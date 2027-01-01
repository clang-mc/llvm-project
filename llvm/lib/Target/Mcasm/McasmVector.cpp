//===-- McasmVector.cpp - Legalize vector dot products for compute --------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// LoopVectorize produces llvm.vector.reduce.add(mul(X, W)). LICM chooses
// where X may be read. Preserve that exact memory operation's position: a
// vector load becomes a sequence of scalar loads into private score slots.
// Fold an affine vector load from a constant object into a provider table.
// No C loop is cloned, unrolled, deleted or interchanged here.
//
//===----------------------------------------------------------------------===//

#include "McasmCompute.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/Analysis/CFG.h"
#include "llvm/Analysis/ConstantFolding.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/ScalarEvolutionExpressions.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/IntrinsicsMcasm.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include "llvm/Transforms/Utils/Local.h"
#include "llvm/Transforms/Utils/ScalarEvolutionExpander.h"

using namespace llvm;

namespace {
constexpr unsigned MaxRows = 4096;
constexpr unsigned MaxCoefficients = 256 * 1024;

struct Dot {
  IntrinsicInst *Sum;
  LoadInst *Input;
  const Loop *SourceLoop;
  const SCEV *Row;
  Value *Select;
  unsigned Count, Width, First;
  Constant *Table;
};

static bool isTable(const Value *V) {
  auto *G = dyn_cast<GlobalVariable>(V);
  return G && G->isConstant() && G->hasDefinitiveInitializer() &&
         !G->isThreadLocal() && !G->isExternallyInitialized();
}

// Reject padding, relocations, poison and partially known constant objects.
// Read each lane using LLVM's data layout, including nested arrays.
static bool appendRows(Value *Base, uint64_t Start, uint64_t Step,
                       unsigned Count, unsigned Width, const DataLayout &DL,
                       SmallVectorImpl<uint32_t> &Weights) {
  auto *GV = dyn_cast<GlobalVariable>(Base);
  if (!isTable(Base) || Start + (Count - 1) * Step + 4 * Width >
                            DL.getTypeAllocSize(GV->getValueType()))
    return false;
  auto *I32 = Type::getInt32Ty(GV->getContext());
  for (unsigned R = 0; R < Count; ++R)
    for (unsigned J = 0; J < Width; ++J) {
      APInt Offset(32, Start + R * Step + 4 * J);
      auto *C = dyn_cast_or_null<ConstantInt>(
          ConstantFoldLoadFromConst(GV->getInitializer(), I32, Offset, DL));
      if (!C)
        return false;
      Weights.push_back(C->getZExtValue());
    }
  return true;
}

// Do not keep a value in caller-clobbered slots through a possible call.
// Library calls and inline assembly count even if their IR memory effects
// are read-only. A path that reloads the input establishes a new snapshot.
static bool crossesCall(LoadInst *X, Instruction *Use,
                        ArrayRef<CallBase *> Calls) {
  SmallPtrSet<BasicBlock *, 1> Reload{X->getParent()};
  for (CallBase *Call : Calls) {
    if (!isPotentiallyReachable(X, Call))
      continue;
    if (Call->getParent() == X->getParent()) {
      if (Call->comesBefore(X))
        continue;
      if (Use->getParent() == X->getParent() && Use->comesBefore(Call))
        continue;
      return true;
    }
    if (Use->getParent() != X->getParent() &&
        isPotentiallyReachable(Call, Use, &Reload))
      return true;
  }
  return false;
}

static std::optional<Dot> selectDot(IntrinsicInst *Sum, LoadInst *X,
                                    LoadInst *W, ScalarEvolution &SE,
                                    unsigned Budget,
                                    ArrayRef<CallBase *> Calls) {
  auto *VT = dyn_cast<FixedVectorType>(X->getType());
  if (!VT || !VT->getElementType()->isIntegerTy(32) ||
      X->getPointerAddressSpace() || W->getPointerAddressSpace() ||
      !X->isSimple() || !W->isSimple() || X->getAlign() < Align(4) ||
      !W->hasOneUse() || X == W)
    return std::nullopt;
  const unsigned Width = VT->getNumElements();
  if (Width < McasmMinDotWidth || Width > McasmVectorSlots)
    return std::nullopt;

  // Strength reduction may have converted the offset to a pointer PHI.
  // Ask SCEV for the actual byte stride instead of matching address syntax.
  const auto *Ptr = SE.getSCEV(W->getPointerOperand());
  const auto *AR = dyn_cast<SCEVAddRecExpr>(Ptr);
  const Loop *L = AR ? AR->getLoop() : nullptr;
  if (AR && (!L->contains(Sum) || !L->contains(W)))
    return std::nullopt;
  // A fully unrolled outer loop leaves one constant address per reduction.
  const auto *First = AR ? AR->getStart() : Ptr;
  const auto *Base = dyn_cast<SCEVUnknown>(SE.getPointerBase(First));
  auto *Start = dyn_cast<SCEVConstant>(SE.removePointerBase(First));
  auto *Step = AR && AR->isAffine()
                   ? dyn_cast<SCEVConstant>(AR->getStepRecurrence(SE))
                   : nullptr;
  if (!Base || crossesCall(X, Sum, Calls))
    return std::nullopt;

  unsigned Count = L ? SE.getSmallConstantMaxTripCount(L) : 1;
  auto *Sel = dyn_cast<SelectInst>(Base->getValue());
  if (Sel && (!Sel->getCondition()->getType()->isIntegerTy(1) ||
              (L && !L->isLoopInvariant(Sel))))
    return std::nullopt;

  // The usual case only needs a counter, even for padded rows. A variable
  // trip count, tiled loop or indirect lookup can instead use the original
  // byte offset when SCEV proves it is a multiple of the row size. The
  // original vector load must be within the object for any defined input.
  const DataLayout &DL = Sum->getDataLayout();
  auto *Ty = Sum->getType();
  const SCEV *Row = SE.getZero(Ty);
  uint64_t Offset = 0, Stride = 4 * Width;
  if (Start &&
      (!AR || (Step && !Step->getAPInt().isNegative() &&
               Step->getAPInt().uge(Stride) && Count && Count <= MaxRows &&
               L->getLoopPreheader() && L->getLoopLatch()))) {
    Offset = Start->getAPInt().getZExtValue();
    if (AR) {
      Stride = Step->getAPInt().getZExtValue();
      Row = SE.getAddRecExpr(Row, SE.getOne(Ty), L, SCEV::FlagAnyWrap);
    }
  } else {
    if (!isTable(Base->getValue()) || !isPowerOf2_64(Stride))
      return std::nullopt;
    auto *GV = cast<GlobalVariable>(Base->getValue());
    const SCEV *Bytes = SE.removePointerBase(Ptr);
    if (SE.getMinTrailingZeros(Bytes) < Log2_64(Stride))
      return std::nullopt;
    Row = SE.getUDivExpr(Bytes, SE.getConstant(Ty, Stride));
    Count = DL.getTypeAllocSize(GV->getValueType()) / Stride;
  }
  if (!Count || Count > MaxRows / (Sel ? 2 : 1) ||
      Count * Width * (Sel ? 2 : 1) > Budget)
    return std::nullopt;

  SmallVector<uint32_t, 128> Weights;
  auto Read = [&](Value *V) {
    return appendRows(V, Offset, Stride, Count, Width, DL, Weights);
  };
  if (Sel ? (!Read(Sel->getTrueValue()) || !Read(Sel->getFalseValue()))
          : !Read(Base->getValue()))
    return std::nullopt;
  auto *Data = ConstantDataArray::get(X->getContext(), ArrayRef(Weights));
  return Dot{Sum,   X,     L, Row, Sel ? Sel->getCondition() : nullptr,
             Count, Width, 0, Data};
}
} // namespace

McasmDotOperand llvm::getMcasmDotOperand(const LoadInst &L) {
  if (!L.hasOneUse() || !L.getType()->getScalarType()->isIntegerTy(32) ||
      !L.isSimple() || L.getPointerAddressSpace() || L.getAlign() < Align(4))
    return McasmDotOperand::None;
  auto *Mul = dyn_cast<BinaryOperator>(*L.user_begin());
  if (!Mul || Mul->getOpcode() != Instruction::Mul || !Mul->hasOneUse())
    return McasmDotOperand::None;
  if (L.getType()->isIntegerTy(32)) {
    auto *Add = dyn_cast<BinaryOperator>(*Mul->user_begin());
    if (!Add || Add->getOpcode() != Instruction::Add)
      return McasmDotOperand::None;
  }
  auto *Other = dyn_cast<LoadInst>(Mul->getOperand(Mul->getOperand(0) == &L));
  if (!Other || !Other->isSimple() || Other->getPointerAddressSpace() ||
      Other->getAlign() < Align(4))
    return McasmDotOperand::None;
  auto Table = [](const LoadInst &Load) {
    SmallVector<const Value *, 2> Objects;
    getUnderlyingObjects(Load.getPointerOperand(), Objects);
    return !Objects.empty() && Objects.size() <= 2 &&
           llvm::all_of(Objects, isTable);
  };
  if (Table(L))
    return McasmDotOperand::Table;
  return Table(*Other) ? McasmDotOperand::Input : McasmDotOperand::None;
}

bool llvm::lowerMcasmVectorDots(Function &F, ScalarEvolution &SE) {
  SmallVector<IntrinsicInst *> Sums;
  SmallVector<CallBase *> Calls;
  for (Instruction &I : instructions(F)) {
    if (auto *II = dyn_cast<IntrinsicInst>(&I)) {
      if (II->getIntrinsicID() == Intrinsic::vector_reduce_add &&
          II->getType()->isIntegerTy(32))
        Sums.push_back(II);
      else if (II->getIntrinsicID() == Intrinsic::mcasm_vset ||
               II->getIntrinsicID() == Intrinsic::mcasm_vdot)
        return false;
      else if (!isa<DbgInfoIntrinsic>(II) &&
               II->getIntrinsicID() !=
                   Intrinsic::experimental_noalias_scope_decl)
        Calls.push_back(II);
    } else if (auto *CB = dyn_cast<CallBase>(&I))
      Calls.push_back(CB);
  }

  SmallVector<Dot, 8> Dots;
  DenseMap<LoadInst *, unsigned> Inputs;
  unsigned Next = 0, Budget = MaxCoefficients;
  for (IntrinsicInst *Sum : Sums) {
    auto *Mul = dyn_cast<BinaryOperator>(Sum->getArgOperand(0));
    if (!Mul || Mul->getOpcode() != Instruction::Mul || !Mul->hasOneUse())
      continue;
    auto *A = dyn_cast<LoadInst>(Mul->getOperand(0));
    auto *B = dyn_cast<LoadInst>(Mul->getOperand(1));
    if (!A || !B)
      continue;
    auto D = selectDot(Sum, A, B, SE, Budget, Calls);
    if (!D)
      D = selectDot(Sum, B, A, SE, Budget, Calls);
    if (!D)
      continue;
    if (D->Table->isNullValue()) {
      Dots.push_back(*D);
      continue;
    }
    if (!Inputs.contains(D->Input)) {
      if (Next + D->Width > McasmVectorSlots)
        continue;
      Inputs[D->Input] = Next;
      Next += D->Width;
    }
    D->First = Inputs.lookup(D->Input);
    Budget -= D->Count * D->Width * (D->Select ? 2 : 1);
    Dots.push_back(*D);
  }
  if (Dots.empty())
    return false;

  // Only after successful selection, legalize each distinct SSA input once.
  // Interleave lane loads and writes. Legalizing a whole vector load first
  // would make every element live at the same time, spilling onto the stack.
  for (auto [X, First] : Inputs) {
    IRBuilder<> B(X);
    for (unsigned J = 0;
         J < cast<FixedVectorType>(X->getType())->getNumElements(); ++J) {
      Value *P =
          B.CreateGEP(B.getInt32Ty(), X->getPointerOperand(), B.getInt32(J));
      auto *Lane = B.CreateAlignedLoad(B.getInt32Ty(), P, Align(4));
      B.CreateIntrinsic(Intrinsic::mcasm_vset, {B.getInt32(First + J), Lane});
    }
  }

  SmallPtrSet<BasicBlock *, 8> Headers;
  {
    SCEVExpander Exp(SE, "vdot");
    for (const Dot &D : Dots) {
      IRBuilder<> B(D.Sum);
      auto *Ty = B.getInt32Ty();
      for (auto *L = D.SourceLoop; L; L = L->getParentLoop())
        Headers.insert(L->getHeader());
      if (D.Table->isNullValue()) {
        D.Sum->replaceAllUsesWith(B.getInt32(0));
        continue;
      }
      Value *Row = Exp.expandCodeFor(D.Row, Ty, D.Sum);
      if (D.Select)
        Row = B.CreateAdd(
            Row, B.CreateSelect(D.Select, B.getInt32(0), B.getInt32(D.Count)));
      auto *Info = MDNode::get(F.getContext(),
                               {ConstantAsMetadata::get(B.getInt32(D.First)),
                                ConstantAsMetadata::get(B.getInt32(D.Width)),
                                ConstantAsMetadata::get(D.Table)});
      Value *Result =
          B.CreateIntrinsic(Intrinsic::mcasm_vdot,
                            {Row, MetadataAsValue::get(F.getContext(), Info)});
      D.Sum->replaceAllUsesWith(Result);
    }
  }
  for (const Dot &D : Dots)
    RecursivelyDeleteTriviallyDeadInstructions(D.Sum);
  for (auto *Header : Headers)
    DeleteDeadPHIs(Header);
  return true;
}
