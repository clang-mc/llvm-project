//===-- McasmPrepareF32.cpp - Guard local f32 expressions -----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// A native compute expression cannot decode infinities or NaNs. For arithmetic
// without a finite-math contract, guard a bounded, single-block expression
// immediately before its last operation. Only its pure operations are repeated
// in the fast arm. SelectionDAG sees ordinary LLVM floating-point operations
// with proven nnan/ninf facts. The original operations remain the slow arm.
// A read-only reduction can carry its accumulator in an FPR until either
// normal completion or an edge into a software continuation.
//
//===----------------------------------------------------------------------===//

#include "McasmCompute.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/MDBuilder.h"
#include "llvm/Pass.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include <algorithm>
#include <cmath>
#include <optional>

using namespace llvm;

namespace {
cl::opt<bool> F32Reductions("mcasm-f32-reductions", cl::Hidden, cl::init(true),
                            cl::desc("Keep guarded reductions in Mcasm FPRs"));

static bool supported(const Instruction &I) {
  if (!I.getType()->isFloatTy())
    return false;
  switch (I.getOpcode()) {
  case Instruction::FAdd:
  case Instruction::FSub:
  case Instruction::FMul:
    return true;
  case Instruction::FDiv:
    return useMcasmSingleF32() && llvm::all_of(I.operands(), [](Value *V) {
      return isa<Argument, PHINode, FreezeInst, LoadInst, ConstantFP>(V);
    });
  case Instruction::Call: {
    const auto *II = dyn_cast<IntrinsicInst>(&I);
    return II && !II->hasOperandBundles() && !II->isMustTailCall() &&
           !II->isConvergent() && !II->cannotDuplicate() &&
           (II->getIntrinsicID() == Intrinsic::fmuladd ||
            II->getIntrinsicID() == Intrinsic::sqrt);
  }
  default:
    return false;
  }
}

// For inputs bounded by 2^E, the magnitude is at most
// 2^(Exponent + Degree * E), including after round-to-nearest. Constrain E
// at every step, so a small final result cannot hide an overflowing product.
// A finite square is nonnegative even if its operands have a negative zero.
struct Range {
  unsigned Exponent;
  bool NonNegative = false;
  bool NoNegZero = false;
  unsigned Expanded = 1;
  unsigned Degree = 0;
};

class Expression {
  unsigned InputExponent = 127;
  Instruction &Root;
  SmallSetVector<Value *, 8> Inputs;
  SmallVector<Instruction *, 12> Order;
  DenseMap<Value *, Range> Ranges;
  unsigned Arithmetic = 0;
  SmallVector<std::pair<Value *, Value *>, 4> Terms;
  bool Additive = true;

  static Range product(Range X, Range Y, bool Square) {
    return {X.Exponent + Y.Exponent, Square, Square,
            X.Expanded + Y.Expanded + 1, X.Degree + Y.Degree};
  }

  static Range sum(Range X, Range Y, bool Sub = false) {
    return {std::max(X.Exponent, Y.Exponent) + 1,
            !Sub && X.NonNegative && Y.NonNegative,
            X.NoNegZero || (!Sub && Y.NoNegZero), X.Expanded + Y.Expanded + 1,
            std::max(X.Degree, Y.Degree)};
  }

  std::optional<Range> collect(Value *V, unsigned Depth = 0) {
    if (Depth > 12 || Arithmetic > 12 || Inputs.size() > 8)
      return std::nullopt;
    if (auto It = Ranges.find(V); It != Ranges.end())
      return It->second;
    if (auto *Const = dyn_cast<ConstantFP>(V)) {
      const APFloat &F = Const->getValueAPF();
      if (!F.isFinite())
        return std::nullopt;
      int Power = 0;
      double Fraction = std::frexp(std::abs(F.convertToDouble()), &Power);
      unsigned Bound = std::max(0, Power - int(Fraction == 0.5));
      if (Bound > 127)
        return std::nullopt;
      return Range{Bound, !F.isNegative(), !F.isNegZero()};
    }
    auto *Load = dyn_cast<LoadInst>(V);
    if (isa<Argument, PHINode, FreezeInst>(V) || (Load && Load->isSimple())) {
      Inputs.insert(V);
      return Range{0, false, false, 1, 1};
    }

    auto *I = dyn_cast<Instruction>(V);
    if (!I || I->getParent() != Root.getParent() || !supported(*I))
      return std::nullopt;
    // The finite fast-math case goes straight to SelectionDAG. Optional
    // contraction alone is compatible with two binary32 roundings.
    FastMathFlags FMF = I->getFastMathFlags();
    FMF.setAllowContract(false);
    if (FMF.any())
      return std::nullopt;
    auto X = collect(I->getOperand(0), Depth + 1);
    if (!X)
      return std::nullopt;
    Range R;
    auto *II = dyn_cast<IntrinsicInst>(I);
    if (II && II->getIntrinsicID() == Intrinsic::sqrt) {
      if (!X->NonNegative)
        return std::nullopt;
      R = {(X->Exponent + 1) / 2, true, X->NoNegZero, X->Expanded + 1,
           (X->Degree + 1) / 2};
    } else {
      auto Y = collect(I->getOperand(1), Depth + 1);
      if (!Y)
        return std::nullopt;
      if (I->getOpcode() == Instruction::FDiv) {
        if (I != &Root)
          return std::nullopt;
        if (auto *C = dyn_cast<ConstantFP>(I->getOperand(1)))
          if (!C->getValueAPF().isNormal())
            return std::nullopt;
        // A dedicated quotient guard checks both biased exponents.
        R = {127, false, false, 3};
      } else if (I->getOpcode() == Instruction::FMul || II) {
        R = product(*X, *Y, I->getOperand(0) == I->getOperand(1));
        if (II) {
          auto Z = collect(I->getOperand(2), Depth + 1);
          if (!Z)
            return std::nullopt;
          R = sum(R, *Z);
          ++Arithmetic;
        }
      } else {
        R = sum(*X, *Y, I->getOpcode() == Instruction::FSub);
      }
    }
    if (R.Exponent > 127 || R.Expanded > 32)
      return std::nullopt;
    if (R.Degree)
      InputExponent = std::min(InputExponent, (127 - R.Exponent) / R.Degree);
    ++Arithmetic;
    Ranges.try_emplace(V, R);
    Order.push_back(I);
    return R;
  }

  // For sums of up to four products, pair the exponents. This admits
  // e.g. 2^100 * 2^-100 without relaxing the bounds on either operand.
  bool collectTerms(Value *V) {
    if (Terms.size() == 4)
      return false;
    if (Inputs.contains(V)) {
      Terms.emplace_back(V, nullptr);
      return true;
    }
    auto *I = dyn_cast<Instruction>(V);
    if (!I)
      return false;
    if (I->getOpcode() == Instruction::FDiv)
      return false;
    Value *X = I->getOperand(0);
    if (auto *II = dyn_cast<IntrinsicInst>(I))
      if (II->getIntrinsicID() == Intrinsic::sqrt)
        return collectTerms(X);
    Value *Y = I->getOperand(1);
    if (I->getOpcode() == Instruction::FAdd ||
        I->getOpcode() == Instruction::FSub) {
      Additive &= I->getOpcode() == Instruction::FAdd;
      return collectTerms(X) && collectTerms(Y);
    }
    if (!Inputs.contains(X) || !Inputs.contains(Y))
      return false;
    Terms.emplace_back(X, Y);
    return !isa<IntrinsicInst>(I) || collectTerms(I->getOperand(2));
  }

  // The only way finite addition can give -0 is -0 + -0. A raw final
  // addend provides a cheap witness. For a difference inspect only the LHS.
  Value *zeroWitness() const {
    if (auto *II = dyn_cast<IntrinsicInst>(&Root))
      return II->getIntrinsicID() == Intrinsic::fmuladd &&
                     Inputs.contains(II->getOperand(2))
                 ? II->getOperand(2)
                 : nullptr;
    if (Root.getOpcode() == Instruction::FAdd &&
        Inputs.contains(Root.getOperand(1)))
      return Root.getOperand(1);
    if ((Root.getOpcode() == Instruction::FAdd ||
         Root.getOpcode() == Instruction::FSub) &&
        Inputs.contains(Root.getOperand(0)))
      return Root.getOperand(0);
    return nullptr;
  }

  // For a sum of finite products that rounded to zero, the result is
  // -0 iff *every* term has negative sign. Opposite nonzero terms cancel
  // to +0; if every term is negative none can cancel, so each must itself
  // have rounded to -0. Inspect the original bits, including signed zeros.
  // Clamp to [-1,0] to extract a sign. The low bit of the difference
  // gives XOR; the minimum combines the resulting 0/1 predicates.
  Value *zeroSign(IRBuilder<> &B, const DenseMap<Value *, Value *> &Values) {
    auto Sign = [&](Value *V) -> Value * {
      if (auto *C = dyn_cast<ConstantFP>(V))
        return B.getInt32(C->isNegative() ? -1 : 0);
      Value *Bits = B.CreateBitCast(Values.lookup(V), B.getInt32Ty());
      Value *Low =
          B.CreateBinaryIntrinsic(Intrinsic::smin, Bits, B.getInt32(0));
      return B.CreateBinaryIntrinsic(Intrinsic::smax, Low, B.getInt32(-1));
    };
    Value *All = nullptr;
    for (auto [X, Y] : Terms) {
      Value *Diff = B.CreateSub(Sign(X), Y ? Sign(Y) : B.getInt32(0));
      Value *Negative = B.CreateAnd(Diff, 1);
      All = All ? B.CreateBinaryIntrinsic(Intrinsic::smin, All, Negative)
                : Negative;
    }
    return B.CreateBitCast(B.CreateShl(All, 31), B.getFloatTy());
  }

  Value *emitFast(IRBuilder<> &B, DenseMap<Value *, Value *> &Values) {
    FastMathFlags FMF;
    FMF.setNoNaNs();
    FMF.setNoInfs();
    B.setFastMathFlags(FMF);
    for (Instruction *I : Order) {
      B.SetCurrentDebugLocation(I->getDebugLoc());
      auto operand = [&](unsigned N) {
        Value *V = I->getOperand(N);
        return isa<ConstantFP>(V) ? V : Values.lookup(V);
      };
      Value *X = operand(0);
      switch (I->getOpcode()) {
      case Instruction::FAdd:
        Values[I] = B.CreateFAdd(X, operand(1));
        break;
      case Instruction::FSub:
        Values[I] = B.CreateFSub(X, operand(1));
        break;
      case Instruction::FDiv:
        Values[I] = B.CreateFDiv(X, operand(1));
        break;
      case Instruction::FMul:
        Values[I] = B.CreateFMul(X, operand(1));
        break;
      case Instruction::Call:
        if (cast<IntrinsicInst>(I)->getIntrinsicID() == Intrinsic::sqrt)
          Values[I] = B.CreateUnaryIntrinsic(Intrinsic::sqrt, X);
        else
          Values[I] = B.CreateFAdd(B.CreateFMul(X, operand(1)), operand(2));
        break;
      default:
        llvm_unreachable("unexpected f32 operation");
      }
    }
    return Values.lookup(&Root);
  }

  bool guardReduction();

  void guard(bool NoNegZero) {
    IRBuilder<> B(&Root);
    DenseMap<Value *, Value *> Values;
    DenseMap<Value *, Value *> Exponents;
    Value *Highest = nullptr;
    bool Paired = collectTerms(&Root);
    bool Repair = Paired && Additive;
    bool Divide = Root.getOpcode() == Instruction::FDiv;
    if (Arithmetic == 1 && (Divide || Root.getOpcode() == Instruction::FMul)) {
      // Even when one operand is a constant, a zero product or quotient
      // has the XOR of the original signs, including underflow.
      Terms.clear();
      Terms.emplace_back(Root.getOperand(0), Root.getOperand(1));
      Repair = true;
    }
    Value *Witness = NoNegZero || Repair ? nullptr : zeroWitness();
    Value *SignOK = nullptr;
    for (Value *Input : Inputs) {
      // A guard and its computation must observe the same bits, even for
      // an undef input. Never duplicate or move the actual input loads.
      Value *Frozen = B.CreateFreeze(Input);
      Values[Input] = Frozen;
      Value *Bits = B.CreateBitCast(Frozen, B.getInt32Ty());
      Value *Exponent = B.CreateAnd(B.CreateLShr(Bits, 23), 255);
      Exponents[Input] = Exponent;
      Highest =
          Highest ? B.CreateBinaryIntrinsic(Intrinsic::smax, Highest, Exponent)
                  : Exponent;
      if (Input == Witness)
        SignOK = B.CreateICmpNE(Bits, B.getInt32(INT32_MIN));
    }
    unsigned Limit = InputExponent + 126;
    if (Divide) {
      auto exponent = [&](Value *V) -> Value * {
        if (auto *C = dyn_cast<ConstantFP>(V))
          return B.getInt32(C->getValueAPF().bitcastToAPInt().extractBitsAsZExtValue(8, 23));
        return Exponents.lookup(V);
      };
      Value *X = exponent(Root.getOperand(0));
      Value *Y = exponent(Root.getOperand(1));
      // Exclude specials and non-normal divisors. A difference of at
      // most 126 then implies |x/y| < 2^127, including subnormal x.
      Limit = 254;
      Highest = B.CreateBinaryIntrinsic(Intrinsic::smax, Highest,
                                        B.CreateSub(B.getInt32(255), Y));
      Highest = B.CreateBinaryIntrinsic(
          Intrinsic::smax, Highest, B.CreateAdd(B.CreateSub(X, Y), B.getInt32(128)));
    } else if (Paired && Arithmetic == 1 && Root.getOpcode() == Instruction::FMul) {
      Value *X = Exponents.lookup(Root.getOperand(0));
      Value *Y = Exponents.lookup(Root.getOperand(1));
      Limit = 379;
      Highest = B.CreateBinaryIntrinsic(Intrinsic::smax, B.CreateAdd(X, Y),
                                        B.CreateAdd(Highest, B.getInt32(125)));
    } else if (Paired && Arithmetic > 1) {
      // |x| < 2^(max(1,E)-126). E1+E2 <= 377 bounds a product
      // by 2^125 and a sum of four by 2^127. E=0 needs no correction
      // here: the other E is at most 254. H+123 rejects E=255.
      Limit = 377;
      Highest = B.CreateAdd(Highest, B.getInt32(Limit - 254));
      for (auto [X, Y] : Terms) {
        Value *EY = Y ? Exponents.lookup(Y) : B.getInt32(127);
        Value *Pair = B.CreateAdd(Exponents.lookup(X), EY);
        Highest = B.CreateBinaryIntrinsic(Intrinsic::smax, Highest, Pair);
      }
    }
    Value *Safe = B.CreateICmpSLE(Highest, B.getInt32(Limit));
    if (SignOK)
      Safe = B.CreateAnd(Safe, SignOK);

    MDBuilder MD(B.getContext());
    Instruction *Fast, *Slow;
    SplitBlockAndInsertIfThenElse(Safe, &Root, &Fast, &Slow,
                                  MD.createBranchWeights(1024, 1));
    Fast->getParent()->setName("compute.f32");
    Slow->getParent()->setName("soft.f32");
    B.SetInsertPoint(Fast);
    Value *Result = emitFast(B, Values);
    BasicBlock *ZeroBlock = nullptr;
    Value *SignedZero = nullptr;
    if (!NoNegZero) {
      // Canonicalize before crossing the storage boundary. Only zero
      // needs sign recovery, or a replay for more general expressions.
      Result = B.CreateFAdd(Result, ConstantFP::getZero(B.getFloatTy()));
      if (!SignOK) {
        Value *Zero = B.CreateICmpEQ(B.CreateBitCast(Result, B.getInt32Ty()),
                                     B.getInt32(0));
        if (Repair) {
          ZeroBlock = BasicBlock::Create(B.getContext(), "sign.f32",
                                         Root.getFunction(), Root.getParent());
          IRBuilder<> Z(ZeroBlock);
          Z.SetCurrentDebugLocation(Root.getDebugLoc());
          SignedZero = zeroSign(Z, Values);
          Z.CreateBr(Root.getParent());
        }
        B.CreateCondBr(Zero, Repair ? ZeroBlock : Slow->getParent(),
                       Root.getParent(), MD.createBranchWeights(1, 1024));
        Fast->eraseFromParent();
      }
    }

    auto *Join = PHINode::Create(Root.getType(), 2, "", Root.getIterator());
    Join->takeName(&Root);
    Root.replaceAllUsesWith(Join);
    Join->addIncoming(Result, B.GetInsertBlock());
    Join->addIncoming(&Root, Slow->getParent());
    if (ZeroBlock)
      Join->addIncoming(SignedZero, ZeroBlock);
    for (Instruction *I : Order) {
      for (Use &U : I->operands())
        if (Inputs.contains(U.get()))
          U.set(Values.lookup(U.get()));
      I->moveBefore(Slow->getIterator());
    }
  }

public:
  explicit Expression(Instruction &Root) : Root(Root) {}

  bool run() {
    auto R = collect(&Root);
    // Bound both live score pressure and growth of the native provider tree.
    if (!R || Arithmetic > 12 || Inputs.empty() || Inputs.size() > 8 ||
        R->Expanded > 4 * Arithmetic + 1)
      return false;
    for (Instruction *I : Order)
      if (I != &Root)
        for (User *U : I->users())
          if (!Ranges.contains(U))
            return false;
    // Do not extend input live ranges across a call, a volatile access
    // or another side effect to bring the arithmetic together.
    unsigned Remaining = Order.size() - 1;
    for (Instruction *I = Root.getPrevNode(); Remaining; I = I->getPrevNode()) {
      if (Ranges.contains(I))
        --Remaining;
      else if (I->mayHaveSideEffects() || isa<CallBase>(I))
        return false;
    }
    // Even a single add can amortize its boundary conversion when the
    // result stays native across the whole recurrence.
    if (F32Reductions && guardReduction())
      return true;
    if (Arithmetic < 2 && !useMcasmSingleF32())
      return false;
    // An immediately consuming ordinary cast needs neither a finite-domain
    // guard nor the sign of zero. Leave the expression intact for one DAG
    // block. The full unsigned conversion expands its input twice.
    if (Root.hasOneUse()) {
      Instruction *Next = Root.getNextNode();
      if (*Root.user_begin() == Next && Next->getType()->isIntegerTy(32) &&
          (isa<FPToSIInst>(Next) ||
           (isa<FPToUIInst>(Next) && 2 * R->Expanded + 5 <= 64)))
        return false;
    }
    guard(R->NoNegZero);
    return true;
  }
};

// Recognize the latch left by loop strength reduction. Only use a defined
// initial count: the bound and the latch must observe the same decrement.
static BinaryOperator *remainingAfterStep(ICmpInst *Cond, bool BackOnTrue) {
  if (Cond->getPredicate() != (BackOnTrue ? ICmpInst::ICMP_NE
                                          : ICmpInst::ICMP_EQ) ||
      !Cond->getOperand(0)->getType()->isIntegerTy(32))
    return nullptr;
  auto *Zero = dyn_cast<ConstantInt>(Cond->getOperand(1));
  auto *Next = dyn_cast<BinaryOperator>(Cond->getOperand(0));
  if (!Zero || !Zero->isZero() || !Next || Next->getOpcode() != Instruction::Add)
    return nullptr;
  auto *Step = dyn_cast<ConstantInt>(Next->getOperand(1));
  auto *IV = dyn_cast<PHINode>(Next->getOperand(0));
  BasicBlock *Header = Cond->getParent();
  if (!Step || !Step->isMinusOne() || !IV || IV->getParent() != Header ||
      IV->getIncomingValueForBlock(Header) != Next ||
      !isGuaranteedNotToBeUndefOrPoison(
          IV->getIncomingValue(1 - IV->getBasicBlockIndex(Header))))
    return nullptr;
  return Next;
}

// Carry the running sum on the native backedge. At the first unsafe
// input the software recurrence consumes the values already loaded, then
// continues at the next iteration. No pre-scan, input replay or changes
// to memory outside this read-only loop are needed.
bool Expression::guardReduction() {
  BasicBlock *Header = Root.getParent();
  auto *Branch = dyn_cast<BranchInst>(Header->getTerminator());
  if (!Branch || !Branch->isConditional() || !Header->hasNPredecessors(2) ||
      Inputs.size() > 3 || Order.size() > 6)
    return false;
  bool BackOnTrue = Branch->getSuccessor(0) == Header;
  BasicBlock *Exit = Branch->getSuccessor(BackOnTrue ? 1 : 0);
  if (Exit == Header || (!BackOnTrue && Branch->getSuccessor(1) != Header))
    return false;
  auto *Cond = dyn_cast<ICmpInst>(Branch->getCondition());
  if (!Cond || Cond->getParent() != Header || !Cond->hasOneUse())
    return false;

  PHINode *Acc = nullptr;
  SmallVector<PHINode *, 6> State;
  for (PHINode &P : Header->phis()) {
    if (P.getType()->isFloatTy() && !Acc)
      Acc = &P;
    else if (P.getType()->isIntegerTy(32) || P.getType()->isPointerTy())
      State.push_back(&P);
    else
      return false;
  }
  if (!Acc || !Inputs.contains(Acc) || Acc->getNumIncomingValues() != 2 ||
      Acc->getIncomingValueForBlock(Header) != &Root || State.size() > 6)
    return false;
  unsigned InitIndex = 1 - Acc->getBasicBlockIndex(Header);
  BasicBlock *Pre = Acc->getIncomingBlock(InitIndex);
  auto *Init = dyn_cast<ConstantFP>(Acc->getIncomingValue(InitIndex));
  if (!Init || !Init->getValueAPF().isPosZero() ||
      !isa<BranchInst>(Pre->getTerminator()))
    return false;

  // With |term| <= 2^100, [-2^125,2^125] is invariant for any number
  // of additions. The increment is smaller than half the gap from either
  // endpoint to the next outward float, and rounding is monotone. Starting
  // from +0, adding a term or its negation cannot yield -0 because the
  // running sum is not -0. In particular, only a left-hand accumulator
  // is admissible for subtraction.
  // Check each intermediate of the term separately. A difference of two
  // values bounded by 2^49 can be squared without exceeding this budget.
  unsigned InputExp = Arithmetic == 1 ? 100 : 49;
  DenseMap<Value *, unsigned> Exp;
  for (Value *V : Inputs) {
    if (V == Acc)
      continue;
    auto *L = dyn_cast<LoadInst>(V);
    if (!L || L->getParent() != Header || !L->isSimple() ||
        L->getAlign() < Align(4))
      return false;
    // Keep the hot path independent of the callee's frame. Do not turn
    // an unknown or by-value pointer into a candidate stack access on
    // every native iteration.
    const Value *Base = getUnderlyingObjectAggressive(L->getPointerOperand());
    auto *Arg = dyn_cast<Argument>(Base);
    if (!isa<GlobalValue>(Base) &&
        (!Arg || Arg->hasPassPointeeByValueCopyAttr()))
      return false;
    // Every input is consumed by the first arithmetic operation. If a
    // later software libcall also needs it, allocator coalescing can
    // extend callee-saved live ranges all the way into the native loop.
    if (llvm::any_of(V->users(), [&](User *U) { return U != Order.front(); }))
      return false;
    Exp[V] = InputExp;
  }
  Instruction *Product = nullptr;
  for (Instruction *I : Order) {
    Value *X = I->getOperand(0);
    if (I == &Root && (I->getOpcode() == Instruction::FAdd ||
                       (I->getOpcode() == Instruction::FSub && X == Acc))) {
      Value *Term = X == Acc ? I->getOperand(1) : X;
      if ((X != Acc && I->getOperand(1) != Acc) || !Exp.count(Term))
        return false;
      auto *T = dyn_cast<Instruction>(Term);
      if (T && T->getOpcode() == Instruction::FMul)
        Product = T;
      break;
    }
    auto *II = dyn_cast<IntrinsicInst>(I);
    if (II && II->getIntrinsicID() != Intrinsic::fmuladd)
      return false;
    Value *Y = I->getOperand(1);
    if (!Exp.count(X) || !Exp.count(Y))
      return false;
    if (I == &Root) {
      if (!II || II->getOperand(2) != Acc)
        return false;
      Product = I;
    } else if (II)
      return false;
    unsigned Power = I->getOpcode() == Instruction::FMul || II
                         ? Exp.lookup(X) + Exp.lookup(Y)
                         : std::max(Exp.lookup(X), Exp.lookup(Y)) + 1;
    if (Power > 100)
      return false;
    Exp[I] = Power;
  }

  // Only induction arithmetic, address generation and the term's input
  // loads can be repeated by the software continuation. Nothing else
  // escapes the loop or observes an intermediate accumulator.
  SmallVector<Instruction *, 16> Prefix;
  bool HasResult = false;
  for (Instruction &I : *Header) {
    for (User *U : I.users()) {
      auto *Use = dyn_cast<Instruction>(U);
      if (!Use)
        return false;
      if (Use->getParent() != Header) {
        if (&I != &Root)
          return false;
        HasResult = true;
      } else if (&I == &Root && Use != Acc)
        return false;
    }
    if (isa<PHINode>(I) || Ranges.count(&I) || &I == Branch || &I == Cond)
      continue;
    if (!Inputs.contains(&I) && !isa<GetElementPtrInst>(I) &&
        !(I.getType()->isIntegerTy(32) && (I.getOpcode() == Instruction::Add ||
                                           I.getOpcode() == Instruction::Sub)))
      return false;
    Prefix.push_back(&I);
  }
  if (!HasResult || Prefix.size() > 16)
    return false;

  if (Pre->getSingleSuccessor() != Header)
    SplitEdge(Pre, Header);
  Function *F = Header->getParent();
  BasicBlock *After = Header->getNextNode();
  auto makeBlock = [&](StringRef Name) {
    return BasicBlock::Create(F->getContext(), Name, F, After);
  };
  BasicBlock *Hot = makeBlock("reduce.f32");
  BasicBlock *Finish = makeBlock("reduce.exit");
  BasicBlock *Bail = makeBlock("reduce.bail");
  BasicBlock *Cold = makeBlock("reduce.soft");
  BasicBlock *Reload = makeBlock("reduce.reload");
  BasicBlock *Join = makeBlock("reduce.join");

  IRBuilder<> B(Branch);
  DenseMap<Value *, Value *> Values, Exponents;
  Values[Acc] = Acc;
  Value *Highest = nullptr;
  for (Value *V : Inputs) {
    if (V == Acc)
      continue;
    Value *Frozen = B.CreateFreeze(V);
    Values[V] = Frozen;
    Value *Bits = B.CreateBitCast(Frozen, B.getInt32Ty());
    Value *E = B.CreateAnd(B.CreateLShr(Bits, 23), 255);
    Exponents[V] = E;
    Highest =
        Highest ? B.CreateBinaryIntrinsic(Intrinsic::smax, Highest, E) : E;
  }

  unsigned Extra = Arithmetic == 1 ? 24 : 12;
  unsigned Limit = InputExp + 126;
  if (Product && Exponents.count(Product->getOperand(0)) &&
      Exponents.count(Product->getOperand(1))) {
    // A direct product may use very different exponents. Guard their sum
    // as well as both input domains. E=0 with E<=254 is always small.
    Value *X = Exponents.lookup(Product->getOperand(0));
    Value *Y = Exponents.lookup(Product->getOperand(1));
    Limit = 352;
    if (X == Y) {
      Limit /= 2;
    } else {
      Highest = B.CreateBinaryIntrinsic(
          Intrinsic::smax, B.CreateAdd(Highest, B.getInt32(Limit - 254)),
          B.CreateAdd(X, Y));
      // The two-word guard also rejects non-finite operands. Do not
      // relax the combined bound without testing both exponents.
      Extra = 0;
    }
  }
  Value *Safe = B.CreateICmpSLE(Highest, B.getInt32(Limit));
  BasicBlock *Miss = Bail;
  if (auto *Remaining = Extra ? remainingAfterStep(Cond, BackOnTrue) : nullptr) {
    // Keep the usual path unchanged. In the final eight steps the prefix
    // is bounded by 2^125 and each remaining term may have magnitude up to
    // 2^124. All successive bounds (2+i)*2^124 are exactly representable.
    Miss = makeBlock("reduce.check.tail");
    IRBuilder<> T(Miss);
    Value *Short = T.CreateICmpULT(Remaining, T.getInt32(8));
    Value *Fits = T.CreateICmpSLE(Highest, T.getInt32(Limit + Extra));
    T.CreateCondBr(T.CreateAnd(Fits, Short), Hot, Bail);
  }
  B.CreateCondBr(Safe, Hot, Miss,
                 MDBuilder(F->getContext()).createBranchWeights(1024, 1));
  // Keep the original latch branch, including its loop metadata and
  // profile, on the hot backedge.
  Branch->moveBefore(*Hot, Hot->end());
  Branch->setSuccessor(BackOnTrue ? 1 : 0, Finish);
  B.SetInsertPoint(Branch);
  Value *Next = emitFast(B, Values);
  Next = B.CreateFAdd(Next, ConstantFP::getZero(B.getFloatTy()));
  Cond->moveBefore(Branch->getIterator());

  IRBuilder<>(Finish).CreateBr(Join);
  IRBuilder<>(Bail).CreateBr(Cold);
  IRBuilder<> J(Join);
  auto *Final = J.CreatePHI(Root.getType(), 2, "reduce.result");
  J.CreateBr(Exit);
  Exit->replacePhiUsesWith(Header, Join);
  Acc->setIncomingValueForBlock(Header, Next);
  Header->replacePhiUsesWith(Header, Hot);
  Root.replaceAllUsesWith(Final);
  Final->addIncoming(Next, Finish);
  Final->addIncoming(&Root, Cold);

  // Rotate the cold recurrence so the failed iteration enters directly at
  // arithmetic. A carried value comes from the failing header once, and
  // from the cold reload block on every subsequent backedge.
  IRBuilder<> C(Cold);
  auto *Sum = C.CreatePHI(Root.getType(), 2, "soft.acc");
  Sum->addIncoming(Acc, Bail);
  Sum->addIncoming(&Root, Reload);
  MapVector<Value *, PHINode *> Carried;
  auto carry = [&](Value *V) -> Value * {
    auto *I = dyn_cast<Instruction>(V);
    if (!I || I->getParent() != Header)
      return V;
    auto &P = Carried[V];
    if (!P) {
      P = C.CreatePHI(V->getType(), 2);
      P->addIncoming(Inputs.contains(V) ? Values.lookup(V) : V, Bail);
    }
    return P;
  };
  DenseMap<Value *, Value *> Repeat;
  for (PHINode *P : State)
    Repeat[P] = carry(P->getIncomingValueForBlock(Hot));
  for (Value *V : Inputs)
    if (V != Acc)
      carry(V);
  Instruction *ColdCond = Cond->clone();
  for (Use &U : ColdCond->operands())
    U.set(carry(U.get()));

  auto remap = [&](Value *V) {
    Value *R = Repeat.lookup(V);
    return R ? R : V;
  };
  IRBuilder<> R(Reload);
  for (Instruction *I : Prefix) {
    Instruction *Copy = I->clone();
    for (Use &U : Copy->operands())
      U.set(remap(U.get()));
    Repeat[I] = R.Insert(Copy);
  }
  R.CreateBr(Cold);
  for (auto [V, P] : Carried)
    P->addIncoming(remap(V), Reload);
  for (Instruction *I : Order) {
    for (Use &U : I->operands()) {
      if (U.get() == Acc)
        U.set(Sum);
      else if (Inputs.contains(U.get()))
        U.set(Carried.lookup(U.get()));
    }
    I->moveBefore(*Cold, Cold->end());
  }
  C.Insert(ColdCond);
  C.CreateCondBr(ColdCond, BackOnTrue ? Reload : Join,
                 BackOnTrue ? Join : Reload);
  return true;
}

class McasmPrepareComputePass final : public FunctionPass {
  CodeGenOptLevel OptLevel;

public:
  static char ID;
  explicit McasmPrepareComputePass(CodeGenOptLevel Level)
      : FunctionPass(ID), OptLevel(Level) {}
  StringRef getPassName() const override {
    return "Mcasm legalize compute operands";
  }
  void getAnalysisUsage(AnalysisUsage &AU) const override {
    if (useMcasmConstMatrix() && OptLevel >= CodeGenOptLevel::Default)
      AU.addRequired<ScalarEvolutionWrapperPass>();
  }
  bool runOnFunction(Function &F) override {
    if (OptLevel < CodeGenOptLevel::Default || F.hasOptSize() ||
        skipFunction(F))
      return false;
    bool Changed = useMcasmConstMatrix() &&
                   lowerMcasmVectorDots(
                       F, getAnalysis<ScalarEvolutionWrapperPass>().getSE());
    if (!useMcasmF32Compute(F))
      return Changed;
    SmallVector<Instruction *, 8> Roots;
    for (BasicBlock &BB : F) {
      if (BB.isEHPad())
        continue;
      for (Instruction &I : BB)
        if (supported(I) && !I.use_empty() &&
            llvm::none_of(I.users(), [&](const User *U) {
              auto *Use = dyn_cast<Instruction>(U);
              return Use && Use->getParent() == &BB && supported(*Use);
            }))
          Roots.push_back(&I);
    }
    for (Instruction *Root : Roots)
      Changed |= Expression(*Root).run();
    return Changed;
  }
};
char McasmPrepareComputePass::ID = 0;
} // namespace

Pass *llvm::createMcasmPrepareComputePass(CodeGenOptLevel OptLevel) {
  return new McasmPrepareComputePass(OptLevel);
}
