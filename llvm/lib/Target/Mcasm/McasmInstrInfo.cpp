//===-- McasmInstrInfo.cpp - Mcasm Instruction Information ----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file contains the Mcasm implementation of the TargetInstrInfo class.
//
//===----------------------------------------------------------------------===//

#include "McasmInstrInfo.h"
#include "MCTargetDesc/McasmBaseInfo.h"
#include "Mcasm.h"
#include "McasmSubtarget.h"
#include "TargetInfo/McasmDebug.h"
#include "llvm/CodeGen/MachineFrameInfo.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/PseudoSourceValue.h"
#include "llvm/Support/ErrorHandling.h"

using namespace llvm;

#define GET_INSTRINFO_CTOR_DTOR
#include "McasmGenInstrInfo.inc"

// Frame indices and MMOs use bytes until frame-index elimination. The
// register allocator can then track spill slots independently of the heap.
static void addFrameReference(const MachineInstrBuilder &MIB, int FI,
                              MachineMemOperand::Flags Access) {
  MachineFunction &MF = *MIB->getMF();
  const auto &MFI = MF.getFrameInfo();
  MachineMemOperand *MMO =
      MF.getMachineMemOperand(MachinePointerInfo::getFixedStack(MF, FI), Access,
                              4, MFI.getObjectAlign(FI));
  MIB.addFrameIndex(FI).addImm(1).addReg(0).addImm(0).addReg(0);
  MIB.addMemOperand(MMO);
}

McasmInstrInfo::McasmInstrInfo(const McasmSubtarget &STI)
    : McasmGenInstrInfo(STI, RI, Mcasm::ADJCALLSTACKDOWN32,
                        Mcasm::ADJCALLSTACKUP32, -1, -1),
      RI(STI.getTargetTriple()) { // Construct RI with Triple
  MCASM_DEBUG_LOG("DEBUG: McasmInstrInfo constructor called\n");
}

// Direct branches carry their comparison operands, with no flags register.
// Keep the opcode first in Cond so generic CFG passes can reverse or reproduce
// the test. Indirect branches, tail calls and inline assembly remain opaque.
static unsigned oppositeBranch(unsigned Opc) {
  switch (Opc) {
  case Mcasm::JE32ri: return Mcasm::JNE32ri;
  case Mcasm::JNE32ri: return Mcasm::JE32ri;
  case Mcasm::JL32ri: return Mcasm::JGE32ri;
  case Mcasm::JGE32ri: return Mcasm::JL32ri;
  case Mcasm::JG32ri: return Mcasm::JLE32ri;
  case Mcasm::JLE32ri: return Mcasm::JG32ri;
  case Mcasm::JZ32r: return Mcasm::JNZ32r;
  case Mcasm::JNZ32r: return Mcasm::JZ32r;
  case Mcasm::JE32rr: return Mcasm::JNE32rr;
  case Mcasm::JNE32rr: return Mcasm::JE32rr;
  case Mcasm::JL32rr: return Mcasm::JGE32rr;
  case Mcasm::JGE32rr: return Mcasm::JL32rr;
  case Mcasm::JG32rr: return Mcasm::JLE32rr;
  case Mcasm::JLE32rr: return Mcasm::JG32rr;
  default: return 0;
  }
}

bool McasmInstrInfo::analyzeBranch(MachineBasicBlock &MBB,
                                   MachineBasicBlock *&TBB,
                                   MachineBasicBlock *&FBB,
                                   SmallVectorImpl<MachineOperand> &Cond,
                                   bool AllowModify) const {
  TBB = FBB = nullptr;
  Cond.clear();
  for (auto I = MBB.getFirstTerminator(); I != MBB.end(); ++I) {
    if (I->isDebugInstr())
      continue;
    unsigned Opc = I->getOpcode();
    if (FBB || I->isBundled() || (TBB && Cond.empty()))
      return true;
    if (Opc == Mcasm::JMP32) {
      if (!I->getOperand(0).isMBB())
        return true;
      (TBB ? FBB : TBB) = I->getOperand(0).getMBB();
      continue;
    }
    if (TBB || !oppositeBranch(Opc))
      return true;
    unsigned Target = I->getNumExplicitOperands() - 1;
    if (!I->getOperand(Target).isMBB())
      return true;
    TBB = I->getOperand(Target).getMBB();
    Cond.push_back(MachineOperand::CreateImm(Opc));
    for (unsigned N = 0; N < Target; ++N)
      Cond.push_back(I->getOperand(N));
  }
  return false;
}

bool McasmInstrInfo::reverseBranchCondition(
    SmallVectorImpl<MachineOperand> &Cond) const {
  unsigned Inverse = oppositeBranch(Cond.front().getImm());
  if (!Inverse)
    return true;
  Cond.front().setImm(Inverse);
  return false;
}

unsigned McasmInstrInfo::insertBranch(MachineBasicBlock &MBB,
                                     MachineBasicBlock *TBB,
                                     MachineBasicBlock *FBB,
                                     ArrayRef<MachineOperand> Cond,
                                     const DebugLoc &DL, int *BytesAdded) const {
  assert(TBB && (!Cond.empty() || !FBB));
  unsigned Opc = Cond.empty() ? Mcasm::JMP32 : Cond.front().getImm();
  auto Branch = BuildMI(MBB, MBB.end(), DL, get(Opc));
  if (!Cond.empty())
    for (const auto &MO : Cond.drop_front())
      Branch.add(MO);
  Branch.addMBB(TBB);
  if (FBB)
    BuildMI(MBB, MBB.end(), DL, get(Mcasm::JMP32)).addMBB(FBB);
  if (BytesAdded)
    *BytesAdded = get(Opc).getSize() + (FBB ? get(Mcasm::JMP32).getSize() : 0);
  return FBB ? 2 : 1;
}

unsigned McasmInstrInfo::removeBranch(MachineBasicBlock &MBB,
                                     int *BytesRemoved) const {
  unsigned Count = 0;
  if (BytesRemoved)
    *BytesRemoved = 0;
  while (Count < 2) {
    auto I = MBB.getLastNonDebugInstr();
    if (I == MBB.end() || I->isBundled() ||
        (I->getOpcode() != Mcasm::JMP32 && !oppositeBranch(I->getOpcode())))
      break;
    if (BytesRemoved)
      *BytesRemoved += I->getDesc().getSize();
    I->eraseFromParent();
    ++Count;
  }
  return Count;
}

void McasmInstrInfo::copyPhysReg(MachineBasicBlock &MBB,
                                 MachineBasicBlock::iterator MI,
                                 const DebugLoc &DL, Register DestReg,
                                 Register SrcReg, bool KillSrc,
                                 bool RenamableDest, bool RenamableSrc) const {
  bool FP = Mcasm::FPR32RegClass.contains(DestReg, SrcReg);
  if (!FP && !Mcasm::GR32RegClass.contains(DestReg, SrcReg))
    report_fatal_error("mcasm: unsupported physical register copy");
  BuildMI(MBB, MI, DL, get(FP ? Mcasm::FMOV32rr : Mcasm::MOV32rr))
      .addDef(DestReg, getRenamableRegState(RenamableDest))
      .addUse(SrcReg,
              getKillRegState(KillSrc) | getRenamableRegState(RenamableSrc));
}

void McasmInstrInfo::storeRegToStackSlot(
    MachineBasicBlock &MBB, MachineBasicBlock::iterator MI, Register SrcReg,
    bool isKill, int FrameIndex, const TargetRegisterClass *RC, Register VReg,
    MachineInstr::MIFlag Flags) const {
  DebugLoc DL;
  if (MI != MBB.end())
    DL = MI->getDebugLoc();

  bool FP = Mcasm::FPR32RegClass.hasSubClassEq(RC);
  if (!FP && !Mcasm::GR32RegClass.hasSubClassEq(RC))
    report_fatal_error("mcasm: unsupported register class for spill");
  MachineInstrBuilder MIB =
      BuildMI(MBB, MI, DL, get(FP ? Mcasm::FSPILL32 : Mcasm::MOV32mr))
          .setMIFlag(Flags);
  addFrameReference(MIB, FrameIndex, MachineMemOperand::MOStore);
  MIB.addUse(SrcReg, getKillRegState(isKill));
}

void McasmInstrInfo::loadRegFromStackSlot(MachineBasicBlock &MBB,
                                          MachineBasicBlock::iterator MI,
                                          Register DestReg, int FrameIndex,
                                          const TargetRegisterClass *RC,
                                          Register VReg, unsigned SubReg,
                                          MachineInstr::MIFlag Flags) const {
  DebugLoc DL;
  if (MI != MBB.end())
    DL = MI->getDebugLoc();

  bool FP = Mcasm::FPR32RegClass.hasSubClassEq(RC);
  if (SubReg || (!FP && !Mcasm::GR32RegClass.hasSubClassEq(RC)))
    report_fatal_error("mcasm: unsupported register class for reload");
  MachineInstrBuilder MIB =
      BuildMI(MBB, MI, DL, get(FP ? Mcasm::FRELOAD32 : Mcasm::MOV32rm), DestReg)
          .setMIFlag(Flags);
  addFrameReference(MIB, FrameIndex, MachineMemOperand::MOLoad);
}

std::optional<DestSourcePair>
McasmInstrInfo::isCopyInstrImpl(const MachineInstr &MI) const {
  if (MI.isMoveReg())
    return DestSourcePair(MI.getOperand(0), MI.getOperand(1));
  return std::nullopt;
}

// Match exactly a whole-word transfer to/from [FI]. In particular, two
// members of the same aggregate share a frame index but not a stack slot.
static Register stackSlotReg(const MachineInstr &MI, unsigned Opcode,
                             int &FrameIndex, bool PostFE = false) {
  unsigned Actual = MI.getOpcode();
  if (Actual == Mcasm::FSPILL32)
    Actual = Mcasm::MOV32mr;
  if (Actual == Mcasm::FRELOAD32)
    Actual = Mcasm::MOV32rm;
  if (Actual != Opcode || MI.getNumOperands() != Mcasm::AddrNumOperands + 1)
    return Register();
  unsigned Base = Opcode == Mcasm::MOV32rm ? 1 : 0;
  const auto &Addr = MI.getOperand(Base + Mcasm::AddrBaseReg);
  const auto &Disp = MI.getOperand(Base + Mcasm::AddrDisp);
  const auto &Reg = MI.getOperand(Base ? 0 : Mcasm::AddrNumOperands);
  if (!Disp.isImm() || (Addr.isFI() && Disp.getImm() != 0) ||
      MI.getOperand(Base + Mcasm::AddrScaleAmt).getImm() != 1 ||
      MI.getOperand(Base + Mcasm::AddrIndexReg).getReg() ||
      MI.getOperand(Base + Mcasm::AddrSegmentReg).getReg() || Reg.getSubReg() ||
      !Reg.getReg())
    return Register();
  for (const MachineMemOperand *MMO : MI.memoperands())
    if (MMO->isVolatile() || MMO->isAtomic())
      return Register();
  if (PostFE) {
    // PEI has converted offsets to slots. Only the MMO still identifies
    // the stack object unambiguously, even in a realigned frame.
    if (!MI.hasOneMemOperand())
      return Register();
    const auto *MMO = *MI.memoperands_begin();
    const auto *Stack =
        dyn_cast_or_null<FixedStackPseudoSourceValue>(MMO->getPseudoValue());
    if (!Stack || MMO->getOffset() != 0 ||
        MMO->getSize() != LocationSize::precise(4))
      return Register();
    FrameIndex = Stack->getFrameIndex();
  } else {
    if (!Addr.isFI())
      return Register();
    FrameIndex = Addr.getIndex();
  }
  return Reg.getReg();
}

Register McasmInstrInfo::isLoadFromStackSlot(const MachineInstr &MI,
                                             int &FrameIndex) const {
  return stackSlotReg(MI, Mcasm::MOV32rm, FrameIndex);
}

Register McasmInstrInfo::isLoadFromStackSlot(const MachineInstr &MI,
                                             int &FrameIndex,
                                             TypeSize &MemBytes) const {
  Register Reg = isLoadFromStackSlot(MI, FrameIndex);
  MemBytes = TypeSize::getFixed(Reg ? 4 : 0);
  return Reg;
}

Register McasmInstrInfo::isLoadFromStackSlotPostFE(const MachineInstr &MI,
                                                   int &FrameIndex) const {
  return stackSlotReg(MI, Mcasm::MOV32rm, FrameIndex, /*PostFE=*/true);
}

Register McasmInstrInfo::isStoreToStackSlot(const MachineInstr &MI,
                                            int &FrameIndex) const {
  return stackSlotReg(MI, Mcasm::MOV32mr, FrameIndex);
}

Register McasmInstrInfo::isStoreToStackSlot(const MachineInstr &MI,
                                            int &FrameIndex,
                                            TypeSize &MemBytes) const {
  Register Reg = isStoreToStackSlot(MI, FrameIndex);
  MemBytes = TypeSize::getFixed(Reg ? 4 : 0);
  return Reg;
}

Register McasmInstrInfo::isStoreToStackSlotPostFE(const MachineInstr &MI,
                                                  int &FrameIndex) const {
  return stackSlotReg(MI, Mcasm::MOV32mr, FrameIndex, /*PostFE=*/true);
}

bool McasmInstrInfo::isReMaterializableImpl(const MachineInstr &MI) const {
  if (MI.getOpcode() != Mcasm::MOV32rm)
    return TargetInstrInfo::isReMaterializableImpl(MI);
  int FI;
  if (!isLoadFromStackSlot(MI, FI))
    return false;
  const MachineFrameInfo &MFI = MI.getMF()->getFrameInfo();
  if (!MFI.isFixedObjectIndex(FI) || !MFI.isImmutableObjectIndex(FI) ||
      MFI.getObjectSize(FI) != 4)
    return false;

  // LowerCall creates separate mutable fixed objects for tail arguments.
  // Re-reading a word after an overlapping outgoing store loses its old value.
  int64_t Start = MFI.getObjectOffset(FI);
  for (int I = MFI.getObjectIndexBegin(); I < 0; ++I) {
    if (MFI.isImmutableObjectIndex(I))
      continue;
    int64_t Other = MFI.getObjectOffset(I);
    if (Other < Start + 4 && Start < Other + MFI.getObjectSize(I))
      return false;
  }
  return true;
}
