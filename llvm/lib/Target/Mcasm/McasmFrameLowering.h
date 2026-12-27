//===-- McasmFrameLowering.h - Mcasm Frame Lowering ------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file defines the interfaces that Mcasm uses for frame lowering.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIB_TARGET_MCASM_MCASMFRAMELOWERING_H
#define LLVM_LIB_TARGET_MCASM_MCASMFRAMELOWERING_H

#include "llvm/CodeGen/TargetFrameLowering.h"

namespace llvm {

class MachineFunction;
class McasmInstrInfo;
class McasmRegisterInfo;
class McasmSubtarget;

class McasmFrameLowering : public TargetFrameLowering {
public:
  explicit McasmFrameLowering(const McasmSubtarget &STI);

  // Keep the x register ABI even when using precise internal call masks.
  bool isProfitableForNoCSROpt(const Function &) const override { return false; }
  void getCalleeSaves(const MachineFunction &MF,
                      BitVector &SavedRegs) const override;
  bool enableShrinkWrapping(const MachineFunction &MF) const override;
  bool enableExtendedShrinkWrapping(const MachineFunction &MF) const override {
    return enableShrinkWrapping(MF);
  }

  /// emitProlog/emitEpilog - Insert prolog/epilog code into the function.
  void emitPrologue(MachineFunction &MF, MachineBasicBlock &MBB) const override;
  void emitEpilogue(MachineFunction &MF, MachineBasicBlock &MBB) const override;

  /// Get frame index reference for accessing stack objects.
  /// Keep offsets in bytes until final instruction selection or FI elimination.
  StackOffset getFrameIndexReference(const MachineFunction &MF, int FI,
                                     Register &FrameReg) const override;

  /// Eliminate call frame pseudo instructions.
  MachineBasicBlock::iterator
  eliminateCallFramePseudoInstr(MachineFunction &MF, MachineBasicBlock &MBB,
                                MachineBasicBlock::iterator MI) const override;

  bool hasReservedCallFrame(const MachineFunction &MF) const override;
  bool canSimplifyCallFramePseudos(const MachineFunction &MF) const override;
  bool needsFrameIndexResolution(const MachineFunction &MF) const override;

protected:
  bool hasFPImpl(const MachineFunction &MF) const override;

private:
  const McasmSubtarget &Subtarget;
  const McasmInstrInfo &TII;
  const McasmRegisterInfo *TRI;
};

} // namespace llvm

#endif
