//===-- McasmSubtarget.cpp - Mcasm Subtarget Information ------------------===//
//
// MCASM NOTE: Minimal implementation for mcasm backend.
// Most X86-specific features have been removed.
//
//===----------------------------------------------------------------------===//

#include "McasmSubtarget.h"
#include "TargetInfo/McasmDebug.h"
#include "Mcasm.h"
#include "McasmTargetMachine.h"
#include "MCTargetDesc/McasmBaseInfo.h"
#include "llvm/CodeGen/GlobalISel/CallLowering.h"
#include "llvm/CodeGen/GlobalISel/InstructionSelector.h"
#include "llvm/CodeGen/LibcallLoweringInfo.h"
#include "llvm/CodeGen/ScheduleDAGMutation.h"
#include "llvm/IR/GlobalValue.h"
#include "llvm/IR/RuntimeLibcalls.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/TargetParser/Triple.h"

using namespace llvm;

#define DEBUG_TYPE "subtarget"

#define GET_SUBTARGETINFO_TARGET_DESC
#define GET_SUBTARGETINFO_CTOR
#include "McasmGenSubtargetInfo.inc"

static cl::opt<bool>
McasmEarlyIfConv("mcasm-early-ifcvt", cl::Hidden,
               cl::desc("Enable early if-conversion on Mcasm"));

// Classify a blockaddress reference
unsigned char McasmSubtarget::classifyBlockAddressReference() const {
  return classifyLocalReference(nullptr);
}

// Classify a global variable reference
unsigned char
McasmSubtarget::classifyGlobalReference(const GlobalValue *GV) const {
  return classifyGlobalReference(GV, *GV->getParent());
}

unsigned char
McasmSubtarget::classifyLocalReference(const GlobalValue *GV) const {
  // MCASM NOTE: Simplified - always use direct references
  if (!isPositionIndependent())
    return McasmII::MO_NO_FLAG;
  
  // For PIC, use GOT
  if (isTargetELF())
    return McasmII::MO_GOTOFF;
  
  return McasmII::MO_NO_FLAG;
}

unsigned char
McasmSubtarget::classifyGlobalReference(const GlobalValue *GV, const Module &M) const {
  // MCASM NOTE: Simplified classification
  if (TM.shouldAssumeDSOLocal(GV))
    return classifyLocalReference(GV);
  
  // Non-local references use GOT
  return McasmII::MO_GOTPCREL;
}

unsigned char McasmSubtarget::classifyGlobalFunctionReference(
    const GlobalValue *GV, const Module &M) const {
  return classifyGlobalReference(GV, M);
}

unsigned char McasmSubtarget::classifyGlobalFunctionReference(
    const GlobalValue *GV) const {
  return classifyGlobalReference(GV);
}

bool McasmSubtarget::isLegalToCallImmediateAddr() const {
  // MCASM NOTE: mcasm is 32-bit, always allow immediate addresses
  return true;
}

void McasmSubtarget::initSubtargetFeatures(StringRef CPU, StringRef TuneCPU,
                                          StringRef FS) {
  MCASM_DEBUG_LOG("DEBUG: McasmSubtarget::initSubtargetFeatures called\n");
  MCASM_DEBUG_LOG("DEBUG:   CPU = %s, TuneCPU = %s, FS = %s\n",
          CPU.str().c_str(), TuneCPU.str().c_str(), FS.str().c_str());

  // MCASM NOTE: Simplified feature initialization
  std::string CPUName = std::string(CPU);
  if (CPUName.empty())
    CPUName = "generic";

  MCASM_DEBUG_LOG("DEBUG:   CPUName = %s\n", CPUName.c_str());

  std::string TuneCPUName = std::string(TuneCPU);
  if (TuneCPUName.empty())
    TuneCPUName = CPUName;

  MCASM_DEBUG_LOG("DEBUG:   TuneCPUName = %s\n", TuneCPUName.c_str());
  MCASM_DEBUG_LOG("DEBUG:   About to call ParseSubtargetFeatures...\n");

  ParseSubtargetFeatures(CPUName, TuneCPUName, FS);

  MCASM_DEBUG_LOG("DEBUG:   ParseSubtargetFeatures completed\n");
}

McasmSubtarget &McasmSubtarget::initializeSubtargetDependencies(StringRef CPU,
                                                            StringRef TuneCPU,
                                                            StringRef FS) {
  initSubtargetFeatures(CPU, TuneCPU, FS);
  return *this;
}

McasmSubtarget::McasmSubtarget(const Triple &TT, StringRef CPU, StringRef TuneCPU,
                           StringRef FS, const McasmTargetMachine &TM,
                           MaybeAlign StackAlignOverride,
                           unsigned, unsigned)  // Ignore vector width params
    : McasmGenSubtargetInfo(TT, CPU, TuneCPU, FS),
      PICStyle(PICStyles::Style::None), TM(TM), TargetTriple(TT),
      StackAlignOverride(StackAlignOverride),
      InstrInfo(initializeSubtargetDependencies(CPU, TuneCPU, FS)),
      TLInfo(TM, *this), FrameLowering(*this) {

  MCASM_DEBUG_LOG("DEBUG: McasmSubtarget constructor called\n");
  MCASM_DEBUG_LOG("DEBUG:   TT = %s\n", TT.str().c_str());
  MCASM_DEBUG_LOG("DEBUG:   CPU = %s\n", CPU.str().c_str());
  MCASM_DEBUG_LOG("DEBUG:   TuneCPU = %s\n", TuneCPU.str().c_str());
  MCASM_DEBUG_LOG("DEBUG:   FS = %s\n", FS.str().c_str());

  // CRITICAL FIX: TableGen generates incorrect default values for mode flags
  // Force correct values for mcasm (32-bit only)
  In64BitMode = false;  // mcasm is 32-bit only, NEVER 64-bit
  In32BitMode = true;   // mcasm is always 32-bit
  In16BitMode = false;  // mcasm is not 16-bit

  MCASM_DEBUG_LOG("DEBUG:   In64BitMode = %d, In32BitMode = %d, In16BitMode = %d\n",
          In64BitMode, In32BitMode, In16BitMode);

  // Determine the PICStyle based on the target selected
  if (!isPositionIndependent())
    setPICStyle(PICStyles::Style::None);
  else if (In64BitMode)  // Use In64BitMode instead of is64Bit()
    setPICStyle(PICStyles::Style::RIPRel);
  else if (isTargetCOFF())
    setPICStyle(PICStyles::Style::None);
  else if (isTargetDarwin())
    setPICStyle(PICStyles::Style::StubPIC);
  else if (isTargetELF())
    setPICStyle(PICStyles::Style::GOT);

  MCASM_DEBUG_LOG("DEBUG: McasmSubtarget constructor completed successfully\n");
  MCASM_DEBUG_LOG("DEBUG:   TLInfo = %p\n", (void*)&TLInfo);
  MCASM_DEBUG_LOG("DEBUG:   InstrInfo = %p\n", (void*)&InstrInfo);
  MCASM_DEBUG_LOG("DEBUG:   FrameLowering = %p\n", (void*)&FrameLowering);
}

McasmSubtarget::~McasmSubtarget() = default;

const CallLowering *McasmSubtarget::getCallLowering() const {
  return nullptr;  // GlobalISel not supported
}

InstructionSelector *McasmSubtarget::getInstructionSelector() const {
  return nullptr;  // GlobalISel not supported
}

const LegalizerInfo *McasmSubtarget::getLegalizerInfo() const {
  return nullptr;  // GlobalISel not supported
}

const RegisterBankInfo *McasmSubtarget::getRegBankInfo() const {
  return nullptr;  // GlobalISel not supported
}

bool McasmSubtarget::enableEarlyIfConversion() const {
  return false;
}

void McasmSubtarget::getPostRAMutations(
    std::vector<std::unique_ptr<ScheduleDAGMutation>> &Mutations) const {
  // MCASM NOTE: No macro fusion for mcasm
}

bool McasmSubtarget::isPositionIndependent() const {
  return TM.isPositionIndependent();
}

void McasmSubtarget::initLibcallLoweringInfo(LibcallLoweringInfo &Info) const {
  // -----------------------------------------------------------------------
  // Soft-float library calls for f32 (single-precision)
  // -----------------------------------------------------------------------
  Info.setLibcallImpl(RTLIB::ADD_F32, RTLIB::impl___addsf3);
  Info.setLibcallImpl(RTLIB::SUB_F32, RTLIB::impl___subsf3);
  Info.setLibcallImpl(RTLIB::MUL_F32, RTLIB::impl___mulsf3);
  Info.setLibcallImpl(RTLIB::DIV_F32, RTLIB::impl___divsf3);

  // Clang can emit intrinsics even for ordinary calls from <math.h>.
  // Both the software libc and the 26.3 runtime provide the same symbols.
  // Explicit FMA requires a single rounding. Ordinary fmuladd remains
  // eligible for separate operations, including the 26.3 compute path.
  Info.setLibcallImpl(RTLIB::FMA_F32, RTLIB::impl_fmaf);
  Info.setLibcallImpl(RTLIB::SQRT_F32, RTLIB::impl_sqrtf);
  Info.setLibcallImpl(RTLIB::SIN_F32, RTLIB::impl_sinf);
  Info.setLibcallImpl(RTLIB::COS_F32, RTLIB::impl_cosf);
  Info.setLibcallImpl(RTLIB::TAN_F32, RTLIB::impl_tanf);
  Info.setLibcallImpl(RTLIB::ASIN_F32, RTLIB::impl_asinf);
  Info.setLibcallImpl(RTLIB::ACOS_F32, RTLIB::impl_acosf);
  Info.setLibcallImpl(RTLIB::ATAN2_F32, RTLIB::impl_atan2f);
  Info.setLibcallImpl(RTLIB::POW_F32, RTLIB::impl_powf);
  Info.setLibcallImpl(RTLIB::EXP_F32, RTLIB::impl_expf);
  Info.setLibcallImpl(RTLIB::REM_F32, RTLIB::impl_fmodf);
  Info.setLibcallImpl(RTLIB::CEIL_F32, RTLIB::impl_ceilf);
  Info.setLibcallImpl(RTLIB::FLOOR_F32, RTLIB::impl_floorf);
  Info.setLibcallImpl(RTLIB::TRUNC_F32, RTLIB::impl_truncf);
  Info.setLibcallImpl(RTLIB::ROUND_F32, RTLIB::impl_roundf);
  Info.setLibcallImpl(RTLIB::LOG_F32, RTLIB::impl_logf);
  // minnum/maxnum select the numeric argument when one input is NaN.
  // The NaN-propagating minimum/maximum intrinsics need different helpers.
  Info.setLibcallImpl(RTLIB::FMIN_F32, RTLIB::impl_fminf);
  Info.setLibcallImpl(RTLIB::FMAX_F32, RTLIB::impl_fmaxf);

  // -----------------------------------------------------------------------
  // Soft-float library calls for f64 (double-precision)
  // -----------------------------------------------------------------------
  Info.setLibcallImpl(RTLIB::ADD_F64, RTLIB::impl___adddf3);
  Info.setLibcallImpl(RTLIB::SUB_F64, RTLIB::impl___subdf3);
  Info.setLibcallImpl(RTLIB::MUL_F64, RTLIB::impl___muldf3);
  Info.setLibcallImpl(RTLIB::DIV_F64, RTLIB::impl___divdf3);
  Info.setLibcallImpl(RTLIB::FMA_F64, RTLIB::impl_fma);
  Info.setLibcallImpl(RTLIB::SQRT_F64, RTLIB::impl_sqrt);
  Info.setLibcallImpl(RTLIB::SIN_F64, RTLIB::impl_sin);
  Info.setLibcallImpl(RTLIB::COS_F64, RTLIB::impl_cos);
  Info.setLibcallImpl(RTLIB::TAN_F64, RTLIB::impl_tan);
  Info.setLibcallImpl(RTLIB::POW_F64, RTLIB::impl_pow);
  Info.setLibcallImpl(RTLIB::EXP_F64, RTLIB::impl_exp);
  Info.setLibcallImpl(RTLIB::REM_F64, RTLIB::impl_fmod);
  Info.setLibcallImpl(RTLIB::CEIL_F64, RTLIB::impl_ceil);
  Info.setLibcallImpl(RTLIB::FLOOR_F64, RTLIB::impl_floor);
  Info.setLibcallImpl(RTLIB::TRUNC_F64, RTLIB::impl_trunc);
  Info.setLibcallImpl(RTLIB::ROUND_F64, RTLIB::impl_round);
  Info.setLibcallImpl(RTLIB::LOG_F64, RTLIB::impl_log);
  Info.setLibcallImpl(RTLIB::FMIN_F64, RTLIB::impl_fmin);
  Info.setLibcallImpl(RTLIB::FMAX_F64, RTLIB::impl_fmax);

  // -----------------------------------------------------------------------
  // Floating-point comparisons (f32)
  // -----------------------------------------------------------------------
  Info.setLibcallImpl(RTLIB::OEQ_F32, RTLIB::impl___eqsf2);
  Info.setLibcallImpl(RTLIB::OLT_F32, RTLIB::impl___ltsf2);
  Info.setLibcallImpl(RTLIB::OLE_F32, RTLIB::impl___lesf2);
  Info.setLibcallImpl(RTLIB::OGT_F32, RTLIB::impl___gtsf2);
  Info.setLibcallImpl(RTLIB::OGE_F32, RTLIB::impl___gesf2);
  Info.setLibcallImpl(RTLIB::UNE_F32, RTLIB::impl___nesf2);
  Info.setLibcallImpl(RTLIB::UO_F32, RTLIB::impl___unordsf2);

  // -----------------------------------------------------------------------
  // Floating-point comparisons (f64)
  // -----------------------------------------------------------------------
  Info.setLibcallImpl(RTLIB::OEQ_F64, RTLIB::impl___eqdf2);
  Info.setLibcallImpl(RTLIB::OLT_F64, RTLIB::impl___ltdf2);
  Info.setLibcallImpl(RTLIB::OLE_F64, RTLIB::impl___ledf2);
  Info.setLibcallImpl(RTLIB::OGT_F64, RTLIB::impl___gtdf2);
  Info.setLibcallImpl(RTLIB::OGE_F64, RTLIB::impl___gedf2);
  Info.setLibcallImpl(RTLIB::UNE_F64, RTLIB::impl___nedf2);
  Info.setLibcallImpl(RTLIB::UO_F64, RTLIB::impl___unorddf2);

  // -----------------------------------------------------------------------
  // FP type conversions
  // -----------------------------------------------------------------------
  Info.setLibcallImpl(RTLIB::FPEXT_F32_F64,   RTLIB::impl___extendsfdf2);
  Info.setLibcallImpl(RTLIB::FPROUND_F64_F32, RTLIB::impl___truncdfsf2);

  // -----------------------------------------------------------------------
  // FP to integer conversions
  // -----------------------------------------------------------------------
  Info.setLibcallImpl(RTLIB::FPTOSINT_F32_I32, RTLIB::impl___fixsfsi);
  Info.setLibcallImpl(RTLIB::FPTOSINT_F64_I32, RTLIB::impl___fixdfsi);
  Info.setLibcallImpl(RTLIB::FPTOUINT_F32_I32, RTLIB::impl___fixunssfsi);
  Info.setLibcallImpl(RTLIB::FPTOUINT_F64_I32, RTLIB::impl___fixunsdfsi);
  Info.setLibcallImpl(RTLIB::FPTOSINT_F32_I64, RTLIB::impl___fixsfdi);
  Info.setLibcallImpl(RTLIB::FPTOSINT_F64_I64, RTLIB::impl___fixdfdi);
  Info.setLibcallImpl(RTLIB::FPTOUINT_F32_I64, RTLIB::impl___fixunssfdi);
  Info.setLibcallImpl(RTLIB::FPTOUINT_F64_I64, RTLIB::impl___fixunsdfdi);

  // -----------------------------------------------------------------------
  // Integer to FP conversions
  // -----------------------------------------------------------------------
  Info.setLibcallImpl(RTLIB::SINTTOFP_I32_F32, RTLIB::impl___floatsisf);
  Info.setLibcallImpl(RTLIB::SINTTOFP_I32_F64, RTLIB::impl___floatsidf);
  Info.setLibcallImpl(RTLIB::UINTTOFP_I32_F32, RTLIB::impl___floatunsisf);
  Info.setLibcallImpl(RTLIB::UINTTOFP_I32_F64, RTLIB::impl___floatunsidf);
  Info.setLibcallImpl(RTLIB::SINTTOFP_I64_F32, RTLIB::impl___floatdisf);
  Info.setLibcallImpl(RTLIB::SINTTOFP_I64_F64, RTLIB::impl___floatdidf);
  Info.setLibcallImpl(RTLIB::UINTTOFP_I64_F32, RTLIB::impl___floatundisf);
  Info.setLibcallImpl(RTLIB::UINTTOFP_I64_F64, RTLIB::impl___floatundidf);

  // -----------------------------------------------------------------------
  // Integer division and remainder (needed by soft-float helpers)
  // -----------------------------------------------------------------------
  Info.setLibcallImpl(RTLIB::SDIV_I32, RTLIB::impl___divsi3);
  Info.setLibcallImpl(RTLIB::UDIV_I32, RTLIB::impl___udivsi3);
  Info.setLibcallImpl(RTLIB::SREM_I32, RTLIB::impl___modsi3);
  Info.setLibcallImpl(RTLIB::UREM_I32, RTLIB::impl___umodsi3);

  // -----------------------------------------------------------------------
  // Memory operations
  // -----------------------------------------------------------------------
  Info.setLibcallImpl(RTLIB::MEMCPY,   RTLIB::impl_memcpy);
  Info.setLibcallImpl(RTLIB::MEMMOVE,  RTLIB::impl_memmove);
  Info.setLibcallImpl(RTLIB::MEMSET,   RTLIB::impl_memset);

  // -----------------------------------------------------------------------
  // i64 arithmetic operations (needed for double-precision soft-float internals)
  // The double-precision functions use uint64_t internally; LLVM may need
  // to call these when it cannot inline 64-bit operations on this 32-bit target
  // -----------------------------------------------------------------------
  Info.setLibcallImpl(RTLIB::MUL_I64, RTLIB::impl___muldi3);
  Info.setLibcallImpl(RTLIB::SDIV_I64, RTLIB::impl___divdi3);
  Info.setLibcallImpl(RTLIB::UDIV_I64, RTLIB::impl___udivdi3);
  Info.setLibcallImpl(RTLIB::SREM_I64, RTLIB::impl___moddi3);
  Info.setLibcallImpl(RTLIB::UREM_I64, RTLIB::impl___umoddi3);
  Info.setLibcallImpl(RTLIB::SHL_I64, RTLIB::impl___ashldi3);
  Info.setLibcallImpl(RTLIB::SRL_I64, RTLIB::impl___lshrdi3);
  Info.setLibcallImpl(RTLIB::SRA_I64, RTLIB::impl___ashrdi3);
}

