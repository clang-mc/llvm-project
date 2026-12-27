//===-- McasmF32Registers.cpp - Native f32 loop registers ---------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "MCTargetDesc/McasmBaseInfo.h"
#include "McasmCompute.h"
#include "McasmInstrInfo.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/CodeGen/LivePhysRegs.h"
#include "llvm/CodeGen/MachineFrameInfo.h"
#include "llvm/CodeGen/MachineFunctionPass.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachineLoopInfo.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include "llvm/CodeGen/TargetSubtargetInfo.h"
#include <iterator>
#include <tuple>

using namespace llvm;

namespace {
// An encoded vreg and the FPR scratch of COMPUTE_F32 normally have the
// same lifetime. A guarded reduction has dedicated edges for the final
// value and the first unsafe term. Keep the accumulator native between
// those edges. Discover the recurrence from machine SSA, not block names.
class McasmF32Accumulator final : public MachineFunctionPass {
  static bool exitsVia(const MachineRegisterInfo &MRI, Register V,
                       const MachineInstr &Internal,
                       const MachineBasicBlock *Edge) {
    bool HasInternal = false, HasExit = false;
    for (const MachineOperand &MO : MRI.use_nodbg_operands(V)) {
      const MachineInstr *MI = MO.getParent();
      if (MI == &Internal) {
        if (HasInternal)
          return false;
        HasInternal = true;
      } else if (MI->isPHI() &&
                 MI->getOperand(MO.getOperandNo() + 1).getMBB() == Edge)
        HasExit = true;
      else
        return false;
    }
    return HasInternal && HasExit;
  }

  static bool promote(MachineInstr &MI, MachineRegisterInfo &MRI,
                      const TargetInstrInfo &TII, MachineLoopInfo &MLI) {
    // A range check can become several machine blocks. The sole latch
    // computes the next accumulator and only the dedicated exits need
    // its bit representation. Do not depend on a particular guard shape.
    MachineBasicBlock *Body = MI.getParent();
    MachineLoop *Loop = MLI.getLoopFor(Body);
    if (!Loop || Loop->getLoopLatch() != Body || Body->succ_size() != 2 ||
        !Loop->hasDedicatedExits())
      return false;
    MachineBasicBlock *Header = Loop->getHeader();
    MachineBasicBlock *Pre = Loop->getLoopPreheader();
    if (!Pre || Header == Body || Header->pred_size() != 2)
      return false;
    SmallVector<MachineBasicBlock *, 2> Exits;
    Loop->getUniqueExitBlocks(Exits);
    if (Exits.size() != 2)
      return false;
    auto *Finish = Exits[0], *Bail = Exits[1];
    if (!Body->isSuccessor(Finish))
      std::swap(Finish, Bail);
    if (!Body->isSuccessor(Finish) || Finish->pred_size() != 1)
      return false;
    for (auto *BB : Loop->getBlocks())
      for (const MachineInstr &I : *BB)
        if (I.isCall() || I.isInlineAsm() ||
            (&I != &MI && I.getOpcode() == Mcasm::COMPUTE_F32))
          return false;

    Register Result = MI.getOperand(0).getReg();
    Register Next = MI.getOperand(1).getReg();
    if (!Result.isVirtual() || !Next.isVirtual() || !MRI.use_empty(Next))
      return false;
    for (MachineInstr &Phi : Header->phis()) {
      if (!Phi.isPHI() || Phi.getNumExplicitOperands() != 5)
        continue;
      unsigned Back = Phi.getOperand(2).getMBB() == Body ? 1 : 3;
      Register Score = Phi.getOperand(0).getReg();
      Register Start = Phi.getOperand(4 - Back).getReg();
      if (Phi.getOperand(Back).getReg() != Result || !Start.isVirtual() ||
          !exitsVia(MRI, Score, MI, Bail) ||
          !exitsVia(MRI, Result, Phi, Finish))
        continue;
      MachineInstr *Zero = MRI.getVRegDef(Start);
      // The induction variable and the accumulator can share a zero
      // materialization through a copy in the preheader.
      if (Zero && Zero->isCopy() && Zero->getOperand(1).getReg().isVirtual() &&
          !Zero->getOperand(1).getSubReg())
        Zero = MRI.getVRegDef(Zero->getOperand(1).getReg());
      if (!Zero || Zero->getOpcode() != Mcasm::MOV32ri ||
          !Zero->getOperand(1).isImm() || Zero->getOperand(1).getImm())
        continue;

      const DebugLoc DL = MI.getDebugLoc();
      Register Init = MRI.createVirtualRegister(MRI.getRegClass(Next));
      Register Acc = MRI.createVirtualRegister(MRI.getRegClass(Next));
      if (!buildMcasmNativeCompute(MI, Score, Acc, Next, TII))
        continue;
      BuildMI(*Pre, Pre->getFirstTerminator(), DL, TII.get(Mcasm::FMOV32rz),
              Init);
      BuildMI(*Header, Phi, DL, TII.get(TargetOpcode::PHI), Acc)
          .addReg(Init)
          .addMBB(Pre)
          .addReg(Next)
          .addMBB(Body);
      MRI.markUsesInDebugValueAsUndef(Score);
      MRI.markUsesInDebugValueAsUndef(Result);
      Phi.eraseFromParent();
      MI.eraseFromParent();
      BuildMI(*Bail, Bail->getFirstNonPHI(), DL, TII.get(Mcasm::FENC32rr),
              Score)
          .addReg(Acc);
      BuildMI(*Finish, Finish->getFirstNonPHI(), DL, TII.get(Mcasm::FENC32rr),
              Result)
          .addReg(Next);
      return true;
    }
    return false;
  }

public:
  static char ID;
  McasmF32Accumulator() : MachineFunctionPass(ID) {}
  StringRef getPassName() const override {
    return "Mcasm promote loop accumulators to FPRs";
  }
  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.addRequired<MachineLoopInfoWrapperPass>();
    AU.setPreservesCFG();
    MachineFunctionPass::getAnalysisUsage(AU);
  }
  bool runOnMachineFunction(MachineFunction &MF) override {
    if (!useMcasmF32Compute(MF.getFunction()) ||
        skipFunction(MF.getFunction()) || !MF.getRegInfo().isSSA())
      return false;
    const auto &TII = *MF.getSubtarget().getInstrInfo();
    auto &MLI = getAnalysis<MachineLoopInfoWrapperPass>().getLI();
    bool Changed = false;
    for (MachineBasicBlock &BB : MF)
      for (MachineInstr &MI : make_early_inc_range(BB))
        if (MI.getOpcode() == Mcasm::COMPUTE_F32)
          Changed |= promote(MI, MF.getRegInfo(), TII, MLI);
    return Changed;
  }
};
char McasmF32Accumulator::ID = 0;

// Normal allocation needs just one FPR. Allocators that split every
// inter-block live range still need a legal spill path. Private slots are
// ordinary stack words, and only a spilled value pays for the conversion.
// Expansion runs after allocation and before frame-index elimination.
class McasmExpandF32Spills final : public MachineFunctionPass {
  static bool isSpill(const MachineInstr &MI) {
    return MI.getOpcode() == Mcasm::FSPILL32 ||
           MI.getOpcode() == Mcasm::FRELOAD32;
  }

  static void expand(MachineInstr &MI, Register Tmp, int SaveSlot,
                     const TargetInstrInfo &TII) {
    auto &BB = *MI.getParent();
    const DebugLoc DL = MI.getDebugLoc();
    auto save = [&](int FI) {
      TII.storeRegToStackSlot(BB, MI, Tmp, true, FI, &Mcasm::GR32RegClass,
                              Register());
    };
    auto load = [&](int FI) {
      TII.loadRegFromStackSlot(BB, MI, Tmp, FI, &Mcasm::GR32RegClass,
                               Register(), 0);
    };
    if (SaveSlot >= 0)
      save(SaveSlot);
    if (MI.getOpcode() == Mcasm::FSPILL32) {
      BuildMI(BB, MI, DL, TII.get(Mcasm::FENC32rr), Tmp)
          .add(MI.getOperand(Mcasm::AddrNumOperands));
      save(MI.getOperand(0).getIndex());
    } else {
      load(MI.getOperand(1).getIndex());
      BuildMI(BB, MI, DL, TII.get(Mcasm::FDEC32rr))
          .add(MI.getOperand(0))
          .addReg(Tmp, RegState::Kill);
    }
    if (SaveSlot >= 0)
      load(SaveSlot);
    MI.eraseFromParent();
  }

public:
  static char ID;
  McasmExpandF32Spills() : MachineFunctionPass(ID) {}
  StringRef getPassName() const override { return "Mcasm expand FPR spills"; }
  bool runOnMachineFunction(MachineFunction &MF) override {
    if (!MF.getFrameInfo().hasStackObjects())
      return false;
    const auto &TII = *MF.getSubtarget().getInstrInfo();
    const auto &MRI = MF.getRegInfo();
    int Emergency = -1;
    bool Changed = false;
    for (MachineBasicBlock &BB : MF) {
      if (llvm::none_of(BB, isSpill))
        continue;
      LivePhysRegs Live(*MF.getSubtarget().getRegisterInfo());
      Live.addLiveOuts(BB);
      SmallVector<std::tuple<MachineInstr *, Register, int>, 4> Plans;
      for (MachineInstr &MI : llvm::reverse(BB)) {
        Live.stepBackward(MI);
        if (!isSpill(MI))
          continue;
        // Only the frame index and an FPR are operands. Use a dead
        // caller-saved score if available, or preserve a live score in
        // a single shared emergency slot when all temporaries are live.
        Register Tmp;
        bool Free = false;
        for (MCPhysReg R : Mcasm::GR32_TMPRegClass) {
          if (MRI.isReserved(R))
            continue;
          Tmp = R;
          if (MRI.tracksLiveness() && Live.available(MRI, R)) {
            Free = true;
            break;
          }
        }
        assert(Tmp && "mcasm needs an allocatable score");
        if (!Free && Emergency < 0)
          Emergency = MF.getFrameInfo().CreateSpillStackObject(4, Align(4));
        // Record a plan separately so backward liveness visits exactly
        // the original instructions, including adjacent spill pseudos.
        Plans.emplace_back(&MI, Tmp, Free ? -1 : Emergency);
      }
      for (auto [MI, Tmp, SaveSlot] : Plans)
        expand(*MI, Tmp, SaveSlot, TII);
      Changed = true;
    }
    return Changed;
  }
};
char McasmExpandF32Spills::ID = 0;
} // namespace

Pass *llvm::createMcasmF32AccumulatorPass() {
  return new McasmF32Accumulator();
}

Pass *llvm::createMcasmExpandF32SpillsPass() {
  return new McasmExpandF32Spills();
}
