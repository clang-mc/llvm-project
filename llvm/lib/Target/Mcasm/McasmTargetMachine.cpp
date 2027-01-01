//===-- McasmTargetMachine.cpp - Mcasm target and code generation pipeline -===//
//
//===----------------------------------------------------------------------===//

#include "McasmTargetMachine.h"
#include "TargetInfo/McasmDebug.h"
#include "MCTargetDesc/McasmMCTargetDesc.h"
#include "MCTargetDesc/McasmFilteredStream.h"
#include "TargetInfo/McasmTargetInfo.h"
#include "Mcasm.h"
#include "McasmCompute.h"
#include "McasmCallingConv.h"
#include "McasmSubtarget.h"
#include "McasmISelDAGToDAG.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Transforms/IPO/ArgumentPromotion.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
#include "llvm/Support/Error.h"
#include "llvm/TargetParser/McasmABI.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/CodeGen/GlobalISel/CallLowering.h"
#include "llvm/CodeGen/GlobalISel/InstructionSelector.h"
#include "llvm/CodeGen/GlobalISel/LegalizerInfo.h"
#include "llvm/CodeGen/RegisterBankInfo.h"
#include "llvm/CodeGen/MachineScheduler.h"
#include "llvm/MC/MCSubtargetInfo.h"
#include "llvm/MC/MCStreamer.h"
#include "llvm/MC/MCAsmInfo.h"
#include "llvm/MC/MCInstrInfo.h"
#include "llvm/MC/MCRegisterInfo.h"
#include "llvm/MC/MCInstPrinter.h"
#include "llvm/MC/MCCodeEmitter.h"
#include "llvm/MC/MCAsmBackend.h"
#include "llvm/Support/FormattedStream.h"
#include "llvm/Support/Errc.h"
#include "llvm/Support/MathExtras.h"
#include "McasmTargetObjectFile.h"
#include "McasmMachineFunctionInfo.h"
#include "llvm/CodeGen/TargetPassConfig.h"
#include "llvm/CodeGen/Passes.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Pass.h"
#include "llvm/Support/CodeGen.h"
#include "llvm/Target/TargetLoweringObjectFile.h"
#include "llvm/Target/TargetOptions.h"
#include "llvm/Analysis/TargetTransformInfo.h"
#include "llvm/Analysis/IVDescriptors.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Transforms/Scalar/EarlyCSE.h"
#include "llvm/Transforms/Scalar/LICM.h"
#include "llvm/Transforms/Scalar/SimpleLoopUnswitch.h"
#include "llvm/Transforms/Scalar/SimplifyCFG.h"
#include "llvm/CodeGen/BasicTTIImpl.h"
#include <optional>

using namespace llvm;

namespace {
// Target costs for the scalar, scoreboard-based runtime.
class McasmTTIImpl : public BasicTTIImplBase<McasmTTIImpl> {
  using TTI = TargetTransformInfo;
  using BaseT = BasicTTIImplBase<McasmTTIImpl>;
  friend BaseT;

  const McasmSubtarget *ST;
  const McasmTargetLowering *TLI;
  bool Specialize;
  bool VectorDots;
  unsigned ArgLimit;

  static bool isArgWord(Type *Ty) {
    return Ty->isPointerTy() || Ty->isFloatTy() ||
           (Ty->isIntegerTy() && Ty->getIntegerBitWidth() <= 32);
  }

  // ArgumentPromotion counts IR arguments, including explicit sret. Each
  // existing wide scalar occupies one extra word of the register bank. Do
  // not guess how aggregates or implicit return buffers will be lowered.
  static unsigned getArgLimit(const Function &F) {
    auto *Ret = F.getReturnType();
    if (!Ret->isVoidTy() && !isArgWord(Ret) && !Ret->isDoubleTy() &&
        !Ret->isIntegerTy(64))
      return 0;
    unsigned Limit = getMcasmNumArgRegs();
    for (const Argument &A : F.args()) {
      auto *Ty = A.getType();
      if (isArgWord(Ty))
        continue;
      if (!Limit || (!Ty->isIntegerTy(64) && !Ty->isDoubleTy()))
        return 0;
      --Limit;
    }
    return Limit;
  }

  // A shared helper has a fixed argument/result cost plus approximately
  // fourteen scoreboard and macro commands per active base-16 digit.
  unsigned lookupCost(uint32_t Mask) const {
    unsigned Digits = Specialize ? llvm::popcount(getMcasmAndDigits(Mask)) : 8;
    if (Digits == 1)
      return (Mask & 15) ? 12 : 18;
    return 6 + 14 * Digits;
  }

  const McasmSubtarget *getST() const { return ST; }
  const McasmTargetLowering *getTLI() const { return TLI; }

public:
  explicit McasmTTIImpl(const McasmTargetMachine *TM, const Function &F)
      : BaseT(TM, F.getDataLayout()), ST(TM->getSubtargetImpl(F)),
        TLI(ST->getTargetLowering()),
        Specialize(specializeMcasmLookups(F, TM->getOptLevel())),
        VectorDots(useMcasmConstMatrix() &&
                   TM->getOptLevel() >= CodeGenOptLevel::Default &&
                   !F.hasOptNone() && !F.hasOptSize()),
        ArgLimit(getArgLimit(F)) {}

  // SimplifyCFG may speculate one expensive operation to expose more IR
  // optimizations. Price scalar floating-point arithmetic at least as high
  // as a libcall for that decision. The native path still has guards and an
  // ABI boundary. Bitcasts, sign changes and plain selects are cheap.
  InstructionCost getInstructionCost(const User *U,
                                     ArrayRef<const Value *> Args,
                                     TTI::TargetCostKind Kind) const override {
    InstructionCost Cost = BaseT::getInstructionCost(U, Args, Kind);
    const auto *I = dyn_cast<Instruction>(U);
    if (VectorDots &&
        (Kind == TTI::TCK_CodeSize || Kind == TTI::TCK_SizeAndLatency))
      if (auto *II = dyn_cast<IntrinsicInst>(U); II && isMcasmComputeDot(II))
        return 3;
    if (Kind != TTI::TCK_SizeAndLatency || !I || Cost >= TTI::TCC_Expensive)
      return Cost;

    auto IsFP = [](Type *Ty) { return Ty->isFloatTy() || Ty->isDoubleTy(); };
    if ((I->isBinaryOp() || isa<FCmpInst>(I)) &&
        IsFP(I->getOperand(0)->getType()))
      return TTI::TCC_Expensive;
    if (isa<CastInst>(I) && !isa<BitCastInst>(I) &&
        (IsFP(I->getType()) || IsFP(I->getOperand(0)->getType())))
      return TTI::TCC_Expensive;
    if (auto *II = dyn_cast<IntrinsicInst>(I); II && IsFP(II->getType())) {
      switch (II->getIntrinsicID()) {
      case Intrinsic::fma:
      case Intrinsic::fmuladd:
      case Intrinsic::sqrt:
      case Intrinsic::sin:
      case Intrinsic::cos:
      case Intrinsic::pow:
      case Intrinsic::exp:
      case Intrinsic::log:
      case Intrinsic::floor:
      case Intrinsic::ceil:
      case Intrinsic::trunc:
      case Intrinsic::round:
      case Intrinsic::minnum:
      case Intrinsic::maxnum:
        return TTI::TCC_Expensive;
      }
    }
    return Cost;
  }

  unsigned getMaxNumArgs() const override { return ArgLimit; }

  bool areTypesABICompatible(const Function *Caller, const Function *Callee,
                             ArrayRef<Type *> Types) const override {
    // Charge each *new* field one word. A promoted i64 would otherwise be
    // counted once by ArgumentPromotion but occupy a pair of registers.
    return llvm::all_of(Types, isArgWord) &&
           BaseT::areTypesABICompatible(Caller, Callee, Types);
  }

  // 256 caller-clobbered score slots. Model eight 32-lane input vectors.
  // Only a reduction consumes them directly. Widening an unrelated group
  // of stores through SLP would have to scalarize it again.
  unsigned getNumberOfRegisters(unsigned ClassID) const override {
    if (ClassID == getRegisterClassForType(/*Vector=*/true))
      return VectorDots ? McasmVectorSlots / McasmVectorLanes : 0;
    return Mcasm::GR32_NOSPRegClass.getNumRegs();
  }

  TypeSize getRegisterBitWidth(TTI::RegisterKind K) const override {
    if (VectorDots && K == TTI::RGK_FixedWidthVector)
      return TypeSize::getFixed(32 * McasmVectorLanes);
    return BaseT::getRegisterBitWidth(K);
  }
  unsigned getNumberOfParts(Type *T) const override {
    if (VectorDots && isa<FixedVectorType>(T) &&
        T->getScalarType()->isIntegerTy(32))
      return divideCeil(cast<FixedVectorType>(T)->getNumElements(),
                        McasmVectorLanes);
    return BaseT::getNumberOfParts(T);
  }
  bool preferInLoopReduction(RecurKind K, Type *T) const override {
    return VectorDots && K == RecurKind::Add && T->isIntegerTy(32);
  }
  unsigned getMaximumVF(unsigned Width, unsigned Opcode) const override {
    return VectorDots ? 1 : BaseT::getMaximumVF(Width, Opcode);
  }

  InstructionCost
  getMulAccReductionCost(bool U, unsigned Op, Type *Dst, VectorType *Ty,
                         TTI::TargetCostKind Kind) const override {
    if (VectorDots && Op == Instruction::Add && Dst->isIntegerTy(32) &&
        isa<FixedVectorType>(Ty) && Ty->getElementType() == Dst)
      return 3 * getNumberOfParts(Ty);
    return BaseT::getMulAccReductionCost(U, Op, Dst, Ty, Kind);
  }

  InstructionCost
  getMemoryOpCost(unsigned Op, Type *T, Align A, unsigned AS,
                  TTI::TargetCostKind Kind,
                  TTI::OperandValueInfo Info = {TTI::OK_AnyValue, TTI::OP_None},
                  const Instruction *I = nullptr) const override {
    if (VectorDots && T->isVectorTy() && I) {
      auto *Load = dyn_cast<LoadInst>(I);
      auto *VT = dyn_cast<FixedVectorType>(T);
      if (!Load || !VT || AS || !Load->isSimple() || A < Align(4) ||
          !VT->getElementType()->isIntegerTy(32) ||
          VT->getNumElements() < McasmMinDotWidth)
        return Kind == TTI::TCK_RecipThroughput
                   ? InstructionCost::getInvalid()
                   : BaseT::getMemoryOpCost(Op, T, A, AS, Kind, Info, I);
      // A table load folds into the provider. Its partner still has to
      // stage every lane. No general SIMD load/store instruction exists.
      switch (getMcasmDotOperand(*Load)) {
      case McasmDotOperand::Table:
        return 0;
      case McasmDotOperand::Input:
        return VT->getNumElements();
      case McasmDotOperand::None:
        break;
      }
      if (Kind == TTI::TCK_RecipThroughput)
        return InstructionCost::getInvalid();
    }
    return BaseT::getMemoryOpCost(Op, T, A, AS, Kind, Info, I);
  }

  void getUnrollingPreferences(Loop *L, ScalarEvolution &SE,
                               TTI::UnrollingPreferences &UP,
                               OptimizationRemarkEmitter *ORE) const override {
    BaseT::getUnrollingPreferences(L, SE, UP, ORE);
    if (!VectorDots || !L->isInnermost())
      return;
    for (auto *BB : L->blocks())
      for (const Instruction &I : *BB) {
        // Give LoopVectorize the first chance at constant multiply-adds.
        // Full unrolling before LV would leave only disjoint scalar ops.
        if (auto *Load = dyn_cast<LoadInst>(&I);
            Load && Load->getType()->isIntegerTy(32) &&
            getMcasmDotOperand(*Load) == McasmDotOperand::Table) {
          unsigned Count = SE.getSmallConstantTripCount(L);
          if (Count && Count % McasmMinDotWidth == 0)
            UP.FullUnrollMaxCount = McasmMinDotWidth - 1;
          return;
        }
        // Once vectorized, a complete bank of inputs can be hoisted and
        // shared. Budget for the staged lanes plus control and reduction.
        if (auto *II = dyn_cast<IntrinsicInst>(&I);
            II && isMcasmComputeDot(II)) {
          constexpr unsigned Groups = McasmVectorSlots / McasmVectorLanes;
          UP.Threshold =
              std::max(UP.Threshold, Groups * (McasmVectorLanes + 12));
          return;
        }
      }
  }

  // Keep dot products intact until their target-specific legalization.
  bool shouldExpandReduction(const IntrinsicInst *II) const override {
    return !isMcasmComputeDot(II) && BaseT::shouldExpandReduction(II);
  }

  InstructionCost getArithmeticInstrCost(
      unsigned Opcode, Type *Ty, TTI::TargetCostKind CostKind,
      TTI::OperandValueInfo Opd1Info = {TTI::OK_AnyValue, TTI::OP_None},
      TTI::OperandValueInfo Opd2Info = {TTI::OK_AnyValue, TTI::OP_None},
      ArrayRef<const Value *> Args = {},
      const Instruction *CxtI = nullptr) const override {
    // Estimate executed scoreboard operations. Keep code size estimates
    // separate: the body of a shared runtime helper is emitted only once.
    if (CostKind == TTI::TCK_RecipThroughput || CostKind == TTI::TCK_Latency) {
      if (Ty->isIntegerTy(64)) {
        switch (Opcode) {
        case Instruction::Mul:
          return 32;
        case Instruction::Add:
        case Instruction::Sub:
          return 10;
        case Instruction::Shl:
        case Instruction::LShr:
        case Instruction::AShr:
          return Opd2Info.isConstant() ? 6 : 54;
        default:
          break;
        }
      }
      if (Ty->isIntegerTy(32)) {
        switch (Opcode) {
        case Instruction::And:
        case Instruction::Or:
        case Instruction::Xor:
          if (Opd1Info.isConstant() || Opd2Info.isConstant()) {
            for (const Value *V : Args) {
              auto *C = dyn_cast<ConstantInt>(V);
              if (!C || !C->getType()->isIntegerTy(32))
                continue;
              if ((Opcode == Instruction::And && C->getValue().isMask()) ||
                  (Opcode == Instruction::Xor && C->isMinValue(true)))
                return 1;
              uint32_t Mask = C->getZExtValue();
              if (llvm::popcount(Mask & ~(Mask << 1)) > 4)
                return lookupCost(Mask);
            }
            return 5;
          }
          if (auto *BO = dyn_cast_or_null<BinaryOperator>(CxtI)) {
            if (BO->getOpcode() == Opcode && BO->getType() == Ty &&
                BO->getParent() && BO->getFunction() && BO->getModule()) {
              uint32_t Common = getMcasmBitOverlap(*BO);
              if (Opcode == Instruction::Xor)
                Common &= 0x7fffffff;
              unsigned Bits = llvm::popcount(Common);
              if (!Bits)
                return 1;
              if (Bits == 1 || (useMcasmBitProducts(Common, Specialize) &&
                                !BO->getFunction()->hasOptSize()))
                return 8 * Bits;
              return lookupCost(Common);
            }
          }
          return lookupCost(UINT32_MAX);
        case Instruction::Shl:
        case Instruction::AShr:
          return Opd2Info.isConstant() ? 1 : 32;
        case Instruction::LShr:
          return Opd2Info.isConstant() ? 4 : 40;
        case Instruction::UDiv:
        case Instruction::URem:
          return Opd2Info.isConstant() ? 16 : 24;
        case Instruction::SDiv:
        case Instruction::SRem:
          return Opd2Info.isConstant() ? 6 : 10;
        default:
          break;
        }
      }
    }
    return BaseT::getArithmeticInstrCost(Opcode, Ty, CostKind, Opd1Info,
                                         Opd2Info, Args, CxtI);
  }
};
} // end anonymous namespace

// MCASM NOTE: Minimal target initialization - only 32-bit target
extern "C" LLVM_C_ABI void LLVMInitializeMcasmTarget() {
  MCASM_DEBUG_LOG("DEBUG: LLVMInitializeMcasmTarget called\n");
  RegisterTargetMachine<McasmTargetMachine> X(getTheMcasm_32Target());
  MCASM_DEBUG_LOG("DEBUG: RegisterTargetMachine completed\n");
}

static void debugLog(const char *msg) {
  MCASM_DEBUG_LOG("DEBUG: %s\n", msg);
}

static std::unique_ptr<TargetLoweringObjectFile> createTLOF(const Triple &TT) {
  debugLog("createTLOF called");
  // Use custom McasmTargetObjectFile for symbol name formatting
  return std::make_unique<McasmTargetObjectFile>();
}

McasmTargetMachine::McasmTargetMachine(const Target &T, const Triple &TT,
                                       StringRef CPU, StringRef FS,
                                       const TargetOptions &Options,
                                       std::optional<Reloc::Model> RM,
                                       std::optional<CodeModel::Model> CM,
                                       CodeGenOptLevel OL, bool JIT)
    : CodeGenTargetMachineImpl(T,
                               llvm::McasmABI::DataLayout,
                               TT, CPU, FS, Options,
                               RM.value_or(Reloc::Static),
                               CM.value_or(CodeModel::Small), OL),
      TLOF(createTLOF(getTargetTriple())), IsJIT(JIT) {
  debugLog("McasmTargetMachine constructor body entered");

  // Mcasm uses SelectionDAG exclusively. FastISel is not supported.
  setFastISel(false);
  setO0WantsFastISel(false);

  // mcasm doesn't need .addrsig or .file directives
  this->Options.EmitAddrsig = false;

  debugLog("About to call initAsmInfo()");
  initAsmInfo();
  debugLog("initAsmInfo() completed");
}

McasmTargetMachine::~McasmTargetMachine() = default;

// Get or create subtarget for the given function
const McasmSubtarget *McasmTargetMachine::getSubtargetImpl(const Function &F) const {
  MCASM_DEBUG_LOG("DEBUG: McasmTargetMachine::getSubtargetImpl called for function '%s'\n",
          F.getName().str().c_str());

  Attribute CPUAttr = F.getFnAttribute("target-cpu");
  Attribute TuneAttr = F.getFnAttribute("tune-cpu");
  Attribute FSAttr = F.getFnAttribute("target-features");

  StringRef CPU =
      CPUAttr.isValid() ? CPUAttr.getValueAsString() : (StringRef)getTargetCPU();
  StringRef TuneCPU = TuneAttr.isValid() ? TuneAttr.getValueAsString() : (StringRef)CPU;
  StringRef FS =
      FSAttr.isValid() ? FSAttr.getValueAsString() : (StringRef)getTargetFeatureString();

  MCASM_DEBUG_LOG("DEBUG:   CPU = '%s', TuneCPU = '%s', FS = '%s'\n",
          CPU.str().c_str(), TuneCPU.str().c_str(), FS.str().c_str());

  SmallString<512> Key;
  Key.reserve(CPU.size() + TuneCPU.size() + FS.size());
  Key += CPU;
  Key += TuneCPU;
  Key += FS;

  auto &I = SubtargetMap[Key];
  if (!I) {
    MCASM_DEBUG_LOG("DEBUG:   Creating new McasmSubtarget\n");
    I = std::make_unique<McasmSubtarget>(TargetTriple, CPU, TuneCPU, FS, *this,
                                         MaybeAlign(), 0, 0);
    MCASM_DEBUG_LOG("DEBUG:   McasmSubtarget created at %p\n", (void*)I.get());
  } else {
    MCASM_DEBUG_LOG("DEBUG:   Using cached McasmSubtarget at %p\n", (void*)I.get());
  }
  return I.get();
}

void McasmTargetMachine::reset() {
  // Stub
}

TargetTransformInfo McasmTargetMachine::getTargetTransformInfo(const Function &F) const {
  return TargetTransformInfo(std::make_unique<McasmTTIImpl>(this, F));
}

MachineFunctionInfo *McasmTargetMachine::createMachineFunctionInfo(
    BumpPtrAllocator &Allocator, const Function &F,
    const TargetSubtargetInfo *STI) const {
  return McasmMachineFunctionInfo::create<McasmMachineFunctionInfo>(Allocator,
                                                                     F, STI);
}

yaml::MachineFunctionInfo *McasmTargetMachine::createDefaultFuncInfoYAML() const {
  return nullptr;
}

yaml::MachineFunctionInfo *McasmTargetMachine::convertFuncInfoToYAML(
    const MachineFunction &) const {
  return nullptr;
}

bool McasmTargetMachine::parseMachineFunctionInfo(
    const yaml::MachineFunctionInfo &, PerFunctionMIParsingState &,
    SMDiagnostic &, SMRange &) const {
  return false;
}

bool McasmTargetMachine::isNoopAddrSpaceCast(unsigned, unsigned) const {
  return false;
}

ScheduleDAGInstrs *McasmTargetMachine::createMachineScheduler(
    MachineSchedContext *) const {
  return nullptr;
}

ScheduleDAGInstrs *McasmTargetMachine::createPostMachineScheduler(
    MachineSchedContext *) const {
  return nullptr;
}

namespace {
// A shared return PHI can tie the entry's result to a callee-saved register
// that is live across the entire loop. Pre-RA tail duplication intentionally
// skips returns. Let the entry edge return its own value instead, before
// coalescing commits to that register. LLVM still owns frame placement.
class McasmPrepareReturns final : public FunctionPass {
  static char ID;

public:
  McasmPrepareReturns() : FunctionPass(ID) {}
  StringRef getPassName() const override { return "Mcasm prepare early returns"; }
  bool runOnFunction(Function &F) override {
    if (skipFunction(F) || F.hasOptSize())
      return false;
    auto *Entry = &F.getEntryBlock();
    auto *Br = dyn_cast<BranchInst>(Entry->getTerminator());
    if (!Br || !Br->isConditional() ||
        Br->getSuccessor(0) == Br->getSuccessor(1))
      return false;
    for (BasicBlock *Exit : successors(Entry)) {
      auto *Ret = dyn_cast<ReturnInst>(Exit->getTerminator());
      if (!Ret || Exit->getFirstNonPHIOrDbg() != Ret->getIterator() ||
          Exit->getSinglePredecessor())
        continue;
      auto *Phi = dyn_cast_or_null<PHINode>(Ret->getReturnValue());
      if (!Phi || Phi->getParent() != Exit || !Phi->hasOneUse())
        continue;
      BasicBlock *Early = SplitEdge(Entry, Exit);
      FoldReturnIntoUncondBranch(Ret, Exit, Early);
      return true;
    }
    return false;
  }
};
char McasmPrepareReturns::ID = 0;

class McasmPassConfig : public TargetPassConfig {
public:
  McasmPassConfig(McasmTargetMachine &TM, PassManagerBase &PM)
    : TargetPassConfig(TM, PM) {
    MCASM_DEBUG_LOG("DEBUG: McasmPassConfig constructor\n");
  }

  McasmTargetMachine &getMcasmTargetMachine() const {
    return getTM<McasmTargetMachine>();
  }

  bool addInstSelector() override {
    MCASM_DEBUG_LOG("DEBUG: McasmPassConfig::addInstSelector called\n");
    // Add the instruction selector pass
    addPass(createMcasmISelDag(getMcasmTargetMachine(), getOptLevel()));
    MCASM_DEBUG_LOG("DEBUG: McasmPassConfig::addInstSelector completed\n");
    return false;  // false means we handled it
  }

  void addIRPasses() override {
    MCASM_DEBUG_LOG("DEBUG: McasmPassConfig::addIRPasses called\n");

    // Call base class to add standard IR passes
    TargetPassConfig::addIRPasses();

    // Preserve dense bit operations for digit selection at speed levels.
    addPass(createMcasmLowerBitOpsPass(getOptLevel()));

    MCASM_DEBUG_LOG("DEBUG: McasmPassConfig::addIRPasses completed\n");
  }

  bool addPreISel() override {
    // Finish IR changes before the generic stack protector and verifier.
    addPass(createMcasmPrepareComputePass(getOptLevel()));
    if (getOptLevel() != CodeGenOptLevel::None)
      addPass(new McasmPrepareReturns());
    return false;
  }

  bool addIRTranslator() override {
    MCASM_DEBUG_LOG("DEBUG: McasmPassConfig::addIRTranslator called\n");
    return TargetPassConfig::addIRTranslator();
  }

  void addCodeGenPrepare() override {
    MCASM_DEBUG_LOG("DEBUG: McasmPassConfig::addCodeGenPrepare called\n");

    // Call base class to add CodeGenPrepare pass
    TargetPassConfig::addCodeGenPrepare();

    MCASM_DEBUG_LOG("DEBUG: McasmPassConfig::addCodeGenPrepare completed\n");
  }

  bool addLegalizeMachineIR() override {
    MCASM_DEBUG_LOG("DEBUG: McasmPassConfig::addLegalizeMachineIR called\n");
    return TargetPassConfig::addLegalizeMachineIR();
  }

  bool addRegBankSelect() override {
    MCASM_DEBUG_LOG("DEBUG: McasmPassConfig::addRegBankSelect called\n");
    return TargetPassConfig::addRegBankSelect();
  }

  bool addGlobalInstructionSelect() override {
    MCASM_DEBUG_LOG("DEBUG: McasmPassConfig::addGlobalInstructionSelect called\n");
    return TargetPassConfig::addGlobalInstructionSelect();
  }

  void addMachineSSAOptimization() override {
    MCASM_DEBUG_LOG("DEBUG: McasmPassConfig::addMachineSSAOptimization called\n");
    // Promote guarded reductions while PHIs and boundary edges are intact.
    addPass(createMcasmF32AccumulatorPass());
    // Keeping a quotient live between blocks pays off with the default
    // global allocator. Fast allocation spills it at the preheader edge,
    // making short loops more expensive than the original byte induction.
    if (getOptimizeRegAlloc() && usingDefaultRegAlloc())
      addPass(createMcasmSlotIVPass());
    TargetPassConfig::addMachineSSAOptimization();
    MCASM_DEBUG_LOG("DEBUG: McasmPassConfig::addMachineSSAOptimization completed\n");
  }

  void addPreRegAlloc() override {
    MCASM_DEBUG_LOG("DEBUG: McasmPassConfig::addPreRegAlloc called\n");
    // Strip inline asm register inputs the template never references, before
    // the allocator materializes them into spurious `mov rN, <var>` copies.
    addPass(createMcasmInlineAsmElimPass());
    TargetPassConfig::addPreRegAlloc();
    MCASM_DEBUG_LOG("DEBUG: McasmPassConfig::addPreRegAlloc completed\n");
  }

  void addPostRegAlloc() override {
    MCASM_DEBUG_LOG("DEBUG: McasmPassConfig::addPostRegAlloc called\n");
    TargetPassConfig::addPostRegAlloc();
    addPass(createMcasmExpandF32SpillsPass());
    MCASM_DEBUG_LOG("DEBUG: McasmPassConfig::addPostRegAlloc completed\n");
  }

  void addPreSched2() override {
    MCASM_DEBUG_LOG("DEBUG: McasmPassConfig::addPreSched2 called\n");
    TargetPassConfig::addPreSched2();
    MCASM_DEBUG_LOG("DEBUG: McasmPassConfig::addPreSched2 completed\n");
  }

  void addPreEmitPass() override {
    MCASM_DEBUG_LOG("DEBUG: McasmPassConfig::addPreEmitPass called\n");
    TargetPassConfig::addPreEmitPass();
    MCASM_DEBUG_LOG("DEBUG: McasmPassConfig::addPreEmitPass completed\n");
  }
};
}

TargetPassConfig *McasmTargetMachine::createPassConfig(PassManagerBase &PM) {
  MCASM_DEBUG_LOG("DEBUG: McasmTargetMachine::createPassConfig called\n");
  auto *PC = new McasmPassConfig(*this, PM);
  MCASM_DEBUG_LOG("DEBUG: McasmTargetMachine::createPassConfig completed, PC=%p\n", (void*)PC);
  return PC;
}

bool McasmTargetMachine::addPassesToEmitFile(
    PassManagerBase &PM, raw_pwrite_stream &Out, raw_pwrite_stream *DwoOut,
    CodeGenFileType FileType, bool DisableVerify,
    MachineModuleInfoWrapperPass *MMIWP) {
  MCASM_DEBUG_LOG("DEBUG: McasmTargetMachine::addPassesToEmitFile called\n");
  MCASM_DEBUG_LOG("DEBUG:   FileType=%d, DisableVerify=%d, MMIWP=%p\n",
          (int)FileType, (int)DisableVerify, (void*)MMIWP);

  MCASM_DEBUG_LOG("DEBUG: About to call base class addPassesToEmitFile\n");
  bool Result = CodeGenTargetMachineImpl::addPassesToEmitFile(
      PM, Out, DwoOut, FileType, DisableVerify, MMIWP);
  MCASM_DEBUG_LOG("DEBUG: Base class addPassesToEmitFile returned %d\n", (int)Result);

  return Result;
}

namespace {
// The streamer owns a formatted_raw_ostream. Construct the filter first so
// that the formatted stream can still flush into it during destruction.
struct McasmFilterOwner {
  McasmFilteredStream Filter;
  explicit McasmFilterOwner(raw_ostream &Out) : Filter(Out) {}
};

class McasmAsmOutput final : private McasmFilterOwner,
                             public formatted_raw_ostream {
public:
  explicit McasmAsmOutput(raw_ostream &Out)
      : McasmFilterOwner(Out), formatted_raw_ostream(Filter) {}
};
} // namespace

bool McasmTargetMachine::addAsmPrinter(PassManagerBase &PM,
                                       raw_pwrite_stream &Out,
                                       raw_pwrite_stream *DwoOut,
                                       CodeGenFileType FileType,
                                       MCContext &Context) {
  MCASM_DEBUG_LOG("DEBUG: McasmTargetMachine::addAsmPrinter called\n");
  MCASM_DEBUG_LOG("DEBUG:   FileType=%d, DwoOut=%p, Context=%p\n",
          (int)FileType, (void*)DwoOut, (void*)&Context);

  MCASM_DEBUG_LOG("DEBUG: About to call base class addAsmPrinter\n");
  bool Result = CodeGenTargetMachineImpl::addAsmPrinter(PM, Out, DwoOut, FileType, Context);
  MCASM_DEBUG_LOG("DEBUG: Base class addAsmPrinter returned %d\n", (int)Result);

  return Result;
}

Expected<std::unique_ptr<MCStreamer>>
McasmTargetMachine::createMCStreamer(raw_pwrite_stream &Out,
                                     raw_pwrite_stream *DwoOut,
                                     CodeGenFileType FileType,
                                     MCContext &Context) {
  MCASM_DEBUG_LOG("DEBUG: McasmTargetMachine::createMCStreamer called\n");
  MCASM_DEBUG_LOG("DEBUG:   FileType=%d (0=AssemblyFile, 1=ObjectFile)\n", (int)FileType);

  // 鑾峰彇 MC 缁勪欢
  MCASM_DEBUG_LOG("DEBUG: Step 1 - getting MC components\n");
  const MCSubtargetInfo &STI = *getMCSubtargetInfo();
  MCASM_DEBUG_LOG("DEBUG:   STI obtained\n");
  const MCAsmInfo &MAI = *getMCAsmInfo();
  MCASM_DEBUG_LOG("DEBUG:   MAI obtained\n");
  const MCRegisterInfo &MRI = *getMCRegisterInfo();
  MCASM_DEBUG_LOG("DEBUG:   MRI obtained\n");
  const MCInstrInfo &MII = *getMCInstrInfo();
  MCASM_DEBUG_LOG("DEBUG:   MII obtained\n");

  std::unique_ptr<MCStreamer> AsmStreamer;

  switch (FileType) {
  case CodeGenFileType::AssemblyFile: {
    MCASM_DEBUG_LOG("DEBUG: Step 2 - creating MCInstPrinter\n");
    MCASM_DEBUG_LOG("DEBUG:   Triple = %s\n", getTargetTriple().str().c_str());
    MCASM_DEBUG_LOG("DEBUG:   Target name = %s\n", getTarget().getName());
    MCASM_DEBUG_LOG("DEBUG:   Assembler dialect = %u\n", MAI.getAssemblerDialect());

    MCASM_DEBUG_LOG("DEBUG:   About to call getTarget().createMCInstPrinter()\n");
    std::unique_ptr<MCInstPrinter> InstPrinter(getTarget().createMCInstPrinter(
        getTargetTriple(),
        Options.MCOptions.OutputAsmVariant.value_or(MAI.getAssemblerDialect()),
        MAI, MII, MRI));
    MCASM_DEBUG_LOG("DEBUG:   createMCInstPrinter returned, InstPrinter=%p\n", (void*)InstPrinter.get());

    if (!InstPrinter) {
      fprintf(stderr, "ERROR: createMCInstPrinter returned nullptr\n");
      return createStringError("Failed to create MCInstPrinter for mcasm");
    }

    MCASM_DEBUG_LOG("DEBUG: Step 3 - applying InstPrinter options\n");
    for (StringRef Opt : Options.MCOptions.InstPrinterOptions) {
      MCASM_DEBUG_LOG("DEBUG:   Applying option: %s\n", Opt.str().c_str());
      if (!InstPrinter->applyTargetSpecificCLOption(Opt))
        return createStringError("invalid InstPrinter option '" + Opt + "'");
    }
    MCASM_DEBUG_LOG("DEBUG:   All InstPrinter options applied\n");

    // 鍒涘缓 code emitter (濡傛灉闇€瑕佹樉绀虹紪鐮?
    std::unique_ptr<MCCodeEmitter> MCE;
    if (Options.MCOptions.ShowMCEncoding) {
      MCASM_DEBUG_LOG("DEBUG: Step 4 - creating MCCodeEmitter\n");
      MCE.reset(getTarget().createMCCodeEmitter(MII, Context));
      MCASM_DEBUG_LOG("DEBUG:   createMCCodeEmitter returned, MCE=%p\n", (void*)MCE.get());
    } else {
      MCASM_DEBUG_LOG("DEBUG: Step 4 - skipping MCCodeEmitter (ShowMCEncoding=false)\n");
    }

    MCASM_DEBUG_LOG("DEBUG: Step 5 - creating MCAsmBackend\n");
    std::unique_ptr<MCAsmBackend> MAB(
        getTarget().createMCAsmBackend(STI, MRI, Options.MCOptions));
    MCASM_DEBUG_LOG("DEBUG:   createMCAsmBackend returned, MAB=%p\n", (void*)MAB.get());

    if (!MAB) {
      fprintf(stderr, "ERROR: createMCAsmBackend returned nullptr\n");
      return createStringError("Failed to create MCAsmBackend for mcasm");
    }

    auto FOut = std::make_unique<McasmAsmOutput>(Out);

    MCASM_DEBUG_LOG("DEBUG: Step 8 - calling getTarget().createAsmStreamer()\n");
    MCStreamer *S = getTarget().createAsmStreamer(
        Context, std::move(FOut), std::move(InstPrinter), std::move(MCE),
        std::move(MAB));
    MCASM_DEBUG_LOG("DEBUG:   createAsmStreamer returned, S=%p\n", (void*)S);

    if (!S) {
      fprintf(stderr, "ERROR: createAsmStreamer returned nullptr\n");
      return createStringError("Failed to create AsmStreamer for mcasm");
    }

    AsmStreamer.reset(S);
    MCASM_DEBUG_LOG("DEBUG: Step 9 - AsmStreamer reset completed\n");
    break;
  }
  case CodeGenFileType::ObjectFile: {
    fprintf(stderr, "ERROR: ObjectFile generation not supported for mcasm\n");
    return createStringError("mcasm does not support object file generation");
  }
  default:
    fprintf(stderr, "ERROR: Unknown FileType=%d\n", (int)FileType);
    return createStringError("Unknown CodeGenFileType");
  }

  MCASM_DEBUG_LOG("DEBUG: createMCStreamer completed successfully\n");
  return std::move(AsmStreamer);
}

namespace {
// Run on the linked program before internalization and inlining. The bundled
// libc has strong definitions for all these names. Match the entire ABI before
// switching bundles so a partial or incompatible library stays intact.
struct McasmComputeMathPass : PassInfoMixin<McasmComputeMathPass> {
  PreservedAnalyses run(Module &M, ModuleAnalysisManager &) {
    SmallVector<Function *, 12> Bodies;
    for (StringRef Name : McasmABI::ComputeMath) {
      Function *F = M.getFunction(Name);
      unsigned Arity = Name == "powf" || Name == "fmodf" ? 2 : 1;
      if (!F || F->isDeclaration() || !F->hasExternalLinkage() ||
          F->getCallingConv() != CallingConv::C || F->isVarArg() ||
          F->arg_size() != Arity || !F->getReturnType()->isFloatTy() ||
          !llvm::all_of(F->args(), [](const Argument &A) {
            return A.getType()->isFloatTy();
          }))
        return PreservedAnalyses::all();
      Bodies.push_back(F);
    }
    for (Function *F : Bodies) {
      F->deleteBody();
      // Inferred attributes describe the software implementation.
      F->setAttributes(AttributeList());
    }
    M.addModuleFlag(Module::Error, "mcasm-compute-math", 1);
    return PreservedAnalyses::none();
  }
};
} // namespace

namespace {
cl::opt<bool> PromoteByVal("mcasm-promote-byval", cl::Hidden, cl::init(true),
                          cl::desc("Promote small internal Mcasm byval arguments"));

struct McasmPromoteByVal : PassInfoMixin<McasmPromoteByVal> {
  PreservedAnalyses run(LazyCallGraph::SCC &C, CGSCCAnalysisManager &AM,
                        LazyCallGraph &CG, CGSCCUpdateResult &UR) {
    // Avoid applying a second, unrestricted IPO transform to unrelated
    // pointer-based code. LLVM checks all call sites and escape conditions.
    if (C.size() == 1) {
      const Function &F = C.begin()->getFunction();
      if (F.hasLocalLinkage() && !F.hasOptSize() &&
          llvm::any_of(F.args(), [](const Argument &A) { return A.hasByValAttr(); }))
        return ArgumentPromotionPass(4).run(C, AM, CG, UR);
    }
    return PreservedAnalyses::all();
  }
};
} // namespace

void McasmTargetMachine::registerPassBuilderCallbacks(PassBuilder &PB) {
  PB.registerVectorizerEndEPCallback([](FunctionPassManager &PM,
                                        OptimizationLevel Level) {
    if (!useMcasmConstMatrix() ||
        (Level != OptimizationLevel::O2 && Level != OptimizationLevel::O3))
      return;
    PM.addPass(createFunctionToLoopPassAdaptor(
        SimpleLoopUnswitchPass(/*NonTrivial=*/true), /*UseMemorySSA=*/true));
    PM.addPass(SimplifyCFGPass());
    // Reuse identical vector loads across unrolled iterations only when
    // MemorySSA proves that the intervening stores do not clobber them.
    PM.addPass(EarlyCSEPass(/*UseMemorySSA=*/true));
    PM.addPass(createFunctionToLoopPassAdaptor(LICMPass(LICMOptions()),
                                               /*UseMemorySSA=*/true));
  });
  PB.registerCGSCCOptimizerLateEPCallback(
      [](CGSCCPassManager &PM, OptimizationLevel Level) {
        if (PromoteByVal && (Level == OptimizationLevel::O2 ||
                            Level == OptimizationLevel::O3))
          PM.addPass(McasmPromoteByVal());
      });
  PB.registerPipelineParsingCallback(
      [](StringRef Name, ModulePassManager &MPM,
         ArrayRef<PassBuilder::PipelineElement>) {
        if (Name != "mcasm-compute-math")
          return false;
        MPM.addPass(McasmComputeMathPass());
        return true;
      });
}

Error McasmTargetMachine::buildCodeGenPipeline(
    PassManager<Module, AnalysisManager<Module>> &,
    raw_pwrite_stream &,
    raw_pwrite_stream *,
    CodeGenFileType,
    const CGPassBuilderOption &,
    MCContext &,
    PassInstrumentationCallbacks *) {
  return Error::success();
}

