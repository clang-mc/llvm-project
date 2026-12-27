//===-- McasmRegisterInfo.cpp - Mcasm Register Information ----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file contains the Mcasm implementation of the TargetRegisterInfo class.
//
// MCASM NOTE: This is a minimal rewrite for the mcasm backend, which is a
// simplified 32-bit integer-only architecture. The key responsibility here
// is eliminateFrameIndex, which converts BYTE offsets to mcasm UNITS.
//
//===----------------------------------------------------------------------===//

#include "McasmRegisterInfo.h"
#include "TargetInfo/McasmDebug.h"
#include "Mcasm.h"
#include "McasmFrameLowering.h"
#include "McasmInstrInfo.h"
#include "McasmSubtarget.h"
#include "llvm/CodeGen/MachineFrameInfo.h"
#include "llvm/CodeGen/MachineFunction.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include "llvm/Support/ErrorHandling.h"

using namespace llvm;

#define GET_REGINFO_ENUM
#include "McasmGenRegisterInfo.inc"

#define GET_REGINFO_TARGET_DESC
#include "McasmGenRegisterInfo.inc"

#define GET_INSTRINFO_ENUM
#include "McasmGenInstrInfo.inc"

McasmRegisterInfo::McasmRegisterInfo(const Triple &TT)
    : McasmGenRegisterInfo(Mcasm::rax) {}

const TargetRegisterClass *
McasmRegisterInfo::getPointerRegClass(unsigned Kind) const {
  // mcasm uses 32-bit pointers (GR32)
  return &Mcasm::GR32RegClass;
}

const MCPhysReg *
McasmRegisterInfo::getCalleeSavedRegs(const MachineFunction *MF) const {
  // Callee-saved registers: x0-x15 (defined in McasmCallingConv.td)
  // This is handled by CSR_Mcasm_32 in TableGen
  return CSR_Mcasm_32_SaveList;
}

const uint32_t *
McasmRegisterInfo::getCallPreservedMask(const MachineFunction &,
                                        CallingConv::ID) const {
  return CSR_Mcasm_32_RegMask;
}

ArrayRef<MCPhysReg>
McasmRegisterInfo::getIntraCallClobberedRegs(const MachineFunction *MF) const {
  // The assembler can substitute a version-specific runtime body for an
  // external symbol. Inline commands may also execute opaque VM operations.
  if (MF->getFunction().hasLocalLinkage() && !MF->hasInlineAsm())
    return {};
  static const auto Volatile = [] {
    SmallVector<MCPhysReg> Regs;
    for (auto *RC : {&Mcasm::GR32_NOSPRegClass, &Mcasm::FPR32RegClass})
      for (MCPhysReg R : RC->getRegisters())
        if (MachineOperand::clobbersPhysReg(CSR_Mcasm_32_RegMask, R))
          Regs.push_back(R);
    return Regs;
  }();
  return Volatile;
}

BitVector
McasmRegisterInfo::getReservedRegs(const MachineFunction &MF) const {
  BitVector Reserved(getNumRegs());

  // Reserve stack pointer
  Reserved.set(Mcasm::rsp);
  if (MF.getFrameInfo().hasVarSizedObjects() ||
      MF.getFrameInfo().getMaxAlign() > Align(4))
    Reserved.set(Mcasm::x15);
  if (MF.getFrameInfo().getMaxAlign() > Align(4))
    Reserved.set(Mcasm::x14);

  // Reserve compiler-reserved registers s0-s4
  Reserved.set(Mcasm::s0);
  Reserved.set(Mcasm::s1);
  Reserved.set(Mcasm::s2);
  Reserved.set(Mcasm::s3);
  Reserved.set(Mcasm::s4);

  return Reserved;
}

bool McasmRegisterInfo::eliminateFrameIndex(MachineBasicBlock::iterator II,
                                            int SPAdj, unsigned FIOperandNum,
                                            RegScavenger *RS) const {
  MCASM_DEBUG_LOG("DEBUG eliminateFrameIndex: called, FIOperandNum=%u\n", FIOperandNum);

  MachineInstr &MI = *II;
  MachineFunction &MF = *MI.getParent()->getParent();
  const McasmFrameLowering *TFI = static_cast<const McasmFrameLowering *>(
      MF.getSubtarget().getFrameLowering());

  int FrameIndex = MI.getOperand(FIOperandNum).getIndex();
  unsigned NumOperands = MI.getNumOperands();
  MCASM_DEBUG_LOG("DEBUG eliminateFrameIndex: FrameIndex=%d, Opcode=%u, NumOperands=%u, FIOperandNum=%u\n",
          FrameIndex, MI.getOpcode(), NumOperands, FIOperandNum);
  if (McasmDebug::isEnabled()) {
    MCASM_DEBUG_LOG("DEBUG eliminateFrameIndex: Instruction: ");
    MI.print(llvm::errs());
    MCASM_DEBUG_LOG("\n");
  }

  // Get the frame index reference in byte units.
  Register FrameReg;
  StackOffset Offset = TFI->getFrameIndexReference(MF, FrameIndex, FrameReg);

  int64_t ByteOffset = Offset.getFixed();

  if (MI.getOpcode() == Mcasm::FRAMEADDR32) {
    MachineBasicBlock &MBB = *MI.getParent();
    const McasmInstrInfo *TII = MF.getSubtarget<McasmSubtarget>().getInstrInfo();
    DebugLoc DL = MI.getDebugLoc();
    Register DstReg = MI.getOperand(0).getReg();
    int64_t ExtraOffset = MI.getOperand(FIOperandNum + 1).getImm();
    int64_t FinalOffset = ByteOffset + ExtraOffset;

    BuildMI(MBB, II, DL, TII->get(Mcasm::MOV32rr), DstReg).addReg(FrameReg);
    BuildMI(MBB, II, DL, TII->get(Mcasm::MUL32ri), DstReg)
        .addReg(DstReg).addImm(4);
    if (FinalOffset != 0)
      BuildMI(MBB, II, DL, TII->get(Mcasm::ADD32ri), DstReg)
          .addReg(DstReg)
          .addImm(FinalOffset);
    MI.eraseFromParent();
    return true;
  }

  // Check if this is an ALU instruction (like ADD) with FrameIndex as source
  // Memory operands have format: [BaseReg + Scale*IndexReg + Disp + Segment]
  // This requires 5 operands starting from FIOperandNum
  // If we don't have 5 operands, it's likely an ALU instruction
  if (FIOperandNum + 4 >= NumOperands) {
    // Not a memory operand format (doesn't have 5 operands after FI)
    // This is likely an ALU instruction like ADD32ri with FrameIndex
    // For computing addresses like &stack_var + offset
    MCASM_DEBUG_LOG("DEBUG eliminateFrameIndex: Special case - ALU with FrameIndex (address calculation)\n");

    // For ADD32ri with FrameIndex, we need to:
    // 1. Insert MOV dst, FrameReg
    // 2. Then ADD dst, (McasmOffset + imm)
    // But since two-address form requires dst == src1, we can:
    // - Replace FrameIndex with the destination register
    // - Insert a MOV before this instruction to initialize dst = FrameReg

    MachineBasicBlock &MBB = *MI.getParent();
    const McasmInstrInfo *TII = MF.getSubtarget<McasmSubtarget>().getInstrInfo();
    DebugLoc DL = MI.getDebugLoc();

    // Get destination register from the ADD instruction
    Register DstReg = MI.getOperand(0).getReg();

    // Insert: MOV DstReg, FrameReg
    BuildMI(MBB, II, DL, TII->get(Mcasm::MOV32rr), DstReg)
        .addReg(FrameReg);
    MCASM_DEBUG_LOG("DEBUG eliminateFrameIndex: Inserted MOV %u, %u\n",
            DstReg.id(), FrameReg.id());

    BuildMI(MBB, II, DL, TII->get(Mcasm::MUL32ri), DstReg)
        .addReg(DstReg).addImm(4);

    // Now replace FrameIndex with DstReg (for two-address form)
    MI.getOperand(FIOperandNum).ChangeToRegister(DstReg, false);

    // Adjust the immediate by McasmOffset
    if (FIOperandNum + 1 < NumOperands && MI.getOperand(FIOperandNum + 1).isImm()) {
      int64_t OldImm = MI.getOperand(FIOperandNum + 1).getImm();
      MI.getOperand(FIOperandNum + 1).setImm(OldImm + ByteOffset);
      MCASM_DEBUG_LOG("DEBUG eliminateFrameIndex: Adjusted immediate from %lld to %lld\n",
              (long long)OldImm, (long long)(OldImm + ByteOffset));
    }

    MCASM_DEBUG_LOG("DEBUG eliminateFrameIndex: ALU case completed\n");
    return false;
  }

  // Only direct, naturally aligned frame references (including spills)
  // reach this path. Address-taking uses FRAMEADDR32 above.
  ByteOffset += MI.getOperand(FIOperandNum + 3).getImm();
  if (ByteOffset % 4 != 0)
    report_fatal_error("mcasm: unaligned physical frame operand");
  int64_t McasmOffset = ByteOffset / 4;

  MI.getOperand(FIOperandNum).ChangeToRegister(FrameReg, false);
  MCASM_DEBUG_LOG("DEBUG eliminateFrameIndex: Changed operand 0\n");

  MI.getOperand(FIOperandNum + 1).ChangeToImmediate(1);           // Scale = 1
  MCASM_DEBUG_LOG("DEBUG eliminateFrameIndex: Changed operand 1\n");

  MI.getOperand(FIOperandNum + 2).ChangeToRegister(0, false);     // IndexReg = 0
  MCASM_DEBUG_LOG("DEBUG eliminateFrameIndex: Changed operand 2\n");

  MI.getOperand(FIOperandNum + 3).ChangeToImmediate(McasmOffset); // Displacement
  MCASM_DEBUG_LOG("DEBUG eliminateFrameIndex: Changed operand 3\n");

  MI.getOperand(FIOperandNum + 4).ChangeToRegister(0, false);     // Segment = 0
  MCASM_DEBUG_LOG("DEBUG eliminateFrameIndex: Changed operand 4\n");

  MCASM_DEBUG_LOG("DEBUG eliminateFrameIndex: Normal case completed\n");
  return false;
}

Register
McasmRegisterInfo::getFrameRegister(const MachineFunction &MF) const {
  return MF.getSubtarget().getFrameLowering()->hasFP(MF) ? Mcasm::x15
                                                         : Mcasm::rsp;
}

