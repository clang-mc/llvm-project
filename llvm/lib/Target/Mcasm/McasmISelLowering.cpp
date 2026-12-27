//===-- McasmISelLowering.cpp - Mcasm DAG Lowering Implementation --------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file implements the McasmTargetLowering class.
//
// MCASM NOTE: Minimal stub implementation for mcasm backend.
//
//===----------------------------------------------------------------------===//

#include "McasmISelLowering.h"
#include "TargetInfo/McasmDebug.h"
#include "Mcasm.h"
#include "McasmCallingConv.h"
#include "McasmCompute.h"
#include "McasmMachineFunctionInfo.h"
#include "McasmSubtarget.h"
#include "McasmTargetMachine.h"
#include "McasmTargetObjectFile.h"
#include "llvm/CodeGen/CallingConvLower.h"
#include "llvm/CodeGen/ISDOpcodes.h"
#include "llvm/CodeGen/MachineBasicBlock.h"
#include "llvm/CodeGen/MachineFrameInfo.h"
#include "llvm/CodeGen/MachineFunction.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include "llvm/CodeGen/SelectionDAG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/IntrinsicsMcasm.h"
#include "llvm/Support/KnownBits.h"
#include "llvm/Support/ErrorHandling.h"

#include <cstdlib>

using namespace llvm;

#define DEBUG_TYPE "mcasm-lower"

// Include TableGen-generated files
#define GET_REGINFO_ENUM
#include "McasmGenRegisterInfo.inc"

#define GET_INSTRINFO_ENUM
#include "McasmGenInstrInfo.inc"

// NOTE: We use C++ custom calling convention instead of TableGen
// #include "McasmGenCallingConv.inc"

// Normalize samesign unsigned integer predicates to signed variants.
// For same-sign operands, unsigned and signed ordering are equivalent.
static ISD::CondCode normalizeSameSignIntCC(ISD::CondCode CC) {
  switch (CC) {
  case ISD::SETUGT: return ISD::SETGT;
  case ISD::SETUGE: return ISD::SETGE;
  case ISD::SETULT: return ISD::SETLT;
  case ISD::SETULE: return ISD::SETLE;
  default: return CC;
  }
}

// C data pointers count bytes. Only raw memory operands and rsp count slots.
static SDValue byteAddress(SDValue Slot, SDLoc DL, SelectionDAG &DAG) {
  return DAG.getNode(ISD::MUL, DL, MVT::i32, Slot,
                     DAG.getConstant(4, DL, MVT::i32));
}

McasmTargetLowering::McasmTargetLowering(const McasmTargetMachine &TM,
                                         const McasmSubtarget &STI)
    : TargetLowering(TM, STI), Subtarget(STI) {

  // Set up the register classes
  addRegisterClass(MVT::i32, &Mcasm::GR32RegClass);

  // Keep f32/f64 soft at the ABI and in memory. Pre-legalization combines
  // can select finite f32 expressions with a private FPR scratch def.
  // All remaining floating-point arithmetic follows normal softening.

  // i64 type handling - mcasm is 32-bit, so i64 operations need special handling
  // Tell LLVM that i64 is not a native type and should be promoted/expanded
  setOperationPromotedToType(ISD::LOAD, MVT::i1, MVT::i32);
  setOperationPromotedToType(ISD::STORE, MVT::i1, MVT::i32);
  // Custom i32 operations form the boundary between the byte-addressed
  // SelectionDAG and the slot-addressed VM. In particular an unaligned word
  // must not be expanded into halfwords which legalize back into the same load.
  setOperationAction(ISD::LOAD, MVT::i32, Custom);
  setOperationAction(ISD::STORE, MVT::i32, Custom);
  setLoadExtAction(ISD::EXTLOAD,  MVT::i32, MVT::i1,  Custom);
  setLoadExtAction(ISD::SEXTLOAD, MVT::i32, MVT::i1,  Custom);
  setLoadExtAction(ISD::ZEXTLOAD, MVT::i32, MVT::i1,  Custom);
  setLoadExtAction(ISD::EXTLOAD,  MVT::i32, MVT::i8,  Custom);
  setLoadExtAction(ISD::SEXTLOAD, MVT::i32, MVT::i8,  Custom);
  setLoadExtAction(ISD::ZEXTLOAD, MVT::i32, MVT::i8,  Custom);
  setLoadExtAction(ISD::EXTLOAD,  MVT::i32, MVT::i16, Custom);
  setLoadExtAction(ISD::SEXTLOAD, MVT::i32, MVT::i16, Custom);
  setLoadExtAction(ISD::ZEXTLOAD, MVT::i32, MVT::i16, Custom);
  setTruncStoreAction(MVT::i32, MVT::i1, Custom);
  setTruncStoreAction(MVT::i32, MVT::i8, Custom);
  setTruncStoreAction(MVT::i32, MVT::i16, Custom);
  // Compute derived properties
  computeRegisterProperties(STI.getRegisterInfo());

  // CRITICAL: Explicitly mark i64 as needing integer promotion/expansion
  // This tells LLVM's type legalizer how to handle i64 on our 32-bit target
  setOperationAction(ISD::ATOMIC_LOAD, MVT::i64, Expand);
  setOperationAction(ISD::ATOMIC_STORE, MVT::i64, Expand);

  // Preserve byte-addressed C pointer semantics in SelectionDAG and only
  // convert to word addresses at the final memory operation.
  setOperationAction(ISD::PTRADD, MVT::i32, Custom);

  // Stack configuration
  setStackPointerRegisterToSaveRestore(Mcasm::rsp);
  setMinFunctionAlignment(Align(4));
  setMinStackArgumentAlignment(Align(4));

  // Use known bits before legalization hides the inputs behind target nodes.
  setTargetDAGCombine(ISD::SETCC);
  setTargetDAGCombine(ISD::AND);
  setTargetDAGCombine(ISD::SRL);
  setTargetDAGCombine(ISD::SRA);
  setTargetDAGCombine(ISD::SHL);
  setTargetDAGCombine(ISD::OR);
  setTargetDAGCombine(ISD::XOR);
  setTargetDAGCombine(ISD::SDIV);
  setTargetDAGCombine(ISD::SREM);
  setTargetDAGCombine(ISD::UDIV);
  setTargetDAGCombine(ISD::UREM);
  setTargetDAGCombine({ISD::ADD, ISD::SUB, ISD::MUL, ISD::SMAX, ISD::SMIN,
                       ISD::UMAX, ISD::UMIN, ISD::FP_TO_SINT, ISD::FP_TO_UINT,
                       ISD::SINT_TO_FP, ISD::UINT_TO_FP,
                       ISD::FADD, ISD::FSUB, ISD::FMUL, ISD::FDIV,
                       ISD::FABS, ISD::FNEG, ISD::FSQRT,
                       ISD::FMINIMUM, ISD::FMAXIMUM, ISD::FMINNUM, ISD::FMAXNUM,
                       ISD::BITCAST, ISD::VECREDUCE_ADD});

  // Basic arithmetic operations - legal by default for i32
  setOperationAction(ISD::ADD, MVT::i32, Legal);
  setOperationAction(ISD::SUB, MVT::i32, Legal);
  setOperationAction(ISD::MUL, MVT::i32, Legal);

  // Expose the high word to the generic i64 multiply legalizer.
  setOperationAction(ISD::MULHS, MVT::i32, Custom);
  setOperationAction(ISD::MULHU, MVT::i32, Custom);
  setOperationAction(ISD::SMUL_LOHI, MVT::i32, Expand);
  setOperationAction(ISD::UMUL_LOHI, MVT::i32, Expand);

  // LLVM signed division truncates toward zero. Correct floor division
  // when the operands can have opposite signs and a nonzero remainder.
  setOperationAction(ISD::SDIV, MVT::i32, Custom);
  setOperationAction(ISD::SREM, MVT::i32, Custom);

  // The half-dividend algorithm shares its quotient and residual when
  // both results are used. No combined DIVREM instruction is needed.
  setOperationAction(ISD::UDIV, MVT::i32, Custom);
  setOperationAction(ISD::UREM, MVT::i32, Custom);
  setOperationAction(ISD::UDIVREM, MVT::i32, Expand);
  setOperationAction(ISD::SDIVREM, MVT::i32, Expand);

  // Floating point operations - use soft float library calls via Expand
  // LLVM will automatically generate library calls for soft float
  // f32 operations
  setOperationAction(ISD::FADD, MVT::f32, Expand);
  setOperationAction(ISD::FSUB, MVT::f32, Expand);
  setOperationAction(ISD::FMUL, MVT::f32, Expand);
  setOperationAction(ISD::FDIV, MVT::f32, Expand);
  // ExpandIRInsts otherwise synthesizes a frexp-based remainder loop.
  setOperationAction(ISD::FREM, MVT::f32, LibCall);
  setOperationAction(ISD::FNEG, MVT::f32, Expand);
  setOperationAction(ISD::FABS, MVT::f32, Expand);
  setOperationAction(ISD::FSQRT, MVT::f32, Expand);
  setOperationAction(ISD::FSIN, MVT::f32, Expand);
  setOperationAction(ISD::FCOS, MVT::f32, Expand);
  setOperationAction(ISD::FPOW, MVT::f32, Expand);
  setOperationAction(ISD::FLOG, MVT::f32, Expand);
  setOperationAction(ISD::FLOG2, MVT::f32, Expand);
  setOperationAction(ISD::FLOG10, MVT::f32, Expand);
  setOperationAction(ISD::FEXP, MVT::f32, Expand);
  setOperationAction(ISD::FEXP2, MVT::f32, Expand);
  setOperationAction(ISD::FCEIL, MVT::f32, Expand);
  setOperationAction(ISD::FFLOOR, MVT::f32, Expand);
  setOperationAction(ISD::FTRUNC, MVT::f32, Expand);
  setOperationAction(ISD::FRINT, MVT::f32, Expand);
  setOperationAction(ISD::FNEARBYINT, MVT::f32, Expand);
  setOperationAction(ISD::FROUND, MVT::f32, Expand);
  setOperationAction(ISD::FMA, MVT::f32, Expand);
  setOperationAction(ISD::FMINNUM, MVT::f32, Expand);
  setOperationAction(ISD::FMAXNUM, MVT::f32, Expand);

  // f64 operations
  setOperationAction(ISD::FADD, MVT::f64, Expand);
  setOperationAction(ISD::FSUB, MVT::f64, Expand);
  setOperationAction(ISD::FMUL, MVT::f64, Expand);
  setOperationAction(ISD::FDIV, MVT::f64, Expand);
  setOperationAction(ISD::FREM, MVT::f64, LibCall);
  setOperationAction(ISD::FNEG, MVT::f64, Expand);
  setOperationAction(ISD::FABS, MVT::f64, Expand);
  setOperationAction(ISD::FSQRT, MVT::f64, Expand);
  setOperationAction(ISD::FSIN, MVT::f64, Expand);
  setOperationAction(ISD::FCOS, MVT::f64, Expand);
  setOperationAction(ISD::FPOW, MVT::f64, Expand);
  setOperationAction(ISD::FLOG, MVT::f64, Expand);
  setOperationAction(ISD::FLOG2, MVT::f64, Expand);
  setOperationAction(ISD::FLOG10, MVT::f64, Expand);
  setOperationAction(ISD::FEXP, MVT::f64, Expand);
  setOperationAction(ISD::FEXP2, MVT::f64, Expand);
  setOperationAction(ISD::FCEIL, MVT::f64, Expand);
  setOperationAction(ISD::FFLOOR, MVT::f64, Expand);
  setOperationAction(ISD::FTRUNC, MVT::f64, Expand);
  setOperationAction(ISD::FRINT, MVT::f64, Expand);
  setOperationAction(ISD::FNEARBYINT, MVT::f64, Expand);
  setOperationAction(ISD::FROUND, MVT::f64, Expand);
  setOperationAction(ISD::FMA, MVT::f64, Expand);
  setOperationAction(ISD::FMINNUM, MVT::f64, Expand);
  setOperationAction(ISD::FMAXNUM, MVT::f64, Expand);

  // Floating point comparisons
  setOperationAction(ISD::SETCC, MVT::f32, Expand);
  setOperationAction(ISD::SETCC, MVT::f64, Expand);

  // Soft-float compare libcalls used by SETCC expansion.
  // Include unordered compare to support UEQ/UNO/ORD paths.
  setLibcallImpl(RTLIB::OEQ_F32, RTLIB::impl___eqsf2);
  setLibcallImpl(RTLIB::OLT_F32, RTLIB::impl___ltsf2);
  setLibcallImpl(RTLIB::OLE_F32, RTLIB::impl___lesf2);
  setLibcallImpl(RTLIB::OGT_F32, RTLIB::impl___gtsf2);
  setLibcallImpl(RTLIB::OGE_F32, RTLIB::impl___gesf2);
  setLibcallImpl(RTLIB::UNE_F32, RTLIB::impl___nesf2);
  setLibcallImpl(RTLIB::UO_F32, RTLIB::impl___unordsf2);
  setLibcallImpl(RTLIB::OEQ_F64, RTLIB::impl___eqdf2);
  setLibcallImpl(RTLIB::OLT_F64, RTLIB::impl___ltdf2);
  setLibcallImpl(RTLIB::OLE_F64, RTLIB::impl___ledf2);
  setLibcallImpl(RTLIB::OGT_F64, RTLIB::impl___gtdf2);
  setLibcallImpl(RTLIB::OGE_F64, RTLIB::impl___gedf2);
  setLibcallImpl(RTLIB::UNE_F64, RTLIB::impl___nedf2);
  setLibcallImpl(RTLIB::UO_F64, RTLIB::impl___unorddf2);

  // Floating point conversions
  setOperationAction(ISD::FP_TO_SINT, MVT::i32, Expand);
  setOperationAction(ISD::FP_TO_UINT, MVT::i32, Expand);
  setOperationAction(ISD::SINT_TO_FP, MVT::f32, Expand);
  setOperationAction(ISD::SINT_TO_FP, MVT::f64, Expand);
  setOperationAction(ISD::UINT_TO_FP, MVT::f32, Expand);
  setOperationAction(ISD::UINT_TO_FP, MVT::f64, Expand);
  setOperationAction(ISD::FP_EXTEND, MVT::f64, Expand);
  setOperationAction(ISD::FP_ROUND, MVT::f32, Expand);

  // ========================================================================
  // i64 support - mcasm is 32-bit, so i64 is split into two i32 values
  // ========================================================================
  // There is no carry flag. Expand wide adds/subtracts with an unsigned
  // comparison of the low words and arithmetic on the high words.
  setOperationAction(ISD::ADDC, MVT::i32, Expand);
  setOperationAction(ISD::ADDE, MVT::i32, Expand);
  setOperationAction(ISD::SUBC, MVT::i32, Expand);
  setOperationAction(ISD::SUBE, MVT::i32, Expand);

  setOperationAction(ISD::ADD, MVT::i64, Expand);
  setOperationAction(ISD::SUB, MVT::i64, Expand);
  setOperationAction(ISD::MUL, MVT::i64, Expand);
  setOperationAction(ISD::SDIV, MVT::i64, Expand);
  setOperationAction(ISD::UDIV, MVT::i64, Expand);
  setOperationAction(ISD::SREM, MVT::i64, Expand);
  setOperationAction(ISD::UREM, MVT::i64, Expand);
  setOperationAction(ISD::SHL, MVT::i64, Expand);
  setOperationAction(ISD::SRL, MVT::i64, Expand);
  setOperationAction(ISD::SRA, MVT::i64, Expand);

  // SelectionDAG makeLibCall() uses TargetLowering's libcall map.
  // Explicitly map i64 helper calls used by custom i64 lowering.
  setLibcallImpl(RTLIB::MUL_I64, RTLIB::impl___muldi3);
  setLibcallImpl(RTLIB::SDIV_I64, RTLIB::impl___divdi3);
  setLibcallImpl(RTLIB::UDIV_I64, RTLIB::impl___udivdi3);
  setLibcallImpl(RTLIB::SREM_I64, RTLIB::impl___moddi3);
  setLibcallImpl(RTLIB::UREM_I64, RTLIB::impl___umoddi3);
  setLibcallImpl(RTLIB::SHL_I64, RTLIB::impl___ashldi3);
  setLibcallImpl(RTLIB::SRL_I64, RTLIB::impl___lshrdi3);
  setLibcallImpl(RTLIB::SRA_I64, RTLIB::impl___ashrdi3);

  // Disable i64 optimizations to prevent crashes
  setMaxAtomicSizeInBitsSupported(32);
  MaxStoresPerMemset = 16;
  MaxStoresPerMemcpy = 16;
  MaxStoresPerMemmove = 16;

  // i64 calling convention handled in CC_Mcasm (see McasmCallingConv.cpp)

  // Handle sext i1 -> i32 early to avoid legalization loops.
  setOperationAction(ISD::SIGN_EXTEND, MVT::i32, Custom);
  setOperationAction(ISD::SIGN_EXTEND, MVT::i1, Custom);
  // Custom-lower sext to i64 to avoid unstable generic splitting paths.
  setOperationAction(ISD::SIGN_EXTEND, MVT::i64, Custom);
  // Handle sign_extend_inreg i1/i8/i16 in i32 containers.
  setOperationAction(ISD::SIGN_EXTEND_INREG, MVT::i1, Custom);
  setOperationAction(ISD::SIGN_EXTEND_INREG, MVT::i8, Custom);
  setOperationAction(ISD::SIGN_EXTEND_INREG, MVT::i16, Custom);
  setOperationAction(ISD::SIGN_EXTEND_INREG, MVT::i32, Custom);
  // Rotates, funnel shifts and variable i64 shifts share a split scale.
  setOperationAction(ISD::ROTL, MVT::i32, Custom);
  setOperationAction(ISD::ROTR, MVT::i32, Custom);
  setOperationAction(ISD::FSHL, MVT::i32, Custom);
  setOperationAction(ISD::FSHR, MVT::i32, Custom);
  setOperationAction(ISD::SHL_PARTS, MVT::i32, Custom);
  setOperationAction(ISD::SRL_PARTS, MVT::i32, Custom);
  setOperationAction(ISD::SRA_PARTS, MVT::i32, Custom);

  // Avoid byte-table lookups and software bitwise operations.
  setOperationAction(ISD::CTTZ,            MVT::i32, Custom);
  setOperationAction(ISD::CTTZ_ZERO_UNDEF, MVT::i32, Custom);
  setOperationAction(ISD::CTLZ,            MVT::i32, Custom);
  setOperationAction(ISD::CTLZ_ZERO_UNDEF, MVT::i32, Custom);
  setOperationAction(ISD::CTPOP,           MVT::i32, Custom);

  // Includes shifts and bitwise operations introduced by type legalization.
  setOperationAction(ISD::AND, MVT::i32, Custom);
  setOperationAction(ISD::OR,  MVT::i32, Custom);
  setOperationAction(ISD::XOR, MVT::i32, Custom);
  setOperationAction(ISD::SHL, MVT::i32, Custom);
  setOperationAction(ISD::SRL, MVT::i32, Custom);
  setOperationAction(ISD::SRA, MVT::i32, Custom);

  // Store-success predicates define the whole register, including on failure.
  setBooleanContents(ZeroOrOneBooleanContent);
  setOperationAction(ISD::SETCC, MVT::i32, Custom);

  // Control flow operations
  setOperationAction(ISD::BR_JT, MVT::Other, Expand);
  // BR_CC must be Custom so we can handle unsigned comparisons via MSB flip.
  setOperationAction(ISD::BR_CC, MVT::i32, Custom);
  // SELECT_CC stays Expand; with SETCC+SELECT both Custom, there is no cycle.
  setOperationAction(ISD::SELECT_CC, MVT::i32, Expand);
  // A conditional score write can consume the comparison directly.
  setOperationAction(ISD::SELECT, MVT::i32, Custom);
  // Custom-lower i64 select by splitting into two i32 selects.
  setOperationAction(ISD::SELECT, MVT::i64, Custom);
  // BRCOND handles boolean-valued conditions (compare to 0 and branch).
  setOperationAction(ISD::BRCOND, MVT::Other, Custom);

  // Global addresses and constants
  setOperationAction(ISD::GlobalAddress, MVT::i32, Custom);
  // mcasm is single-threaded: treat TLS globals as regular globals.
  setOperationAction(ISD::GlobalTLSAddress, MVT::i32, Custom);
  setOperationAction(ISD::BlockAddress, MVT::i32, Custom);
  setOperationAction(ISD::ConstantPool, MVT::i32, Custom);
  setOperationAction(ISD::JumpTable, MVT::i32, Custom);

  // Stack operations
  setOperationAction(ISD::DYNAMIC_STACKALLOC, MVT::i32, Custom);
  setOperationAction(ISD::STACKSAVE, MVT::Other, Custom);
  setOperationAction(ISD::STACKRESTORE, MVT::Other, Custom);

  // Expand unsupported operations
  setOperationAction(ISD::VASTART, MVT::Other, Custom);
  setOperationAction(ISD::VAARG, MVT::Other, Custom);
  setOperationAction(ISD::VACOPY, MVT::Other, Custom);
  setOperationAction(ISD::VAEND, MVT::Other, Expand);

  // MC scratch-string build intrinsics (int_mcasm_str_begin/append) are lowered
  // in lowerINTRINSIC_VOID: a constant string folds to O(1) `set value`
  // commands, otherwise a call to the runtime *_rt fallback.
  setOperationAction(ISD::INTRINSIC_VOID, MVT::Other, Custom);

  // Vector operations - mcasm does not support SIMD/vector operations
  // Expand all vector operations to scalar operations
  setOperationAction(ISD::BUILD_VECTOR, MVT::Other, Custom);
  setOperationAction(ISD::EXTRACT_VECTOR_ELT, MVT::Other, Expand);
  setOperationAction(ISD::INSERT_VECTOR_ELT, MVT::Other, Expand);
  setOperationAction(ISD::SCALAR_TO_VECTOR, MVT::Other, Expand);
  setOperationAction(ISD::VECTOR_SHUFFLE, MVT::Other, Expand);
  setOperationAction(ISD::CONCAT_VECTORS, MVT::Other, Expand);

  // Explicitly mark that we don't support any vector types
  for (MVT VT : MVT::fixedlen_vector_valuetypes()) {
    setOperationAction(ISD::BUILD_VECTOR, VT, Expand);
    setOperationAction(ISD::EXTRACT_VECTOR_ELT, VT, Expand);
    setOperationAction(ISD::INSERT_VECTOR_ELT, VT, Expand);
    setOperationAction(ISD::SCALAR_TO_VECTOR, VT, Expand);
    setOperationAction(ISD::VECTOR_SHUFFLE, VT, Expand);
    setOperationAction(ISD::CONCAT_VECTORS, VT, Expand);
    setOperationAction(ISD::EXTRACT_SUBVECTOR, VT, Expand);
    setOperationAction(ISD::SELECT, VT, Expand);

    // Arithmetic operations on vectors
    setOperationAction(ISD::ADD, VT, Expand);
    setOperationAction(ISD::SUB, VT, Expand);
    setOperationAction(ISD::MUL, VT, Expand);
    setOperationAction(ISD::SDIV, VT, Expand);
    setOperationAction(ISD::UDIV, VT, Expand);
    setOperationAction(ISD::SREM, VT, Expand);
    setOperationAction(ISD::UREM, VT, Expand);

    // Bitwise operations on vectors
    setOperationAction(ISD::AND, VT, Expand);
    setOperationAction(ISD::OR, VT, Expand);
    setOperationAction(ISD::XOR, VT, Expand);

    // Shift operations on vectors
    setOperationAction(ISD::SHL, VT, Expand);
    setOperationAction(ISD::SRA, VT, Expand);
    setOperationAction(ISD::SRL, VT, Expand);

    // Load/store operations on vectors
    setOperationAction(ISD::LOAD, VT, Expand);
    setOperationAction(ISD::STORE, VT, Expand);
  }

  // Disable indexed addressing modes for all value types
  // This forces LLVM to expand GEP into simple ADD operations
  // which avoids issues with mcasm's 4-byte address units
  for (MVT VT : MVT::all_valuetypes()) {
    setIndexedLoadAction(ISD::PRE_INC, VT, Expand);
    setIndexedLoadAction(ISD::PRE_DEC, VT, Expand);
    setIndexedLoadAction(ISD::POST_INC, VT, Expand);
    setIndexedLoadAction(ISD::POST_DEC, VT, Expand);
    setIndexedStoreAction(ISD::PRE_INC, VT, Expand);
    setIndexedStoreAction(ISD::PRE_DEC, VT, Expand);
    setIndexedStoreAction(ISD::POST_INC, VT, Expand);
    setIndexedStoreAction(ISD::POST_DEC, VT, Expand);
  }
}

bool McasmTargetLowering::shouldPreservePtrArith(const Function &F, EVT PtrVT) const {
  return true;
}

bool McasmTargetLowering::allowsMisalignedMemoryAccesses(
    EVT VT, unsigned AS, Align Alignment, MachineMemOperand::Flags Flags,
    unsigned *Fast) const {
  // Only naturally aligned 32-bit accesses map directly to hardware. Smaller
  // or misaligned accesses are synthesized by custom lowering.
  if (Fast)
    *Fast = 0;
  if (VT == MVT::i32 && Alignment >= Align(4)) {
    if (Fast)
      *Fast = 1;
    return true;
  }
  return TargetLowering::allowsMisalignedMemoryAccesses(VT, AS, Alignment,
                                                        Flags, Fast);
}

TargetLowering::ConstraintType
McasmTargetLowering::getConstraintType(StringRef Constraint) const {
  if (Constraint.size() == 1) {
    switch (Constraint[0]) {
    case 'r':
      return C_RegisterClass;
    case 'm':
      return C_Memory;
    case 'i':
    case 'n':
      return C_Immediate;
    default:
      break;
    }
  }
  return TargetLowering::getConstraintType(Constraint);
}

std::pair<unsigned, const TargetRegisterClass *>
McasmTargetLowering::getRegForInlineAsmConstraint(
    const TargetRegisterInfo *TRI, StringRef Constraint, MVT VT) const {
  // The generic lookup skips FPR32 because f32 still uses a soft ABI.
  // A named clobber carries no value and can refer to the native scratch
  // bank without making f32 legal for ordinary inline-asm operands.
  if (VT == MVT::Other && Constraint.starts_with("{") &&
      Constraint.ends_with("}")) {
    StringRef Name = Constraint.drop_front().drop_back();
    for (MCPhysReg R : Mcasm::FPR32RegClass)
      if (Name.equals_insensitive(TRI->getRegAsmName(R)))
        return {R, &Mcasm::FPR32RegClass};
  }
  if (Constraint.size() == 1) {
    switch (Constraint[0]) {
    case 'r':
      if (VT == MVT::i32 || VT == MVT::f32 || VT == MVT::Other ||
          VT == MVT::iPTR || VT == MVT::i1 || VT == MVT::i8 ||
          VT == MVT::i16)
        return std::make_pair(0U, &Mcasm::GR32RegClass);
      break;
    default:
      break;
    }
  }

  return TargetLowering::getRegForInlineAsmConstraint(TRI, Constraint, VT);
}

void McasmTargetLowering::LowerAsmOperandForConstraint(
    SDValue Op, StringRef Constraint, std::vector<SDValue> &Ops,
    SelectionDAG &DAG) const {
  if (Constraint.size() == 1) {
    switch (Constraint[0]) {
    case 'i':
    case 'n':
      TargetLowering::LowerAsmOperandForConstraint(Op, Constraint, Ops, DAG);
      return;
    default:
      break;
    }
  }
  TargetLowering::LowerAsmOperandForConstraint(Op, Constraint, Ops, DAG);
}

SDValue McasmTargetLowering::LowerFormalArguments(
    SDValue Chain, CallingConv::ID CallConv, bool isVarArg,
    const SmallVectorImpl<ISD::InputArg> &Ins, const SDLoc &dl,
    SelectionDAG &DAG, SmallVectorImpl<SDValue> &InVals) const {
  MachineFunction &MF = DAG.getMachineFunction();
  MachineFrameInfo &MFI = MF.getFrameInfo();
  MachineRegisterInfo &RegInfo = MF.getRegInfo();
  constexpr unsigned ArgSlotSize = 4;
  SmallVector<SDValue, 8> OutChains;

  // Analyze incoming arguments according to calling convention
  SmallVector<CCValAssign, 16> ArgLocs;
  CCState CCInfo(CallConv, isVarArg, MF, ArgLocs, *DAG.getContext());
  CCInfo.AnalyzeFormalArguments(Ins, CC_Mcasm);

  for (unsigned i = 0, e = ArgLocs.size(); i != e; ++i) {
    CCValAssign &VA = ArgLocs[i];

    if (VA.isRegLoc()) {
      // Argument passed in register
      const TargetRegisterClass *RC = &Mcasm::GR32RegClass;
      unsigned VReg = RegInfo.createVirtualRegister(RC);
      RegInfo.addLiveIn(VA.getLocReg(), VReg);
      SDValue ArgValue = DAG.getCopyFromReg(Chain, dl, VReg, MVT::i32);
      // f32 parameters are passed as i32 bits (BCvt), restore to f32
      if (VA.getLocInfo() == CCValAssign::BCvt)
        ArgValue = DAG.getNode(ISD::BITCAST, dl, VA.getValVT(), ArgValue);
      else if (VA.getValVT() != VA.getLocVT() && VA.getValVT().isInteger())
        ArgValue = DAG.getNode(ISD::TRUNCATE, dl, VA.getValVT(), ArgValue);
      InVals.push_back(ArgValue);
    } else {
      // Argument passed on stack
      assert(VA.isMemLoc() && "Expected memory location");
      int FI = MFI.CreateFixedObject(4, VA.getLocMemOffset(), true);
      SDValue FINode = DAG.getFrameIndex(FI, MVT::i32);
      SDValue Load = DAG.getLoad(MVT::i32, dl, Chain, FINode,
                                  MachinePointerInfo::getFixedStack(MF, FI));
      if (VA.getValVT() != VA.getLocVT() && VA.getValVT().isInteger())
        Load = DAG.getNode(ISD::TRUNCATE, dl, VA.getValVT(), Load);
      InVals.push_back(Load);
    }
  }

  // Record the size (in bytes) of this function's incoming stack-argument area
  // so tail-call lowering can verify a callee's outgoing stack arguments fit
  // within it. The vararg path below overwrites this with the same value.
  MF.getInfo<McasmMachineFunctionInfo>()->setArgumentStackSize(
      CCInfo.getStackSize());

  if (isVarArg) {
    static const MCPhysReg ArgRegs[] = {Mcasm::r0, Mcasm::r1, Mcasm::r2,
                                        Mcasm::r3, Mcasm::r4, Mcasm::r5,
                                        Mcasm::r6, Mcasm::r7};
    auto *FuncInfo = MF.getInfo<McasmMachineFunctionInfo>();
    unsigned FirstVAReg = CCInfo.getFirstUnallocated(ArgRegs);
    const unsigned NumRegs = sizeof(ArgRegs) / sizeof(ArgRegs[0]);
    const unsigned VarArgsRegSaveSize =
        ArgSlotSize * (NumRegs - FirstVAReg);
    FuncInfo->setArgumentStackSize(CCInfo.getStackSize());
    FuncInfo->setVarArgsRegSaveSize(VarArgsRegSaveSize);

    if (VarArgsRegSaveSize == 0) {
      // All argument registers are consumed by fixed parameters.
      // Variable arguments start in the incoming stack argument area.
      int FI = MFI.CreateFixedObject(ArgSlotSize, CCInfo.getStackSize(), true);
      FuncInfo->setVarArgsFrameIndex(FI);
      FuncInfo->setRegSaveFrameIndex(0);
    } else {
      int FI =
          MFI.CreateFixedObject(VarArgsRegSaveSize,
                                -static_cast<int64_t>(VarArgsRegSaveSize), false);
      FuncInfo->setVarArgsFrameIndex(FI);
      FuncInfo->setRegSaveFrameIndex(FI);

      SDValue FIN = DAG.getFrameIndex(FI, MVT::i32);
      const TargetRegisterClass *RC = &Mcasm::GR32RegClass;
      for (unsigned I = FirstVAReg; I < NumRegs; ++I) {
        Register VReg = RegInfo.createVirtualRegister(RC);
        RegInfo.addLiveIn(ArgRegs[I], VReg);
        SDValue ArgValue = DAG.getCopyFromReg(Chain, dl, VReg, MVT::i32);
        SDValue Store = DAG.getStore(
            ArgValue.getValue(1), dl, ArgValue, FIN,
            MachinePointerInfo::getFixedStack(MF, FI,
                                              (I - FirstVAReg) * ArgSlotSize));
        OutChains.push_back(Store);
        FIN = DAG.getMemBasePlusOffset(FIN, TypeSize::getFixed(ArgSlotSize),
                                       dl);
      }
    }
  }

  if (!OutChains.empty()) {
    OutChains.push_back(Chain);
    Chain = DAG.getNode(ISD::TokenFactor, dl, MVT::Other, OutChains);
  }

  return Chain;
}

bool McasmTargetLowering::IsEligibleForTailCallOptimization(
    CallLoweringInfo &CLI, const SmallVectorImpl<CCValAssign> &ArgLocs,
    CCState &CCInfo) const {
  SelectionDAG &DAG = CLI.DAG;
  MachineFunction &MF = DAG.getMachineFunction();
  const Function &CallerF = MF.getFunction();
  CallingConv::ID CallerCC = CallerF.getCallingConv();
  CallingConv::ID CalleeCC = CLI.CallConv;
  SDValue Callee = CLI.Callee;

  // Return-value correctness and tail-call *position* (the caller returns the
  // callee's value, compatible return attributes) are already guaranteed by
  // isInTailCallPosition(), which gates CLI.IsTailCall before we get here (or
  // by the frontend for musttail). We only validate mcasm ABI constraints.

  // Only C / fastcc, and the caller and callee must use the same convention so
  // their callee-saved sets and argument layouts agree.
  auto isSupportedCC = [](CallingConv::ID CC) {
    return CC == CallingConv::C || CC == CallingConv::Fast;
  };
  if (!isSupportedCC(CallerCC) || !isSupportedCC(CalleeCC) ||
      CallerCC != CalleeCC)
    return false;

  // Variadic calls use a register-save area / non-trivial argument layout that
  // the tail path does not reconstruct.
  if (CLI.IsVarArg || CallerF.isVarArg())
    return false;

  // Byval arguments (indirect memory copies) are not handled on the tail path.
  for (const ISD::OutputArg &Out : CLI.Outs)
    if (Out.Flags.isByVal())
      return false;

  // Outgoing stack arguments are written into the caller's *incoming* argument
  // area and the callee reads them there after our epilogue restores rsp. That
  // is only safe if the callee needs no more stack-argument space than our
  // caller reserved for us; otherwise we would clobber the caller's frame.
  unsigned NumBytesOut = CCInfo.getStackSize();
  unsigned CallerArgStackSize =
      MF.getInfo<McasmMachineFunctionInfo>()->getArgumentStackSize();
  if (NumBytesOut > CallerArgStackSize)
    return false;

  // Only a direct local label is reachable by JMP.
  if (auto *G = dyn_cast<GlobalAddressSDNode>(Callee)) {
    const GlobalValue *GV = G->getGlobal();
    const auto *F = dyn_cast<Function>(GV);
    // Per the ISA, JMP/Jcc cannot target an external label. The backend emits
    // `extern ns:fn` for imported/undefined functions, so only a function
    // *defined* in this module (and not interposable) has a JMP-able local
    // label.
    if (!F || F->isDeclarationForLinker() || F->hasDLLImportStorageClass() ||
        GV->isInterposable())
      return false;
    return true;
  }

  // Runtime symbols use external labels. The assembler has CALLD but no
  // dynamic jump, so indirect calls need a real call and return as well.
  return false;
}

SDValue McasmTargetLowering::LowerCall(
    CallLoweringInfo &CLI, SmallVectorImpl<SDValue> &InVals) const {
  SelectionDAG &DAG = CLI.DAG;
  SDLoc &dl = CLI.DL;
  SmallVectorImpl<ISD::OutputArg> &Outs = CLI.Outs;
  SmallVectorImpl<SDValue> &OutVals = CLI.OutVals;
  SmallVectorImpl<ISD::InputArg> &Ins = CLI.Ins;
  SDValue Chain = CLI.Chain;
  SDValue Callee = CLI.Callee;
  CallingConv::ID CallConv = CLI.CallConv;
  bool isVarArg = CLI.IsVarArg;
  bool &IsTailCall = CLI.IsTailCall;
  MachineFunction &MF = DAG.getMachineFunction();
  // Analyze outgoing arguments
  SmallVector<CCValAssign, 16> ArgLocs;
  CCState CCInfo(CallConv, isVarArg, MF, ArgLocs, *DAG.getContext());
  CCInfo.AnalyzeCallOperands(Outs, CC_Mcasm);

  // Get the size of the outgoing arguments stack space
  unsigned NumBytes = CCInfo.getStackSize();

  if (IsTailCall) {
    IsTailCall = IsEligibleForTailCallOptimization(CLI, ArgLocs, CCInfo);
    if (!IsTailCall && CLI.CB && CLI.CB->isMustTailCall())
      report_fatal_error("mcasm: cannot lower this musttail call to a local jump");
  }

  // The ABI passes a byval aggregate as a pointer to the caller's private
  // copy. Materialize it before CALLSEQ_START: a large copy can itself call
  // memcpy. The callee may write the copy even if an alias to the original
  // object is passed in another argument. Byval already rules out tail calls.
  for (unsigned I = 0, E = Outs.size(); I != E; ++I) {
    const ISD::ArgFlagsTy &Flags = Outs[I].Flags;
    if (!Flags.isByVal())
      continue;
    unsigned Size = Flags.getByValSize();
    Align Alignment = Flags.getNonZeroByValAlign();
    int FI = MF.getFrameInfo().CreateStackObject(
        std::max(1u, Size), std::max(Align(4), Alignment), /*isSS=*/false);
    SDValue Copy = DAG.getFrameIndex(FI, MVT::i32);
    Chain = DAG.getMemcpy(Chain, dl, Copy, OutVals[I],
                          DAG.getConstant(Size, dl, MVT::i32), Alignment,
                          /*IsVolatile=*/false, /*AlwaysInline=*/false,
                          /*CI=*/nullptr, /*OverrideTailCall=*/false,
                          MachinePointerInfo::getFixedStack(MF, FI),
                          MachinePointerInfo());
    OutVals[I] = Copy;
  }

  // A tail call reuses the caller's incoming argument area for any outgoing
  // stack arguments (see below) and therefore emits no call-frame sequence.
  // Only a normal call brackets its stack arguments with CALLSEQ_START/END.
  SDValue OutgoingBase;
  if (!IsTailCall && NumBytes > 0) {
    Chain = DAG.getCALLSEQ_START(Chain, NumBytes, 0, dl);
    // A dynamic alloca or another call may have moved rsp. An unchained
    // RegisterSDNode lets CSE reuse the previous call's argument address.
    SDValue SP = DAG.getCopyFromReg(Chain, dl, Mcasm::rsp, MVT::i32);
    Chain = SP.getValue(1);
    OutgoingBase = byteAddress(SP, dl, DAG);
  }

  auto materializeSextExtractI32 = [&](SDValue V) -> SDValue {
    if (V.getOpcode() != ISD::EXTRACT_ELEMENT)
      return V;
    SDValue Base = V.getOperand(0);
    auto *IdxC = dyn_cast<ConstantSDNode>(V.getOperand(1));
    if (!IdxC || Base.getOpcode() != ISD::SIGN_EXTEND)
      return V;

    SDValue Src = Base.getOperand(0);
    EVT SrcVT = Src.getValueType();
    if (!SrcVT.isInteger())
      return V;

    SDValue Lo;
    if (SrcVT == MVT::i32) {
      Lo = Src;
    } else if (SrcVT == MVT::i1) {
      SDValue Bit = DAG.getNode(ISD::ZERO_EXTEND, dl, MVT::i32, Src);
      Lo = DAG.getNode(ISD::SUB, dl, MVT::i32,
                       DAG.getConstant(0, dl, MVT::i32), Bit);
    } else if (SrcVT == MVT::i8) {
      SDValue X = DAG.getNode(ISD::ZERO_EXTEND, dl, MVT::i32, Src);
      SDValue Low = DAG.getNode(ISD::AND, dl, MVT::i32, X,
                                DAG.getConstant(0xFF, dl, MVT::i32));
      SDValue BiasX = DAG.getNode(ISD::XOR, dl, MVT::i32, Low,
                                  DAG.getConstant(0x80, dl, MVT::i32));
      Lo = DAG.getNode(ISD::SUB, dl, MVT::i32, BiasX,
                       DAG.getConstant(0x80, dl, MVT::i32));
    } else if (SrcVT == MVT::i16) {
      SDValue X = DAG.getNode(ISD::ZERO_EXTEND, dl, MVT::i32, Src);
      SDValue Low = DAG.getNode(ISD::AND, dl, MVT::i32, X,
                                DAG.getConstant(0xFFFF, dl, MVT::i32));
      SDValue BiasX = DAG.getNode(ISD::XOR, dl, MVT::i32, Low,
                                  DAG.getConstant(0x8000, dl, MVT::i32));
      Lo = DAG.getNode(ISD::SUB, dl, MVT::i32, BiasX,
                       DAG.getConstant(0x8000, dl, MVT::i32));
    } else {
      return V;
    }

    if (IdxC->getZExtValue() == 0)
      return Lo;
    if (IdxC->getZExtValue() == 1)
      return DAG.getNode(ISD::SRA, dl, MVT::i32, Lo,
                         DAG.getConstant(31, dl, MVT::i32));
    return V;
  };

  SmallVector<std::pair<unsigned, SDValue>, 8> RegsToPass;
  SmallVector<SDValue, 8> MemOpChains;

  // Walk the register/memloc assignments
  for (unsigned i = 0, e = ArgLocs.size(); i != e; ++i) {
    CCValAssign &VA = ArgLocs[i];
    SDValue Arg = OutVals[VA.getValNo()];
    Arg = materializeSextExtractI32(Arg);

    if (VA.getLocInfo() == CCValAssign::SExt && Arg.getValueType().isInteger() &&
        Arg.getValueType() != VA.getLocVT())
      Arg = DAG.getNode(ISD::SIGN_EXTEND, dl, VA.getLocVT(), Arg);
    else if ((VA.getLocInfo() == CCValAssign::ZExt ||
              VA.getLocInfo() == CCValAssign::AExt) &&
             Arg.getValueType().isInteger() && Arg.getValueType() != VA.getLocVT())
      Arg = DAG.getNode(ISD::ZERO_EXTEND, dl, VA.getLocVT(), Arg);
    else if (VA.getLocInfo() == CCValAssign::BCvt)
      Arg = DAG.getNode(ISD::BITCAST, dl, VA.getLocVT(), Arg);

    if (VA.isRegLoc()) {
      // Queue up register to pass
      RegsToPass.push_back(std::make_pair(VA.getLocReg(), Arg));
    } else {
      // Stack argument
      assert(VA.isMemLoc() && "Expected memory location");
      int64_t ByteOff = VA.getLocMemOffset();
      if (IsTailCall) {
        // Reuse the caller's incoming argument area: store to the fixed frame
        // object at the same offset. mcasm keeps no return address on the data
        // stack, so incoming and outgoing stack-argument offsets both start at
        // 0 and line up one-to-one. The store executes while our frame is still
        // set up (resolved to [rsp+framesize+off]); the epilogue then restores
        // rsp so the callee reads the value at [rsp+off].
        MachineFunction &MFn = DAG.getMachineFunction();
        int FI = MFn.getFrameInfo().CreateFixedObject(4, ByteOff,
                                                      /*IsImmutable=*/false);
        SDValue FIN = DAG.getFrameIndex(FI, MVT::i32);
        MemOpChains.push_back(DAG.getStore(
            Chain, dl, Arg, FIN, MachinePointerInfo::getFixedStack(MFn, FI)));
      } else {
        // CCState stack offsets are already byte offsets and must remain so
        // until the final direct word memory operand is formed.
        SDValue PtrOff = DAG.getNode(ISD::ADD, dl, MVT::i32, OutgoingBase,
                                     DAG.getIntPtrConstant(ByteOff, dl));
        MemOpChains.push_back(DAG.getStore(Chain, dl, Arg, PtrOff,
                                           MachinePointerInfo()));
      }
    }
  }

  // Emit copies for argument registers
  if (!MemOpChains.empty())
    Chain = DAG.getNode(ISD::TokenFactor, dl, MVT::Other, MemOpChains);

  // Build register list for CopyToReg
  SDValue Glue;
  for (unsigned i = 0, e = RegsToPass.size(); i != e; ++i) {
    Chain = DAG.getCopyToReg(Chain, dl, RegsToPass[i].first,
                             RegsToPass[i].second, Glue);
    Glue = Chain.getValue(1);
  }

  // Convert GlobalAddress/ExternalSymbol to TargetGlobalAddress/TargetExternalSymbol
  // Direct calls will use CALL instruction, indirect calls will use CALLD
  if (GlobalAddressSDNode *G = dyn_cast<GlobalAddressSDNode>(Callee)) {
    Callee = DAG.getTargetGlobalAddress(G->getGlobal(), dl, MVT::i32,
                                         G->getOffset());
  } else if (ExternalSymbolSDNode *E = dyn_cast<ExternalSymbolSDNode>(Callee)) {
    Callee = DAG.getTargetExternalSymbol(E->getSymbol(), MVT::i32);
  }
  // If Callee is already a register (indirect call via function pointer),
  // it will be matched by CALLD pattern

  // Emit call or tail call instruction
  SmallVector<SDValue, 8> Ops;
  Ops.push_back(Chain);
  Ops.push_back(Callee);

  // Add register operands
  for (unsigned i = 0, e = RegsToPass.size(); i != e; ++i)
    Ops.push_back(DAG.getRegister(RegsToPass[i].first,
                                   RegsToPass[i].second.getValueType()));

  // Keep ABI clobbers on the call, including tail and indirect calls. IPRA
  // can replace the mask with the exact clobbers of a known local callee.
  const auto *TRI = Subtarget.getRegisterInfo();
  Ops.push_back(DAG.getRegisterMask(TRI->getCallPreservedMask(MF, CallConv)));
  if (Glue.getNode())
    Ops.push_back(Glue);

  if (IsTailCall) {
    // Propagate the callee's register mask even in a tail-only wrapper,
    // where hasCalls() is false. The jump needs no return value handling.
    MF.getFrameInfo().setHasTailCall();
    return DAG.getNode(McasmISD::TC_RETURN, dl, MVT::Other, Ops);
  }

  // Regular call
  Chain = DAG.getNode(McasmISD::CALL, dl, DAG.getVTList(MVT::Other, MVT::Glue),
                      Ops);
  Glue = Chain.getValue(1);

  // Handle return values
  SmallVector<CCValAssign, 16> RVLocs;
  CCState RVInfo(CallConv, isVarArg, MF, RVLocs, *DAG.getContext());
  RVInfo.AnalyzeCallResult(Ins, RetCC_Mcasm);

  for (unsigned i = 0; i != RVLocs.size(); ++i) {
    SDValue RV = DAG.getCopyFromReg(Chain, dl, RVLocs[i].getLocReg(),
                                    RVLocs[i].getLocVT(), Glue);
    Chain = RV.getValue(1);
    Glue = RV.getValue(2);

    SDValue Val = RV;
    if (RVLocs[i].getLocInfo() == CCValAssign::BCvt)
      Val = DAG.getNode(ISD::BITCAST, dl, RVLocs[i].getValVT(), Val);
    else if (RVLocs[i].getValVT() != RVLocs[i].getLocVT() &&
             RVLocs[i].getValVT().isInteger())
      Val = DAG.getNode(ISD::TRUNCATE, dl, RVLocs[i].getValVT(), Val);
    InVals.push_back(Val);
  }

  // Clean up stack if needed
  if (NumBytes > 0) {
    Chain = DAG.getCALLSEQ_END(Chain, NumBytes, 0, Glue, dl);
    Glue = Chain.getValue(1);
  }

  return Chain;
}

SDValue McasmTargetLowering::LowerReturn(
    SDValue Chain, CallingConv::ID CallConv, bool isVarArg,
    const SmallVectorImpl<ISD::OutputArg> &Outs,
    const SmallVectorImpl<SDValue> &OutVals, const SDLoc &dl,
    SelectionDAG &DAG) const {
  MachineFunction &MF = DAG.getMachineFunction();

  SmallVector<CCValAssign, 16> RVLocs;
  CCState CCInfo(CallConv, isVarArg, MF, RVLocs, *DAG.getContext());
  CCInfo.AnalyzeReturn(Outs, RetCC_Mcasm);

  auto materializeSextExtractI32 = [&](SDValue V) -> SDValue {
    if (V.getOpcode() != ISD::EXTRACT_ELEMENT)
      return V;
    SDValue Base = V.getOperand(0);
    auto *IdxC = dyn_cast<ConstantSDNode>(V.getOperand(1));
    if (!IdxC || Base.getOpcode() != ISD::SIGN_EXTEND)
      return V;

    SDValue Src = Base.getOperand(0);
    EVT SrcVT = Src.getValueType();
    if (!SrcVT.isInteger())
      return V;

    SDValue Lo;
    if (SrcVT == MVT::i32) {
      Lo = Src;
    } else if (SrcVT == MVT::i1) {
      SDValue Bit = DAG.getNode(ISD::ZERO_EXTEND, dl, MVT::i32, Src);
      Lo = DAG.getNode(ISD::SUB, dl, MVT::i32,
                       DAG.getConstant(0, dl, MVT::i32), Bit);
    } else if (SrcVT == MVT::i8) {
      SDValue X = DAG.getNode(ISD::ZERO_EXTEND, dl, MVT::i32, Src);
      SDValue Low = DAG.getNode(ISD::AND, dl, MVT::i32, X,
                                DAG.getConstant(0xFF, dl, MVT::i32));
      SDValue BiasX = DAG.getNode(ISD::XOR, dl, MVT::i32, Low,
                                  DAG.getConstant(0x80, dl, MVT::i32));
      Lo = DAG.getNode(ISD::SUB, dl, MVT::i32, BiasX,
                       DAG.getConstant(0x80, dl, MVT::i32));
    } else if (SrcVT == MVT::i16) {
      SDValue X = DAG.getNode(ISD::ZERO_EXTEND, dl, MVT::i32, Src);
      SDValue Low = DAG.getNode(ISD::AND, dl, MVT::i32, X,
                                DAG.getConstant(0xFFFF, dl, MVT::i32));
      SDValue BiasX = DAG.getNode(ISD::XOR, dl, MVT::i32, Low,
                                  DAG.getConstant(0x8000, dl, MVT::i32));
      Lo = DAG.getNode(ISD::SUB, dl, MVT::i32, BiasX,
                       DAG.getConstant(0x8000, dl, MVT::i32));
    } else {
      return V;
    }

    if (IdxC->getZExtValue() == 0)
      return Lo;
    if (IdxC->getZExtValue() == 1)
      return DAG.getNode(ISD::SRA, dl, MVT::i32, Lo,
                         DAG.getConstant(31, dl, MVT::i32));
    return V;
  };

  SDValue Glue;
  SmallVector<SDValue, 4> RetOps;
  RetOps.push_back(Chain);  // Operand 0: Chain

  // NOTE: mcasm RET instruction has NO parameters
  // Caller cleanup is done by caller using ADD rsp or POP after CALL
  // (see ZH_Calling-Convention.md: "璋冪敤鑰呮竻鐞?)

  // Copy return values to their assigned locations
  for (unsigned i = 0, e = RVLocs.size(); i != e; ++i) {
    CCValAssign &VA = RVLocs[i];
    assert(VA.isRegLoc() && "Only register returns are supported");

    // Use VA.getValNo() 鈥?RVLocs entries can be multiple for a single original value
    SDValue Val = OutVals[VA.getValNo()];
    Val = materializeSextExtractI32(Val);

    // Frame addresses remain symbolic until PEI knows the final byte offset.

    // f32 return values must be bitcast to i32 bits before writing to return register
    if (VA.getLocInfo() == CCValAssign::BCvt)
      Val = DAG.getNode(ISD::BITCAST, dl, VA.getLocVT(), Val);
    else if (VA.getLocInfo() == CCValAssign::SExt && Val.getValueType().isInteger() &&
             Val.getValueType() != VA.getLocVT())
      Val = DAG.getNode(ISD::SIGN_EXTEND, dl, VA.getLocVT(), Val);
    else if ((VA.getLocInfo() == CCValAssign::ZExt ||
              VA.getLocInfo() == CCValAssign::AExt) &&
             Val.getValueType().isInteger() && Val.getValueType() != VA.getLocVT())
      Val = DAG.getNode(ISD::ZERO_EXTEND, dl, VA.getLocVT(), Val);

    Chain = DAG.getCopyToReg(Chain, dl, VA.getLocReg(), Val, Glue);
    Glue = Chain.getValue(1);
    RetOps.push_back(DAG.getRegister(VA.getLocReg(), VA.getLocVT()));
  }

  RetOps[0] = Chain;  // Update chain

  // Add glue if present
  if (Glue.getNode())
    RetOps.push_back(Glue);

  return DAG.getNode(McasmISD::RET_GLUE, dl, MVT::Other, RetOps);
}

const char *McasmTargetLowering::getTargetNodeName(unsigned Opcode) const {
  switch (Opcode) {
  default: return nullptr;
  case McasmISD::CALL:            return "McasmISD::CALL";
  case McasmISD::TC_RETURN:       return "McasmISD::TC_RETURN";
  case McasmISD::RET_GLUE:        return "McasmISD::RET_GLUE";
  case McasmISD::CMP:             return "McasmISD::CMP";
  case McasmISD::BRCOND:          return "McasmISD::BRCOND";
  case McasmISD::BR_CC:           return "McasmISD::BR_CC";
  case McasmISD::DATA_ADDRESS:   return "McasmISD::DATA_ADDRESS";
  case McasmISD::SLOT_LOAD:      return "McasmISD::SLOT_LOAD";
  case McasmISD::SLOT_STORE:     return "McasmISD::SLOT_STORE";
  case McasmISD::SLOT_UPDATE:    return "McasmISD::SLOT_UPDATE";
  case McasmISD::Wrapper:         return "McasmISD::Wrapper";
  case McasmISD::WrapperPIC:      return "McasmISD::WrapperPIC";
  case McasmISD::FunctionWrapper: return "McasmISD::FunctionWrapper";
  case McasmISD::LOOKUP_AND:
    return "McasmISD::LOOKUP_AND";
  case McasmISD::LOOKUP_NIBBLE:
    return "McasmISD::LOOKUP_NIBBLE";
  case McasmISD::COMPUTE:
    return "McasmISD::COMPUTE";
  case McasmISD::COMPUTE_F32:
    return "McasmISD::COMPUTE_F32";
  case McasmISD::FLOOR_DIV:
    return "McasmISD::FLOOR_DIV";
  case McasmISD::FLOOR_REM:
    return "McasmISD::FLOOR_REM";
  case McasmISD::SETCC_SCORE:     return "McasmISD::SETCC_SCORE";
  case McasmISD::SELECT_SCORE:    return "McasmISD::SELECT_SCORE";
  }
}

namespace {
// Each part is contained in a single physical word. A naturally aligned
// halfword may start in lane 0 or 2. Byte parts also handle packed fields
// straddling two words without speculatively accessing the next slot.
struct SlotPart {
  SDValue Slot;
  SDValue Factor;
  MachineMemOperand *MMO;
  int64_t FrameDisplacement = 0;
};

class ByteAccess {
  SelectionDAG &DAG;
  SDLoc DL;
  MemSDNode *Mem;
  SDValue Ptr;

public:
  ByteAccess(SelectionDAG &DAG, SDValue Op, SDValue Ptr)
      : DAG(DAG), DL(Op), Mem(cast<MemSDNode>(Op)), Ptr(Ptr) {}

  unsigned size() const { return Mem->getMemoryVT().getStoreSize(); }

  unsigned partSize() const {
    return std::min<uint64_t>(size(), Mem->getAlign().value());
  }

  SDValue constant(uint32_t X) const {
    return DAG.getConstant(X, DL, MVT::i32);
  }

  SDValue binary(unsigned Opcode, SDValue A, SDValue B) const {
    return DAG.getNode(Opcode, DL, MVT::i32, A, B);
  }

  SDValue divide(SDValue X, SDValue By) const {
    if (isOneConstant(By))
      return X;
    if (auto *C = dyn_cast<ConstantSDNode>(X))
      if (auto *D = dyn_cast<ConstantSDNode>(By))
        return constant(C->getSExtValue() >> Log2_32(D->getZExtValue()));
    return binary(McasmISD::FLOOR_DIV, X, By);
  }

  SDValue remainder(SDValue X, uint32_t Modulus) const {
    if (auto *C = dyn_cast<ConstantSDNode>(X))
      return constant(C->getZExtValue() % Modulus);
    return binary(McasmISD::FLOOR_REM, X, constant(Modulus));
  }

  SlotPart part(unsigned Offset) const {
    SDValue P = Offset ? binary(ISD::ADD, Ptr, constant(Offset)) : Ptr;
    MachineMemOperand *MMO = Mem->getMemOperand();
    if (partSize() != size())
      MMO = DAG.getMachineFunction().getMachineMemOperand(
          MMO, Offset, LLT::scalar(partSize() * 8));

    // Recover an explicitly materialized static slot without a multiply/divide.
    SDValue Base = P;
    int64_t Addend = 0;
    if ((P.getOpcode() == ISD::ADD || P.getOpcode() == ISD::PTRADD) &&
        isa<ConstantSDNode>(P.getOperand(1))) {
      Base = P.getOperand(0);
      Addend = cast<ConstantSDNode>(P.getOperand(1))->getSExtValue();
    }
    SDValue Symbol;
    if (Base.getOpcode() == McasmISD::DATA_ADDRESS)
      Symbol = Base.getOperand(0);
    else if (auto *GA = dyn_cast<GlobalAddressSDNode>(Base)) {
      if (!isMcasmFunctionSymbol(GA->getGlobal())) {
        Symbol = DAG.getTargetGlobalAddress(GA->getGlobal(), DL, MVT::i32);
        Addend += GA->getOffset();
      }
    }
    if (Symbol) {
      SDValue S = DAG.getNode(McasmISD::Wrapper, DL, MVT::i32, Symbol);
      if (Addend >> 2)
        S = binary(ISD::ADD, S, constant(Addend >> 2));
      return {S, constant(1U << ((Addend & 3) * 8)), MMO};
    }
    if (auto *FI = dyn_cast<FrameIndexSDNode>(Base)) {
      int Index = FI->getIndex();
      const auto &MFI = DAG.getMachineFunction().getFrameInfo();
      if (MFI.getObjectAlign(Index) >= Align(4)) {
        if (partSize() == 4 && Addend % 4 == 0)
          return {DAG.getTargetFrameIndex(Index, MVT::i32), constant(1), MMO,
                  Addend};
        return {divide(P, constant(4)), constant(1U << ((Addend & 3) * 8)), MMO};
      }
    }

    SDValue Slot = divide(P, constant(4));
    if (partSize() == 4)
      return {Slot, constant(1), MMO};
    if (Mem->getAlign() >= Align(4))
      return {Slot, constant(1U << (Offset * 8)), MMO};

    // 256^lane = (1 + 255 * lowBit) * (1 + 65535 * highBit).
    // All divisors are positive and scoreboard remainder is nonnegative.
    SDValue High = divide(remainder(P, 4), constant(2));
    SDValue Factor = binary(ISD::ADD, constant(1),
                            binary(ISD::MUL, High, constant(65535)));
    if (partSize() == 1) {
      SDValue Low = binary(ISD::ADD, constant(1),
                           binary(ISD::MUL, remainder(P, 2), constant(255)));
      Factor = binary(ISD::MUL, Factor, Low);
    }
    return {Slot, Factor, MMO};
  }
};
} // namespace

SDValue McasmTargetLowering::lowerByteSemanticLoad(SDValue Op,
                                                   SelectionDAG &DAG) const {
  auto *LD = cast<LoadSDNode>(Op);
  if (Op.getValueType() != MVT::i32 || LD->isIndexed())
    return SDValue();
  SDLoc DL(Op);
  ByteAccess A(DAG, Op, LD->getBasePtr());
  SDValue Chain = LD->getChain(), Value;
  unsigned Part = A.partSize();
  for (unsigned I = 0; I < A.size(); I += Part) {
    auto [Slot, Factor, MMO, Disp] = A.part(I);
    SDValue Word = DAG.getMemIntrinsicNode(
        McasmISD::SLOT_LOAD, DL, DAG.getVTList(MVT::i32, MVT::Other),
        {Chain, Slot, DAG.getTargetConstant(Disp, DL, MVT::i32)},
        MVT::getIntegerVT(Part * 8), MMO);
    Chain = Word.getValue(1);
    SDValue V = Word;
    if (Part < 4) {
      V = A.divide(V, Factor);
      V = A.remainder(V, LD->getMemoryVT() == MVT::i1 ? 2 : 1U << (Part * 8));
    }
    if (I)
      V = A.binary(ISD::MUL, V, A.constant(1U << (I * 8)));
    Value = Value ? A.binary(ISD::ADD, Value, V) : V;
  }
  if (LD->getExtensionType() == ISD::SEXTLOAD) {
    unsigned Bits = LD->getMemoryVT().getSizeInBits();
    // Wrap the sign bit into the high position and use floor division.
    SDValue Scale = A.constant(1U << (32 - Bits));
    if (Bits == 1)
      Value = A.binary(ISD::SUB, A.constant(0), Value);
    else
      Value = A.divide(A.binary(ISD::MUL, Value, Scale), Scale);
  }
  return DAG.getMergeValues({Value, Chain}, DL);
}

SDValue McasmTargetLowering::lowerByteSemanticStore(SDValue Op,
                                                    SelectionDAG &DAG) const {
  auto *ST = cast<StoreSDNode>(Op);
  SDValue Value = ST->getValue();
  if (Value.getValueType() != MVT::i32 || ST->isIndexed())
    return SDValue();
  SDLoc DL(Op);
  ByteAccess A(DAG, Op, ST->getBasePtr());
  SDValue Chain = ST->getChain();
  unsigned Part = A.partSize();
  for (unsigned I = 0; I < A.size(); I += Part) {
    auto [Slot, Factor, MMO, Disp] = A.part(I);
    if (Part == 4)
      return DAG.getMemIntrinsicNode(McasmISD::SLOT_STORE, DL,
                                     DAG.getVTList(MVT::Other),
                                     {Chain, Slot, Value, DAG.getTargetConstant(Disp, DL, MVT::i32)},
                                     MVT::i32, MMO);
    SDValue V = A.divide(Value, A.constant(1U << (I * 8)));
    unsigned Mod = 1U << (Part * 8);
    V = A.remainder(V, ST->getMemoryVT() == MVT::i1 ? 2 : Mod);
    Chain = DAG.getMemIntrinsicNode(
        McasmISD::SLOT_UPDATE, DL, DAG.getVTList(MVT::Other),
        {Chain, Slot, V, Factor, DAG.getTargetConstant(Mod, DL, MVT::i32)},
        MVT::getIntegerVT(Part * 8), MMO);
  }
  return Chain;
}

// Only expand the RMW after DAG scheduling. Independent byte stores often
// share a chain input (e.g. memset); hoisting their helper loads above each
// other would lose earlier updates to the same slot.
MachineBasicBlock *McasmTargetLowering::EmitInstrWithCustomInserter(
    MachineInstr &MI, MachineBasicBlock *MBB) const {
  assert(MI.getOpcode() == Mcasm::UPDATE_SLOT ||
         MI.getOpcode() == Mcasm::UPDATE_SLOT_IMM);
  MachineFunction &MF = *MBB->getParent();
  const auto &TII = *MF.getSubtarget().getInstrInfo();
  MachineRegisterInfo &MRI = MF.getRegInfo();
  auto Reg = [&]() { return MRI.createVirtualRegister(&Mcasm::GR32RegClass); };
  auto Emit = [&](unsigned Opc, Register Dst) {
    return BuildMI(*MBB, MI, MI.getDebugLoc(), TII.get(Opc), Dst);
  };
  Register Slot = MI.getOperand(0).getReg();
  Register V = MI.getOperand(1).getReg();
  const MachineOperand &Factor = MI.getOperand(2);
  int64_t Mod = MI.getOperand(3).getImm();
  Register Old = Reg(), Shifted = Reg(), Field = Reg(), Diff = Reg();
  Register Delta = Reg(), Result = Reg();
  auto Address = [&](MachineInstrBuilder MIB) {
    return MIB.addReg(Slot).addImm(1).addReg(0).addImm(0).addReg(0);
  };
  // Model the physical slot conservatively: a byte can be anywhere within
  // it. Never attach a narrow TBAA tag or a store flag to the helper load.
  const MachineMemOperand *MMO = *MI.memoperands_begin();
  auto Physical = [&](MachineMemOperand::Flags Flags) {
    if (MMO->isVolatile())
      Flags |= MachineMemOperand::MOVolatile;
    return MF.getMachineMemOperand(MMO->getPointerInfo().getWithOffset(-3),
                                   Flags, LocationSize::precise(7), Align(1));
  };
  Address(Emit(Mcasm::MOV32rm, Old)).addMemOperand(Physical(MachineMemOperand::MOLoad));
  if (Factor.isImm() && Factor.getImm() == 1)
    Shifted = Old;
  else if (Factor.isImm())
    Emit(Mcasm::DIV32ri, Shifted).addReg(Old).addImm(Factor.getImm());
  else
    Emit(Mcasm::DIV32rr, Shifted).addReg(Old).addReg(Factor.getReg());
  Emit(Mcasm::REM32ri, Field).addReg(Shifted).addImm(Mod);
  Emit(Mcasm::SUB32rr, Diff).addReg(V).addReg(Field);
  if (Factor.isImm() && Factor.getImm() == 1)
    Delta = Diff;
  else if (Factor.isImm())
    Emit(Mcasm::MUL32ri, Delta).addReg(Diff).addImm(Factor.getImm());
  else
    Emit(Mcasm::MUL32rr, Delta).addReg(Diff).addReg(Factor.getReg());
  Emit(Mcasm::ADD32rr, Result).addReg(Old).addReg(Delta);
  Address(BuildMI(*MBB, MI, MI.getDebugLoc(), TII.get(Mcasm::MOV32mr)))
      .addReg(Result).addMemOperand(Physical(MachineMemOperand::MOStore));
  MI.eraseFromParent();
  return MBB;
}

SDValue McasmTargetLowering::LowerOperation(SDValue Op, SelectionDAG &DAG) const {
  switch (Op.getOpcode()) {
  case ISD::STACKSAVE:
  case ISD::STACKRESTORE:
  case ISD::DYNAMIC_STACKALLOC: {
    SDLoc DL(Op);
    SDValue Chain = Op.getOperand(0);
    auto C = [&](uint32_t V) { return DAG.getConstant(V, DL, MVT::i32); };
    if (Op.getOpcode() == ISD::STACKRESTORE) {
      SDValue S = DAG.getNode(McasmISD::FLOOR_DIV, DL, MVT::i32,
                              Op.getOperand(1), C(4));
      return DAG.getCopyToReg(Chain, DL, Mcasm::rsp, S);
    }
    SDValue SP = DAG.getCopyFromReg(Chain, DL, Mcasm::rsp, MVT::i32);
    SDValue Addr = byteAddress(SP, DL, DAG);
    Chain = SP.getValue(1);
    if (Op.getOpcode() == ISD::DYNAMIC_STACKALLOC) {
      uint32_t Alignment = std::max<uint64_t>(
          4, cast<ConstantSDNode>(Op.getOperand(2))->getZExtValue());
      Addr = DAG.getNode(ISD::SUB, DL, MVT::i32, Addr, Op.getOperand(1));
      SDValue Units = DAG.getNode(McasmISD::FLOOR_DIV, DL, MVT::i32, Addr,
                                  C(Alignment));
      SDValue Slots = DAG.getNode(ISD::MUL, DL, MVT::i32, Units,
                                  C(Alignment / 4));
      Chain = DAG.getCopyToReg(Chain, DL, Mcasm::rsp, Slots);
      Addr = byteAddress(Slots, DL, DAG);
    }
    return DAG.getMergeValues({Addr, Chain}, DL);
  }
  case ISD::LOAD:
    if (SDValue V = lowerByteSemanticLoad(Op, DAG))
      return V;
    break;
  case ISD::STORE:
    if (SDValue V = lowerByteSemanticStore(Op, DAG))
      return V;
    break;
  case ISD::GlobalAddress:
  case ISD::GlobalTLSAddress:
    return lowerGlobalAddress(Op, DAG);
  case ISD::BlockAddress:
    return lowerBlockAddress(Op, DAG);
  case ISD::ConstantPool:
    return lowerConstantPool(Op, DAG);
  case ISD::JumpTable:
    return lowerJumpTable(Op, DAG);
  case ISD::BRCOND:
    return lowerBRCOND(Op, DAG);
  case ISD::BR_CC:
    return lowerBR_CC(Op, DAG);
  case ISD::SETCC:
    return lowerSETCC(Op, DAG);
  case ISD::SELECT:
    return lowerSELECT(Op, DAG);
  case ISD::SHL_PARTS:
  case ISD::SRL_PARTS:
  case ISD::SRA_PARTS:
    return lowerShiftParts(Op, DAG);
  case ISD::ROTL:
  case ISD::ROTR:
  case ISD::FSHL:
  case ISD::FSHR:
    return lowerFunnelShift(Op, DAG);
  case ISD::MULHU:
  case ISD::MULHS:
    return lowerMulHigh(Op, DAG);
  case ISD::CTTZ:
  case ISD::CTTZ_ZERO_UNDEF:
  case ISD::CTLZ:
  case ISD::CTLZ_ZERO_UNDEF:
    return lowerCountZeros(Op, DAG);
  case ISD::CTPOP:
    return lowerCTPOP(Op, DAG);
  case ISD::INTRINSIC_VOID:
    return lowerINTRINSIC_VOID(Op, DAG);

  case ISD::AND:
  case ISD::OR:
  case ISD::XOR:
    if (Op.getValueType() == MVT::i32)
      return lowerI32AndOrXor(Op, DAG);
    break;
  case ISD::SHL:
  case ISD::SRL:
  case ISD::SRA:
    if (Op.getValueType() == MVT::i32)
      return lowerI32Shift(Op, DAG);
    if (Op.getValueType() == MVT::i64)
      return LowerI64LibCall(Op, DAG,
                             Op.getOpcode() == ISD::SHL   ? RTLIB::SHL_I64
                             : Op.getOpcode() == ISD::SRL ? RTLIB::SRL_I64
                                                          : RTLIB::SRA_I64);
    break;

  // Wide arithmetic fallback and word-sized division.
  case ISD::MUL:
    if (Op.getValueType() == MVT::i64)
      return LowerI64LibCall(Op, DAG, RTLIB::MUL_I64);
    break;
  case ISD::SDIV:
    if (Op.getValueType() == MVT::i32)
      return lowerSignedDivRem(Op, DAG);
    if (Op.getValueType() == MVT::i64)
      return LowerI64LibCall(Op, DAG, RTLIB::SDIV_I64);
    break;
  case ISD::UDIV:
    if (Op.getValueType() == MVT::i32)
      return lowerUnsignedDivRem(Op, DAG);
    if (Op.getValueType() == MVT::i64)
      return LowerI64LibCall(Op, DAG, RTLIB::UDIV_I64);
    break;
  case ISD::SREM:
    if (Op.getValueType() == MVT::i32)
      return lowerSignedDivRem(Op, DAG);
    if (Op.getValueType() == MVT::i64)
      return LowerI64LibCall(Op, DAG, RTLIB::SREM_I64);
    break;
  case ISD::UREM:
    if (Op.getValueType() == MVT::i32)
      return lowerUnsignedDivRem(Op, DAG);
    if (Op.getValueType() == MVT::i64)
      return LowerI64LibCall(Op, DAG, RTLIB::UREM_I64);
    break;
  case ISD::BUILD_VECTOR:
    // mcasm does not support vector operations - return SDValue() to let LLVM expand
    return SDValue();

  case ISD::VASTART:
    return lowerVASTART(Op, DAG);
  case ISD::VACOPY:
    return lowerVACOPY(Op, DAG);
  case ISD::VAARG:
    return lowerVAARG(Op, DAG);

  case ISD::PTRADD: {
    // Preserve byte-addressed C pointer semantics in DAG. Memory operations
    // later convert byte pointers to word addresses as needed for mcasm.
    SDLoc dl(Op);
    SDValue Ptr = Op.getOperand(0);
    SDValue ByteOffset = Op.getOperand(1);
    EVT PtrVT = Op.getValueType();  // Preserve the pointer type

    return DAG.getNode(ISD::ADD, dl, PtrVT, Ptr, ByteOffset);
  }

  case ISD::SIGN_EXTEND_INREG: {
    // sext_n(x): ((x & mask) ^ bias) - bias for n in {1,8,16}.
    MVT VT = Op.getSimpleValueType();
    if (VT != MVT::i32)
      break;
    auto *ExtVT = dyn_cast<VTSDNode>(Op.getOperand(1));
    if (!ExtVT)
      break;
    MVT InRegVT = ExtVT->getVT().getSimpleVT();
    uint32_t Mask = 0;
    uint32_t Bias = 0;
    switch (InRegVT.SimpleTy) {
    case MVT::i1:
      Mask = 0x1;
      Bias = 0x1;
      break;
    case MVT::i8:
      Mask = 0xFF;
      Bias = 0x80;
      break;
    case MVT::i16:
      Mask = 0xFFFF;
      Bias = 0x8000;
      break;
    case MVT::i32:
      // sign_extend_inreg(x, i32) is a no-op when the value is already i32.
      return Op.getOperand(0);
    default:
      break;
    }
    if (Mask == 0)
      break;
    SDLoc dl(Op);
    SDValue V = Op.getOperand(0);
    SDValue Low = DAG.getNode(ISD::AND, dl, MVT::i32, V,
                              DAG.getConstant(Mask, dl, MVT::i32));
    SDValue X = DAG.getNode(ISD::XOR, dl, MVT::i32, Low,
                            DAG.getConstant(Bias, dl, MVT::i32));
    return DAG.getNode(ISD::SUB, dl, MVT::i32, X,
                       DAG.getConstant(Bias, dl, MVT::i32));
  }

  case ISD::SIGN_EXTEND: {
    // sext i1 -> i32: 0 - zext(bit)
    SDLoc dl(Op);
    EVT ResVT = Op.getValueType();
    SDValue In = Op.getOperand(0);
    EVT InVT = In.getValueType();

    auto sextToI32 = [&](SDValue V, EVT VT) -> SDValue {
      if (VT == MVT::i32)
        return V;
      SDValue V32 = DAG.getNode(ISD::ZERO_EXTEND, dl, MVT::i32, V);
      if (VT == MVT::i1) {
        return DAG.getNode(ISD::SUB, dl, MVT::i32,
                           DAG.getConstant(0, dl, MVT::i32), V32);
      }
      if (VT == MVT::i8) {
        SDValue Low = DAG.getNode(ISD::AND, dl, MVT::i32, V32,
                                  DAG.getConstant(0xFF, dl, MVT::i32));
        SDValue X = DAG.getNode(ISD::XOR, dl, MVT::i32, Low,
                                DAG.getConstant(0x80, dl, MVT::i32));
        return DAG.getNode(ISD::SUB, dl, MVT::i32, X,
                           DAG.getConstant(0x80, dl, MVT::i32));
      }
      if (VT == MVT::i16) {
        SDValue Low = DAG.getNode(ISD::AND, dl, MVT::i32, V32,
                                  DAG.getConstant(0xFFFF, dl, MVT::i32));
        SDValue X = DAG.getNode(ISD::XOR, dl, MVT::i32, Low,
                                DAG.getConstant(0x8000, dl, MVT::i32));
        return DAG.getNode(ISD::SUB, dl, MVT::i32, X,
                           DAG.getConstant(0x8000, dl, MVT::i32));
      }
      return SDValue();
    };

    if (ResVT == MVT::i32) {
      SDValue S = sextToI32(In, InVT);
      if (S)
        return S;
      break;
    }

    if (ResVT == MVT::i64) {
      SDValue Lo = sextToI32(In, InVT);
      if (!Lo)
        break;
      SDValue Hi = DAG.getNode(ISD::SRA, dl, MVT::i32, Lo,
                               DAG.getConstant(31, dl, MVT::i32));
      return DAG.getNode(ISD::BUILD_PAIR, dl, MVT::i64, Lo, Hi);
    }
    break;
  }

  default:
    break;
  }
  return SDValue(); // operation not handled
}

void McasmTargetLowering::ReplaceNodeResults(
    SDNode *N, SmallVectorImpl<SDValue> &Results, SelectionDAG &DAG) const {
  SDLoc DL(N);

  auto sextToI32 = [&](SDValue V) -> SDValue {
    EVT VT = V.getValueType();
    if (VT == MVT::i32)
      return V;

    SDValue X = DAG.getNode(ISD::ZERO_EXTEND, DL, MVT::i32, V);
    if (VT == MVT::i1)
      return DAG.getNode(ISD::SUB, DL, MVT::i32,
                         DAG.getConstant(0, DL, MVT::i32), X);
    if (VT == MVT::i8) {
      SDValue Low = DAG.getNode(ISD::AND, DL, MVT::i32, X,
                                DAG.getConstant(0xFF, DL, MVT::i32));
      SDValue BiasX = DAG.getNode(ISD::XOR, DL, MVT::i32, Low,
                                  DAG.getConstant(0x80, DL, MVT::i32));
      return DAG.getNode(ISD::SUB, DL, MVT::i32, BiasX,
                         DAG.getConstant(0x80, DL, MVT::i32));
    }
    if (VT == MVT::i16) {
      SDValue Low = DAG.getNode(ISD::AND, DL, MVT::i32, X,
                                DAG.getConstant(0xFFFF, DL, MVT::i32));
      SDValue BiasX = DAG.getNode(ISD::XOR, DL, MVT::i32, Low,
                                  DAG.getConstant(0x8000, DL, MVT::i32));
      return DAG.getNode(ISD::SUB, DL, MVT::i32, BiasX,
                         DAG.getConstant(0x8000, DL, MVT::i32));
    }
    return SDValue();
  };

  switch (N->getOpcode()) {
  case ISD::SIGN_EXTEND:
    if (N->getValueType(0) == MVT::i32) {
      SDValue S = sextToI32(N->getOperand(0));
      if (S) {
        Results.push_back(S);
        return;
      }
      break;
    }
    if (N->getValueType(0) == MVT::i64) {
      SDValue Lo = sextToI32(N->getOperand(0));
      if (!Lo)
        break;
      SDValue Hi = DAG.getNode(ISD::SRA, DL, MVT::i32, Lo,
                               DAG.getConstant(31, DL, MVT::i32));
      Results.push_back(DAG.getNode(ISD::BUILD_PAIR, DL, MVT::i64, Lo, Hi));
      return;
    }
    break;
  case ISD::SELECT:
    if (N->getValueType(0) == MVT::i64) {
      SDValue Cond = N->getOperand(0);
      SDValue TV = N->getOperand(1);
      SDValue FV = N->getOperand(2);
      auto [TLo, THi] = DAG.SplitScalar(TV, DL, MVT::i32, MVT::i32);
      auto [FLo, FHi] = DAG.SplitScalar(FV, DL, MVT::i32, MVT::i32);
      SDValue LoSel = DAG.getNode(ISD::SELECT, DL, MVT::i32, Cond, TLo, FLo);
      SDValue HiSel = DAG.getNode(ISD::SELECT, DL, MVT::i32, Cond, THi, FHi);
      Results.push_back(DAG.getNode(ISD::BUILD_PAIR, DL, MVT::i64, LoSel, HiSel));
      return;
    }
    break;
  default:
    break;
  }

  report_fatal_error("mcasm: unhandled custom legalisation node");
}

SDValue McasmTargetLowering::lowerVASTART(SDValue Op,
                                          SelectionDAG &DAG) const {
  MachineFunction &MF = DAG.getMachineFunction();
  MachineFrameInfo &MFI = MF.getFrameInfo();
  auto *FuncInfo = MF.getInfo<McasmMachineFunctionInfo>();
  SDLoc DL(Op);
  EVT PtrVT = getPointerTy(DAG.getDataLayout());
  assert(MF.getFunction().isVarArg() && "vastart in non-variadic function");
  int VarArgsFI = FuncInfo->getVarArgsFrameIndex();
  if (!MFI.isFixedObjectIndex(VarArgsFI))
    report_fatal_error("mcasm: varargs frame index is not initialized");
  SDValue VarArgsAddr = DAG.getFrameIndex(VarArgsFI, PtrVT);

  // vastart stores the address of the first vararg slot into the va_list.
  const Value *SV = nullptr;
  if (auto *SVN = dyn_cast<SrcValueSDNode>(Op.getOperand(2)))
    SV = SVN->getValue();
  return DAG.getStore(Op.getOperand(0), DL, VarArgsAddr, Op.getOperand(1),
                      MachinePointerInfo(SV));
}

SDValue McasmTargetLowering::lowerVACOPY(SDValue Op, SelectionDAG &DAG) const {
  SDLoc DL(Op);
  EVT PtrVT = getPointerTy(DAG.getDataLayout());
  SDValue Chain = Op.getOperand(0);
  SDValue DstPtr = Op.getOperand(1);
  SDValue SrcPtr = Op.getOperand(2);

  const Value *DstSV = nullptr;
  const Value *SrcSV = nullptr;
  if (auto *SVN = dyn_cast<SrcValueSDNode>(Op.getOperand(3)))
    DstSV = SVN->getValue();
  if (auto *SVN = dyn_cast<SrcValueSDNode>(Op.getOperand(4)))
    SrcSV = SVN->getValue();

  SDValue Load =
      DAG.getLoad(PtrVT, DL, Chain, SrcPtr, MachinePointerInfo(SrcSV));
  return DAG.getStore(Load.getValue(1), DL, Load, DstPtr,
                      MachinePointerInfo(DstSV));
}

SDValue McasmTargetLowering::lowerVAARG(SDValue Op, SelectionDAG &DAG) const {
  SDNode *Node = Op.getNode();
  EVT VT = Node->getValueType(0);
  SDValue Chain = Node->getOperand(0);
  SDValue VAListPtr = Node->getOperand(1);
  const Value *SV = nullptr;
  if (auto *SVN = dyn_cast<SrcValueSDNode>(Node->getOperand(2)))
    SV = SVN->getValue();
  SDLoc DL(Node);
  EVT PtrVT = getPointerTy(DAG.getDataLayout());

  SDValue VAListLoad =
      DAG.getLoad(PtrVT, DL, Chain, VAListPtr, MachinePointerInfo(SV));
  SDValue VAList = VAListLoad;

  const MaybeAlign MA(Node->getConstantOperandVal(3));
  if (MA && *MA > getMinStackArgumentAlignment()) {
    uint64_t AlignBytes = MA->value();
    if (AlignBytes == 0)
      AlignBytes = 1;
    VAList = DAG.getNode(ISD::ADD, DL, PtrVT, VAList,
                         DAG.getConstant(AlignBytes - 1, DL, PtrVT));
    VAList = DAG.getNode(ISD::AND, DL, PtrVT, VAList,
                         DAG.getSignedConstant(-(int64_t)AlignBytes, DL, PtrVT));
  }

  uint64_t ArgBytes = DAG.getDataLayout()
                          .getTypeAllocSize(VT.getTypeForEVT(*DAG.getContext()))
                          .getKnownMinValue();
  SDValue NextVAList = DAG.getNode(ISD::ADD, DL, PtrVT, VAList,
                                   DAG.getConstant(alignTo(ArgBytes, 4), DL, PtrVT));

  // Store the incremented va_list pointer.
  Chain = DAG.getStore(VAListLoad.getValue(1), DL, NextVAList, VAListPtr,
                       MachinePointerInfo(SV));

  // Load the current argument from the original va_list pointer.
  return DAG.getLoad(VT, DL, Chain, VAList, MachinePointerInfo());
}

SDValue McasmTargetLowering::lowerGlobalAddress(SDValue Op,
                                                SelectionDAG &DAG) const {
  SDLoc DL(Op);
  EVT Ty = Op.getValueType();
  GlobalAddressSDNode *N = cast<GlobalAddressSDNode>(Op);
  const GlobalValue *GV = N->getGlobal();
  int64_t Offset = N->getOffset();

  // mcasm does not support symbol+offset syntax. Materialize symbol base only,
  // then apply offsets with PTRADD so lowering can preserve byte offsets.
  SDValue TargetAddr = DAG.getTargetGlobalAddress(GV, DL, Ty, 0);

  bool isFunction = isMcasmFunctionSymbol(GV);
  MCASM_DEBUG_LOG("DEBUG lowerGlobalAddress: GV=%s, isFunction=%d\n",
          GV->getName().str().c_str(), isFunction);

  SDValue BaseAddr;
  if (isFunction) {
    // Function address - use FunctionWrapper -> will match MOVD32ri
    MCASM_DEBUG_LOG("DEBUG: Using FunctionWrapper for %s\n", GV->getName().str().c_str());
    BaseAddr = DAG.getNode(McasmISD::FunctionWrapper, DL, Ty, TargetAddr);
  } else {
    // DATA_ADDRESS converts the physical slot to a C byte address.
    MCASM_DEBUG_LOG("DEBUG: Using Wrapper for %s\n", GV->getName().str().c_str());
    BaseAddr = DAG.getNode(McasmISD::DATA_ADDRESS, DL, Ty, TargetAddr);
  }

  if (Offset == 0)
    return BaseAddr;
  return DAG.getNode(ISD::PTRADD, DL, Ty, BaseAddr,
                     DAG.getConstant(Offset, DL, Ty));
}

SDValue McasmTargetLowering::lowerBlockAddress(SDValue Op,
                                               SelectionDAG &DAG) const {
  SDLoc DL(Op);
  EVT Ty = Op.getValueType();
  BlockAddressSDNode *N = cast<BlockAddressSDNode>(Op);
  const BlockAddress *BA = N->getBlockAddress();
  int64_t Offset = N->getOffset();

  SDValue TargetAddr = DAG.getTargetBlockAddress(BA, Ty, 0);
  SDValue BaseAddr = DAG.getNode(McasmISD::Wrapper, DL, Ty, TargetAddr);
  if (Offset == 0)
    return BaseAddr;
  return DAG.getNode(ISD::PTRADD, DL, Ty, BaseAddr,
                     DAG.getConstant(Offset, DL, Ty));
}

SDValue McasmTargetLowering::lowerConstantPool(SDValue Op,
                                               SelectionDAG &DAG) const {
  SDLoc DL(Op);
  EVT Ty = Op.getValueType();
  ConstantPoolSDNode *N = cast<ConstantPoolSDNode>(Op);
  const Constant *C = N->getConstVal();
  int64_t Offset = N->getOffset();

  SDValue TargetAddr = DAG.getTargetConstantPool(C, Ty, N->getAlign(), 0);
  SDValue BaseAddr = DAG.getNode(McasmISD::Wrapper, DL, Ty, TargetAddr);
  if (Offset == 0)
    return BaseAddr;
  return DAG.getNode(ISD::PTRADD, DL, Ty, BaseAddr,
                     DAG.getConstant(Offset, DL, Ty));
}

SDValue McasmTargetLowering::lowerJumpTable(SDValue Op,
                                            SelectionDAG &DAG) const {
  SDLoc DL(Op);
  EVT Ty = Op.getValueType();
  JumpTableSDNode *N = cast<JumpTableSDNode>(Op);
  int JTI = N->getIndex();

  SDValue TargetAddr = DAG.getTargetJumpTable(JTI, Ty);
  return DAG.getNode(McasmISD::Wrapper, DL, Ty, TargetAddr);
}

SDValue McasmTargetLowering::lowerBRCOND(SDValue Op, SelectionDAG &DAG) const {
  SDLoc DL(Op);
  SDValue Chain = Op.getOperand(0);
  SDValue Cond = Op.getOperand(1);
  SDValue Dest = Op.getOperand(2);

  // If the condition is a setcc node, we can directly use its operands
  if (Cond.getOpcode() == ISD::SETCC) {
    SDValue LHS = Cond.getOperand(0);
    SDValue RHS = Cond.getOperand(1);
    ISD::CondCode CC = cast<CondCodeSDNode>(Cond.getOperand(2))->get();
    if (Cond->getFlags().hasSameSign())
      CC = normalizeSameSignIntCC(CC);

    // mcasm only has signed comparison instructions (JG/JL/JGE/JLE).
    // Convert unsigned comparisons to signed by adding 0x80000000 to both
    // operands (flips the MSB).  ADD(x, 0x80000000) ≡ XOR(x, 0x80000000)
    // mod 2^32; ADD is Legal (not Custom), avoiding a libcall here.
    MVT OpVT = LHS.getSimpleValueType();
    if (OpVT == MVT::i32) {
      SDValue MSB = DAG.getConstant(0x80000000U, DL, MVT::i32);
      auto flipMSB = [&](SDValue V) {
        return DAG.getNode(ISD::ADD, DL, MVT::i32, V, MSB);
      };
      switch (CC) {
      case ISD::SETULT: LHS = flipMSB(LHS); RHS = flipMSB(RHS); CC = ISD::SETLT; break;
      case ISD::SETULE: LHS = flipMSB(LHS); RHS = flipMSB(RHS); CC = ISD::SETLE; break;
      case ISD::SETUGT: LHS = flipMSB(LHS); RHS = flipMSB(RHS); CC = ISD::SETGT; break;
      case ISD::SETUGE: LHS = flipMSB(LHS); RHS = flipMSB(RHS); CC = ISD::SETGE; break;
      default: break;
      }
    }

    // Create BR_CC node: chain, lhs, rhs, cc, dest
    return DAG.getNode(McasmISD::BR_CC, DL, MVT::Other, Chain, LHS, RHS,
                       DAG.getCondCode(CC), Dest);
  }

  // Non-SETCC condition: the value is already a boolean-like i32.
  // Compare to zero with JNZ (branch if non-zero = true).
  SDValue Zero = DAG.getConstant(0, DL, MVT::i32);
  return DAG.getNode(McasmISD::BR_CC, DL, MVT::Other, Chain, Cond, Zero,
                     DAG.getCondCode(ISD::SETNE), Dest);
}

SDValue McasmTargetLowering::lowerBR_CC(SDValue Op, SelectionDAG &DAG) const {
  SDLoc DL(Op);
  // ISD::BR_CC operand layout: chain, cc, lhs, rhs, dest
  SDValue Chain = Op.getOperand(0);
  ISD::CondCode CC = cast<CondCodeSDNode>(Op.getOperand(1))->get();
  SDValue LHS   = Op.getOperand(2);
  SDValue RHS   = Op.getOperand(3);
  SDValue Dest  = Op.getOperand(4);
  if (Op->getFlags().hasSameSign())
    CC = normalizeSameSignIntCC(CC);

  // mcasm only has signed comparison instructions (JG/JL/JGE/JLE).
  // Convert unsigned comparisons to signed by adding 0x80000000 to both
  // operands.  ADD(x, 0x80000000) ≡ XOR(x, 0x80000000) mod 2^32;
  // ADD is already legal and flips the sign bit modulo 2^32.
  MVT OpVT = LHS.getSimpleValueType();
  if (OpVT == MVT::i32) {
    SDValue MSB = DAG.getConstant(0x80000000U, DL, MVT::i32);
    auto flipMSB = [&](SDValue V) {
      return DAG.getNode(ISD::ADD, DL, MVT::i32, V, MSB);
    };
    switch (CC) {
    case ISD::SETULT: LHS=flipMSB(LHS); RHS=flipMSB(RHS); CC=ISD::SETLT; break;
    case ISD::SETULE: LHS=flipMSB(LHS); RHS=flipMSB(RHS); CC=ISD::SETLE; break;
    case ISD::SETUGT: LHS=flipMSB(LHS); RHS=flipMSB(RHS); CC=ISD::SETGT; break;
    case ISD::SETUGE: LHS=flipMSB(LHS); RHS=flipMSB(RHS); CC=ISD::SETGE; break;
    default: break;
    }
  }

  // Emit McasmISD::BR_CC: chain, lhs, rhs, cc, dest
  return DAG.getNode(McasmISD::BR_CC, DL, MVT::Other,
                     Chain, LHS, RHS, DAG.getCondCode(CC), Dest);
}

// Keep floor operations distinct from LLVM's truncating SDIV/SREM. For a
// positive power of two these compute an arithmetic shift and a low-bit mask.
static SDValue floorPow2(SelectionDAG &DAG, const SDLoc &DL, SDValue X,
                         unsigned Shift, bool Remainder = false) {
  assert(Shift > 0 && Shift < 31 && "divisor must be positive");
  // A masked logical shift often introduces two successive remainders.
  if (Remainder && X.getOpcode() == McasmISD::FLOOR_REM) {
    if (auto *D = dyn_cast<ConstantSDNode>(X.getOperand(1))) {
      if (D->getAPIntValue().isPowerOf2()) {
        if (D->getZExtValue() <= (1u << Shift))
          return X;
        X = X.getOperand(0);
      }
    }
  }
  if (auto *C = dyn_cast<ConstantSDNode>(X)) {
    const APInt &V = C->getAPIntValue();
    return DAG.getConstant(Remainder ? V.getLoBits(Shift) : V.ashr(Shift), DL,
                           MVT::i32);
  }
  return DAG.getNode(Remainder ? McasmISD::FLOOR_REM : McasmISD::FLOOR_DIV, DL,
                     MVT::i32, X, DAG.getConstant(1u << Shift, DL, MVT::i32));
}

// A five-step binary search. Scale by 2^K only when a group was consumed.
// For trailing zeros every such division is exact, including negative X.
SDValue McasmTargetLowering::lowerCountZeros(SDValue Op,
                                             SelectionDAG &DAG) const {
  SDLoc DL(Op);
  MVT VT = MVT::i32;
  bool Leading =
      Op.getOpcode() == ISD::CTLZ || Op.getOpcode() == ISD::CTLZ_ZERO_UNDEF;
  auto C = [&](unsigned V) { return DAG.getConstant(V, DL, VT); };
  auto Compare = [&](SDValue L, SDValue R, ISD::CondCode CC) {
    return DAG.getNode(McasmISD::SETCC_SCORE, DL, VT, L, R, DAG.getCondCode(CC));
  };
  SDValue Orig = Op.getOperand(0), X = Orig, Count = C(0);
  for (unsigned K = 16; K; K >>= 1) {
    SDValue Take =
        Leading ? Compare(X, C(1u << K), ISD::SETGE)
                : Compare(floorPow2(DAG, DL, X, K, true), C(0), ISD::SETEQ);
    Count = DAG.getNode(ISD::ADD, DL, VT, Count,
                        DAG.getNode(ISD::MUL, DL, VT, Take, C(K)));
    if (K > 1) {
      SDValue Scale = DAG.getNode(ISD::MUL, DL, VT, Take, C((1u << K) - 1));
      X = DAG.getNode(McasmISD::FLOOR_DIV, DL, VT, X,
                      DAG.getNode(ISD::ADD, DL, VT, Scale, C(1)));
    }
  }
  if (Leading) {
    // For positive X, Count is floor(log2(X)). Negative X took no steps.
    SDValue Negative = Compare(Orig, C(0), ISD::SETLT);
    Count = DAG.getNode(ISD::SUB, DL, VT, C(31), Count);
    Count = DAG.getNode(ISD::SUB, DL, VT, Count,
                        DAG.getNode(ISD::MUL, DL, VT, Negative, C(31)));
  }
  if (Op.getOpcode() == ISD::CTLZ || Op.getOpcode() == ISD::CTTZ)
    Count =
        DAG.getNode(ISD::ADD, DL, VT, Count, Compare(Orig, C(0), ISD::SETEQ));
  return Count;
}

SDValue McasmTargetLowering::lowerCTPOP(SDValue Op, SelectionDAG &DAG) const {
  SDLoc DL(Op);
  MVT VT = MVT::i32;
  SDValue X = Op.getOperand(0);
  // Each bit of weight 2^k contributes 2^k - (2^(k-1) + ... + 1) = 1.
  // For negative inputs floor division sign-extends. Replacing X with
  // X + 2^32 in X - sum(X >> i, i=1..30) adds 4, of which the omitted
  // unsigned shift by 31 consumes 1. The net correction is therefore 3.
  SDValue Count = X;
  for (unsigned I = 1; I <= 30; ++I) {
    X = floorPow2(DAG, DL, X, 1);
    Count = DAG.getNode(ISD::SUB, DL, VT, Count, X);
  }
  SDValue Sign = floorPow2(DAG, DL, X, 1);
  return DAG.getNode(
      ISD::SUB, DL, VT, Count,
      DAG.getNode(ISD::MUL, DL, VT, Sign, DAG.getConstant(3, DL, VT)));
}

void McasmTargetLowering::computeKnownBitsForTargetNode(
    SDValue Op, KnownBits &Known, const APInt &DemandedElts,
    const SelectionDAG &DAG, unsigned Depth) const {
  // The score holds the success flag itself. All but the low bit are zero
  // even when the predicate was expanded to several score comparisons.
  auto IsBoolean = [](SDValue V) {
    auto *C = dyn_cast<ConstantSDNode>(V);
    return C && C->getZExtValue() <= 1;
  };
  if (Op.getOpcode() == McasmISD::SETCC_SCORE ||
      (Op.getOpcode() == McasmISD::SELECT_SCORE &&
       IsBoolean(Op.getOperand(0)) && IsBoolean(Op.getOperand(1)))) {
    Known.Zero.setBitsFrom(1);
    return;
  }
  TargetLowering::computeKnownBitsForTargetNode(Op, Known, DemandedElts, DAG, Depth);
}

SDValue McasmTargetLowering::lowerSETCC(SDValue Op, SelectionDAG &DAG) const {
  SDLoc DL(Op);
  SDValue LHS = Op.getOperand(0);
  SDValue RHS = Op.getOperand(1);
  ISD::CondCode CC = cast<CondCodeSDNode>(Op.getOperand(2))->get();
  if (Op->getFlags().hasSameSign())
    CC = normalizeSameSignIntCC(CC);

  // Only handle i32 operands; other types are handled elsewhere.
  if (LHS.getSimpleValueType() != MVT::i32)
    return SDValue();

  // Convert unsigned comparisons to signed by flipping the MSB.
  // ADD(x, 0x80000000) == XOR(x, 0x80000000) mod 2^32 (MSB toggles, carry
  // discarded). ADD is already legal on this target.
  SDValue MSB = DAG.getConstant(0x80000000U, DL, MVT::i32);
  auto flipMSB = [&](SDValue V) {
    return DAG.getNode(ISD::ADD, DL, MVT::i32, V, MSB);
  };

  switch (CC) {
  default:
    return SDValue(); // Let LLVM handle unsupported CCs
  case ISD::SETULT: LHS = flipMSB(LHS); RHS = flipMSB(RHS); CC = ISD::SETLT; break;
  case ISD::SETULE: LHS = flipMSB(LHS); RHS = flipMSB(RHS); CC = ISD::SETLE; break;
  case ISD::SETUGT: LHS = flipMSB(LHS); RHS = flipMSB(RHS); CC = ISD::SETGT; break;
  case ISD::SETUGE: LHS = flipMSB(LHS); RHS = flipMSB(RHS); CC = ISD::SETGE; break;
  case ISD::SETLT:
  case ISD::SETLE:
  case ISD::SETGT:
  case ISD::SETGE:
  case ISD::SETEQ:
  case ISD::SETNE:
    break;
  }

  // Materialize a 0/1 result with the VM score predicate.
  return DAG.getNode(McasmISD::SETCC_SCORE, DL, MVT::i32,
                     LHS, RHS, DAG.getCondCode(CC));
}

SDValue McasmTargetLowering::lowerSELECT(SDValue Op, SelectionDAG &DAG) const {
  SDLoc DL(Op);
  SDValue Cond = Op.getOperand(0);
  SDValue TrueVal = Op.getOperand(1);
  SDValue FalseVal = Op.getOperand(2);

  // Legalization can visit the select before or after its comparison. Use
  // lowerSETCC's signed normalization in both orders, including unsigned tests.
  if (Cond.getOpcode() == ISD::SETCC)
    if (SDValue Score = lowerSETCC(Cond, DAG))
      Cond = Score;

  SDValue LHS, RHS;
  ISD::CondCode CC;
  // At -O0 consuming two frame addresses already ties up the fast
  // allocator's working registers. Shorten both comparison live ranges by
  // materializing the predicate first in this case.
  bool KeepBool = DAG.getOptLevel() == CodeGenOptLevel::None &&
                  TrueVal.getOpcode() == ISD::FrameIndex &&
                  FalseVal.getOpcode() == ISD::FrameIndex;
  if (Cond.getOpcode() == McasmISD::SETCC_SCORE && !KeepBool) {
    LHS = Cond.getOperand(0);
    RHS = Cond.getOperand(1);
    CC = cast<CondCodeSDNode>(Cond.getOperand(2))->get();
    if (isa<ConstantSDNode>(LHS) && !isa<ConstantSDNode>(RHS)) {
      std::swap(LHS, RHS);
      CC = ISD::getSetCCSwappedOperands(CC);
    }
  } else {
    LHS = DAG.getZExtOrTrunc(Cond, DL, MVT::i32);
    RHS = DAG.getConstant(0, DL, MVT::i32);
    CC = ISD::SETNE;
  }

  auto selectI32 = [&](SDValue TV, SDValue FV) -> SDValue {
    if (TV == FV)
      return TV;
    // A multi-test boolean already has a tied fallback. Feed the select
    // arms directly to the test rather than materializing a boolean first.
    if (Cond.getOpcode() == McasmISD::SELECT_SCORE && Cond.hasOneUse() &&
        ((isNullConstant(Cond.getOperand(0)) && isOneConstant(Cond.getOperand(1))) ||
         (isOneConstant(Cond.getOperand(0)) && isNullConstant(Cond.getOperand(1))))) {
      if (isOneConstant(Cond.getOperand(0)))
        std::swap(TV, FV);
      SmallVector<SDValue, 16> Ops{FV, TV};
      Ops.append(Cond->op_begin() + 2, Cond->op_end());
      return DAG.getNode(McasmISD::SELECT_SCORE, DL, MVT::i32, Ops);
    }
    // Equality makes the two operands interchangeable on the equal path.
    if ((TV == LHS && FV == RHS) || (TV == RHS && FV == LHS)) {
      if (CC == ISD::SETEQ)
        return FV;
      if (CC == ISD::SETNE)
        return TV;
    }
    // FV is tied to the result. Prefer an available register as the old
    // value and a literal for the conditional write. Otherwise try to reuse
    // a dying input without a copy.
    ISD::CondCode Pred = CC;
    if (!isa<ConstantSDNode>(TV) &&
        (isa<ConstantSDNode>(FV) || (TV.hasOneUse() && !FV.hasOneUse()))) {
      std::swap(TV, FV);
      Pred = ISD::getSetCCInverse(Pred, MVT::i32);
    }
    return DAG.getNode(McasmISD::SELECT_SCORE, DL, MVT::i32,
                       {FV, TV, LHS, RHS, DAG.getCondCode(Pred)});
  };

  if (Op.getSimpleValueType() == MVT::i32)
    return selectI32(TrueVal, FalseVal);

  if (Op.getSimpleValueType() == MVT::i64) {
    SDValue C0 = DAG.getConstant(0, DL, MVT::i32);
    SDValue C1 = DAG.getConstant(1, DL, MVT::i32);
    SDValue TLo = DAG.getNode(ISD::EXTRACT_ELEMENT, DL, MVT::i32, TrueVal, C0);
    SDValue THi = DAG.getNode(ISD::EXTRACT_ELEMENT, DL, MVT::i32, TrueVal, C1);
    SDValue FLo = DAG.getNode(ISD::EXTRACT_ELEMENT, DL, MVT::i32, FalseVal, C0);
    SDValue FHi = DAG.getNode(ISD::EXTRACT_ELEMENT, DL, MVT::i32, FalseVal, C1);
    SDValue LoSel = selectI32(TLo, FLo);
    SDValue HiSel = selectI32(THi, FHi);
    return DAG.getNode(ISD::BUILD_PAIR, DL, MVT::i64, LoSel, HiSel);
  }

  return SDValue();
}

// Multiplication by a power of two stays native on Mcasm (see
// DAGCombiner::visitMUL). Truncate the product to the low word.
static SDValue buildNativeShl(SelectionDAG &DAG, const SDLoc &DL, SDValue X,
                              unsigned N) {
  if (N == 0)
    return X;
  if (N >= 32)
    return DAG.getConstant(0, DL, MVT::i32);
  return DAG.getNode(ISD::MUL, DL, MVT::i32, X,
                     DAG.getConstant(uint64_t(1) << N, DL, MVT::i32));
}

// Remove sign extension with a single remainder. For N == 1 the modulus
// 2^31 is not representable, so subtract the sign mask times 2^31.
static SDValue buildNativeSrlSra(SelectionDAG &DAG, const SDLoc &DL, SDValue X,
                                 unsigned N, bool Arith) {
  assert(N > 0 && N <= 31);
  MVT VT = MVT::i32;
  SDValue Q = floorPow2(DAG, DL, X, std::min(N, 30u));
  if (N == 31) {
    SDValue Sign = floorPow2(DAG, DL, Q, 1);
    return Arith ? Sign
                 : DAG.getNode(ISD::SUB, DL, VT, DAG.getConstant(0, DL, VT),
                               Sign);
  }
  if (Arith || DAG.SignBitIsZero(X))
    return Q;
  if (N >= 2)
    return floorPow2(DAG, DL, Q, 32 - N, true);
  SDValue Sign = floorPow2(DAG, DL, Q, 30);
  return DAG.getNode(ISD::SUB, DL, VT, Q,
                     buildNativeShl(DAG, DL, Sign, 32 - N));
}

SDValue McasmTargetLowering::lowerSignedDivRem(SDValue Op,
                                               SelectionDAG &DAG) const {
  SDLoc DL(Op);
  MVT VT = MVT::i32;
  SDValue X = Op.getOperand(0), Y = Op.getOperand(1);
  bool Rem = Op.getOpcode() == ISD::SREM;
  if (Op->getFlags().hasExact() ||
      (DAG.SignBitIsZero(X) && DAG.SignBitIsZero(Y)))
    return DAG.getNode(Rem ? McasmISD::FLOOR_REM : McasmISD::FLOOR_DIV, DL, VT,
                       X, Y);

  // For a constant divisor, bias negative dividends by |Y| - 1. The
  // adjustment cannot overflow. INT_MIN has no positive i32 magnitude.
  SDValue Zero = DAG.getConstant(0, DL, VT);
  if (auto *C = dyn_cast<ConstantSDNode>(Y)) {
    int64_t D = C->getSExtValue();
    if (D && D != INT32_MIN) {
      SDValue AbsD = DAG.getConstant(std::abs(D), DL, VT);
      SDValue Sign = buildNativeSrlSra(DAG, DL, X, 31, true);
      SDValue Bias = DAG.getNode(ISD::MUL, DL, VT, Sign,
                                 DAG.getConstant(std::abs(D) - 1, DL, VT));
      SDValue Q = DAG.getNode(McasmISD::FLOOR_DIV, DL, VT,
                              DAG.getNode(ISD::SUB, DL, VT, X, Bias), AbsD);
      if (Rem)
        return DAG.getNode(ISD::SUB, DL, VT, X,
                           DAG.getNode(ISD::MUL, DL, VT, Q, AbsD));
      return D < 0 ? DAG.getNode(ISD::SUB, DL, VT, Zero, Q) : Q;
    }
  }

  // Floor remainder R has Y's sign and |R| < |Y|. Thus floor(-R / Y)
  // is -1 exactly when R is nonzero. Multiplying by the quotient's sign
  // mask gives the 0/1 correction, shared by signed division and remainder.
  SDValue Q = DAG.getNode(McasmISD::FLOOR_DIV, DL, VT, X, Y);
  SDValue R = DAG.getNode(McasmISD::FLOOR_REM, DL, VT, X, Y);
  SDValue NonzeroMask = DAG.getNode(McasmISD::FLOOR_DIV, DL, VT,
                                    DAG.getNode(ISD::SUB, DL, VT, Zero, R), Y);
  SDValue Fix = DAG.getNode(ISD::MUL, DL, VT, NonzeroMask,
                            buildNativeSrlSra(DAG, DL, Q, 31, true));
  if (Rem)
    return DAG.getNode(ISD::SUB, DL, VT, R,
                       DAG.getNode(ISD::MUL, DL, VT, Fix, Y));
  return DAG.getNode(ISD::ADD, DL, VT, Q, Fix);
}

// Let Q = 2 * floor((X >> 1) / Y). Then Q is the exact unsigned
// quotient or one less, so a single unsigned comparison finishes both
// division and remainder. For Y >= 2^31, Q must be zero. Zero the numerator
// in that case to keep the native division exact even with a negative Y.
SDValue McasmTargetLowering::lowerUnsignedDivRem(SDValue Op,
                                                 SelectionDAG &DAG) const {
  SDLoc DL(Op);
  MVT VT = MVT::i32;
  SDValue X = Op.getOperand(0), Y = Op.getOperand(1);
  bool Rem = Op.getOpcode() == ISD::UREM;
  if (DAG.SignBitIsZero(X) && DAG.SignBitIsZero(Y))
    return DAG.getNode(Rem ? McasmISD::FLOOR_REM : McasmISD::FLOOR_DIV, DL, VT,
                       X, Y);
  SDValue Half = buildNativeSrlSra(DAG, DL, X, 1, false);
  if (!DAG.SignBitIsZero(Y)) {
    SDValue Mask = buildNativeSrlSra(DAG, DL, Y, 31, true);
    SDValue Small =
        DAG.getNode(ISD::ADD, DL, VT, Mask, DAG.getConstant(1, DL, VT));
    Half = DAG.getNode(ISD::MUL, DL, VT, Half, Small);
  }
  SDValue Q = buildNativeShl(
      DAG, DL, DAG.getNode(McasmISD::FLOOR_DIV, DL, VT, Half, Y), 1);
  SDValue R =
      DAG.getNode(ISD::SUB, DL, VT, X, DAG.getNode(ISD::MUL, DL, VT, Q, Y));
  SDValue Fix = DAG.getSetCC(DL, VT, R, Y, ISD::SETUGE);
  if (Rem)
    return DAG.getNode(ISD::SUB, DL, VT, R,
                       DAG.getNode(ISD::MUL, DL, VT, Fix, Y));
  return DAG.getNode(ISD::ADD, DL, VT, Q, Fix);
}

// Split A and B at base 2^16. Propagate the carry after EACH cross
// product so no 33-bit temporary is needed. Low digits are unsigned even
// for MULHS. Signed cross products plus a low digit fit in signed i32,
// and unsigned cross products plus a low digit fit in unsigned i32.
SDValue McasmTargetLowering::lowerMulHigh(SDValue Op, SelectionDAG &DAG) const {
  SDLoc DL(Op);
  MVT VT = MVT::i32;
  bool Signed = Op.getOpcode() == ISD::MULHS;
  SDValue A = Op.getOperand(0), B = Op.getOperand(1);
  auto Low = [&](SDValue X) { return floorPow2(DAG, DL, X, 16, true); };
  auto High = [&](SDValue X) {
    return buildNativeSrlSra(DAG, DL, X, 16, Signed);
  };
  auto Mul = [&](SDValue X, SDValue Y) {
    return DAG.getNode(ISD::MUL, DL, VT, X, Y);
  };
  auto Add = [&](SDValue X, SDValue Y) {
    return DAG.getNode(ISD::ADD, DL, VT, X, Y);
  };

  SDValue AL = Low(A), BL = Low(B), AH = High(A), BH = High(B);
  SDValue Carry = buildNativeSrlSra(DAG, DL, Mul(AL, BL), 16, false);
  SDValue T = Add(Mul(AH, BL), Carry);
  SDValue U = Add(Mul(AL, BH), Low(T));
  return Add(Mul(AH, BH), Add(High(T), High(U)));
}

// Decompose (X & C) for a constant C into contiguous runs of set bits.  Each
// run [lo,hi] of width w contributes  ((X >> lo) mod 2^w) << lo , and the runs
// are disjoint so their contributions are summed.  Returns SDValue() when C has
// more than four runs, so the caller can fall back to a runtime helper.
static SDValue buildNativeAndConst(SelectionDAG &DAG, const SDLoc &DL,
                                   SDValue X, uint32_t C) {
  MVT VT = MVT::i32;
  if (C == 0)
    return DAG.getConstant(0, DL, VT);
  if (C == 0xFFFFFFFFu)
    return X;

  struct Seg {
    unsigned Lo, Hi;
  };
  SmallVector<Seg, 8> Segs;
  for (unsigned i = 0; i < 32;) {
    if ((C >> i) & 1u) {
      unsigned Lo = i;
      while (i < 32 && ((C >> i) & 1u))
        ++i;
      Segs.push_back({Lo, i - 1});
    } else {
      ++i;
    }
  }
  if (Segs.size() > 4)
    return SDValue();

  SDValue Acc;
  for (const Seg &Sg : Segs) {
    unsigned Lo = Sg.Lo, Hi = Sg.Hi, W = Hi - Lo + 1;

    // A following remainder or left shift discards any sign extension.
    SDValue T = Lo ? buildNativeSrlSra(DAG, DL, X, Lo, true) : X;
    if (W == 31 && Lo == 0) {
      SDValue Sign = buildNativeSrlSra(DAG, DL, X, 31, true);
      T = DAG.getNode(ISD::SUB, DL, VT, X, buildNativeShl(DAG, DL, Sign, 31));
    } else if (Hi < 31) {
      T = floorPow2(DAG, DL, T, W, true);
    }
    SDValue Contrib = buildNativeShl(DAG, DL, T, Lo);
    Acc = Acc ? DAG.getNode(ISD::ADD, DL, VT, Acc, Contrib) : Contrib;
  }
  return Acc;
}

namespace {
// Factor 2^(N mod 32) into Base = 2^(N & 30) and Unit = 1 + (N & 1).
// Both divisors stay positive even for N == 31. Building the scale once
// allows all the words of a shift, including the carry, to share it.
class ShiftScale {
  SelectionDAG &DAG;
  SDLoc DL;
  SDValue Base, Unit;

  SDValue c(uint32_t V) const { return DAG.getConstant(V, DL, MVT::i32); }
  SDValue add(SDValue X, SDValue Y) const {
    return DAG.getNode(ISD::ADD, DL, MVT::i32, X, Y);
  }
  SDValue sub(SDValue X, SDValue Y) const {
    return DAG.getNode(ISD::SUB, DL, MVT::i32, X, Y);
  }
  SDValue mul(SDValue X, SDValue Y) const {
    return DAG.getNode(ISD::MUL, DL, MVT::i32, X, Y);
  }
  SDValue div(SDValue X, SDValue Y) const {
    if (auto *K = dyn_cast<ConstantSDNode>(Y)) {
      if (K->isOne())
        return X;
      if (K->getAPIntValue().isPowerOf2() && !K->getAPIntValue().isNegative())
        return floorPow2(DAG, DL, X, K->getAPIntValue().logBase2());
    }
    return DAG.getNode(McasmISD::FLOOR_DIV, DL, MVT::i32, X, Y);
  }

public:
  ShiftScale(SelectionDAG &DAG, const SDLoc &DL, SDValue N) : DAG(DAG), DL(DL) {
    KnownBits Known = DAG.computeKnownBits(N);
    auto bit = [&](unsigned I) {
      if (Known.Zero[I] || Known.One[I])
        return c(Known.One[I]);
      SDValue X = I ? floorPow2(DAG, DL, N, I) : N;
      return floorPow2(DAG, DL, X, 1, true);
    };
    Unit = add(c(1), bit(0));
    Base = c(1);
    for (unsigned I = 1; I != 5; ++I) {
      // Each set bit contributes a factor of 4, 16, 256 or 65536.
      SDValue Factor = add(c(1), mul(bit(I), c((1u << (1u << I)) - 1)));
      Base = mul(Base, Factor);
    }
  }

  SDValue shl(SDValue X) const { return mul(X, mul(Base, Unit)); }
  SDValue ashr(SDValue X) const { return div(div(X, Base), Unit); }

  // X:Y shifted right by N. Add (X - sign(Y)) * 2^(32-N) to
  // the arithmetic shift of Y. This also works at N == 0 since
  // -2 * INT_MIN wraps to zero. X == 0 gives a logical right shift.
  SDValue right(SDValue Y, SDValue X = {}) const {
    SDValue Q = ashr(Y);
    if (!X && DAG.SignBitIsZero(Y))
      return Q;
    SDValue Sign = buildNativeSrlSra(DAG, DL, Y, 31, true);
    SDValue Weight = mul(ashr(c(0x80000000u)), c(-2));
    return add(Q, mul(sub(X ? X : c(0), Sign), Weight));
  }

  // High word of (X:Y) << N. First drop bit 0 of Y so the remaining
  // unsigned dividend fits in a positive scoreboard value. The remaining
  // divisor is 2^(31-N) = (2^30 / Base) * (3 - Unit).
  SDValue left(SDValue X, SDValue Y) const {
    SDValue Half = buildNativeSrlSra(DAG, DL, Y, 1, false);
    SDValue Cross = div(div(Half, div(c(1u << 30), Base)), sub(c(3), Unit));
    return add(shl(X), Cross);
  }
};
} // namespace

SDValue McasmTargetLowering::lowerShiftParts(SDValue Op,
                                             SelectionDAG &DAG) const {
  SDLoc DL(Op);
  SDValue Lo = Op.getOperand(0), Hi = Op.getOperand(1), N = Op.getOperand(2);
  ShiftScale Scale(DAG, DL, N);
  // For defined i64 shifts, N / 32 is either zero or one.
  SDValue Large = floorPow2(DAG, DL, N, 5);
  SDValue Zero = DAG.getConstant(0, DL, MVT::i32);
  auto choose = [&](SDValue SmallCase, SDValue LargeCase) {
    SDValue Delta = DAG.getNode(ISD::SUB, DL, MVT::i32, LargeCase, SmallCase);
    return DAG.getNode(ISD::ADD, DL, MVT::i32, SmallCase,
                       DAG.getNode(ISD::MUL, DL, MVT::i32, Delta, Large));
  };
  if (Op.getOpcode() == ISD::SHL_PARTS) {
    SDValue Low = Scale.shl(Lo);
    return DAG.getMergeValues(
        {choose(Low, Zero), choose(Scale.left(Hi, Lo), Low)}, DL);
  }
  bool Signed = Op.getOpcode() == ISD::SRA_PARTS;
  SDValue High = Signed ? Scale.ashr(Hi) : Scale.right(Hi);
  SDValue Fill = Signed ? buildNativeSrlSra(DAG, DL, Hi, 31, true) : Zero;
  return DAG.getMergeValues(
      {choose(Scale.right(Lo, Hi), High), choose(High, Fill)}, DL);
}

SDValue McasmTargetLowering::lowerFunnelShift(SDValue Op,
                                              SelectionDAG &DAG) const {
  SDLoc DL(Op);
  bool Left = Op.getOpcode() == ISD::FSHL || Op.getOpcode() == ISD::ROTL;
  SDValue Hi = Op.getOperand(0);
  SDValue Lo = Op.getNumOperands() == 3 ? Op.getOperand(1) : Hi;
  SDValue Amt = Op.getOperand(Op.getNumOperands() - 1);
  if (auto *C = dyn_cast<ConstantSDNode>(Amt)) {
    unsigned N = C->getZExtValue() % 32;
    if (!N)
      return Left ? Hi : Lo;
    unsigned L = Left ? N : 32 - N;
    return DAG.getNode(ISD::ADD, DL, MVT::i32, buildNativeShl(DAG, DL, Hi, L),
                       buildNativeSrlSra(DAG, DL, Lo, 32 - L, false));
  }
  ShiftScale Scale(DAG, DL, Amt);
  return Left ? Scale.left(Hi, Lo) : Scale.right(Lo, Hi);
}

SDValue McasmTargetLowering::lowerI32Shift(SDValue Op, SelectionDAG &DAG) const {
  SDValue X = Op.getOperand(0);
  auto *AmtC = dyn_cast<ConstantSDNode>(Op.getOperand(1));
  if (!AmtC) {
    ShiftScale Scale(DAG, SDLoc(Op), Op.getOperand(1));
    if (Op.getOpcode() == ISD::SHL)
      return Scale.shl(X);
    return Op.getOpcode() == ISD::SRA ? Scale.ashr(X) : Scale.right(X);
  }

  SDLoc DL(Op);
  unsigned Opc = Op.getOpcode();
  uint64_t N = AmtC->getZExtValue();

  if (N == 0)
    return X;

  // Out-of-range shifts are poison in IR. Keep the VM convention:
  // shl/srl -> 0, sra -> sign splat (shift by 31).
  if (N >= 32) {
    if (Opc == ISD::SRA)
      N = 31;
    else
      return DAG.getConstant(0, DL, MVT::i32);
  }

  switch (Opc) {
  case ISD::SHL:
    return buildNativeShl(DAG, DL, X, (unsigned)N);
  case ISD::SRL:
  case ISD::SRA:
    return buildNativeSrlSra(DAG, DL, X, (unsigned)N, Opc == ISD::SRA);
  default:
    return SDValue();
  }
}

// A floor division by a positive power of two is an arithmetic shift.
// Preserve replicated sign bits across legalization, including the pair of
// divisions needed for an i32 sign mask.
unsigned McasmTargetLowering::ComputeNumSignBitsForTargetNode(
    SDValue Op, const APInt &DemandedElts, const SelectionDAG &DAG,
    unsigned Depth) const {
  if (Op.getOpcode() == McasmISD::FLOOR_DIV && Op.getValueType() == MVT::i32) {
    auto *C = dyn_cast<ConstantSDNode>(Op.getOperand(1));
    if (C && C->getAPIntValue().isStrictlyPositive() &&
        C->getAPIntValue().isPowerOf2())
      return std::min(32u, DAG.ComputeNumSignBits(Op.getOperand(0), Depth + 1) +
                               C->getAPIntValue().logBase2());
  }
  return TargetLowering::ComputeNumSignBitsForTargetNode(Op, DemandedElts, DAG,
                                                         Depth);
}

// Keep intersections visible to CSE and expand multi-digit lookups only
// after register allocation. Scheduling the individual digits of several
// independent intersections together creates long, overlapping live ranges.
static SDValue buildLookupAnd(SelectionDAG &DAG, const SDLoc &DL, SDValue X,
                              SDValue Y, uint32_t Mask = UINT32_MAX) {
  if (specializeMcasmLookups(DAG.getMachineFunction().getFunction(),
                             DAG.getOptLevel())) {
    KnownBits A = DAG.computeKnownBits(X), B = DAG.computeKnownBits(Y);
    Mask &= (~(A.Zero | B.Zero)).getZExtValue();
  } else {
    // Keep all call sites on a single helper, even across library bundles.
    Mask = UINT32_MAX;
  }
  if (!Mask)
    return DAG.getConstant(0, DL, MVT::i32);
  unsigned Digits = getMcasmAndDigits(Mask);
  if (isPowerOf2_32(Digits)) {
    // A single digit needs no accumulator or running quotients. Keep the
    // packed index in the DAG so register allocation can reuse dying inputs.
    unsigned Shift = 4 * llvm::countr_zero(Digits);
    auto Digit = [&](SDValue V) {
      if (Shift)
        V = floorPow2(DAG, DL, V, Shift);
      return floorPow2(DAG, DL, V, 4, true);
    };
    SDValue Index = DAG.getNode(ISD::ADD, DL, MVT::i32,
                                buildNativeShl(DAG, DL, Digit(X), 4), Digit(Y));
    SDValue Value = DAG.getNode(McasmISD::LOOKUP_NIBBLE, DL, MVT::i32, Index);
    return buildNativeShl(DAG, DL, Value, Shift);
  }
  SDValue D = DAG.getTargetConstant(Digits, DL, MVT::i32);
  // Commuted inputs can arise when combining AND with OR or XOR.
  if (SDNode *Other = DAG.getNodeIfExists(McasmISD::LOOKUP_AND,
                                          DAG.getVTList(MVT::i32), {Y, X, D}))
    return SDValue(Other, 0);
  return DAG.getNode(McasmISD::LOOKUP_AND, DL, MVT::i32, X, Y, D);
}

SDValue McasmTargetLowering::lowerI32AndOrXor(SDValue Op,
                                              SelectionDAG &DAG) const {
  SDLoc DL(Op);
  MVT VT = MVT::i32;
  unsigned Opc = Op.getOpcode();

  if ((Opc == ISD::OR && Op->getFlags().hasDisjoint()) ||
      ((Opc == ISD::OR || Opc == ISD::XOR) &&
       DAG.haveNoCommonBitsSet(Op.getOperand(0), Op.getOperand(1))))
    return DAG.getNode(ISD::ADD, DL, VT, Op.getOperand(0), Op.getOperand(1));

  SDValue LHS = Op.getOperand(0);
  SDValue RHS = Op.getOperand(1);
  if (isa<ConstantSDNode>(LHS))
    std::swap(LHS, RHS);
  SDValue Common;
  if (auto *C = dyn_cast<ConstantSDNode>(RHS)) {
    uint32_t CV = C->getZExtValue();
    if (Opc == ISD::XOR && CV == 0x80000000u)
      return DAG.getNode(ISD::ADD, DL, VT, LHS, RHS);
    if (Opc == ISD::XOR && CV == UINT32_MAX)
      return DAG.getNode(ISD::SUB, DL, VT, DAG.getConstant(-1, DL, VT), LHS);

    // Restrict the run decomposition to bits that can actually be set.
    KnownBits KnownX = DAG.computeKnownBits(LHS);
    Common =
        buildNativeAndConst(DAG, DL, LHS, CV & ~KnownX.Zero.getZExtValue());
  }
  if (!Common) {
    // SETCC_SCORE produces exactly zero or one. The product is the AND.
    if (LHS.getOpcode() == McasmISD::SETCC_SCORE &&
        RHS.getOpcode() == McasmISD::SETCC_SCORE)
      Common = DAG.getNode(ISD::MUL, DL, VT, LHS, RHS);
    // An all-zero or all-one word selects zero or the other operand.
    else if (DAG.ComputeNumSignBits(LHS) == 32 ||
             DAG.ComputeNumSignBits(RHS) == 32)
      Common = DAG.getNode(ISD::SUB, DL, VT, DAG.getConstant(0, DL, VT),
                           DAG.getNode(ISD::MUL, DL, VT, LHS, RHS));
    else
      Common = buildLookupAnd(DAG, DL, LHS, RHS);
  }

  // X | Y = X + Y - (X & Y), X ^ Y = X + Y - 2 * (X & Y) modulo 2^32.
  if (Opc == ISD::AND)
    return Common;
  if (Opc == ISD::XOR)
    Common = DAG.getNode(ISD::ADD, DL, VT, Common, Common);
  return DAG.getNode(ISD::SUB, DL, VT, DAG.getNode(ISD::ADD, DL, VT, LHS, RHS),
                     Common);
}

// A single consumer may observe only the sign or whether a value is zero.
// Match after type legalization too: i64 equality becomes a zero test of
// (LoX ^ LoY) | (HiX ^ HiY), and sign tests use just the upper word.
static SDValue combineBitTest(SDNode *N, SelectionDAG &DAG) {
  if (!N->hasOneUse() || isa<ConstantSDNode>(N->getOperand(1)))
    return SDValue();

  SDNode *U = *N->user_begin();
  SDLoc DL(N);
  MVT VT = MVT::i32;
  SDValue L = N->getOperand(0), R = N->getOperand(1);
  unsigned Op = N->getOpcode();
  if (U->getOpcode() == ISD::SRL || U->getOpcode() == ISD::SRA) {
    auto *C = dyn_cast<ConstantSDNode>(U->getOperand(1));
    if (!C || C->getAPIntValue() != 31 || U->getFlags().hasExact())
      return SDValue();
  } else {
    bool Branch = U->getOpcode() == ISD::BR_CC;
    if (!Branch && U->getOpcode() != ISD::SETCC &&
        U->getOpcode() != McasmISD::SETCC_SCORE)
      return SDValue();
    auto *C = dyn_cast<ConstantSDNode>(U->getOperand(Branch ? 3 : 1));
    if (!C)
      return SDValue();
    auto CC = cast<CondCodeSDNode>(U->getOperand(Branch ? 1 : 2))->get();
    if (Op == ISD::OR && C->isZero() &&
        (CC == ISD::SETEQ || CC == ISD::SETNE)) {
      // Add two 0/1 flags: adding the original words could wrap to zero.
      auto Nonzero = [&](SDValue V) {
        bool Diff = V.getOpcode() == ISD::XOR && V.hasOneUse();
        return DAG.getNode(McasmISD::SETCC_SCORE, DL, VT,
                           Diff ? V.getOperand(0) : V,
                           Diff ? V.getOperand(1) : DAG.getConstant(0, DL, VT),
                           DAG.getCondCode(ISD::SETNE));
      };
      return DAG.getNode(ISD::ADD, DL, VT, Nonzero(L), Nonzero(R));
    }
    if (!(CC == ISD::SETLT && C->isZero()) &&
        !(CC == ISD::SETGT && C->isAllOnes()))
      return SDValue();
  }
  // Only the sign bit survives. Keep the comparison's polarity intact.
  auto Sign = [&](SDValue V) {
    return buildNativeSrlSra(DAG, DL, V, 31, true);
  };
  if (Op == ISD::AND)
    return DAG.getNode(ISD::MUL, DL, VT,
                       buildNativeSrlSra(DAG, DL, L, 31, false), R);
  if (Op == ISD::OR)
    return DAG.getNode(ISD::ADD, DL, VT, Sign(L), Sign(R));
  return DAG.getNode(ISD::ADD, DL, VT, buildNativeShl(DAG, DL, Sign(L), 31), R);
}

static SDValue combineMaskedBits(SDNode *N, SelectionDAG &DAG) {
  SDValue L = N->getOperand(0), R = N->getOperand(1);
  if (!L.hasOneUse() || !isa<ConstantSDNode>(R))
    return SDValue();
  // Integer promotion often leaves a logical operation followed by & 1.
  // Only the low bit of each operand matters, even if its upper bits
  // are unspecified. No table lookup is necessary for boolean algebra.
  if (N->getOpcode() == ISD::AND && isOneConstant(R) &&
      (L.getOpcode() == ISD::AND || L.getOpcode() == ISD::OR ||
       L.getOpcode() == ISD::XOR)) {
    SDLoc DL(N);
    SDValue X = L.getOperand(0), Y = L.getOperand(1);
    if (L.getOpcode() == ISD::XOR)
      return floorPow2(DAG, DL, DAG.getNode(ISD::ADD, DL, MVT::i32, X, Y), 1,
                       true);
    X = floorPow2(DAG, DL, X, 1, true);
    Y = floorPow2(DAG, DL, Y, 1, true);
    SDValue Product = DAG.getNode(ISD::MUL, DL, MVT::i32, X, Y);
    if (L.getOpcode() == ISD::AND)
      return Product;
    return DAG.getNode(ISD::SUB, DL, MVT::i32,
                       DAG.getNode(ISD::ADD, DL, MVT::i32, X, Y), Product);
  }

  // Restrict the lookup to the digits observed by a single consumer.
  // Retain the consumer to handle partial digits and sign extension.
  if (L.getOpcode() == ISD::AND && !isa<ConstantSDNode>(L.getOperand(1))) {
    uint64_t C = cast<ConstantSDNode>(R)->getAPIntValue().getLimitedValue();
    uint32_t Mask = UINT32_MAX;
    if (N->getOpcode() == ISD::AND)
      Mask = C;
    else if (C < 32 && N->getOpcode() == ISD::SHL)
      Mask >>= C;
    else if (C < 31 &&
             (N->getOpcode() == ISD::SRL || N->getOpcode() == ISD::SRA))
      Mask <<= C;
    unsigned Digits = getMcasmAndDigits(Mask);
    if (Digits != 0xff) {
      SDValue V =
          buildLookupAnd(DAG, SDLoc(L), L.getOperand(0), L.getOperand(1), Mask);
      // A complete digit mask is already enforced by the helper.
      if (N->getOpcode() == ISD::AND &&
          llvm::popcount(Mask) == 4 * llvm::popcount(Digits))
        return V;
      return DAG.getNode(N->getOpcode(), SDLoc(N), MVT::i32, V, R);
    }
  }
  return SDValue();
}

SDValue McasmTargetLowering::PerformDAGCombine(SDNode *N,
                                               DAGCombinerInfo &DCI) const {
  // Two single-use comparisons can share a conditional move. Invert both
  // tests and swap the constants for OR. No operation is speculated across
  // a control-flow edge, and the default is explicit even on short circuit.
  if ((N->getOpcode() == ISD::AND || N->getOpcode() == ISD::OR) &&
      (N->getValueType(0) == MVT::i1 || N->getValueType(0) == MVT::i32) &&
      DCI.DAG.getOptLevel() != CodeGenOptLevel::None) {
    SelectionDAG &DAG = DCI.DAG;
    SDValue L = N->getOperand(0), R = N->getOperand(1);
    auto isTest = [](SDValue V) {
      return V.hasOneUse() &&
             (V.getOpcode() == McasmISD::SETCC_SCORE ||
              (V.getOpcode() == ISD::SETCC && V.getOperand(0).getValueType() == MVT::i32));
    };
    if (isTest(L) && isTest(R)) {
      SDLoc DL(N);
      bool Invert = N->getOpcode() == ISD::OR;
      SmallVector<SDValue, 8> Ops{DAG.getConstant(Invert, DL, MVT::i32),
                                  DAG.getConstant(!Invert, DL, MVT::i32)};
      for (SDValue V : {L, R}) {
        if (V.getOpcode() == ISD::SETCC)
          V = lowerSETCC(V, DAG);
        if (!V)
          return {};
        auto CC = cast<CondCodeSDNode>(V.getOperand(2))->get();
        if (Invert)
          CC = ISD::getSetCCInverse(CC, MVT::i32);
        Ops.append({V.getOperand(0), V.getOperand(1), DAG.getCondCode(CC)});
      }
      SDValue Test = DAG.getNode(McasmISD::SELECT_SCORE, DL, MVT::i32, Ops);
      return DAG.getZExtOrTrunc(Test, DL, N->getValueType(0));
    }
  }

  if (DCI.isBeforeLegalize() && N->getOpcode() < ISD::BUILTIN_OP_END &&
      (N->getValueType(0) == MVT::i32 || N->getValueType(0) == MVT::f32 ||
       N->getValueType(0) == MVT::i1))
    if (SDValue Block = tryMcasmCompute(N, DCI.DAG))
      return Block;

  // The combiner also visits target nodes such as unary address wrappers.
  // Only the registered binary ISD operations have the operand layout below.
  if (N->getOpcode() >= ISD::BUILTIN_OP_END || N->getNumOperands() != 2 ||
      N->getValueType(0) != MVT::i32)
    return SDValue();

  SelectionDAG &DAG = DCI.DAG;
  SDValue L = N->getOperand(0), R = N->getOperand(1);
  bool Specialize =
      specializeMcasmLookups(DAG.getMachineFunction().getFunction(), DAG.getOptLevel());
  if (Specialize) {
    if (N->getOpcode() == ISD::AND || N->getOpcode() == ISD::OR ||
        N->getOpcode() == ISD::XOR)
      if (SDValue V = combineBitTest(N, DAG))
        return V;
    if (SDValue V = combineMaskedBits(N, DAG))
      return V;
  }

  switch (N->getOpcode()) {
  case ISD::AND: {
    // (X >> N) & (2^W - 1) only observes the low W quotient bits.
    // A floor division needs no sign correction when N + W <= 32.
    auto *Mask = dyn_cast<ConstantSDNode>(R);
    if (!Mask || !Mask->getAPIntValue().isMask() || L.getOpcode() != ISD::SRL ||
        !L.hasOneUse())
      break;
    unsigned Width = Mask->getAPIntValue().popcount();
    if (!Width || Width >= 31)
      break;
    SDLoc DL(N);
    SDValue X = L.getOperand(0), Amt = L.getOperand(1);
    SDValue Q;
    if (auto *Shift = dyn_cast<ConstantSDNode>(Amt)) {
      uint64_t K = Shift->getZExtValue();
      if (K == 0 || K > 32 - Width)
        break;
      Q = buildNativeSrlSra(DAG, DL, X, K, true);
    } else {
      // A defined variable i32 shift is at most 31.
      if (Width != 1 || Amt.getValueType() != MVT::i32)
        break;
      Q = ShiftScale(DAG, DL, Amt).ashr(X);
    }
    return floorPow2(DAG, DL, Q, Width, true);
  }
  case ISD::UDIV:
  case ISD::UREM:
  case ISD::SDIV:
  case ISD::SREM:
    if (DAG.SignBitIsZero(L) && DAG.SignBitIsZero(R)) {
      bool Rem = N->getOpcode() == ISD::UREM || N->getOpcode() == ISD::SREM;
      return DAG.getNode(Rem ? McasmISD::FLOOR_REM : McasmISD::FLOOR_DIV,
                         SDLoc(N), MVT::i32, L, R);
    }
    break;
  case ISD::OR:
  case ISD::XOR:
    if ((N->getOpcode() == ISD::OR && N->getFlags().hasDisjoint()) ||
        DAG.haveNoCommonBitsSet(L, R))
      return DAG.getNode(ISD::ADD, SDLoc(N), MVT::i32, L, R);
    // A shift can expose a narrow overlap that disappears when legalized
    // to scoreboard arithmetic. Capture that information while available.
    if (Specialize && !isa<ConstantSDNode>(L) && !isa<ConstantSDNode>(R) &&
        (L.getOpcode() == ISD::SRL || L.getOpcode() == ISD::SHL ||
         R.getOpcode() == ISD::SRL || R.getOpcode() == ISD::SHL))
      return lowerI32AndOrXor(SDValue(N, 0), DAG);
    break;
  }
  return SDValue();
}

//===----------------------------------------------------------------------===//
// MC scratch-string build intrinsics (int_mcasm_str_begin / str_append)
//===----------------------------------------------------------------------===//

// If Ptr resolves to a compile-time-constant C string (a definitive-initializer
// constant global, optionally at a constant byte offset), read its bytes up to
// the NUL terminator into Out and return true. Otherwise return false.
static bool getMcasmConstCString(SDValue Ptr, std::string &Out) {
  // By the time INTRINSIC_VOID is legalized, its GlobalAddress operand has
  // already been custom-lowered (see lowerGlobalAddress): a bare symbol becomes
  // McasmISD::DATA_ADDRESS(TargetGlobalAddress) and a symbol+offset becomes
  // PTRADD(Wrapper(...), constByteOffset). Peel those back to the underlying
  // GlobalAddressSDNode plus a byte offset. TargetGlobalAddress is still a
  // GlobalAddressSDNode, so dyn_cast below matches it.
  int64_t Offset = 0;
  for (bool Changed = true; Changed;) {
    Changed = false;
    unsigned Opc = Ptr.getOpcode();
    if ((Opc == ISD::PTRADD || Opc == ISD::ADD) &&
        isa<ConstantSDNode>(Ptr.getOperand(1))) {
      Offset += Ptr.getConstantOperandVal(1);
      Ptr = Ptr.getOperand(0);
      Changed = true;
    } else if (Opc == McasmISD::DATA_ADDRESS || Opc == McasmISD::Wrapper ||
               Opc == McasmISD::FunctionWrapper) {
      Ptr = Ptr.getOperand(0);
      Changed = true;
    }
  }
  auto *GA = dyn_cast<GlobalAddressSDNode>(Ptr);
  if (!GA)
    return false;
  Offset += GA->getOffset();
  if (Offset < 0)
    return false;
  const auto *GV = dyn_cast<GlobalVariable>(GA->getGlobal());
  if (!GV || !GV->hasDefinitiveInitializer())
    return false;
  const Constant *Init = GV->getInitializer();

  // A zero-initialized array is an empty C string at any in-range offset.
  if (isa<ConstantAggregateZero>(Init)) {
    Out.clear();
    return true;
  }

  const auto *CDS = dyn_cast<ConstantDataSequential>(Init);
  if (!CDS || CDS->getElementByteSize() != 1)
    return false;
  StringRef Bytes = CDS->getRawDataValues();
  if ((uint64_t)Offset > Bytes.size())
    return false;
  StringRef Tail = Bytes.substr(Offset);
  size_t NulPos = Tail.find('\0');
  if (NulPos != StringRef::npos)
    Tail = Tail.substr(0, NulPos);
  Out.assign(Tail.begin(), Tail.end());
  return true;
}

// Escape a raw string for a Minecraft SNBT double-quoted literal inside an
// `inline ... set value "..."` command. The clang-mc `inline` directive passes
// its line through verbatim, so the bytes we emit are exactly what Minecraft's
// SNBT parser sees: backslash and quote must be escaped, and control characters
// that would otherwise split or corrupt the single-line command are escaped too.
static std::string escapeMcSnbtString(StringRef S) {
  std::string O;
  O.reserve(S.size());
  for (char C : S) {
    switch (C) {
    case '\\': O += "\\\\"; break;
    case '"':  O += "\\\""; break;
    case '\n': O += "\\n"; break;
    case '\r': O += "\\r"; break;
    case '\t': O += "\\t"; break;
    default:   O += C; break;
    }
  }
  return O;
}

SDValue McasmTargetLowering::lowerINTRINSIC_VOID(SDValue Op,
                                                 SelectionDAG &DAG) const {
  unsigned IID = Op.getConstantOperandVal(1);
  const bool IsBegin = IID == Intrinsic::mcasm_str_begin;
  const bool IsAppend = IID == Intrinsic::mcasm_str_append;
  if (!IsBegin && !IsAppend)
    return SDValue(); // Not ours: leave as-is for default legalization.

  SDLoc DL(Op);
  SDValue Chain = Op.getOperand(0);
  SDValue StrPtr = Op.getOperand(2); // operand 1 is the intrinsic ID.

  // Constant operand: fold to O(1) MC scratch-string commands. See task §3.1.
  std::string Lit;
  if (getMcasmConstCString(StrPtr, Lit)) {
    std::string Cmd;
    if (IsBegin) {
      // str.begin(L) -> seed scratch s1 in one command.
      Cmd = "inline data modify storage std:vm s1 set value {str: \"" +
            escapeMcSnbtString(Lit) + "\", next: \"\"}";
    } else {
      // str.append("") is a no-op: drop the node, keep the chain.
      if (Lit.empty())
        return Chain;
      // str.append(L) -> stage the whole literal into s1.next then merge once,
      // independent of the string length.
      Cmd = "inline data modify storage std:vm s1.next set value \"" +
            escapeMcSnbtString(Lit) + "\"\n" +
            "inline function std:_internal/merge_string with storage std:vm s1";
    }

    // Carry the ready-to-emit command text through a STR_CMD machine node as an
    // ExternalSymbol operand. createExternalSymbolName copies it into storage
    // that lives as long as the MachineFunction (getTargetExternalSymbol does
    // not copy), so it survives to McasmAsmPrinter::emitInstruction.
    const char *Persist = DAG.getMachineFunction().createExternalSymbolName(Cmd);
    SDValue Sym = DAG.getTargetExternalSymbol(Persist, MVT::i32);
    SDNode *MN = DAG.getMachineNode(Mcasm::STR_CMD, DL, MVT::Other,
                                    {Sym, Chain});
    return SDValue(MN, 0);
  }

  // Non-constant operand: call the runtime fallback (the existing char-by-char
  // loop). See task §2.4 / §3.2.
  const char *FnName = IsBegin ? "__mc_str_begin_rt" : "__mc_str_append_rt";
  Type *PtrTy = PointerType::getUnqual(*DAG.getContext());
  TargetLowering::ArgListTy Args;
  Args.emplace_back(StrPtr, PtrTy);
  SDValue Callee =
      DAG.getExternalSymbol(FnName, getPointerTy(DAG.getDataLayout()));
  TargetLowering::CallLoweringInfo CLI(DAG);
  CLI.setDebugLoc(DL).setChain(Chain).setLibCallee(
      CallingConv::C, Type::getVoidTy(*DAG.getContext()), Callee,
      std::move(Args));
  std::pair<SDValue, SDValue> Res = LowerCallTo(CLI);
  return Res.second; // the call's output chain
}

// Lower i64 operations to libcalls
// This bypasses LLVM's type legalization which doesn't work for mcasm
SDValue McasmTargetLowering::LowerI64LibCall(SDValue Op, SelectionDAG &DAG,
                                               RTLIB::Libcall LC) const {
  SDLoc DL(Op);
  MVT VT = Op.getSimpleValueType();

  // Get operands
  SmallVector<SDValue, 2> Ops(Op->op_begin(), Op->op_end());

  // Use LLVM's makeLibCall utility
  // This handles all the argument setup automatically
  MakeLibCallOptions CallOptions;
  std::pair<SDValue, SDValue> CallResult =
      makeLibCall(DAG, LC, VT, Ops, CallOptions, DL);

  return CallResult.first;
}
