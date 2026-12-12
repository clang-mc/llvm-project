//===-- McasmFrameLowering.cpp - Mcasm Frame Lowering --------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file contains the Mcasm implementation of TargetFrameLowering.
//
//===----------------------------------------------------------------------===//

#include "McasmFrameLowering.h"
#include "TargetInfo/McasmDebug.h"
#include "McasmSubtarget.h"
#include "McasmInstrInfo.h"
#include "McasmRegisterInfo.h"
#include "llvm/CodeGen/MachineFunction.h"
#include "llvm/CodeGen/MachineFrameInfo.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/RegisterScavenging.h"

#define GET_REGINFO_ENUM
#include "McasmGenRegisterInfo.inc"

#define GET_INSTRINFO_ENUM
#include "McasmGenInstrInfo.inc"

using namespace llvm;

// PEI includes negative fixed objects (the varargs register save area) in
// the final stack size. Count that space once and keep FI offsets signed.
static uint64_t getMcasmFrameSize(const MachineFunction &MF) {
  const auto &MFI = MF.getFrameInfo();
  return alignTo(MFI.getStackSize(), std::max(Align(4), MFI.getMaxAlign()));
}

// x15 points to a stable save area below the fixed frame. With over-aligned
// locals x14 points to the next aligned address after the two saved registers.
// Negative fixed objects (va_start) and incoming arguments stay relative to
// the original stack top, even when realignment introduces a gap.
static unsigned framePrefixSlots(const MachineFrameInfo &MFI) {
  if (MFI.getMaxAlign() > Align(4))
    return 2 + (MFI.getMaxAlign().value() / 4 - 1);
  return MFI.hasVarSizedObjects() ? 1 : 0;
}

static MachineInstrBuilder &atSP(MachineInstrBuilder &MI, int64_t Disp) {
  MI.addReg(Mcasm::rsp).addImm(1).addReg(0).addImm(Disp).addReg(0);
  return MI;
}

McasmFrameLowering::McasmFrameLowering(const McasmSubtarget &STI)
    : TargetFrameLowering(TargetFrameLowering::StackGrowsDown, Align(4), 0),
      Subtarget(STI), TII(*STI.getInstrInfo()), TRI(STI.getRegisterInfo()) {}

void McasmFrameLowering::emitPrologue(MachineFunction &MF,
                                      MachineBasicBlock &MBB) const {
  MCASM_DEBUG_LOG("DEBUG emitPrologue: function=%s\n", MF.getName().str().c_str());
  MachineFrameInfo &MFI = MF.getFrameInfo();
  unsigned Prefix = framePrefixSlots(MFI);
  uint64_t StackSize = getMcasmFrameSize(MF) + 4 * Prefix;
  if (StackSize == 0) {
    MCASM_DEBUG_LOG("DEBUG emitPrologue: empty frame\n");
    return;
  }

  MachineBasicBlock::iterator InsertPt = MBB.begin();
  DebugLoc DL;
  if (InsertPt != MBB.end())
    DL = InsertPt->getDebugLoc();

  BuildMI(MBB, InsertPt, DL, TII.get(Mcasm::SUB32ri), Mcasm::rsp)
      .addReg(Mcasm::rsp)
      .addImm(StackSize / 4)
      .setMIFlag(MachineInstr::FrameSetup);
  if (Prefix) {
    auto Save = [&](Register Reg, unsigned Slot) {
      auto MI = BuildMI(MBB, InsertPt, DL, TII.get(Mcasm::MOV32mr));
      atSP(MI, Slot).addReg(Reg).setMIFlag(MachineInstr::FrameSetup);
    };
    Save(Mcasm::x15, 0);
    BuildMI(MBB, InsertPt, DL, TII.get(Mcasm::MOV32rr), Mcasm::x15)
        .addReg(Mcasm::rsp).setMIFlag(MachineInstr::FrameSetup);
    if (Prefix > 1) {
      Save(Mcasm::x14, 1);
      unsigned AlignSlots = MFI.getMaxAlign().value() / 4;
      BuildMI(MBB, InsertPt, DL, TII.get(Mcasm::MOV32rr), Mcasm::x14)
          .addReg(Mcasm::rsp).setMIFlag(MachineInstr::FrameSetup);
      auto Adjust = [&](unsigned Opcode, unsigned N) {
        BuildMI(MBB, InsertPt, DL, TII.get(Opcode), Mcasm::x14)
            .addReg(Mcasm::x14).addImm(N).setMIFlag(MachineInstr::FrameSetup);
      };
      Adjust(Mcasm::ADD32ri, Prefix);
      Adjust(Mcasm::DIV32ri, AlignSlots);
      Adjust(Mcasm::MUL32ri, AlignSlots);
    }
  }
  MCASM_DEBUG_LOG("DEBUG emitPrologue: completed\n");
}

void McasmFrameLowering::emitEpilogue(MachineFunction &MF,
                                      MachineBasicBlock &MBB) const {
  MCASM_DEBUG_LOG("DEBUG emitEpilogue: function=%s\n", MF.getName().str().c_str());
  MachineFrameInfo &MFI = MF.getFrameInfo();
  unsigned Prefix = framePrefixSlots(MFI);
  uint64_t StackSize = getMcasmFrameSize(MF) + 4 * Prefix;
  if (StackSize == 0) {
    MCASM_DEBUG_LOG("DEBUG emitEpilogue: empty frame\n");
    return;
  }

  MachineBasicBlock::iterator InsertPt = MBB.getFirstTerminator();
  DebugLoc DL;
  if (InsertPt != MBB.end())
    DL = InsertPt->getDebugLoc();

  if (Prefix) {
    BuildMI(MBB, InsertPt, DL, TII.get(Mcasm::MOV32rr), Mcasm::rsp)
        .addReg(Mcasm::x15).setMIFlag(MachineInstr::FrameDestroy);
    auto Restore = [&](Register Reg, unsigned Slot) {
      auto MI = BuildMI(MBB, InsertPt, DL, TII.get(Mcasm::MOV32rm), Reg);
      atSP(MI, Slot).setMIFlag(MachineInstr::FrameDestroy);
    };
    if (Prefix > 1)
      Restore(Mcasm::x14, 1);
    Restore(Mcasm::x15, 0);
  }
  BuildMI(MBB, InsertPt, DL, TII.get(Mcasm::ADD32ri), Mcasm::rsp)
      .addReg(Mcasm::rsp)
      .addImm(StackSize / 4)
      .setMIFlag(MachineInstr::FrameDestroy);
  MCASM_DEBUG_LOG("DEBUG emitEpilogue: completed\n");
}

bool McasmFrameLowering::needsFrameIndexResolution(const MachineFunction &MF) const {
  return true;  // We need frame index resolution for stack slots
}

bool McasmFrameLowering::hasFPImpl(const MachineFunction &MF) const {
  return framePrefixSlots(MF.getFrameInfo()) != 0;
}

StackOffset McasmFrameLowering::getFrameIndexReference(
    const MachineFunction &MF, int FI, Register &FrameReg) const {
  const auto &MFI = MF.getFrameInfo();
  unsigned Prefix = framePrefixSlots(MFI);
  bool AlignedLocal = Prefix > 1 && !MFI.isFixedObjectIndex(FI);
  FrameReg = AlignedLocal ? Mcasm::x14 : (Prefix ? Mcasm::x15 : Mcasm::rsp);
  int64_t Offset = MFI.getObjectOffset(FI) - getOffsetOfLocalArea();
  Offset += getMcasmFrameSize(MF);
  return StackOffset::getFixed(Offset + (AlignedLocal ? 0 : 4 * Prefix));
}

MachineBasicBlock::iterator McasmFrameLowering::eliminateCallFramePseudoInstr(
    MachineFunction &MF, MachineBasicBlock &MBB,
    MachineBasicBlock::iterator MI) const {
  if (hasReservedCallFrame(MF))
    return MBB.erase(MI);

  int64_t Amount = MI->getOperand(0).getImm();
  if (Amount != 0) {
    unsigned Opc = MI->getOpcode() == Mcasm::ADJCALLSTACKDOWN32
                       ? Mcasm::SUB32ri
                       : Mcasm::ADD32ri;
    MachineInstr::MIFlag Flag =
        MI->getOpcode() == Mcasm::ADJCALLSTACKDOWN32
            ? MachineInstr::FrameSetup
            : MachineInstr::FrameDestroy;
    BuildMI(MBB, MI, MI->getDebugLoc(), TII.get(Opc), Mcasm::rsp)
        .addReg(Mcasm::rsp)
        .addImm(alignTo(Amount, 4) / 4)
        .setMIFlag(Flag);
  }
  return MBB.erase(MI);
}

void McasmFrameLowering::determineCalleeSaves(MachineFunction &MF,
                                              BitVector &SavedRegs,
                                              RegScavenger *RS) const {
  // TODO: Implement when we have callee-saved register support
  // For now, use parent class default implementation
  TargetFrameLowering::determineCalleeSaves(MF, SavedRegs, RS);
}

bool McasmFrameLowering::spillCalleeSavedRegisters(
    MachineBasicBlock &MBB, MachineBasicBlock::iterator MI,
    ArrayRef<CalleeSavedInfo> CSI, const TargetRegisterInfo *TRI) const {
  // TODO: Implement when we have MOV and stack instructions
  // For now, return false (use default spilling)
  return false;
}

bool McasmFrameLowering::restoreCalleeSavedRegisters(
    MachineBasicBlock &MBB, MachineBasicBlock::iterator MI,
    MutableArrayRef<CalleeSavedInfo> CSI,
    const TargetRegisterInfo *TRI) const {
  // TODO: Implement when we have MOV and stack instructions
  // For now, return false (use default restoring)
  return false;
}

bool McasmFrameLowering::hasReservedCallFrame(const MachineFunction &MF) const {
  // Return true if we always reserve space for the call frame
  return !hasFP(MF);
}

bool McasmFrameLowering::canSimplifyCallFramePseudos(
    const MachineFunction &MF) const {
  // We can simplify call frame pseudos if we have a reserved call frame
  return hasReservedCallFrame(MF);
}

