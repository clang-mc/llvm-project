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
#include "McasmISelLowering.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/CodeGen/MachineInstr.h"
#include "llvm/CodeGen/SelectionDAG.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/raw_ostream.h"
#include <algorithm>
#include <cmath>

using namespace llvm;

namespace {
cl::opt<bool> EnableBlocks("mcasm-compute-blocks", cl::Hidden, cl::init(false),
                           cl::desc("Select Minecraft 26.3 compute blocks"));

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
  FDiv,
  FromInt,
  FromFloat
};
constexpr StringLiteral Names[] = {
    "add",  "sub",       "mul",       "min",  "max",      "sdiv",
    "srem", "floor_div", "floor_mod", "fdiv", "from_int", "from_float"};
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
};

static Arg imm(int32_t X) { return {Int, X, {}, {double(X), double(X)}}; }

struct Step {
  Op Code;
  Arg L, R;
};

class Block {
  SelectionDAG &DAG;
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

  Arg arithmetic(Op Code, Arg L, Arg R, bool FP = false, bool NSW = false) {
    Bounds X = L.Range, Y = R.Range, Out;
    if (Code == Add)
      Out = {X.Lo + Y.Lo, X.Hi + Y.Hi};
    else if (Code == Sub)
      Out = {X.Lo - Y.Hi, X.Hi - Y.Lo};
    else if (Code == FDiv) {
      if (Y.Lo <= 0 && Y.Hi >= 0)
        return fail();
      const auto [Lo, Hi] =
          std::minmax({X.Lo / Y.Lo, X.Lo / Y.Hi, X.Hi / Y.Lo, X.Hi / Y.Hi});
      Out = {Lo, Hi};
    } else {
      const auto [Lo, Hi] =
          std::minmax({X.Lo * Y.Lo, X.Lo * Y.Hi, X.Hi * Y.Lo, X.Hi * Y.Hi});
      Out = {Lo, Hi};
    }
    // Never rely on signed provider overflow to implement wrapping LLVM
    // operations. Bound every intermediate, including those under a mask.
    if (FP) {
      Out = {float(Out.Lo), float(Out.Hi)};
      if (!std::isfinite(Out.Lo) || !std::isfinite(Out.Hi))
        Failed = true;
    } else if (!Out.fits()) {
      // nsw permits excluding signed overflow on defined executions. An
      // unsigned nuw operation can still cross the signed provider limit.
      if (!NSW)
        return fail();
      Out = {};
    }
    return emit(Code, L, R, Out, FP ? 8 : 1);
  }

  Arg minmax(Op Code, Arg L, Arg R) {
    Bounds X = L.Range, Y = R.Range;
    Bounds Out = Code == Min
                     ? Bounds{std::min(X.Lo, Y.Lo), std::min(X.Hi, Y.Hi)}
                     : Bounds{std::max(X.Lo, Y.Lo), std::max(X.Hi, Y.Hi)};
    return emit(Code, L, R, Out, 3);
  }

  // The low W bits of a quotient are independent of sign extension when
  // Shift+W <= 32. This also handles the high byte of a negative score.
  Arg field(Arg X, unsigned Shift, unsigned Width) {
    if (Shift) {
      const int32_t Div = 1 << Shift;
      X = emit(FloorDiv, X, imm(Div),
               {std::floor(X.Range.Lo / Div), std::floor(X.Range.Hi / Div)});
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

  Arg visit(SDValue V, unsigned Depth) {
    if (Failed || Depth > 24 || ++Visits > 192)
      return fail();
    auto It = Seen.find(V);
    if (It != Seen.end())
      return It->second;
    size_t Size = Steps.size(), Mark = Seen.size();
    unsigned OldCost = Cost;
    Arg A = lower(V, Depth);
    // Cut at the last legal score. For example, (x+y) may need wrapping
    // scoreboard arithmetic even when a subsequent dot product can fuse.
    if (Failed && Depth && V.getValueType() == MVT::i32 && !V.isUndef() &&
        !isa<ConstantSDNode>(V)) {
      while (Seen.size() > Mark)
        Seen.pop_back();
      Steps.truncate(Size);
      Cost = OldCost;
      Failed = false;
      A = {Reg, 0, V, {}};
    }
    Seen.try_emplace(V, A);
    return A;
  }

  Arg lower(SDValue V, unsigned Depth) {
    bool FP = V.getValueType() == MVT::f32;
    if (!FP && V.getValueType() != MVT::i32)
      return fail();
    if (auto *C = dyn_cast<ConstantSDNode>(V))
      return imm(C->getSExtValue());
    if (auto *C = dyn_cast<ConstantFPSDNode>(V)) {
      const APFloat &F = C->getValueAPF();
      if (!F.isFinite())
        return fail();
      double X = F.convertToDouble();
      return {Float, int32_t(F.bitcastToAPInt().getZExtValue()), {}, {X, X}};
    }
    unsigned Opc = V.getOpcode();
    auto operand = [&](unsigned I) {
      return visit(V.getOperand(I), Depth + 1);
    };
    switch (Opc) {
    case ISD::BITCAST:
    case ISD::VECREDUCE_ADD:
      if (!FP)
        return packed(V, Depth);
      return fail();
    case ISD::FP_TO_UINT:
    case ISD::FP_TO_SINT: {
      Arg A = operand(0);
      if (!A.Range.fits() || (Opc == ISD::FP_TO_UINT && A.Range.Lo < 0))
        return fail();
      return emit(FromFloat, A, imm(0),
                  {std::trunc(A.Range.Lo), std::trunc(A.Range.Hi)}, 8);
    }
    case ISD::UINT_TO_FP:
    case ISD::SINT_TO_FP: {
      Arg A = operand(0);
      if (Opc == ISD::UINT_TO_FP && A.Range.Lo < 0)
        return fail();
      return emit(FromInt, A, imm(0), {float(A.Range.Lo), float(A.Range.Hi)},
                  8);
    }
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
      return arithmetic(Mul, operand(0), imm(1 << K->getZExtValue()), false,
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
    case ISD::ADD:
    case ISD::SUB:
    case ISD::MUL:
    case ISD::FADD:
    case ISD::FSUB:
    case ISD::FDIV:
    case ISD::FMUL: {
      Arg X = operand(0), Y = operand(1);
      return arithmetic(Opc == ISD::ADD || Opc == ISD::FADD   ? Add
                        : Opc == ISD::SUB || Opc == ISD::FSUB ? Sub
                        : Opc == ISD::FDIV                    ? FDiv
                                                              : Mul,
                        X, Y, FP, !FP && V->getFlags().hasNoSignedWrap());
    }
    default:
      break;
    }
    // Never reinterpret a soft-float register's bits as a numerical score.
    // Unmatched integer producers (including loads) remain normal DAG inputs.
    if (FP || V.isUndef() || V.getOpcode() == ISD::TargetConstant)
      return fail();
    return {Reg, 0, V, {}};
  }

public:
  explicit Block(SelectionDAG &DAG) : DAG(DAG) {}

  SDValue build(SDNode *Root) {
    Arg Result = visit(SDValue(Root, 0), 0);
    if (Failed || Result.Kind != Local || Result.Data != int(Steps.size()) - 1)
      return {};
    // One command still pays for a loot context. Charge repeated subtrees
    // by their expanded size, and leave shared producers for other uses.
    if (Cost * 2 + Steps.size() < 10 + Result.Expanded)
      return {};
    // A single machine instruction must have all its input scores available
    // at once. Leave room for unrelated live values and spill code.
    unsigned Inputs = 0;
    for (const auto &[V, A] : Seen) {
      if (A.Kind == Reg && ++Inputs > 12)
        return {};
      if (A.Kind == Local && V.getNode() != Root && !V.hasOneUse())
        for (SDNode *User : V->users())
          if (!Seen.count(SDValue(User, 0)))
            return {};
    }

    SDLoc DL(Root);
    SmallVector<SDValue, 32> Ops;
    auto put = [&](int32_t X) {
      Ops.push_back(DAG.getTargetConstant(X, DL, MVT::i32));
    };
    auto arg = [&](const Arg &A) {
      put(A.Kind);
      if (A.Kind == Reg)
        Ops.push_back(A.Input);
      else
        put(A.Data);
    };
    for (const Step &S : Steps) {
      put(S.Code);
      arg(S.L);
      if (S.Code != FromInt && S.Code != FromFloat)
        arg(S.R);
    }
    return DAG.getNode(McasmISD::COMPUTE, DL, MVT::i32, Ops);
  }
};
} // namespace

bool llvm::isMcasmComputeDot(const IntrinsicInst *II) {
  if (!EnableBlocks || II->getIntrinsicID() != Intrinsic::vector_reduce_add ||
      !II->getType()->isIntegerTy(32) || II->getFunction()->hasOptNone())
    return false;
  auto *Mul = dyn_cast<BinaryOperator>(II->getArgOperand(0));
  if (!Mul || Mul->getOpcode() != Instruction::Mul || !Mul->hasOneUse())
    return false;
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
  return Block(DAG).build(Root);
}

std::string llvm::formatMcasmCompute(const MachineInstr &MI) {
  std::string Text;
  raw_string_ostream OS(Text);
  OS << "\tcompute "
     << McasmInstPrinter::getRegisterName(MI.getOperand(0).getReg()) << " {\n";
  unsigned I = 1, Step = 0;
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
    if (Code != FromInt && Code != FromFloat)
      printArg();
    OS << '\n';
  }
  OS << "\t  yield %" << Step - 1 << "\n\t}";
  return Text;
}
