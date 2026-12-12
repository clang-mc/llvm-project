//===-- McasmLowerBitOps.cpp - Link runtime and lower bitops -------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Mcasm.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PatternMatch.h"
#include "llvm/IR/Type.h"
#include "llvm/Pass.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/KnownBits.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"

using namespace llvm;

bool llvm::useMcasmLookup(const Function &F, CodeGenOptLevel OptLevel) {
  return OptLevel >= CodeGenOptLevel::Default && !F.hasOptSize() &&
         !F.hasOptNone();
}

uint32_t llvm::getMcasmBitOverlap(const BinaryOperator &BO) {
  assert(BO.getType()->isIntegerTy(32) && BO.isBitwiseLogicOp());
  if (BO.getOpcode() == Instruction::Or &&
      cast<PossiblyDisjointInst>(BO).isDisjoint())
    return 0;
  SimplifyQuery Q(BO.getModule()->getDataLayout(), &BO);
  WithCache<const Value *> L(BO.getOperand(0)), R(BO.getOperand(1));
  if (haveNoCommonBitsSet(L, R, Q))
    return 0;
  return (~(L.getKnownBits(Q).Zero | R.getKnownBits(Q).Zero)).getZExtValue();
}

namespace {

static cl::opt<bool> McasmLowerBitopsToLibcalls(
    "mcasm-lower-bitops-to-libcalls", cl::Hidden, cl::init(true),
    cl::desc("Simplify bit operations and lower fallback calls before ISel"));

class McasmLowerBitOpsPass final : public ModulePass {
public:
  static char ID;
  explicit McasmLowerBitOpsPass(CodeGenOptLevel OptLevel)
      : ModulePass(ID), OptLevel(OptLevel) {}

  bool runOnModule(Module &M) override;

private:
  CodeGenOptLevel OptLevel;
};

char McasmLowerBitOpsPass::ID = 0;

static bool isRuntimeFunctionName(StringRef N) {
  return N == "__bit_and" || N == "__bit_or" || N == "__bit_xor" ||
         N == "__bit_not" || N == "__bit_shl" || N == "__bit_shr" ||
         N == "__bit_sar" || N == "__pow2u" || N == "__adddi3" ||
         N == "__subdi3";
}

static FunctionCallee getFn(Module &M, StringRef Name, Type *RetTy,
                            ArrayRef<Type *> Args) {
  return M.getOrInsertFunction(Name, FunctionType::get(RetTy, Args, false));
}

// i32 bit-ops with a compile-time constant operand are lowered natively by the
// backend (SelectionDAG) into mul/div/add/sub sequences, avoiding the __bit_*
// libcalls.  Detect those here so the IR pass leaves them alone and they reach
// the DAG.  For and/or/xor a constant on either side qualifies; for the shifts
// the shift amount (operand 1) must be constant.
static bool hasNativeConstBitOp(BinaryOperator *BO) {
  if (!BO->getType()->isIntegerTy(32))
    return false;
  switch (BO->getOpcode()) {
  case Instruction::And:
  case Instruction::Or:
  case Instruction::Xor:
    return isa<ConstantInt>(BO->getOperand(0)) ||
           isa<ConstantInt>(BO->getOperand(1));
  case Instruction::Shl:
  case Instruction::LShr:
  case Instruction::AShr:
    return isa<ConstantInt>(BO->getOperand(1));
  default:
    return false;
  }
}

static ConstantInt *getRepresentableSignedNarrowConst(ConstantInt *CI64,
                                                      IntegerType *DstTy) {
  if (!CI64 || !CI64->getType()->isIntegerTy(64) || !DstTy)
    return nullptr;
  unsigned BW = DstTy->getBitWidth();
  APInt Narrow = CI64->getValue().trunc(BW);
  if (Narrow.sext(64) != CI64->getValue())
    return nullptr;
  return cast<ConstantInt>(ConstantInt::get(DstTy, Narrow));
}

static bool matchSExtToI64(Value *V, Value *&Src, IntegerType *&SrcTy) {
  auto *SI = dyn_cast<SExtInst>(V);
  if (!SI)
    return false;
  if (!SI->getType()->isIntegerTy(64))
    return false;
  SrcTy = dyn_cast<IntegerType>(SI->getSrcTy());
  if (!SrcTy || SrcTy->getBitWidth() > 32)
    return false;
  Src = SI->getOperand(0);
  return true;
}

static bool isShiftByBitWidthMinusOne(Value *V, Value *X) {
  auto *CI = dyn_cast<ConstantInt>(V);
  if (!CI || !X->getType()->isIntegerTy())
    return false;
  unsigned BW = cast<IntegerType>(X->getType())->getBitWidth();
  return CI->getValue() == BW - 1;
}

static bool matchSignedSignMask(Value *V, Value *X) {
  auto *BO = dyn_cast<BinaryOperator>(V);
  return BO && BO->getOpcode() == Instruction::AShr &&
         BO->getOperand(0) == X &&
         isShiftByBitWidthMinusOne(BO->getOperand(1), X);
}

static Value *buildBranchFriendlyAbs(Instruction &InsertBefore, Value *X,
                                     bool IntMinIsPoison) {
  auto *ITy = cast<IntegerType>(X->getType());
  IRBuilder<> HeadBuilder(&InsertBefore);
  Value *Zero = ConstantInt::get(ITy, 0);
  Value *IsNeg = HeadBuilder.CreateICmpSLT(X, Zero, X->getName() + ".isneg");

  BasicBlock *ThenBB = nullptr;
  BasicBlock *ElseBB = nullptr;
  SplitBlockAndInsertIfThenElse(IsNeg, &InsertBefore, &ThenBB, &ElseBB);

  BasicBlock *TailBB = InsertBefore.getParent();
  IRBuilder<> ThenBuilder(ThenBB->getTerminator());
  Value *NegX = ThenBuilder.CreateNeg(X, X->getName() + ".neg", IntMinIsPoison);

  auto *Phi = PHINode::Create(ITy, 2, X->getName() + ".abs",
                              InsertBefore.getIterator());
  Phi->addIncoming(NegX, ThenBB);
  Phi->addIncoming(X, ElseBB);
  return Phi;
}

static Value *getBitTrickAbsInput(Instruction &I) {
  auto *Sub = dyn_cast<BinaryOperator>(&I);
  if (!Sub || Sub->getOpcode() != Instruction::Sub ||
      !Sub->getType()->isIntegerTy())
    return nullptr;

  Value *Mask = Sub->getOperand(1);
  auto *Xor = dyn_cast<BinaryOperator>(Sub->getOperand(0));
  if (!Xor || Xor->getOpcode() != Instruction::Xor)
    return nullptr;

  Value *X = nullptr;
  if (Xor->getOperand(1) == Mask && matchSignedSignMask(Mask, Xor->getOperand(0)))
    X = Xor->getOperand(0);
  else if (Xor->getOperand(0) == Mask &&
           matchSignedSignMask(Mask, Xor->getOperand(1)))
    X = Xor->getOperand(1);
  else
    return nullptr;

  return X;
}

static Value *matchBitTrickAbs(Instruction &I) {
  Value *X = getBitTrickAbsInput(I);
  if (!X)
    return nullptr;
  return buildBranchFriendlyAbs(I, X, false);
}

static Value *getWordBasePtr(IRBuilder<> &B, Value *Ptr, Type *IntPtrTy) {
  return Ptr;
}

static Value *getByteLane(IRBuilder<> &B, Value *Ptr, Type *IntPtrTy) {
  return ConstantInt::get(IntPtrTy, 0);
}

static Value *getBitShift(IRBuilder<> &B, Value *Lane, Type *IntPtrTy,
                          Type *I32) {
  Value *Shift = B.CreateShl(Lane, ConstantInt::get(IntPtrTy, 3),
                             "mcasm.bitshift");
  if (Shift->getType() != I32)
    Shift = B.CreateTrunc(Shift, I32, "mcasm.bitshift32");
  return Shift;
}

static void expandSubwordStore(StoreInst &SI, SmallVectorImpl<Instruction *> &ToErase,
                               Type *I32, Type *IntPtrTy) {
  Type *Ty = SI.getValueOperand()->getType();
  if (!(Ty->isIntegerTy(8) || Ty->isIntegerTy(16)))
    return;
  if (SI.isVolatile() || SI.isAtomic())
    return;

  IRBuilder<> B(&SI);
  B.SetCurrentDebugLocation(SI.getDebugLoc());

  Value *Ptr = SI.getPointerOperand();
  Value *Lane = getByteLane(B, Ptr, IntPtrTy);
  Value *WordPtr = getWordBasePtr(B, Ptr, IntPtrTy);
  auto *OldWord = B.CreateLoad(I32, WordPtr, "mcasm.oldword");
  OldWord->setAlignment(Align(4));

  Value *Shift = getBitShift(B, Lane, IntPtrTy, I32);
  Value *Stored = B.CreateZExtOrTrunc(SI.getValueOperand(), I32, "mcasm.store32");

  if (Ty->isIntegerTy(8)) {
    Value *Mask = B.CreateShl(ConstantInt::get(I32, 0xFF), Shift, "mcasm.mask");
    Value *Cleared =
        B.CreateAnd(OldWord, B.CreateXor(Mask, ConstantInt::get(I32, -1)),
                    "mcasm.cleared");
    Value *Inserted = B.CreateShl(
        B.CreateAnd(Stored, ConstantInt::get(I32, 0xFF)), Shift,
        "mcasm.inserted");
    auto *NewStore = B.CreateStore(B.CreateOr(Cleared, Inserted), WordPtr);
    NewStore->setAlignment(Align(4));
    ToErase.push_back(&SI);
    return;
  }

  bool SingleWordHalfword = SI.getAlign() >= Align(2);
  if (SingleWordHalfword) {
    Value *Mask =
        B.CreateShl(ConstantInt::get(I32, 0xFFFF), Shift, "mcasm.mask16");
    Value *Cleared =
        B.CreateAnd(OldWord, B.CreateXor(Mask, ConstantInt::get(I32, -1)),
                    "mcasm.cleared16");
    Value *Inserted = B.CreateShl(
        B.CreateAnd(Stored, ConstantInt::get(I32, 0xFFFF)), Shift,
        "mcasm.inserted16");
    auto *NewStore = B.CreateStore(B.CreateOr(Cleared, Inserted), WordPtr);
    NewStore->setAlignment(Align(4));
    ToErase.push_back(&SI);
    return;
  }

  Value *LowByte = B.CreateAnd(Stored, ConstantInt::get(I32, 0xFF), "mcasm.lo");
  Value *HighByte = B.CreateAnd(B.CreateLShr(Stored, ConstantInt::get(I32, 8)),
                                ConstantInt::get(I32, 0xFF), "mcasm.hi");

  Value *LowMask =
      B.CreateShl(ConstantInt::get(I32, 0xFF), Shift, "mcasm.lowmask");
  Value *LowCleared =
      B.CreateAnd(OldWord, B.CreateXor(LowMask, ConstantInt::get(I32, -1)),
                  "mcasm.lowcleared");
  Value *LowInserted = B.CreateShl(LowByte, Shift, "mcasm.lowinserted");
  auto *FirstStore = B.CreateStore(B.CreateOr(LowCleared, LowInserted), WordPtr);
  FirstStore->setAlignment(Align(4));

  Value *NextPtrInt =
      B.CreateAdd(B.CreatePtrToInt(Ptr, IntPtrTy), ConstantInt::get(IntPtrTy, 1),
                  "mcasm.nextptrint");
  Value *NextPtr = B.CreateIntToPtr(NextPtrInt, Ptr->getType(), "mcasm.nextptr");
  Value *NextLane = getByteLane(B, NextPtr, IntPtrTy);
  Value *NextWordPtr = getWordBasePtr(B, NextPtr, IntPtrTy);
  auto *NextOld = B.CreateLoad(I32, NextWordPtr, "mcasm.nextoldword");
  NextOld->setAlignment(Align(4));
  Value *NextShift = getBitShift(B, NextLane, IntPtrTy, I32);
  Value *NextMask =
      B.CreateShl(ConstantInt::get(I32, 0xFF), NextShift, "mcasm.nextmask");
  Value *NextCleared =
      B.CreateAnd(NextOld, B.CreateXor(NextMask, ConstantInt::get(I32, -1)),
                  "mcasm.nextcleared");
  Value *NextInserted =
      B.CreateShl(HighByte, NextShift, "mcasm.nextinserted");
  auto *SecondStore =
      B.CreateStore(B.CreateOr(NextCleared, NextInserted), NextWordPtr);
  SecondStore->setAlignment(Align(4));
  (void)FirstStore;
  (void)SecondStore;
  ToErase.push_back(&SI);
}

static Value *branchifySelect(SelectInst &Sel) {
  BasicBlock *ThenBB = nullptr;
  BasicBlock *ElseBB = nullptr;
  SplitBlockAndInsertIfThenElse(Sel.getCondition(), &Sel, &ThenBB, &ElseBB);

  auto *Phi = PHINode::Create(Sel.getType(), 2, Sel.getName() + ".branch",
                              Sel.getIterator());
  Phi->addIncoming(Sel.getTrueValue(), ThenBB);
  Phi->addIncoming(Sel.getFalseValue(), ElseBB);
  return Phi;
}

// Extract the masked portion using two shifts that share the same scale.
// Using an arithmetic shift is safe because the left shift or low-bit mask
// discards sign extension, including for shifts by 0 and 31.
static Value *tryVariableMask(IRBuilder<> &B, Value *X, Value *Mask) {
  using namespace PatternMatch;
  Value *N = nullptr;
  if (match(Mask, m_Shl(m_One(), m_Value(N))))
    return B.CreateShl(B.CreateAnd(B.CreateAShr(X, N), 1), N);
  if (match(Mask, m_Shl(m_AllOnes(), m_Value(N))))
    return B.CreateShl(B.CreateAShr(X, N), N);
  if (match(Mask, m_Not(m_Shl(m_AllOnes(), m_Value(N)))) ||
      match(Mask, m_Add(m_Shl(m_One(), m_Value(N)), m_AllOnes())) ||
      match(Mask, m_Sub(m_Shl(m_One(), m_Value(N)), m_One())))
    return B.CreateSub(X, B.CreateShl(B.CreateAShr(X, N), N));
  return nullptr;
}

// Replace bitwise operations while the operands still expose known bits.
static Value *tryNativeBitOp(BinaryOperator &BO, bool EnableLookup) {
  if (!BO.getType()->isIntegerTy(32) || hasNativeConstBitOp(&BO))
    return nullptr;
  IRBuilder<> B(&BO);
  Value *L = BO.getOperand(0), *R = BO.getOperand(1);
  if (BO.getOpcode() == Instruction::Shl) {
    if (computeKnownBits(R, SimplifyQuery(BO.getModule()->getDataLayout(), &BO))
            .countMaxActiveBits() <= 1)
      return B.CreateMul(L, B.CreateAdd(R, B.getInt32(1)));
    return nullptr;
  }
  assert(BO.isBitwiseLogicOp());

  // Only one XOR result bit is observed (e.g. the sign of a float).
  // Clear lower bits to prevent carries into the observed bit.
  if (BO.getOpcode() == Instruction::Xor && BO.hasOneUse()) {
    auto *User = dyn_cast<BinaryOperator>(*BO.user_begin());
    if (User && User->getOpcode() == Instruction::And) {
      auto *Mask = dyn_cast<ConstantInt>(User->getOperand(1));
      if (Mask && Mask->getValue().isPowerOf2())
        return Mask->isOne()
                   ? B.CreateAdd(L, R)
                   : B.CreateAdd(B.CreateAnd(L, Mask), B.CreateAnd(R, Mask));
    }
  }

  uint32_t Overlap = getMcasmBitOverlap(BO);
  if (!Overlap)
    return BO.getOpcode() == Instruction::And ? B.getInt32(0)
                                              : B.CreateAdd(L, R);
  // OR = L + R - (L & R), XOR = L + R - 2*(L & R). The top
  // overlap bit contributes nothing to the XOR correction modulo 2^32.
  if (BO.getOpcode() == Instruction::Xor) {
    Overlap &= 0x7fffffff;
    if (!Overlap)
      return B.CreateAdd(L, R);
  }

  Value *Common = tryVariableMask(B, L, R);
  if (!Common)
    Common = tryVariableMask(B, R, L);
  if (!Common) {
    unsigned Bits = llvm::popcount(Overlap);
    if (!useMcasmBitProducts(Overlap, EnableLookup) ||
        (BO.getFunction()->hasOptSize() && Bits > 1))
      return nullptr;
    // For a small overlap compute just the common digits. Scale one
    // operand to 0 or 1, leaving the other at its original bit position.
    Common = B.getInt32(0);
    while (Overlap) {
      unsigned Index = llvm::countr_zero(Overlap);
      uint32_t Mask = 1u << Index;
      Value *Bit = B.CreateAnd(B.CreateLShr(R, Index), 1);
      Common = B.CreateAdd(Common, B.CreateMul(B.CreateAnd(L, Mask), Bit));
      Overlap &= Overlap - 1;
    }
  }
  if (BO.getOpcode() == Instruction::And)
    return Common;
  if (BO.getOpcode() == Instruction::Xor)
    Common = B.CreateAdd(Common, Common);
  return B.CreateSub(B.CreateAdd(L, R), Common);
}

// Recognize trunc((zext A * zext B) >> S) before type legalization
// splits the product. Two 15-bit digits per input keep both partial
// products and the sum of cross products plus carry below INT_MAX.
// This covers fixed-point math and the 24-bit significands of binary32.
static bool lowerScaledProduct(TruncInst &Trunc, const DataLayout &DL) {
  if (!Trunc.getType()->isIntegerTy(32))
    return false;
  auto *Shift = dyn_cast<BinaryOperator>(Trunc.getOperand(0));
  if (!Shift || Shift->getOpcode() != Instruction::LShr ||
      !Shift->getType()->isIntegerTy(64) || !Shift->hasOneUse())
    return false;
  auto *Amount = dyn_cast<ConstantInt>(Shift->getOperand(1));
  auto *Mul = dyn_cast<BinaryOperator>(Shift->getOperand(0));
  if (!Amount || Amount->getZExtValue() < 15 || Amount->getZExtValue() >= 60 ||
      !Mul || Mul->getOpcode() != Instruction::Mul || !Mul->hasOneUse())
    return false;
  auto *A = dyn_cast<ZExtInst>(Mul->getOperand(0));
  auto *B = dyn_cast<ZExtInst>(Mul->getOperand(1));
  if (!A || !B || A->getSrcTy() != Trunc.getType() ||
      B->getSrcTy() != Trunc.getType())
    return false;
  Value *X = A->getOperand(0), *Y = B->getOperand(0);
  SimplifyQuery Q(DL, &Trunc);
  if (computeKnownBits(X, Q).countMaxActiveBits() > 30 ||
      computeKnownBits(Y, Q).countMaxActiveBits() > 30)
    return false;

  IRBuilder<> IR(&Trunc);
  Value *XL = IR.CreateAnd(X, 32767), *XH = IR.CreateLShr(X, 15);
  Value *YL = IR.CreateAnd(Y, 32767), *YH = IR.CreateLShr(Y, 15);
  Value *Carry = IR.CreateLShr(IR.CreateMul(XL, YL), 15);
  Value *Cross = IR.CreateAdd(IR.CreateMul(XH, YL), IR.CreateMul(XL, YH));
  Cross = IR.CreateAdd(Cross, Carry);
  Value *High = IR.CreateMul(XH, YH);
  unsigned S = Amount->getZExtValue();
  Value *Result;
  if (S < 30)
    Result =
        IR.CreateAdd(IR.CreateShl(High, 30 - S), IR.CreateLShr(Cross, S - 15));
  else
    Result =
        IR.CreateLShr(IR.CreateAdd(High, IR.CreateLShr(Cross, 15)), S - 30);

  Trunc.replaceAllUsesWith(Result);
  Trunc.eraseFromParent();
  Shift->eraseFromParent();
  Mul->eraseFromParent();
  return true;
}

bool McasmLowerBitOpsPass::runOnModule(Module &M) {
  bool Changed = false;

  if (!McasmLowerBitopsToLibcalls)
    return false;

  LLVMContext &Ctx = M.getContext();
  Type *I32 = Type::getInt32Ty(Ctx);
  Type *I64 = Type::getInt64Ty(Ctx);

  // Keep subword loads in IR so SelectionDAG lowering can preserve byte
  // semantics. Rewrite subword stores here into explicit i32 RMW sequences to
  // avoid pathological byte-store DAG lowering.
  {
    SmallVector<Instruction *, 128> ToEraseMem;
    for (Function &F : M) {
      if (F.isDeclaration() || isRuntimeFunctionName(F.getName()))
        continue;

      for (BasicBlock &BB : F) {
        for (Instruction &I : BB) {
          if (auto *SI = dyn_cast<StoreInst>(&I)) {
            expandSubwordStore(*SI, ToEraseMem, I32, Type::getInt32Ty(Ctx));
            if (!ToEraseMem.empty() && ToEraseMem.back() == SI)
              Changed = true;
          }
        }
      }
    }

    for (auto It = ToEraseMem.rbegin(), End = ToEraseMem.rend(); It != End;
         ++It)
      (*It)->eraseFromParent();
  }

  SmallVector<Instruction *, 128> ToErase;

  for (Function &F : M) {
    if (F.isDeclaration() || isRuntimeFunctionName(F.getName()))
      continue;

    bool EnableLookup = useMcasmLookup(F, OptLevel);
    SmallVector<SelectInst *, 32> SelectsToBranchify;
    SmallVector<Instruction *, 16> AbsToBranchify;
    SmallVector<BinaryOperator *, 8> BitOps;
    for (BasicBlock &BB : F) {
      for (Instruction &I : make_early_inc_range(BB)) {
        if (auto *Trunc = dyn_cast<TruncInst>(&I)) {
          Changed |= lowerScaledProduct(*Trunc, M.getDataLayout());
          continue;
        }

        if (auto *BO = dyn_cast<BinaryOperator>(&I))
          if (BO->isBitwiseLogicOp() || BO->getOpcode() == Instruction::Shl)
            BitOps.push_back(BO);

        if (auto *Sel = dyn_cast<SelectInst>(&I)) {
          if (Sel->getType()->isIntegerTy(32) || Sel->getType()->isIntegerTy(64))
            SelectsToBranchify.push_back(Sel);
          continue;
        }

        if (auto *II = dyn_cast<IntrinsicInst>(&I)) {
          if (II->getIntrinsicID() == Intrinsic::abs &&
              II->getType()->isIntegerTy(32)) {
            AbsToBranchify.push_back(II);
            continue;
          }
        }

        if (I.getType()->isIntegerTy(32) && getBitTrickAbsInput(I)) {
          AbsToBranchify.push_back(&I);
          continue;
        }
      }
    }

    // Visit consumers first so that masks and shifts on their inputs are
    // still visible to ValueTracking.
    for (BinaryOperator *BO : reverse(BitOps)) {
      if (Value *V = tryNativeBitOp(*BO, EnableLookup)) {
        BO->replaceAllUsesWith(V);
        BO->eraseFromParent();
        Changed = true;
      }
    }

    for (SelectInst *Sel : SelectsToBranchify) {
      if (!Sel->getParent())
        continue;
      Value *BrSel = branchifySelect(*Sel);
      Sel->replaceAllUsesWith(BrSel);
      ToErase.push_back(Sel);
      Changed = true;
    }

    for (Instruction *I : AbsToBranchify) {
      if (!I->getParent())
        continue;

      Value *AbsV = nullptr;
      if (auto *II = dyn_cast<IntrinsicInst>(I)) {
        bool IntMinIsPoison =
            cast<ConstantInt>(II->getArgOperand(1))->isOne();
        AbsV = buildBranchFriendlyAbs(*II, II->getArgOperand(0), IntMinIsPoison);
      } else {
        AbsV = matchBitTrickAbs(*I);
      }
      if (!AbsV)
        continue;

      I->replaceAllUsesWith(AbsV);
      ToErase.push_back(I);
      Changed = true;
    }

    SmallVector<PHINode *, 16> PhisToErase;
    for (BasicBlock &BB : F) {
      for (Instruction &I : BB) {
        if (auto *Sel = dyn_cast<SelectInst>(&I)) {
          if (!Sel->getType()->isIntegerTy(64))
            continue;

          Value *Src = nullptr, *Other = nullptr;
          IntegerType *SrcTy = nullptr;
          Value *TrueV = Sel->getTrueValue();
          Value *FalseV = Sel->getFalseValue();

          bool TrueIsSExt = matchSExtToI64(TrueV, Src, SrcTy);
          if (TrueIsSExt) {
            Other = FalseV;
          } else {
            bool FalseIsSExt = matchSExtToI64(FalseV, Src, SrcTy);
            if (!FalseIsSExt)
              continue;
            Other = TrueV;
          }
          auto *OtherCI = dyn_cast<ConstantInt>(Other);
          ConstantInt *NarrowC = getRepresentableSignedNarrowConst(OtherCI, SrcTy);
          if (!NarrowC)
            continue;

          IRBuilder<> B(Sel);
          Value *NarrowSel = TrueIsSExt
                                 ? B.CreateSelect(Sel->getCondition(), Src, NarrowC)
                                 : B.CreateSelect(Sel->getCondition(), NarrowC, Src);
          Value *Wide = B.CreateSExt(NarrowSel, I64);
          Sel->replaceAllUsesWith(Wide);
          ToErase.push_back(Sel);
          Changed = true;
          continue;
        }

        if (auto *Phi = dyn_cast<PHINode>(&I)) {
          if (!Phi->getType()->isIntegerTy(64))
            continue;
          if (Phi->getNumIncomingValues() < 2)
            continue;

          IntegerType *SrcTy = nullptr;
          bool Valid = true;
          bool HasSExtArm = false;
          SmallVector<ConstantInt *, 4> PendingConsts;
          for (unsigned Idx = 0; Idx < Phi->getNumIncomingValues(); ++Idx) {
            BasicBlock *Pred = Phi->getIncomingBlock(Idx);
            if (Pred == Phi->getParent()) {
              Valid = false;
              break;
            }
            Value *InV = Phi->getIncomingValue(Idx);
            Value *Src = nullptr;
            IntegerType *ThisTy = nullptr;
            if (matchSExtToI64(InV, Src, ThisTy)) {
              HasSExtArm = true;
              if (!SrcTy)
                SrcTy = ThisTy;
              else if (SrcTy != ThisTy) {
                Valid = false;
                break;
              }
              continue;
            }
            auto *CI = dyn_cast<ConstantInt>(InV);
            if (!CI || !CI->getType()->isIntegerTy(64)) {
              Valid = false;
              break;
            }
            PendingConsts.push_back(CI);
          }
          if (!Valid || !HasSExtArm || !SrcTy)
            continue;
          for (ConstantInt *CI : PendingConsts) {
            if (!getRepresentableSignedNarrowConst(CI, SrcTy)) {
              Valid = false;
              break;
            }
          }
          if (!Valid)
            continue;

          auto *NarrowPhi =
              PHINode::Create(SrcTy, Phi->getNumIncomingValues(),
                              Phi->getName() + ".narrow", Phi->getIterator());
          for (unsigned Idx = 0; Idx < Phi->getNumIncomingValues(); ++Idx) {
            Value *InV = Phi->getIncomingValue(Idx);
            Value *Src = nullptr;
            IntegerType *ThisTy = nullptr;
            if (matchSExtToI64(InV, Src, ThisTy)) {
              NarrowPhi->addIncoming(Src, Phi->getIncomingBlock(Idx));
            } else {
              auto *CI = cast<ConstantInt>(InV);
              NarrowPhi->addIncoming(
                  getRepresentableSignedNarrowConst(CI, SrcTy),
                  Phi->getIncomingBlock(Idx));
            }
          }
          IRBuilder<> B(Phi->getParent(), Phi->getParent()->getFirstNonPHIIt());
          Value *Wide = B.CreateSExt(NarrowPhi, I64);
          Phi->replaceAllUsesWith(Wide);
          PhisToErase.push_back(Phi);
          Changed = true;
          continue;
        }

        // Leave intersections visible to SelectionDAG for digit selection
        // and sharing across AND, OR and XOR. Keep compact libcalls for size.
        if (EnableLookup)
          continue;
        auto *BO = dyn_cast<BinaryOperator>(&I);
        if (!BO || !BO->isBitwiseLogicOp() || !BO->getType()->isIntegerTy(32) ||
            hasNativeConstBitOp(BO) || BO->use_empty())
          continue;

        StringRef Name = BO->getOpcode() == Instruction::And  ? "__bit_and"
                         : BO->getOpcode() == Instruction::Or ? "__bit_or"
                                                              : "__bit_xor";
        FunctionCallee Helper = getFn(M, Name, I32, {I32, I32});
        IRBuilder<> B(BO);
        BO->replaceAllUsesWith(
            B.CreateCall(Helper, {BO->getOperand(0), BO->getOperand(1)}));
        ToErase.push_back(BO);
        Changed = true;
      }
    }

    for (auto It = PhisToErase.rbegin(), End = PhisToErase.rend(); It != End;
         ++It)
      (*It)->eraseFromParent();
  }

  for (auto It = ToErase.rbegin(), End = ToErase.rend(); It != End; ++It)
    (*It)->eraseFromParent();

  return Changed;
}

} // namespace

Pass *llvm::createMcasmLowerBitOpsPass(CodeGenOptLevel OptLevel) {
  return new McasmLowerBitOpsPass(OptLevel);
}
