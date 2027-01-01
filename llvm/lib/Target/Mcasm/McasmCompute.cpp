//===-- McasmCompute.cpp - Form native compute blocks ---------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Match pure expressions before vector and soft-float legalization. Carry the
// operands through register allocation as real uses, then print a single-result
// block. The assembler owns the translation to Minecraft number providers.
//
//===----------------------------------------------------------------------===//

#include "McasmCompute.h"
#include "MCTargetDesc/McasmInstPrinter.h"
#include "MCTargetDesc/McasmMCTargetDesc.h"
#include "McasmISelLowering.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/CodeGen/MachineInstr.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/SelectionDAG.h"
#include "llvm/CodeGen/TargetInstrInfo.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/KnownBits.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/raw_ostream.h"
#include <algorithm>
#include <cmath>
#include <limits>

using namespace llvm;

namespace {
cl::opt<bool> EnableBlocks("mcasm-compute-blocks", cl::Hidden, cl::init(false),
                           cl::desc("Select Minecraft 26.3 compute blocks"));
cl::opt<bool>
    EnableMatrix("mcasm-const-matrix", cl::Hidden, cl::init(true),
                 cl::desc("Specialize constant i32 matrix reductions"));
cl::opt<bool> EnableF32("mcasm-compute-f32", cl::Hidden, cl::init(true),
                        cl::desc("Use binary32 providers in Mcasm compute blocks"));

cl::opt<bool> SingleF32("mcasm-compute-single", cl::Hidden, cl::init(true),
                        cl::desc("Select individual binary32 operations"));

enum Op {
  Add,
  Sub,
  Mul,
  Min,
  Max,
  SDiv,
  SRem,
  FloorDiv,
  FloorMod,
  Pow,
  FAdd,
  FSub,
  FMul,
  FDiv,
  FMin,
  FMax,
  FAbs,
  FNeg,
  FSqrt,
  IToF,
  FToI,
  FDec,
  FTrunc
};
constexpr StringLiteral Names[] = {
    "add",       "sub",  "mul",   "min",  "max",  "sdiv", "srem",  "floor_div",
    "floor_mod", "pow",  "fadd",  "fsub", "fmul", "fdiv", "fmin",  "fmax",
    "fabs",      "fneg", "fsqrt", "itof", "ftoi", "fdec", "ftrunc"};

static bool isUnary(Op Code) { return Code >= FAbs; }

constexpr double MaxFloat = std::numeric_limits<float>::max();
enum Source { Reg, Int, Float, Local };

struct Bounds {
  double Lo = INT32_MIN, Hi = INT32_MAX;
  bool fits() const { return Lo >= INT32_MIN && Hi <= INT32_MAX; }
};

struct Arg {
  Source Kind;
  int32_t Data;
  SDValue Input;
  Bounds Range;
  unsigned Expanded = 0;
  // May the original LLVM operation have produced -0? Decoding or
  // materializing in an FPR can erase this sign, so check it at the exit.
  bool MayNegZero = false;
};

static Arg imm(int32_t X) { return {Int, X, {}, {double(X), double(X)}}; }
static Arg fimm(float X) { return {Float, bit_cast<int32_t>(X), {}, {X, X}}; }

struct Step {
  Op Code;
  Arg L, R;
};

class Block {
  SelectionDAG &DAG;
  const bool UseF32;
  SmallVector<Step, 12> Steps;
  MapVector<SDValue, Arg> Seen;
  unsigned Visits = 0;
  unsigned Cost = 0;
  bool Failed = false;

  Arg emit(Op Code, Arg L, Arg R, Bounds Range, unsigned Weight = 1) {
    unsigned Nodes = 1 + L.Expanded + R.Expanded;
    if (Steps.size() >= 48 || Nodes > 64) {
      Failed = true;
      return imm(0);
    }
    Cost += Weight;
    Steps.push_back({Code, L, R});
    return {Local, int32_t(Steps.size() - 1), {}, Range, Nodes};
  }

  Arg arithmetic(Op Code, Arg L, Arg R, bool NSW = false, bool Finite = false,
                 bool Square = false) {
    Bounds X = L.Range, Y = R.Range, Out;
    if (Code == Add || Code == FAdd)
      Out = {X.Lo + Y.Lo, X.Hi + Y.Hi};
    else if (Code == Sub || Code == FSub)
      Out = {X.Lo - Y.Hi, X.Hi - Y.Lo};
    else if (Code == FDiv) {
      if (Y.Lo <= 0 && Y.Hi >= 0) {
        // A guarded nnan+ninf quotient of two finite operands implies a
        // nonzero divisor. This is not implied for an arbitrary denominator
        // by the result of an integer conversion alone.
        if (!Finite || (Y.Lo == 0 && Y.Hi == 0))
          return fail();
        Out = {-MaxFloat, MaxFloat};
      } else {
        const auto [Lo, Hi] =
            std::minmax({X.Lo / Y.Lo, X.Lo / Y.Hi, X.Hi / Y.Lo, X.Hi / Y.Hi});
        Out = {Lo, Hi};
      }
    } else if (Square) {
      Out = {0, std::max(X.Lo * X.Lo, X.Hi * X.Hi)};
    } else {
      const auto [Lo, Hi] =
          std::minmax({X.Lo * Y.Lo, X.Lo * Y.Hi, X.Hi * Y.Lo, X.Hi * Y.Hi});
      Out = {Lo, Hi};
    }
    // Never rely on signed provider overflow to implement wrapping LLVM
    // operations. Bound every intermediate, including those under a mask.
    if (Code >= FAdd) {
      if (Out.Lo < -MaxFloat || Out.Hi > MaxFloat) {
        if (!Finite)
          return fail();
        Out = {-MaxFloat, MaxFloat};
      }
      Arg Result = emit(Code, L, R, {float(Out.Lo), float(Out.Hi)}, 8);
      // With finite operands, a nonzero sum or difference is at least
      // one subnormal unit. Only -0 + -0 and -0 - +0 can produce -0.
      // A product or quotient can also round a negative value to -0.
      if (Code == FAdd)
        Result.MayNegZero = L.MayNegZero && R.MayNegZero;
      else if (Code == FSub)
        Result.MayNegZero = L.MayNegZero && Y.Lo <= 0 && Y.Hi >= 0;
      else if (!Square) {
        Result.MayNegZero =
            L.MayNegZero || R.MayNegZero || X.Lo < 0 || Y.Lo < 0;
        // itof cannot produce -0. The least nonzero magnitude is one,
        // so neither multiplication by a positive float nor division
        // by one can underflow to zero.
        auto FromInteger = [&](Arg A) {
          return A.Kind == Local && Steps[A.Data].Code == IToF;
        };
        if ((FromInteger(L) && Y.Lo > 0) ||
            (Code == FMul && FromInteger(R) && X.Lo > 0))
          Result.MayNegZero = false;
      }
      return Result;
    }
    if (!Out.fits()) {
      // nsw permits excluding signed overflow on defined executions. An
      // unsigned nuw operation can still cross the signed provider limit.
      if (!NSW)
        return fail();
      Out = {};
    }
    return emit(Code, L, R, Out);
  }

  Arg minmax(Op Code, Arg L, Arg R) {
    Bounds X = L.Range, Y = R.Range;
    Bounds Out = (Code == Min || Code == FMin)
                     ? Bounds{std::min(X.Lo, Y.Lo), std::min(X.Hi, Y.Hi)}
                     : Bounds{std::max(X.Lo, Y.Lo), std::max(X.Hi, Y.Hi)};
    Arg Result = emit(Code, L, R, Out, 3);
    Result.MayNegZero = L.MayNegZero || R.MayNegZero;
    return Result;
  }

  // The low W bits of a quotient are independent of sign extension when
  // Shift+W <= 32. This also handles the high byte of a negative score.
  Arg field(Arg X, unsigned Shift, unsigned Width) {
    if (Shift) {
      // An exponent guard keeps the original float bits live for both
      // successors. A destructive score division would also need a copy.
      // Select the two-node field in this case even for a single stream.
      bool SharedExponent = UseF32 && Shift == 23 && Width == 8 &&
                            X.Kind == Reg &&
                            X.Input.getOpcode() == ISD::BITCAST &&
                            X.Input.getOperand(0).getValueType() == MVT::f32 &&
                            !X.Input.hasOneUse();
      const int32_t Div = 1 << Shift;
      X = emit(FloorDiv, X, imm(Div),
               {std::floor(X.Range.Lo / Div), std::floor(X.Range.Hi / Div)},
               SharedExponent ? 4 : 1);
    }
    const int32_t Mod = 1 << Width;
    if (X.Range.Lo >= 0 && X.Range.Hi < Mod)
      return X;
    return emit(FloorMod, X, imm(Mod), {0, double(Mod - 1)});
  }

  Arg packed(SDValue V, unsigned Depth) {
    bool Dot = V.getOpcode() == ISD::VECREDUCE_ADD;
    SDValue Op = V.getOperand(0);
    if (Dot ? (Op.getOpcode() != ISD::MUL || Op.getValueType() != MVT::v4i32)
            : (Op.getValueType() != MVT::v4i8 ||
               (Op.getOpcode() != ISD::UADDSAT &&
                Op.getOpcode() != ISD::USUBSAT && Op.getOpcode() != ISD::UMAX &&
                Op.getOpcode() != ISD::UMIN)))
      return fail();
    if (!Op.hasOneUse())
      return fail();
    Arg Inputs[2];
    for (unsigned I = 0; I < 2; ++I) {
      SDValue Bytes = Op.getOperand(I);
      if (Dot) {
        if (Bytes.getOpcode() != ISD::ZERO_EXTEND)
          return fail();
        Bytes = Bytes.getOperand(0);
      }
      if (Bytes.getValueType() != MVT::v4i8 ||
          Bytes.getOpcode() != ISD::BITCAST ||
          Bytes.getOperand(0).getValueType() != MVT::i32)
        return fail();
      Inputs[I] = visit(Bytes.getOperand(0), Depth + 1);
    }
    Arg Result = imm(0);
    for (int Shift = 24; Shift >= 0; Shift -= 8) {
      Arg A = field(Inputs[0], Shift, 8), B = field(Inputs[1], Shift, 8);
      if (Dot) {
        Arg Term = arithmetic(Mul, A, B);
        Result = Shift == 24 ? Term : arithmetic(Add, Result, Term);
        continue;
      }
      Arg Byte;
      if (Op.getOpcode() == ISD::UADDSAT)
        Byte = minmax(Min, arithmetic(Add, A, B), imm(255));
      else if (Op.getOpcode() == ISD::USUBSAT)
        Byte = minmax(Max, arithmetic(Sub, A, B), imm(0));
      else
        Byte = minmax(Op.getOpcode() == ISD::UMAX ? Max : Min, A, B);
      // Sign-extend the top byte first. Packing unsigned bytes directly
      // would make the last multiply overflow for half of all results.
      if (Shift == 24)
        Result = arithmetic(Sub, field(arithmetic(Add, Byte, imm(128)), 0, 8),
                            imm(128));
      else
        Result = arithmetic(Add, arithmetic(Mul, Result, imm(256)), Byte);
    }
    return Result;
  }

  Arg fail() {
    Failed = true;
    return imm(0);
  }

  Arg visit(SDValue V, unsigned Depth, bool FiniteInput = false) {
    if (Failed || Depth > 24 || ++Visits > 192)
      return fail();
    auto It = Seen.find(V);
    if (It != Seen.end())
      return It->second;
    size_t Size = Steps.size(), Mark = Seen.size();
    unsigned OldCost = Cost;
    Arg A = lower(V, Depth, FiniteInput);
    // Cut at the last legal score. For example, (x+y) may need wrapping
    // scoreboard arithmetic even when a subsequent dot product can fuse.
    // A finite producer may itself need soft-float semantics, e.g. a
    // division by an unknown denominator. Consume its final ABI bits.
    bool CanDecode = UseF32 && FiniteInput && V.getValueType() == MVT::f32;
    if (Failed && Depth && (V.getValueType() == MVT::i32 || CanDecode) &&
        !V.isUndef() && !isa<ConstantSDNode, ConstantFPSDNode>(V)) {
      while (Seen.size() > Mark)
        Seen.pop_back();
      Steps.truncate(Size);
      Cost = OldCost;
      Failed = false;
      A = CanDecode ? decode(V, true) : Arg{Reg, 0, V, {}};
    }
    Seen.try_emplace(V, A);
    return A;
  }

  // Soft ABI arguments, loads and PHIs arrive as raw binary32. A known
  // exponent bit or the consumer's contract must exclude specials before
  // the finite-only decoder may read them.
  Arg decode(SDValue V, bool FiniteInput) {
    double Limit = MaxFloat;
    if (V.getOpcode() == ISD::BITCAST &&
        V.getOperand(0).getValueType() == MVT::i32) {
      KnownBits KB = DAG.computeKnownBits(V.getOperand(0));
      uint32_t Max = KB.getMaxValue().getZExtValue() & INT32_MAX;
      if (Max < 0x7f800000) {
        Limit = bit_cast<float>(Max);
        FiniteInput = true;
      }
    }
    if (!FiniteInput || V.isUndef())
      return fail();
    Arg Result = emit(FDec, {Reg, 0, V, {}}, imm(0), {-Limit, Limit}, 0);
    Result.MayNegZero = true;
    return Result;
  }

  Arg intToFloat(SDValue V, unsigned Depth) {
    SDValue Src = V.getOperand(0);
    if (Src.getValueType() != MVT::i32)
      return fail();
    Arg A = visit(Src, Depth + 1);
    auto Convert = [&](Arg X) {
      return emit(IToF, X, imm(0), {float(X.Range.Lo), float(X.Range.Hi)}, 8);
    };
    if (V.getOpcode() == ISD::SINT_TO_FP || A.Range.Lo >= 0 ||
        V->getFlags().hasNonNeg() || DAG.SignBitIsZero(Src))
      return Convert(A);

    // Converting the signed word first and adding 2^32 can round twice.
    // Both 16-bit digits and the scaled high digit are exact in binary32.
    // Only the final add rounds, including the tie that rounds up to 2^32.
    Arg Hi = Convert(field(A, 16, 16));
    Arg Lo = Convert(field(A, 0, 16));
    return arithmetic(FAdd, arithmetic(FMul, Hi, fimm(0x1p16f)), Lo);
  }

  // A positive binary32 word is monotone. Its signed representation divided
  // by the encoding of 2^31 is exactly 0 or 1 after discarding negatives.
  Arg upperHalf(Arg Bits) {
    return emit(FloorDiv, minmax(Max, Bits, imm(0)), imm(0x4f000000), {0, 1});
  }

  // A raw ABI word can go straight to the truncated integer, without the
  // general binary32 decoder. The significand is (2^23 + fraction) and its
  // scale is 2^(E - 150). A right shift of 24 already discards every bit
  // (including for subnormals), and a defined cast shifts left at most 8.
  Arg rawFloatToInt(SDValue Src, bool Unsigned) {
    Arg Bits{Reg, 0, Src, {}};
    Seen.try_emplace(Src, Bits);
    // Negative inputs to fptoui can only be in (-1, 0]. Leaving the sign
    // in the exponent makes the right shift discard these values too.
    Arg E = Unsigned ? emit(FloorDiv, Bits, imm(1 << 23), {-256, 255})
                     : field(Bits, 23, 8);
    Arg M = arithmetic(Add, field(Bits, 0, 23), imm(1 << 23));
    if (Unsigned) {
      // In the upper half E == 158. Subtracting 2^24 before multiplying
      // by 2^8 produces exactly x - 2^32 without any signed overflow.
      M = arithmetic(Sub, M, arithmetic(Mul, upperHalf(Bits), imm(1 << 24)));
    } else {
      Arg Sign = minmax(Max, minmax(Min, Bits, imm(1)), imm(-1));
      M = arithmetic(Mul, M, Sign);
    }
    Arg Right = minmax(Max, arithmetic(Sub, imm(150), E), imm(0));
    Arg Left = minmax(Max, arithmetic(Sub, E, imm(150)), imm(0));
    Arg Div = emit(Pow, imm(2), minmax(Min, Right, imm(24)), {1, 1 << 24});
    Arg Scale = emit(Pow, imm(2), minmax(Min, Left, imm(8)), {1, 1 << 8});
    Arg Q = emit(SDiv, M, Div, M.Range);
    return emit(Mul, Q, Scale, {}, 8);
  }

  Arg floatToInt(SDValue V, unsigned Depth) {
    // Ordinary fptosi/fptoui are poison for a nonfinite operand or an
    // unrepresentable truncated result. This proves only the direct input
    // finite, not the operands of an arbitrary floating-point producer.
    SDValue Src = V.getOperand(0);
    if (!UseF32 || Src.getValueType() != MVT::f32)
      return fail();
    bool Unsigned = V.getOpcode() == ISD::FP_TO_UINT;
    if ((!Depth || Src.hasOneUse()) &&
        (Src.getOpcode() == ISD::BITCAST || Src.getOpcode() == ISD::LOAD ||
         Src.getOpcode() == ISD::CopyFromReg))
      return rawFloatToInt(Src, Unsigned);
    Arg A = visit(Src, Depth + 1, /*FiniteInput=*/true);
    Bounds Out{
        std::max(std::trunc(A.Range.Lo), Unsigned ? 0.0 : double(INT32_MIN)),
        std::min(std::trunc(A.Range.Hi),
                 Unsigned ? double(UINT32_MAX) : double(INT32_MAX))};
    if (Out.Lo > Out.Hi)
      return fail();
    if (Unsigned && Out.Hi > INT32_MAX) {
      // For -1 < x < 2^32, trunc(x * 2^-31) is exactly 0 or 1.
      // In the upper half x - 2^32 is exact and fits a signed score.
      // The lower half includes (-1, 0), which must convert to zero.
      Arg Bias = fimm(0x1p32f);
      if (Out.Lo <= INT32_MAX) {
        Arg High;
        if (A.Kind == Local && Steps[A.Data].Code == FDec) {
          // For an ABI input test the original bits instead of expanding
          // the decoder twice. 2^31 has binary32 representation 0x4f000000.
          High = emit(IToF, upperHalf(Steps[A.Data].L), imm(0), {0, 1});
        } else {
          Arg Scaled = arithmetic(FMul, A, fimm(0x1p-31f));
          High = emit(FTrunc, Scaled, imm(0), {0, 1});
        }
        Bias = arithmetic(FMul, High, Bias);
      }
      A = emit(FSub, A, Bias, {}, 8);
      Out = {};
    }
    return emit(FToI, A, imm(0), Out, 8);
  }

  Arg lower(SDValue V, unsigned Depth, bool FiniteInput) {
    bool FP = V.getValueType() == MVT::f32;
    if (FP ? !UseF32 : V.getValueType() != MVT::i32)
      return fail();
    if (auto *C = dyn_cast<ConstantSDNode>(V))
      return imm(C->getSExtValue());
    if (auto *C = dyn_cast<ConstantFPSDNode>(V)) {
      const APFloat &F = C->getValueAPF();
      if (!F.isFinite())
        return fail();
      double X = F.convertToDouble();
      return {Float, int32_t(F.bitcastToAPInt().getZExtValue()),
              {},    {X, X},
              0,     F.isNegZero()};
    }
    unsigned Opc = V.getOpcode();
    bool Finite = FP && V->getFlags().hasNoNaNs() && V->getFlags().hasNoInfs();
    // A finite result proves finite operands for these operations. This
    // does not hold for min/max, or for a divisor (1 / infinity is zero).
    if (FiniteInput &&
        (Opc == ISD::FADD || Opc == ISD::FSUB || Opc == ISD::FMUL ||
         Opc == ISD::FNEG || Opc == ISD::FABS || Opc == ISD::FSQRT))
      Finite = true;
    auto operand = [&](unsigned I) {
      bool Numerator = Opc == ISD::FDIV && I == 0;
      return visit(V.getOperand(I), Depth + 1,
                   Finite || (Numerator && FiniteInput));
    };
    switch (Opc) {
    case ISD::BITCAST:
    case ISD::VECREDUCE_ADD:
      if (!FP)
        return packed(V, Depth);
      return decode(V, FiniteInput);
    case ISD::FP_TO_UINT:
    case ISD::FP_TO_SINT:
      return floatToInt(V, Depth);
    case ISD::UINT_TO_FP:
    case ISD::SINT_TO_FP:
      return intToFloat(V, Depth);
    case ISD::AND: {
      auto *Mask = dyn_cast<ConstantSDNode>(V.getOperand(1));
      if (!Mask || !Mask->getAPIntValue().isMask())
        break;
      unsigned Width = Mask->getAPIntValue().popcount();
      if (Width == 0 || Width > 30)
        break;
      SDValue X = V.getOperand(0);
      if (X.getOpcode() == ISD::SRL || X.getOpcode() == ISD::SRA) {
        auto *K = dyn_cast<ConstantSDNode>(X.getOperand(1));
        if (K && K->getZExtValue() <= std::min(30u, 32 - Width))
          return field(visit(X.getOperand(0), Depth + 1), K->getZExtValue(),
                       Width);
      }
      return field(operand(0), 0, Width);
    }
    case ISD::SHL: {
      auto *K = dyn_cast<ConstantSDNode>(V.getOperand(1));
      if (!K || K->getZExtValue() > 30)
        break;
      return arithmetic(Mul, operand(0), imm(1 << K->getZExtValue()),
                        V->getFlags().hasNoSignedWrap());
    }
    case ISD::SRL:
    case ISD::SRA: {
      auto *K = dyn_cast<ConstantSDNode>(V.getOperand(1));
      if (!K || !K->getZExtValue() || K->getZExtValue() > 30)
        break;
      unsigned Shift = K->getZExtValue();
      Arg X = operand(0);
      if (Opc == ISD::SRL && X.Range.Lo < 0) {
        if (Shift == 1)
          return fail();
        return field(X, Shift, 32 - Shift);
      }
      int32_t Div = 1 << Shift;
      return emit(FloorDiv, X, imm(Div),
                  {std::floor(X.Range.Lo / Div), std::floor(X.Range.Hi / Div)});
    }
    case ISD::SDIV:
    case ISD::SREM:
    case ISD::UREM:
    case ISD::UDIV: {
      Arg X = operand(0), Y = operand(1);
      bool Rem = Opc == ISD::SREM || Opc == ISD::UREM;
      bool Positive = X.Range.Lo >= 0 && Y.Range.Lo >= 0;
      if (!Positive && (Opc == ISD::UREM || Opc == ISD::UDIV))
        return fail();
      if (Y.Kind == Int && Y.Data == 0)
        return fail();
      Bounds Out;
      if (Positive)
        Out = {0, Rem ? Y.Range.Hi - 1 : X.Range.Hi};
      return emit(Rem ? SRem : SDiv, X, Y, Out, Positive ? 1 : 6);
    }
    case ISD::SMAX:
    case ISD::SMIN:
    case ISD::UMAX:
    case ISD::UMIN: {
      Arg X = operand(0), Y = operand(1);
      if ((Opc == ISD::UMAX || Opc == ISD::UMIN) &&
          (X.Range.Lo < 0 || Y.Range.Lo < 0))
        return fail();
      return minmax(Opc == ISD::SMAX || Opc == ISD::UMAX ? Max : Min, X, Y);
    }
    case ISD::FMINIMUM:
    case ISD::FMINNUM:
    case ISD::FMAXIMUM:
    case ISD::FMAXNUM: {
      Arg X = operand(0), Y = operand(1);
      return minmax(Opc == ISD::FMINIMUM || Opc == ISD::FMINNUM ? FMin : FMax,
                    X, Y);
    }
    case ISD::FNEG: {
      Arg X = operand(0);
      Arg Result = emit(FNeg, X, imm(0), {-X.Range.Hi, -X.Range.Lo});
      Result.MayNegZero = X.Range.Lo <= 0 && X.Range.Hi >= 0;
      return Result;
    }
    case ISD::FABS:
    case ISD::FSQRT: {
      Arg X = operand(0);
      if (Opc == ISD::FABS)
        return emit(FAbs, X, imm(0), {0, std::max(-X.Range.Lo, X.Range.Hi)});
      if (X.Range.Lo < 0 && !Finite)
        return fail();
      Arg Result = emit(FSqrt, X, imm(0),
                        {0, float(std::sqrt(std::max(0.0, X.Range.Hi)))}, 8);
      Result.MayNegZero = X.MayNegZero;
      return Result;
    }
    case ISD::ADD:
    case ISD::SUB:
    case ISD::MUL:
    case ISD::FADD:
    case ISD::FSUB:
    case ISD::FDIV:
    case ISD::FMUL: {
      Arg X = operand(0), Y = operand(1);
      if (!FP)
        return arithmetic(Opc == ISD::ADD   ? Add
                          : Opc == ISD::SUB ? Sub
                                            : Mul,
                          X, Y, V->getFlags().hasNoSignedWrap());
      Op Code = Opc == ISD::FADD   ? FAdd
                : Opc == ISD::FSUB ? FSub
                : Opc == ISD::FDIV ? FDiv
                                   : FMul;
      if (Code == FDiv && !Finite && Y.Range.Lo <= 0 && Y.Range.Hi >= 0)
        return fail();
      return arithmetic(Code, X, Y, false, Finite || FiniteInput,
                        Code == FMul && V.getOperand(0) == V.getOperand(1));
    }
    default:
      break;
    }
    // Unmatched producers stay outside the selected expression.
    if (FP)
      return decode(V, FiniteInput);
    if (V.isUndef() || V.getOpcode() == ISD::TargetConstant)
      return fail();
    return {Reg, 0, V, {}};
  }

public:
  explicit Block(SelectionDAG &DAG)
      : DAG(DAG),
        UseF32(useMcasmF32Compute(DAG.getMachineFunction().getFunction())) {}

  SDValue build(SDNode *Root) {
    const bool Encode = Root->getValueType(0) == MVT::f32;
    if (Encode) {
      if (!UseF32)
        return {};
      // Prefer one expression ending in an integer conversion or f32
      // store/return over an eager fenc/fdec between adjacent operations.
      for (SDNode *User : Root->users())
        if (User->getValueType(0) == MVT::f32 ||
            User->getOpcode() == ISD::FP_TO_SINT ||
            User->getOpcode() == ISD::FP_TO_UINT)
          return {};
    }
    Arg Result = visit(SDValue(Root, 0), 0);
    if (Encode && Result.MayNegZero && !Root->getFlags().hasNoSignedZeros())
      return {};
    if (Failed || Result.Kind != Local || Result.Data != int(Steps.size()) - 1)
      return {};
    // One command still pays for a loot context. Charge repeated subtrees
    // by their expanded size, and leave shared producers for other uses.
    if (Cost * 2 + Steps.size() < 10 + Result.Expanded)
      return {};
    // A single machine instruction must have all its input scores available
    // at once. Leave room for unrelated live values and spill code.
    unsigned Inputs = 0;
    for (const Step &S : Steps)
      Inputs += S.Code == FDec;
    if (Encode) {
      unsigned Arithmetic = 0;
      for (const Step &S : Steps) {
        Arithmetic += S.Code == FMul || S.Code == FSub || S.Code == FAdd ||
                      S.Code == FDiv || S.Code == FSqrt || S.Code == IToF ||
                      S.Code == FMin || S.Code == FMax;
      }
      // A standalone integer conversion has no floating inputs to decode
      // and replaces an entire software rounding routine.
      bool IntCast = Root->getOpcode() == ISD::SINT_TO_FP ||
                     Root->getOpcode() == ISD::UINT_TO_FP;
      if ((!IntCast && Arithmetic < (SingleF32 ? 1u : 2u)) || Inputs > 8)
        return {};
    }
    for (const auto &[V, A] : Seen) {
      if (A.Kind == Local && Steps[A.Data].Code == FDec)
        continue;
      if (A.Kind == Reg && ++Inputs > 12)
        return {};
      if (A.Kind == Local && V.getNode() != Root && !V.hasOneUse())
        for (SDNode *User : V->users())
          if (!Seen.count(SDValue(User, 0)))
            return {};
    }

    return emitBlock(SDLoc(Root), Encode);
  }

  // The signed key of a binary32 value is its magnitude with a signed
  // integer sign. Both zeros map to zero. Infinities map to +/-0x7f800000,
  // and all NaNs lie outside that interval. No storage conversion is needed.
  SDValue orderedKey(SDValue V, const SDLoc &DL) {
    if (auto *C = dyn_cast<ConstantFPSDNode>(V)) {
      int32_t Bits = C->getValueAPF().bitcastToAPInt().getSExtValue();
      return DAG.getConstant(Bits < 0 ? INT32_MIN - Bits : Bits, DL, MVT::i32);
    }
    Arg X{Reg, 0, V, {}};
    Arg Lo = minmax(Min, X, imm(0));
    Arg Hi = minmax(Max, X, imm(0));
    // Sign is -1 or 0. Sign * INT_MAX + Sign is exactly the sign bit,
    // even for -0. Subtract Lo before adding Hi to stay in signed range.
    Arg Sign = minmax(Max, Lo, imm(-1));
    Arg Bit = arithmetic(Add, arithmetic(Mul, Sign, imm(INT32_MAX)), Sign);
    Arg Negative = emit(Sub, Bit, Lo, {-INT32_MAX, 0});
    arithmetic(Add, Negative, Hi);
    if (Failed)
      return {};
    return emitBlock(DL, false);
  }

  SDValue emitBlock(const SDLoc &DL, bool Encode) {
    SmallVector<SDValue, 32> Ops;
    auto put = [&](int32_t X) {
      Ops.push_back(DAG.getTargetConstant(X, DL, MVT::i32));
    };
    auto arg = [&](const Arg &A) {
      put(A.Kind);
      if (A.Kind == Reg)
        Ops.push_back(DAG.getBitcast(MVT::i32, A.Input));
      else
        put(A.Data);
    };
    // The encoder already maps both signs of zero to +0. Drop the
    // explicit final IEEE canonicalization when it has no other use.
    const Step &Last = Steps.back();
    if (Encode && Last.Code == FAdd && Last.R.Kind == Float &&
        Last.R.Data == 0 && Last.L.Kind == Local &&
        Last.L.Data == int(Steps.size()) - 2)
      Steps.pop_back();
    for (const Step &S : Steps) {
      put(S.Code);
      arg(S.L);
      if (!isUnary(S.Code))
        arg(S.R);
    }
    if (!Encode)
      return DAG.getNode(McasmISD::COMPUTE, DL, MVT::i32, Ops);
    SDValue Bits = DAG.getNode(McasmISD::COMPUTE_F32, DL, MVT::i32, Ops);
    return DAG.getBitcast(MVT::f32, Bits);
  }
};

// An ordered test is a conjunction of signed score tests. All unordered
// predicates have an ordered complement. Compare keys before legalizing f32
// to software calls, so the allocator can reuse them across comparisons.
static SDValue compareF32(SDNode *N, SelectionDAG &DAG) {
  SDValue X = N->getOperand(0), Y = N->getOperand(1);
  if (X.getValueType() != MVT::f32 || X.isUndef() || Y.isUndef() ||
      !useMcasmF32Compute(DAG.getMachineFunction().getFunction()))
    return {};
  SDLoc DL(N);
  ISD::CondCode CC = cast<CondCodeSDNode>(N->getOperand(2))->get();
  bool Invert = ISD::getUnorderedFlavor(CC) == 1;
  if (Invert)
    CC = ISD::getSetCCInverse(CC, X.getValueType());
  if (isa<ConstantFPSDNode>(X)) {
    std::swap(X, Y);
    CC = ISD::getSetCCSwappedOperands(CC);
  }
  if (isa<ConstantFPSDNode>(X))
    return {};
  auto boolean = [&](bool B) { return DAG.getConstant(B, DL, N->getValueType(0)); };
  if (auto *C = dyn_cast<ConstantFPSDNode>(Y))
    if (C->getValueAPF().isNaN())
      return boolean(Invert);

  bool CheckNaNs = !N->getFlags().hasNoNaNs() &&
                   ISD::getUnorderedFlavor(CC) == 0;
  ISD::CondCode Pred;
  switch (CC) {
  case ISD::SETOLT: case ISD::SETLT: Pred = ISD::SETLT; break;
  case ISD::SETOLE: case ISD::SETLE: Pred = ISD::SETLE; break;
  case ISD::SETOGT: case ISD::SETGT: Pred = ISD::SETGT; break;
  case ISD::SETOGE: case ISD::SETGE: Pred = ISD::SETGE; break;
  case ISD::SETOEQ: case ISD::SETEQ: Pred = ISD::SETEQ; break;
  case ISD::SETONE: case ISD::SETNE: Pred = ISD::SETNE; break;
  case ISD::SETO: Pred = ISD::SETTRUE; break;
  default: return {};
  }
  SDValue A = Block(DAG).orderedKey(X, DL);
  SDValue B = Block(DAG).orderedKey(Y, DL);
  if (!A || !B)
    return {};
  SmallVector<SDValue, 15> Tests;
  auto test = [&](SDValue L, ISD::CondCode P, SDValue R) {
    Tests.append({L, R, DAG.getCondCode(P)});
  };
  if (Pred != ISD::SETTRUE)
    test(A, Pred, B);
  if (CheckNaNs && !(Pred == ISD::SETEQ && isa<ConstantSDNode>(B))) {
    // If A < B, the lower bound on A and upper bound on B suffice.
    // Equality needs just one range check. ONE and ORD require both.
    auto Lo = DAG.getConstant(-0x7f800000, DL, MVT::i32);
    auto Hi = DAG.getConstant(0x7f800000, DL, MVT::i32);
    bool LT = Pred == ISD::SETLT || Pred == ISD::SETLE;
    bool GT = Pred == ISD::SETGT || Pred == ISD::SETGE;
    if (!GT) test(A, ISD::SETGE, Lo);
    if (!LT) test(A, ISD::SETLE, Hi);
    if (Pred != ISD::SETEQ && A != B && !isa<ConstantSDNode>(B)) {
      if (!LT) test(B, ISD::SETGE, Lo);
      if (!GT) test(B, ISD::SETLE, Hi);
    }
  }
  if (Tests.empty())
    return boolean(!Invert);
  SDValue Result;
  if (Tests.size() == 3) {
    if (Invert)
      Tests[2] = DAG.getCondCode(ISD::getSetCCInverse(Pred, MVT::i32));
    Result = DAG.getNode(McasmISD::SETCC_SCORE, DL, MVT::i32, Tests);
  } else {
    // A failed nonterminal "execute if" does not write a success result.
    // Tie the default to the destination and only update on full success.
    Tests.insert(Tests.begin(), {DAG.getConstant(Invert, DL, MVT::i32),
                                 DAG.getConstant(!Invert, DL, MVT::i32)});
    Result = DAG.getNode(McasmISD::SELECT_SCORE, DL, MVT::i32, Tests);
  }
  return DAG.getZExtOrTrunc(Result, DL, N->getValueType(0));
}
} // namespace

// Remove the decoder of a single carried value. Reindex later locals
// and replace each use of the old decoder with a typed FPR operand.
bool llvm::buildMcasmNativeCompute(MachineInstr &MI, Register Score,
                                   Register Acc, Register Next,
                                   const TargetInstrInfo &TII) {
  // Only fold fdec. A numerical itof or an integer use of a score
  // carrying the same bits would have different semantics.
  bool Decoded = false;
  for (unsigned I = 2; I < MI.getNumExplicitOperands();) {
    auto Code = static_cast<Op>(MI.getOperand(I++).getImm());
    if (Code == FDec && MI.getOperand(I + 1).isReg() &&
        MI.getOperand(I + 1).getReg() == Score)
      Decoded = true;
    I += isUnary(Code) ? 2 : 4;
  }
  if (!Decoded)
    return false;

  auto Out = BuildMI(*MI.getParent(), MI, MI.getDebugLoc(),
                     TII.get(Mcasm::COMPUTE_NATIVE), Next);
  int Removed = -1;
  unsigned I = 2;
  for (int Step = 0; I < MI.getNumExplicitOperands(); ++Step) {
    auto Code = static_cast<Op>(MI.getOperand(I++).getImm());
    if (Code == FDec && MI.getOperand(I + 1).isReg() &&
        MI.getOperand(I + 1).getReg() == Score) {
      Removed = Step;
      I += 2;
      continue;
    }
    Out.addImm(Code);
    for (unsigned N = isUnary(Code) ? 1 : 2; N; --N) {
      auto Kind = static_cast<Source>(MI.getOperand(I++).getImm());
      const auto &MO = MI.getOperand(I++);
      if (Kind != Local || Removed < 0 || MO.getImm() < Removed)
        Out.addImm(Kind).add(MO);
      else if (MO.getImm() == Removed)
        Out.addImm(Reg).addReg(Acc);
      else
        Out.addImm(Local).addImm(MO.getImm() - 1);
    }
  }
  assert(Removed >= 0 && "expected a binary32 input");
  return true;
}

bool llvm::useMcasmSingleF32() { return SingleF32; }

bool llvm::useMcasmConstMatrix() { return EnableBlocks && EnableMatrix; }

bool llvm::useMcasmF32Compute(const Function &F) {
  return EnableBlocks && EnableF32 && !F.hasOptNone() &&
         !F.hasFnAttribute(Attribute::StrictFP) &&
         F.getDenormalMode(APFloat::IEEEsingle()) == DenormalMode::getIEEE();
}

bool llvm::isMcasmComputeDot(const IntrinsicInst *II) {
  if (!EnableBlocks || II->getIntrinsicID() != Intrinsic::vector_reduce_add ||
      !II->getType()->isIntegerTy(32) || II->getFunction()->hasOptNone())
    return false;
  auto *Mul = dyn_cast<BinaryOperator>(II->getArgOperand(0));
  if (!Mul || Mul->getOpcode() != Instruction::Mul || !Mul->hasOneUse())
    return false;
  if (useMcasmConstMatrix() && isa<FixedVectorType>(Mul->getType()))
    for (Value *Input : Mul->operands())
      if (auto *L = dyn_cast<LoadInst>(Input);
          L && getMcasmDotOperand(*L) == McasmDotOperand::Table)
        return true;
  for (Value *Input : Mul->operands()) {
    auto *Ext = dyn_cast<ZExtInst>(Input);
    if (!Ext || Ext->getSrcTy() !=
                    FixedVectorType::get(Type::getInt8Ty(II->getContext()), 4))
      return false;
    auto *Cast = dyn_cast<BitCastInst>(Ext->getOperand(0));
    if (!Cast || !Cast->getSrcTy()->isIntegerTy(32))
      return false;
  }
  return true;
}

SDValue llvm::tryMcasmCompute(SDNode *Root, SelectionDAG &DAG) {
  if (!EnableBlocks || DAG.getOptLevel() < CodeGenOptLevel::Default ||
      DAG.getMachineFunction().getFunction().hasOptNone())
    return {};
  if (Root->getOpcode() == ISD::SETCC)
    return compareF32(Root, DAG);
  return Block(DAG).build(Root);
}

std::string llvm::formatMcasmCompute(const MachineInstr &MI) {
  std::string Text;
  raw_string_ostream OS(Text);
  bool Encode = MI.getOpcode() == Mcasm::COMPUTE_F32;
  auto reg = [&](unsigned I) {
    return McasmInstPrinter::getRegisterName(MI.getOperand(I).getReg());
  };
  OS << "\tcompute " << reg(Encode ? 1 : 0) << " {\n";
  unsigned I = MI.getNumExplicitDefs(), Step = 0;
  auto printArg = [&]() {
    auto Kind = static_cast<Source>(MI.getOperand(I++).getImm());
    const MachineOperand &MO = MI.getOperand(I++);
    OS << ", ";
    if (Kind == Reg)
      OS << McasmInstPrinter::getRegisterName(MO.getReg());
    else if (Kind == Local)
      OS << '%' << MO.getImm();
    else if (Kind == Float) {
      APFloat F(APFloat::IEEEsingle(), APInt(32, MO.getImm()));
      SmallString<24> Number;
      F.toString(Number);
      OS << Number << 'f';
    } else
      OS << int32_t(MO.getImm());
  };
  while (I < MI.getNumExplicitOperands()) {
    auto Code = static_cast<Op>(MI.getOperand(I++).getImm());
    OS << "\t  " << Names[Code] << " %" << Step++;
    printArg();
    if (!isUnary(Code))
      printArg();
    OS << '\n';
  }
  OS << "\t  yield %" << Step - 1 << "\n\t}";
  if (Encode)
    OS << "\n\tfenc " << reg(0) << ", " << reg(1);
  return Text;
}
