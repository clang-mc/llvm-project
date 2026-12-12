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
#include "McasmMachineFunctionInfo.h"
#include "McasmSubtarget.h"
#include "McasmTargetMachine.h"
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

static SDValue getAddressUnitSize(SDLoc DL, SelectionDAG &DAG, EVT PtrVT) {
  return DAG.getConstant(4, DL, PtrVT);
}

static SDValue lowerPointerToWordAddress(SDValue Ptr, SDLoc DL,
                                         SelectionDAG &DAG) {
  return Ptr;
}

static SDValue lowerPointerByteLane(SDValue Ptr, SDLoc DL,
                                    SelectionDAG &DAG) {
  EVT PtrVT = Ptr.getValueType();
  return DAG.getConstant(0, DL, PtrVT);
}

static SDValue lowerPointerBitShiftAmount(SDValue Lane, SDLoc DL,
                                          SelectionDAG &DAG) {
  EVT PtrVT = Lane.getValueType();
  return DAG.getNode(ISD::SHL, DL, PtrVT, Lane,
                     DAG.getConstant(3, DL, PtrVT));
}

McasmTargetLowering::McasmTargetLowering(const McasmTargetMachine &TM,
                                         const McasmSubtarget &STI)
    : TargetLowering(TM, STI), Subtarget(STI) {

  // Set up the register classes
  addRegisterClass(MVT::i32, &Mcasm::GR32RegClass);

  // Floating point - mcasm does not have FP hardware
  // f32 and f64 are NOT registered - LLVM will use TypeSoftenFloat to convert:
  //   f32 鈫?i32 (bit representation), f64 鈫?i64 鈫?two i32 halves
  // All FP operations become software library calls (__addsf3, __adddf3, etc.)

  // i64 type handling - mcasm is 32-bit, so i64 operations need special handling
  // Tell LLVM that i64 is not a native type and should be promoted/expanded
  setOperationPromotedToType(ISD::LOAD, MVT::i1, MVT::i32);
  setOperationPromotedToType(ISD::STORE, MVT::i1, MVT::i32);
  // Sub-32-bit loads: Custom so lowerByteSemanticLoad handles them with a
  // word load plus a constant mask.
  // The old ZEXTLOAD re-legalization loop (AND(load,mask) → ZEXTLOAD → byte
  // load → AND(load,mask) → …) is broken at its source by shouldReduceLoadWidth
  // returning false, which stops DAGCombine from re-narrowing AND(load,mask)
  // back into a sub-word zextload.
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
  setOperationAction(ISD::FREM, MVT::f32, Expand);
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
  setOperationAction(ISD::FREM, MVT::f64, Expand);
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

  // Comparison operations
  // mcasm has no native setcc result instruction. Keep custom lowering for
  // standalone compare-to-bool values, but prefer CFG-based lowering for
  // select-like constructs to avoid introducing soft bitop libcalls.
  setOperationAction(ISD::SETCC, MVT::i32, Custom);

  // Control flow operations
  setOperationAction(ISD::BR_JT, MVT::Other, Expand);
  // BR_CC must be Custom so we can handle unsigned comparisons via MSB flip.
  setOperationAction(ISD::BR_CC, MVT::i32, Custom);
  // SELECT_CC stays Expand; with SETCC+SELECT both Custom, there is no cycle.
  setOperationAction(ISD::SELECT_CC, MVT::i32, Expand);
  // mcasm has no CMOV/select instruction. Lower i32 SELECT with custom
  // branchless arithmetic.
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
  setOperationAction(ISD::DYNAMIC_STACKALLOC, MVT::i32, Expand);
  setOperationAction(ISD::STACKSAVE, MVT::Other, Expand);
  setOperationAction(ISD::STACKRESTORE, MVT::Other, Expand);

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
          MFI.CreateFixedObject(VarArgsRegSaveSize, -VarArgsRegSaveSize, false);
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

  // Determine whether the callee is reachable by JMP/JMPD.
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

  // Libcalls / runtime symbols also become `extern` labels -> not JMP-able.
  if (isa<ExternalSymbolSDNode>(Callee))
    return false;

  // Indirect call through a register value (function pointer / label
  // reference): JMPD can target it.
  return true;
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

  // Decide whether this call can really be lowered as a mcasm tail call
  // (JMP/JMPD to the callee). If not, fall back to a normal CALL+RET.
  if (IsTailCall)
    IsTailCall = IsEligibleForTailCallOptimization(CLI, ArgLocs, CCInfo);

  // A tail call reuses the caller's incoming argument area for any outgoing
  // stack arguments (see below) and therefore emits no call-frame sequence.
  // Only a normal call brackets its stack arguments with CALLSEQ_START/END.
  if (!IsTailCall && NumBytes > 0) {
    Chain = DAG.getCALLSEQ_START(Chain, NumBytes, 0, dl);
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
        SDValue PtrOff = DAG.getIntPtrConstant(ByteOff, dl);
        PtrOff = DAG.getNode(ISD::ADD, dl, MVT::i32,
                             DAG.getRegister(Mcasm::rsp, MVT::i32), PtrOff);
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

  if (Glue.getNode())
    Ops.push_back(Glue);

  if (IsTailCall) {
    // Tail call: JMP directly to the callee, no return value handling needed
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

    // Materialize FrameIndex returns as an address expression.
    // Returning an alloca pointer can surface as a raw FrameIndex at this point;
    // CopyToReg expects a register/immediate value, not a frame index node.
    if (Val.getOpcode() == ISD::FrameIndex) {
      auto *FI = cast<FrameIndexSDNode>(Val);
      const auto *TFI = static_cast<const McasmFrameLowering *>(
          MF.getSubtarget().getFrameLowering());
      Register FrameReg;
      StackOffset Offset = TFI->getFrameIndexReference(MF, FI->getIndex(), FrameReg);
      SDValue Base = DAG.getRegister(FrameReg, MVT::i32);
      int64_t Off = Offset.getFixed();
      if (Off != 0)
        Val = DAG.getNode(ISD::ADD, dl, MVT::i32, Base,
                          DAG.getConstant(Off, dl, MVT::i32));
      else
        Val = Base;
    }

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
  case McasmISD::Wrapper:         return "McasmISD::Wrapper";
  case McasmISD::WrapperPIC:      return "McasmISD::WrapperPIC";
  case McasmISD::FunctionWrapper: return "McasmISD::FunctionWrapper";
  case McasmISD::LOOKUP_AND:
    return "McasmISD::LOOKUP_AND";
  case McasmISD::FLOOR_DIV:
    return "McasmISD::FLOOR_DIV";
  case McasmISD::FLOOR_REM:
    return "McasmISD::FLOOR_REM";
  case McasmISD::SETCC_DIA:       return "McasmISD::SETCC_DIA";
  }
}

SDValue McasmTargetLowering::lowerByteSemanticLoad(SDValue Op,
                                                   SelectionDAG &DAG) const {
  auto *LD = cast<LoadSDNode>(Op);
  SDLoc DL(Op);
  MVT VT = Op.getSimpleValueType();
  MVT MemVT = LD->getMemoryVT().getSimpleVT();

  if (VT != MVT::i32 || LD->getExtensionType() == ISD::NON_EXTLOAD)
    return SDValue();

  if (MemVT != MVT::i1 && MemVT != MVT::i8 && MemVT != MVT::i16)
    return SDValue();

  EVT PtrVT = LD->getBasePtr().getValueType();
  SDValue BasePtr = LD->getBasePtr();
  SDValue WordPtr = lowerPointerToWordAddress(BasePtr, DL, DAG);
  SDValue Lane = lowerPointerByteLane(BasePtr, DL, DAG);
  SDValue WideLoad = DAG.getLoad(
      MVT::i32, DL, LD->getChain(), WordPtr, LD->getPointerInfo(), Align(4),
      LD->getMemOperand()->getFlags(), LD->getAAInfo(), LD->getRanges());
  SDValue Value = WideLoad;

  if (MemVT == MVT::i1) {
    if (LD->getExtensionType() != ISD::EXTLOAD)
      Value = DAG.getNode(ISD::AND, DL, MVT::i32, Value,
                          DAG.getConstant(1, DL, MVT::i32));
    if (LD->getExtensionType() == ISD::SEXTLOAD)
      Value = DAG.getNode(ISD::SUB, DL, MVT::i32,
                          DAG.getConstant(0, DL, MVT::i32), Value);
    SDValue Ops[] = {Value, WideLoad.getValue(1)};
    return DAG.getMergeValues(Ops, DL);
  }

  if (MemVT == MVT::i8) {
    SDValue ShiftAmt = lowerPointerBitShiftAmount(Lane, DL, DAG);
    if (PtrVT != MVT::i32)
      ShiftAmt = DAG.getNode(ISD::TRUNCATE, DL, MVT::i32, ShiftAmt);
    Value = DAG.getNode(ISD::SRL, DL, MVT::i32, Value, ShiftAmt);
    Value = DAG.getNode(ISD::AND, DL, MVT::i32, Value,
                        DAG.getConstant(0xFF, DL, MVT::i32));
    if (LD->getExtensionType() == ISD::SEXTLOAD) {
      SDValue Amt = DAG.getConstant(24, DL, MVT::i32);
      Value = DAG.getNode(ISD::SRA, DL, MVT::i32,
                          DAG.getNode(ISD::SHL, DL, MVT::i32, Value, Amt),
                          Amt);
    }
    SDValue Ops[] = {Value, WideLoad.getValue(1)};
    return DAG.getMergeValues(Ops, DL);
  }

  SDValue ShiftAmt = lowerPointerBitShiftAmount(Lane, DL, DAG);
  if (PtrVT != MVT::i32)
    ShiftAmt = DAG.getNode(ISD::TRUNCATE, DL, MVT::i32, ShiftAmt);
  bool SingleWordHalfword = LD->getAlign() >= Align(2);
  if (const auto *LaneC = dyn_cast<ConstantSDNode>(Lane))
    SingleWordHalfword = SingleWordHalfword || LaneC->getZExtValue() != 3;
  if (SingleWordHalfword) {
    Value = DAG.getNode(ISD::SRL, DL, MVT::i32, Value, ShiftAmt);
    Value = DAG.getNode(ISD::AND, DL, MVT::i32, Value,
                        DAG.getConstant(0xFFFF, DL, MVT::i32));
    if (LD->getExtensionType() == ISD::SEXTLOAD) {
      SDValue Amt = DAG.getConstant(16, DL, MVT::i32);
      Value = DAG.getNode(ISD::SRA, DL, MVT::i32,
                          DAG.getNode(ISD::SHL, DL, MVT::i32, Value, Amt),
                          Amt);
    }
    SDValue Ops[] = {Value, WideLoad.getValue(1)};
    return DAG.getMergeValues(Ops, DL);
  }

  SDValue LowByte = DAG.getNode(ISD::SRL, DL, MVT::i32, Value, ShiftAmt);
  LowByte = DAG.getNode(ISD::AND, DL, MVT::i32, LowByte,
                        DAG.getConstant(0xFF, DL, MVT::i32));

  SDValue NextPtr =
      DAG.getNode(ISD::ADD, DL, PtrVT, BasePtr, DAG.getConstant(1, DL, PtrVT));
  SDValue NextWordPtr = lowerPointerToWordAddress(NextPtr, DL, DAG);
  SDValue NextLane = lowerPointerByteLane(NextPtr, DL, DAG);
  SDValue NextLoad =
      DAG.getLoad(MVT::i32, DL, WideLoad.getValue(1), NextWordPtr,
                  MachinePointerInfo(), Align(4),
                  LD->getMemOperand()->getFlags(), LD->getAAInfo(),
                  LD->getRanges());
  SDValue NextShiftAmt = lowerPointerBitShiftAmount(NextLane, DL, DAG);
  if (PtrVT != MVT::i32)
    NextShiftAmt = DAG.getNode(ISD::TRUNCATE, DL, MVT::i32, NextShiftAmt);
  SDValue HighByte =
      DAG.getNode(ISD::SRL, DL, MVT::i32, NextLoad, NextShiftAmt);
  HighByte = DAG.getNode(ISD::AND, DL, MVT::i32, HighByte,
                         DAG.getConstant(0xFF, DL, MVT::i32));
  Value = DAG.getNode(ISD::OR, DL, MVT::i32, LowByte,
                      DAG.getNode(ISD::SHL, DL, MVT::i32, HighByte,
                                  DAG.getConstant(8, DL, MVT::i32)));
  if (LD->getExtensionType() == ISD::SEXTLOAD) {
    SDValue Amt = DAG.getConstant(16, DL, MVT::i32);
    Value = DAG.getNode(ISD::SRA, DL, MVT::i32,
                        DAG.getNode(ISD::SHL, DL, MVT::i32, Value, Amt), Amt);
  }
  SDValue Ops[] = {Value, NextLoad.getValue(1)};
  return DAG.getMergeValues(Ops, DL);
}

SDValue McasmTargetLowering::lowerByteSemanticStore(SDValue Op,
                                                    SelectionDAG &DAG) const {
  auto *ST = cast<StoreSDNode>(Op);
  SDLoc DL(Op);
  MVT MemVT = ST->getMemoryVT().getSimpleVT();
  SDValue Value = ST->getValue();
  MVT ValVT = Value.getSimpleValueType();

  if (ValVT.bitsGT(MVT::i32))
    Value = DAG.getNode(ISD::TRUNCATE, DL, MVT::i32, Value);
  else if (ValVT != MVT::i32)
    Value = DAG.getNode(ISD::ZERO_EXTEND, DL, MVT::i32, Value);

  EVT PtrVT = ST->getBasePtr().getValueType();
  SDValue BasePtr = ST->getBasePtr();
  SDValue WordPtr = lowerPointerToWordAddress(BasePtr, DL, DAG);

  if (!ST->isTruncatingStore())
    return SDValue();

  if (MemVT != MVT::i1 && MemVT != MVT::i8 && MemVT != MVT::i16)
    return SDValue();

  if (MemVT == MVT::i1) {
    Value = DAG.getNode(ISD::AND, DL, MVT::i32, Value,
                        DAG.getConstant(1, DL, MVT::i32));
    return DAG.getStore(ST->getChain(), DL, Value, WordPtr,
                        ST->getPointerInfo(), Align(4),
                        ST->getMemOperand()->getFlags(), ST->getAAInfo());
  }

  SDValue Lane = lowerPointerByteLane(BasePtr, DL, DAG);
  // The read-modify-write helper load must carry pure load semantics.  Reusing
  // the store's MMO flags (which include MOStore) would tag a MOV32rm load with
  // mayStore and trip the machine verifier ("Missing mayStore flag").
  SDValue OldWord =
      DAG.getLoad(MVT::i32, DL, ST->getChain(), WordPtr, ST->getPointerInfo(),
                  Align(4), MachineMemOperand::MOLoad, ST->getAAInfo());
  SDValue ShiftAmt = lowerPointerBitShiftAmount(Lane, DL, DAG);
  if (PtrVT != MVT::i32)
    ShiftAmt = DAG.getNode(ISD::TRUNCATE, DL, MVT::i32, ShiftAmt);

  if (MemVT == MVT::i8) {
    SDValue MaskShifted = DAG.getNode(
        ISD::SHL, DL, MVT::i32, DAG.getConstant(0xFF, DL, MVT::i32), ShiftAmt);
    SDValue Cleared = DAG.getNode(
        ISD::AND, DL, MVT::i32, OldWord,
        DAG.getNode(ISD::XOR, DL, MVT::i32, MaskShifted,
                    DAG.getConstant(-1, DL, MVT::i32)));
    SDValue Inserted =
        DAG.getNode(ISD::SHL, DL, MVT::i32,
                    DAG.getNode(ISD::AND, DL, MVT::i32, Value,
                                DAG.getConstant(0xFF, DL, MVT::i32)),
                    ShiftAmt);
    return DAG.getStore(OldWord.getValue(1), DL,
                        DAG.getNode(ISD::OR, DL, MVT::i32, Cleared, Inserted),
                        WordPtr, ST->getPointerInfo(), Align(4),
                        ST->getMemOperand()->getFlags(), ST->getAAInfo());
  }

  bool SingleWordHalfword = ST->getAlign() >= Align(2);
  if (const auto *LaneC = dyn_cast<ConstantSDNode>(Lane))
    SingleWordHalfword = SingleWordHalfword || LaneC->getZExtValue() != 3;
  if (SingleWordHalfword) {
    SDValue MaskShifted =
        DAG.getNode(ISD::SHL, DL, MVT::i32,
                    DAG.getConstant(0xFFFF, DL, MVT::i32), ShiftAmt);
    SDValue Cleared = DAG.getNode(
        ISD::AND, DL, MVT::i32, OldWord,
        DAG.getNode(ISD::XOR, DL, MVT::i32, MaskShifted,
                    DAG.getConstant(-1, DL, MVT::i32)));
    SDValue Inserted =
        DAG.getNode(ISD::SHL, DL, MVT::i32,
                    DAG.getNode(ISD::AND, DL, MVT::i32, Value,
                                DAG.getConstant(0xFFFF, DL, MVT::i32)),
                    ShiftAmt);
    return DAG.getStore(OldWord.getValue(1), DL,
                        DAG.getNode(ISD::OR, DL, MVT::i32, Cleared, Inserted),
                        WordPtr, ST->getPointerInfo(), Align(4),
                        ST->getMemOperand()->getFlags(), ST->getAAInfo());
  }

  SDValue LowByte = DAG.getNode(ISD::AND, DL, MVT::i32, Value,
                                DAG.getConstant(0xFF, DL, MVT::i32));
  SDValue HighByte = DAG.getNode(ISD::AND, DL, MVT::i32,
                                 DAG.getNode(ISD::SRL, DL, MVT::i32, Value,
                                             DAG.getConstant(8, DL, MVT::i32)),
                                 DAG.getConstant(0xFF, DL, MVT::i32));

  SDValue LowMaskShifted = DAG.getNode(
      ISD::SHL, DL, MVT::i32, DAG.getConstant(0xFF, DL, MVT::i32), ShiftAmt);
  SDValue LowCleared = DAG.getNode(
      ISD::AND, DL, MVT::i32, OldWord,
      DAG.getNode(ISD::XOR, DL, MVT::i32, LowMaskShifted,
                  DAG.getConstant(-1, DL, MVT::i32)));
  SDValue LowInserted =
      DAG.getNode(ISD::SHL, DL, MVT::i32, LowByte, ShiftAmt);
  SDValue FirstStoreValue =
      DAG.getNode(ISD::OR, DL, MVT::i32, LowCleared, LowInserted);
  SDValue FirstStore =
      DAG.getStore(OldWord.getValue(1), DL, FirstStoreValue, WordPtr,
                   ST->getPointerInfo(), Align(4),
                   ST->getMemOperand()->getFlags(), ST->getAAInfo());

  SDValue NextPtr =
      DAG.getNode(ISD::ADD, DL, PtrVT, BasePtr, DAG.getConstant(1, DL, PtrVT));
  SDValue NextWordPtr = lowerPointerToWordAddress(NextPtr, DL, DAG);
  SDValue NextLane = lowerPointerByteLane(NextPtr, DL, DAG);
  SDValue NextOld =
      DAG.getLoad(MVT::i32, DL, FirstStore, NextWordPtr, MachinePointerInfo(),
                  Align(4), MachineMemOperand::MOLoad, ST->getAAInfo());
  SDValue NextShiftAmt = lowerPointerBitShiftAmount(NextLane, DL, DAG);
  if (PtrVT != MVT::i32)
    NextShiftAmt = DAG.getNode(ISD::TRUNCATE, DL, MVT::i32, NextShiftAmt);
  SDValue NextMaskShifted = DAG.getNode(
      ISD::SHL, DL, MVT::i32, DAG.getConstant(0xFF, DL, MVT::i32), NextShiftAmt);
  SDValue NextCleared = DAG.getNode(
      ISD::AND, DL, MVT::i32, NextOld,
      DAG.getNode(ISD::XOR, DL, MVT::i32, NextMaskShifted,
                  DAG.getConstant(-1, DL, MVT::i32)));
  SDValue NextInserted =
      DAG.getNode(ISD::SHL, DL, MVT::i32, HighByte, NextShiftAmt);
  SDValue NextStoreValue =
      DAG.getNode(ISD::OR, DL, MVT::i32, NextCleared, NextInserted);
  return DAG.getStore(NextOld.getValue(1), DL, NextStoreValue, NextWordPtr,
                      MachinePointerInfo(), Align(4),
                      ST->getMemOperand()->getFlags(), ST->getAAInfo());
}

SDValue McasmTargetLowering::LowerOperation(SDValue Op, SelectionDAG &DAG) const {
  switch (Op.getOpcode()) {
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

  // Prefer scoreboard arithmetic and shared digit lookups at speed levels.
  case ISD::AND:
    if (Op.getValueType() == MVT::i32) {
      if (SDValue V = lowerI32AndOrXor(Op, DAG))
        return V;
      return LowerI32BitLibCall(Op, DAG, "__bit_and",
                                {Op.getOperand(0), Op.getOperand(1)});
    }
    break;
  case ISD::OR:
    if (Op.getValueType() == MVT::i32) {
      if (SDValue V = lowerI32AndOrXor(Op, DAG))
        return V;
      return LowerI32BitLibCall(Op, DAG, "__bit_or",
                                {Op.getOperand(0), Op.getOperand(1)});
    }
    break;
  case ISD::XOR:
    if (Op.getValueType() == MVT::i32) {
      if (SDValue V = lowerI32AndOrXor(Op, DAG))
        return V;
      SDValue LHS = Op.getOperand(0);
      SDValue RHS = Op.getOperand(1);
      if (auto *C = dyn_cast<ConstantSDNode>(RHS); C && C->isAllOnes())
        return LowerI32BitLibCall(Op, DAG, "__bit_not", {LHS});
      if (auto *C = dyn_cast<ConstantSDNode>(LHS); C && C->isAllOnes())
        return LowerI32BitLibCall(Op, DAG, "__bit_not", {RHS});
      return LowerI32BitLibCall(Op, DAG, "__bit_xor", {LHS, RHS});
    }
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
                                   DAG.getConstant(ArgBytes, DL, PtrVT));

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

  // Check if this is a function address
  // Functions require MOVD (more expensive, should be cached)
  // Data addresses use regular MOV
  bool isFunction = isa<Function>(GV);
  MCASM_DEBUG_LOG("DEBUG lowerGlobalAddress: GV=%s, isFunction=%d\n",
          GV->getName().str().c_str(), isFunction);

  SDValue BaseAddr;
  if (isFunction) {
    // Function address - use FunctionWrapper -> will match MOVD32ri
    MCASM_DEBUG_LOG("DEBUG: Using FunctionWrapper for %s\n", GV->getName().str().c_str());
    BaseAddr = DAG.getNode(McasmISD::FunctionWrapper, DL, Ty, TargetAddr);
  } else {
    // Data address - use regular Wrapper -> will match MOV32ri
    MCASM_DEBUG_LOG("DEBUG: Using Wrapper for %s\n", GV->getName().str().c_str());
    BaseAddr = DAG.getNode(McasmISD::Wrapper, DL, Ty, TargetAddr);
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
  // ADD is Legal (not Custom), avoiding libcalls in the branch path.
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
    return DAG.getNode(McasmISD::SETCC_DIA, DL, VT, L, R, DAG.getCondCode(CC));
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
  // discarded).  We use ADD (Legal) instead of XOR (Custom) to avoid emitting
  // a __bit_xor libcall for every comparison.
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

  // Emit SETCC_DIA(LHS, RHS, signed_CC): selected to SETCC32rri pseudo and
  // then expanded by EmitInstrWithCustomInserter into a conditional-jump
  // diamond.  Zero Custom bit-op libcalls are emitted.
  return DAG.getNode(McasmISD::SETCC_DIA, DL, MVT::i32,
                     LHS, RHS, DAG.getCondCode(CC));
}

// Lower SELECT to branchless arithmetic (mcasm has no CMOV instruction).
//
// Precondition: Cond is a boolean i32 value (0 = false, 1 = true).
// This holds because: (a) the condition comes from lowerSETCC which produces
// 0/1, and (b) i1 conditions are zero-extended to i32 during type legalization.
//
// result = FalseVal + Cond * (TrueVal - FalseVal), modulo 2^32.
SDValue McasmTargetLowering::lowerSELECT(SDValue Op, SelectionDAG &DAG) const {
  SDLoc DL(Op);
  SDValue Cond = Op.getOperand(0); // 0 or 1
  SDValue TrueVal = Op.getOperand(1);
  SDValue FalseVal = Op.getOperand(2);

  auto materializeFrameIndex = [&](SDValue V) -> SDValue {
    if (V.getOpcode() != ISD::FrameIndex)
      return V;
    return DAG.getNode(ISD::ADD, DL, MVT::i32, V,
                       DAG.getConstant(0, DL, MVT::i32));
  };

  auto selectI32 = [&](SDValue TV, SDValue FV) -> SDValue {
    TV = materializeFrameIndex(TV);
    FV = materializeFrameIndex(FV);
    SDValue Cond32 = Cond;
    if (Cond32.getValueType() != MVT::i32)
      Cond32 = DAG.getNode(ISD::ZERO_EXTEND, DL, MVT::i32, Cond32);

    SDValue Diff = DAG.getNode(ISD::SUB, DL, MVT::i32, TV, FV);
    SDValue Delta = DAG.getNode(ISD::MUL, DL, MVT::i32, Cond32, Diff);
    return DAG.getNode(ISD::ADD, DL, MVT::i32, FV, Delta);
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

  // Constant shifts of 32 or more are UB in IR; match the __bit_* routines:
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

// Keep the intersection visible to CSE, but postpone expansion until
// after register allocation. Scheduling the individual digits of several
// independent intersections together creates long, overlapping live ranges.
static SDValue buildLookupAnd(SelectionDAG &DAG, const SDLoc &DL, SDValue X,
                              SDValue Y, uint32_t Mask = UINT32_MAX) {
  KnownBits A = DAG.computeKnownBits(X), B = DAG.computeKnownBits(Y);
  Mask &= (~(A.Zero | B.Zero)).getZExtValue();
  if (!Mask)
    return DAG.getConstant(0, DL, MVT::i32);
  SDValue D = DAG.getTargetConstant(getMcasmAndDigits(Mask), DL, MVT::i32);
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
    if (!useMcasmLookup(DAG.getMachineFunction().getFunction(),
                        DAG.getOptLevel()))
      return SDValue();
    // SETCC_DIA produces exactly zero or one. The product is the AND.
    if (LHS.getOpcode() == McasmISD::SETCC_DIA &&
        RHS.getOpcode() == McasmISD::SETCC_DIA)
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
        U->getOpcode() != McasmISD::SETCC_DIA)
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
        return DAG.getNode(McasmISD::SETCC_DIA, DL, VT,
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
  // The combiner also visits target nodes such as unary address wrappers.
  // Only the registered binary ISD operations have the operand layout below.
  if (N->getOpcode() >= ISD::BUILTIN_OP_END || N->getNumOperands() != 2 ||
      N->getValueType(0) != MVT::i32)
    return SDValue();

  SelectionDAG &DAG = DCI.DAG;
  SDValue L = N->getOperand(0), R = N->getOperand(1);
  bool EnableLookup =
      useMcasmLookup(DAG.getMachineFunction().getFunction(), DAG.getOptLevel());
  if (EnableLookup) {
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
    if (EnableLookup && !isa<ConstantSDNode>(L) && !isa<ConstantSDNode>(R) &&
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
  // McasmISD::Wrapper(TargetGlobalAddress) and a symbol+offset becomes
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
    } else if (Opc == McasmISD::Wrapper || Opc == McasmISD::FunctionWrapper) {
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

SDValue McasmTargetLowering::LowerI32BitLibCall(SDValue Op, SelectionDAG &DAG,
                                                StringRef Name,
                                                ArrayRef<SDValue> ArgsIn) const {
  SDLoc DL(Op);
  assert(Op.getValueType() == MVT::i32 && "expected i32 bit-op libcall");

  Type *I32Ty = Type::getInt32Ty(*DAG.getContext());

  TargetLowering::ArgListTy Args;
  for (SDValue V : ArgsIn)
    Args.emplace_back(V, I32Ty);

  SDValue Callee = DAG.getExternalSymbol(Name.data(), getPointerTy(DAG.getDataLayout()));

  TargetLowering::CallLoweringInfo CLI(DAG);
  CLI.setDebugLoc(DL)
      .setChain(DAG.getEntryNode())
      .setLibCallee(CallingConv::C, I32Ty, Callee, std::move(Args));

  return LowerCallTo(CLI).first;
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

//===----------------------------------------------------------------------===//
// SETCC32rri pseudo expansion (EmitInstrWithCustomInserter)
//===----------------------------------------------------------------------===//
//
// Expands SETCC32rri into a conditional-jump diamond:
//
//   OrigBB:
//     jcc LHS, RHS, TrueBB   (condition holds)
//     [fall-through to FalseBB]
//   FalseBB:
//     FalseReg = MOV 0
//     [fall-through to DoneBB]
//   TrueBB:
//     TrueReg = MOV 1
//     [fall-through to DoneBB]
//   DoneBB:
//     Dst = PHI [FalseReg, FalseBB] [TrueReg, TrueBB]
//     [remainder of original BB]

static unsigned condCodeToJccOpcode(ISD::CondCode CC) {
  switch (CC) {
  default: llvm_unreachable("Unsupported CondCode in SETCC diamond");
  case ISD::SETLT:  return Mcasm::JL32rr;
  case ISD::SETLE:  return Mcasm::JLE32rr;
  case ISD::SETGT:  return Mcasm::JG32rr;
  case ISD::SETGE:  return Mcasm::JGE32rr;
  case ISD::SETEQ:  return Mcasm::JE32rr;
  case ISD::SETNE:  return Mcasm::JNE32rr;
  }
}

MachineBasicBlock *McasmTargetLowering::EmitInstrWithCustomInserter(
    MachineInstr &MI, MachineBasicBlock *BB) const {
  assert(MI.getOpcode() == Mcasm::SETCC32rri &&
         "EmitInstrWithCustomInserter: unexpected opcode");

  MachineFunction &MF = *BB->getParent();
  MachineRegisterInfo &MRI = MF.getRegInfo();
  const TargetInstrInfo &TII = *MF.getSubtarget().getInstrInfo();
  DebugLoc DL = MI.getDebugLoc();

  Register DstReg = MI.getOperand(0).getReg();
  Register LHSReg = MI.getOperand(1).getReg();
  Register RHSReg = MI.getOperand(2).getReg();
  ISD::CondCode CC = (ISD::CondCode)MI.getOperand(3).getImm();
  unsigned JccOpc = condCodeToJccOpcode(CC);

  MachineBasicBlock *OrigBB = BB;
  const BasicBlock *LLVMBB = OrigBB->getBasicBlock();
  const TargetRegisterClass *RC = MRI.getRegClass(DstReg);

  // Triangle CFG (only two new blocks, no explicit unconditional jump needed):
  //
  //   OrigBB:  TrueReg = 1; jcc LHS,RHS,DoneBB   (taken when cond holds)
  //            [fall-through to FalseBB]
  //   FalseBB: FalseReg = 0
  //            [fall-through to DoneBB]
  //   DoneBB:  Dst = PHI [TrueReg, OrigBB] [FalseReg, FalseBB]
  //            [remainder of original BB]
  //
  // Layout order OrigBB, FalseBB, DoneBB keeps every CFG edge consistent with a
  // physical fall-through (DoneBB sits right before OrigBB's old successor).
  MachineBasicBlock *FalseBB = MF.CreateMachineBasicBlock(LLVMBB);
  MachineBasicBlock *DoneBB  = MF.CreateMachineBasicBlock(LLVMBB);

  MachineFunction::iterator InsertPos = ++OrigBB->getIterator();
  MF.insert(InsertPos, FalseBB);
  MF.insert(InsertPos, DoneBB);

  // Move rest of OrigBB (after MI) and its outgoing edges into DoneBB.
  // transferSuccessorsAndUpdatePHIs (not transferSuccessors) rewrites PHIs in
  // the successor blocks so their incoming-block operand for the moved edges
  // refers to DoneBB instead of OrigBB.  Without it, a SETCC inside a loop
  // produces "PHI operand is not in the CFG" and crashes register allocation.
  DoneBB->splice(DoneBB->begin(), OrigBB,
                 std::next(MI.getIterator()), OrigBB->end());
  DoneBB->transferSuccessorsAndUpdatePHIs(OrigBB);

  // OrigBB: TrueReg = 1; jcc → DoneBB (taken when condition holds);
  //         fall-through → FalseBB
  Register TrueReg = MRI.createVirtualRegister(RC);
  BuildMI(OrigBB, DL, TII.get(Mcasm::MOV32ri), TrueReg).addImm(1);
  BuildMI(OrigBB, DL, TII.get(JccOpc))
      .addReg(LHSReg).addReg(RHSReg).addMBB(DoneBB);
  OrigBB->addSuccessor(FalseBB);
  OrigBB->addSuccessor(DoneBB);

  // FalseBB: FalseReg = 0; fall-through → DoneBB
  Register FalseReg = MRI.createVirtualRegister(RC);
  BuildMI(FalseBB, DL, TII.get(Mcasm::MOV32ri), FalseReg).addImm(0);
  FalseBB->addSuccessor(DoneBB);

  // DoneBB: PHI selects result (TrueReg if jcc taken, else FalseReg)
  BuildMI(*DoneBB, DoneBB->begin(), DL, TII.get(TargetOpcode::PHI), DstReg)
      .addReg(TrueReg).addMBB(OrigBB)
      .addReg(FalseReg).addMBB(FalseBB);

  MI.eraseFromParent();
  return DoneBB;
}

