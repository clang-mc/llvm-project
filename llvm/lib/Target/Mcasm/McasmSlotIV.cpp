//===-- McasmSlotIV.cpp - Keep address inductions in heap slots -----------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// C pointers and GEPs use bytes. The final address of a naturally aligned
// word access is floor(ptr / 4). Carrying this quotient around a loop removes
// both a divide and the copy needed to keep the byte pointer alive.
//
//===----------------------------------------------------------------------===//

#include "MCTargetDesc/McasmBaseInfo.h"
#include "Mcasm.h"
#include "McasmInstrInfo.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/CodeGen/MachineDominators.h"
#include "llvm/CodeGen/MachineFunctionPass.h"
#include "llvm/CodeGen/MachineInstrBuilder.h"
#include "llvm/CodeGen/MachineLoopInfo.h"
#include "llvm/CodeGen/MachineRegisterInfo.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/MathExtras.h"

using namespace llvm;

static cl::opt<bool> EnableSlotIV("mcasm-slot-iv", cl::Hidden, cl::init(true),
                                  cl::desc("Keep Mcasm address IVs in slots"));

namespace {

// Reject arithmetic division, escaped addresses, and partial-word accesses.
// In particular a second use of the quotient as store DATA is an escape.
static bool isWordAddress(const MachineOperand &MO) {
  const MachineInstr &MI = *MO.getParent();
  unsigned Op = MI.getOpcode();
  if (Op != Mcasm::MOV32rm && Op != Mcasm::MOV32mr && Op != Mcasm::MOV32mi)
    return false;
  unsigned Base = Op == Mcasm::MOV32rm ? 1 : 0;
  if (MO.getOperandNo() != Base || MO.getSubReg() || MO.isUndef() ||
      MI.getOperand(Base + Mcasm::AddrIndexReg).getReg() ||
      MI.getOperand(Base + Mcasm::AddrSegmentReg).getReg() ||
      !MI.getOperand(Base + Mcasm::AddrDisp).isImm() ||
      MI.getOperand(Base + Mcasm::AddrDisp).getImm() || !MI.hasOneMemOperand())
    return false;
  const MachineMemOperand *MMO = *MI.memoperands_begin();
  return MMO->getAddrSpace() == 0 && !MMO->isAtomic() && !MMO->isVolatile() &&
         MMO->getAlign() >= Align(4) &&
         MMO->getSize() == LocationSize::precise(4);
}

// Share conversions between sibling loops only when an earlier setup
// dominates the new preheader. Keep the incoming byte register untouched.
using QuotientMap = SmallDenseMap<Register, Register, 4>;

static bool isSlotDivision(const MachineInstr &MI) {
  return MI.getOpcode() == Mcasm::DIV32ri && MI.getOperand(2).isImm() &&
         MI.getOperand(2).getImm() == 4;
}

// Validate the entire use graph before changing any units. A header may
// transfer its IV to a second loop on an exit edge (e.g. a guarded reduction
// resuming in software). In that case both loops must agree on the units.
class SlotPlan {
  MachineRegisterInfo &MRI;
  MachineLoopInfo &MLI;
  MachineDominatorTree &MDT;
  MachineOperand *Start = nullptr;
  MachineBasicBlock *Pre = nullptr;
  SmallVector<MachineInstr *, 8> Scaled;
  SmallVector<MachineInstr *, 4> Divs;
  SmallVector<MachineOperand *, 4> Invariants;

  struct Address {
    Register Reg;
    int64_t Offset;
    Register Index;
  };

  bool trace(MachineInstr &Phi, MachineOperand *Incoming = nullptr) {
    if (Phi.getNumExplicitOperands() != 5)
      return false;
    MachineBasicBlock *Header = Phi.getParent();
    MachineLoop *Loop = MLI.getLoopFor(Header);
    if (!Loop || Loop->getHeader() != Header)
      return false;
    MachineBasicBlock *Entry = Loop->getLoopPreheader();
    MachineBasicBlock *Latch = Loop->getLoopLatch();
    if (!Entry || !Latch)
      return false;
    unsigned Init = Phi.getOperand(2).getMBB() == Entry ? 1 : 3;
    MachineOperand &Input = Phi.getOperand(Init);
    if (!Input.getReg().isVirtual() ||
        MRI.getRegClass(Input.getReg()) != &Mcasm::GR32RegClass ||
        Input.getSubReg() || Input.isUndef() ||
        Phi.getOperand(Init + 1).getMBB() != Entry ||
        Phi.getOperand(5 - Init).getMBB() != Latch)
      return false;
    if (Incoming) {
      if (Incoming != &Input)
        return false;
    } else {
      Pre = Entry;
      Start = &Input;
    }

    SmallDenseSet<Register, 4> Required;
    MachineInstr *Anchor = nullptr;
    bool Step = false;
    SmallVector<Address, 8> Queue{{Phi.getOperand(0).getReg(), 0, Register()}};
    while (!Queue.empty()) {
      auto [Reg, Offset, Dynamic] = Queue.pop_back_val();
      if (!Reg.isVirtual() || MRI.getRegClass(Reg) != &Mcasm::GR32RegClass)
        return false;
      Scaled.push_back(MRI.getVRegDef(Reg));
      for (MachineOperand &Use : MRI.use_nodbg_operands(Reg)) {
        if (Use.getSubReg() || Use.isUndef() || Use.isImplicit())
          return false;
        MachineInstr &MI = *Use.getParent();
        unsigned N = Use.getOperandNo();
        if (&MI == &Phi) {
          if (N != 4 - Init || Dynamic || !Offset)
            return false;
          Step = true;
          continue;
        }
        if (MI.isPHI()) {
          if (Incoming || Dynamic || !trace(MI, &Use))
            return false;
          continue;
        }
        if (!Loop->contains(MI.getParent()))
          return false;
        unsigned Op = MI.getOpcode();
        if (N == 1 && isSlotDivision(MI)) {
          Register Slot = MI.getOperand(0).getReg();
          if (!Slot.isVirtual() || MRI.use_nodbg_empty(Slot))
            return false;
          for (MachineOperand &Addr : MRI.use_nodbg_operands(Slot)) {
            if (!isWordAddress(Addr))
              return false;
            MachineBasicBlock *BB = Addr.getParent()->getParent();
            if (!Dynamic && (BB == Header || (Incoming && BB == Latch)))
              Anchor = Addr.getParent();
            if (Dynamic && BB == Header)
              Required.insert(Dynamic);
          }
          Divs.push_back(&MI);
          continue;
        }
        if (Dynamic)
          return false;
        if (Op == Mcasm::ADD32rr && (N == 1 || N == 2)) {
          MachineOperand &Other = MI.getOperand(3 - N);
          Register Index = Other.getReg();
          if (!Index.isVirtual() || Other.getSubReg() || Other.isUndef() ||
              MRI.getRegClass(Index) != &Mcasm::GR32RegClass ||
              !MDT.dominates(MRI.getVRegDef(Index)->getParent(), Pre))
            return false;
          Invariants.push_back(&Other);
          Queue.push_back({MI.getOperand(0).getReg(), Offset, Index});
          continue;
        }
        if (N != 1 || (Op != Mcasm::ADD32ri && Op != Mcasm::SUB32ri) ||
            !MI.getOperand(2).isImm())
          return false;
        int64_t Delta = MI.getOperand(2).getImm();
        if (!isInt<32>(Delta))
          return false;
        if (Op == Mcasm::SUB32ri)
          Delta = -Delta;
        if (Delta % 4 || !isInt<27>(Offset + Delta))
          return false;
        Queue.push_back(
            {MI.getOperand(0).getReg(), Offset + Delta, Register()});
      }
    }

    // Never pay for a conditional or continuation-only index in the hot
    // preheader. The same index may also be needed on cold paths.
    if (!Incoming && llvm::any_of(Invariants, [&](const MachineOperand *MO) {
          return !Required.contains(MO->getReg());
        }))
      return false;

    // An early-exiting call could observe an indexed access and bypass
    // the word that constrains its base on the first iteration.
    if (!Incoming && Anchor && !Invariants.empty())
      for (const MachineInstr &MI : *Header) {
        if (&MI == Anchor)
          break;
        if (MI.isCall() || MI.isInlineAsm())
          return false;
      }

    // Wrapping an arbitrary i32 recurrence and dividing afterwards does
    // not commute with dividing the step. Require a real aligned access
    // at a constant displacement on EVERY backedge. The first access must
    // also run on loop entry, so setup never runs on a zero-trip bypass.
    //
    // A C ABI address is in the 32 MiB heap. With the bounded offsets above
    // an observed IV is within 64 MiB of that range. One update and a
    // transfer to a continuation loop stay well inside signed i32, even
    // when the continuation first dereferences its IV at the latch. A
    // dynamic offset reaching another valid word must itself be aligned,
    // and cannot wrap a bounded IV back into the heap.
    return Anchor && Step;
  }

  void scale(MachineOperand &Use, const TargetInstrInfo &TII,
             QuotientMap &Quotients) {
    Register R = Use.getReg();
    Register &Q = Quotients[R];
    if (!Q || !MDT.dominates(MRI.getVRegDef(Q)->getParent(), Pre)) {
      Q = MRI.createVirtualRegister(&Mcasm::GR32RegClass);
      BuildMI(*Pre, Pre->getFirstTerminator(), Use.getParent()->getDebugLoc(),
              TII.get(Mcasm::DIV32ri), Q)
          .addReg(R)
          .addImm(4);
      MRI.clearKillFlags(R);
    }
    Use.setReg(Q);
    Use.setIsKill(false);
  }

public:
  SlotPlan(MachineRegisterInfo &MRI, MachineLoopInfo &MLI,
           MachineDominatorTree &MDT)
      : MRI(MRI), MLI(MLI), MDT(MDT) {}

  bool promote(MachineInstr &Phi, const TargetInstrInfo &TII,
               QuotientMap &Quotients) {
    if (!trace(Phi))
      return false;
    scale(*Start, TII, Quotients);
    for (MachineOperand *MO : Invariants)
      scale(*MO, TII, Quotients);
    for (MachineInstr *MI : Scaled) {
      MRI.markUsesInDebugValueAsUndef(MI->getOperand(0).getReg());
      if (MI->isPHI())
        continue;
      MI->clearFlag(MachineInstr::NoSWrap);
      MI->clearFlag(MachineInstr::NoUWrap);
      if (MI->getOpcode() != Mcasm::ADD32rr) {
        MachineOperand &Imm = MI->getOperand(2);
        Imm.setImm(Imm.getImm() / 4);
      }
    }
    for (MachineInstr *MI : Divs) {
      Register R = MI->getOperand(1).getReg();
      // A lone constant displacement belongs in the memory operand.
      MachineInstr *Add = MRI.getVRegDef(R);
      Register Dst = MI->getOperand(0).getReg();
      if (Add->getOpcode() == Mcasm::ADD32ri && MRI.hasOneNonDBGUse(R) &&
          MRI.hasOneNonDBGUse(Dst)) {
        MachineOperand &Base = *MRI.use_nodbg_operands(Dst).begin();
        Base.getParent()
            ->getOperand(Base.getOperandNo() + Mcasm::AddrDisp)
            .setImm(Add->getOperand(2).getImm());
        R = Add->getOperand(1).getReg();
        MRI.markUsesInDebugValueAsUndef(Dst);
      }
      MRI.replaceRegWith(Dst, R);
      MI->eraseFromParent();
      MRI.clearKillFlags(R);
    }
    return true;
  }

  // LSR also leaves base + i*4 when i doubles as a loop counter. Preserve
  // the counter and change just the addressing expression. The first word
  // constrains the base and a word on every subsequent iteration guarantees
  // that the scale cannot overflow before the next observed address.
  bool foldIndex(MachineInstr &Div, const TargetInstrInfo &TII,
                 QuotientMap &Quotients) {
    Register Slot = Div.getOperand(0).getReg();
    Register Addr = Div.getOperand(1).getReg();
    if (!Slot.isVirtual() || !Addr.isVirtual() || !MRI.hasOneNonDBGUse(Slot) ||
        !MRI.hasOneNonDBGUse(Addr))
      return false;
    MachineOperand &Mem = *MRI.use_nodbg_operands(Slot).begin();
    MachineBasicBlock *BB = Div.getParent();
    if (!isWordAddress(Mem) || Mem.getParent()->getParent() != BB)
      return false;
    MachineLoop *Loop = MLI.getLoopFor(BB);
    if (!Loop)
      return false;
    auto *Latch = Loop->getLoopLatch();
    Pre = Loop->getLoopPreheader();
    if (!Pre || !Latch ||
        (BB != Loop->getHeader() &&
         (BB != Latch || Loop->getExitingBlock() != BB)))
      return false;
    auto def = [&](MachineOperand &MO) -> MachineInstr * {
      if (!MO.isReg() || !MO.getReg().isVirtual() || MO.isUndef() ||
          MO.getSubReg())
        return nullptr;
      return MRI.getVRegDef(MO.getReg());
    };
    MachineInstr *Add = def(Div.getOperand(1));
    if (!Add || Add->getOpcode() != Mcasm::ADD32rr)
      return false;
    unsigned IndexOp = 1;
    MachineInstr *Mul = def(Add->getOperand(1));
    if (!Mul || Mul->getOpcode() != Mcasm::MUL32ri) {
      Mul = def(Add->getOperand(2));
      IndexOp = 2;
    }
    if (!Mul || Mul->getOpcode() != Mcasm::MUL32ri ||
        !Mul->getOperand(2).isImm() || Mul->getOperand(2).getImm() != 4)
      return false;
    MachineInstr *Phi = def(Mul->getOperand(1));
    if (!Phi || !Phi->isPHI() || Phi->getParent() != Loop->getHeader() ||
        Phi->getNumExplicitOperands() != 5)
      return false;
    unsigned Init = Phi->getOperand(2).getMBB() == Pre ? 1 : 3;
    MachineInstr *Zero = def(Phi->getOperand(Init));
    MachineInstr *Step = def(Phi->getOperand(4 - Init));
    if (Phi->getOperand(Init + 1).getMBB() != Pre ||
        Phi->getOperand(5 - Init).getMBB() != Latch || !Zero ||
        Zero->getOpcode() != Mcasm::MOV32ri || !Zero->getOperand(1).isImm() ||
        Zero->getOperand(1).getImm() || !Step ||
        Step->getOpcode() != Mcasm::ADD32ri ||
        def(Step->getOperand(1)) != Phi || !Step->getOperand(2).isImm() ||
        Step->getOperand(2).getImm() != 1)
      return false;
    MachineOperand &Base = Add->getOperand(3 - IndexOp);
    MachineInstr *BaseDef = def(Base);
    if (!BaseDef || !MDT.dominates(BaseDef->getParent(), Pre))
      return false;
    if (BaseDef->getOpcode() == Mcasm::ADD32ri &&
        BaseDef->getOperand(2).isImm() && def(BaseDef->getOperand(1))) {
      int64_t Offset = BaseDef->getOperand(2).getImm();
      if (isInt<27>(Offset) && Offset % 4 == 0) {
        Mem.getParent()
            ->getOperand(Mem.getOperandNo() + Mcasm::AddrDisp)
            .setImm(Offset / 4);
        Base.setReg(BaseDef->getOperand(1).getReg());
      }
    }
    scale(Base, TII, Quotients);
    MachineOperand &Index = Add->getOperand(IndexOp);
    Index.setReg(Phi->getOperand(0).getReg());
    MRI.clearKillFlags(Index.getReg());
    MRI.markUsesInDebugValueAsUndef(Addr);
    MRI.markUsesInDebugValueAsUndef(Slot);
    Add->clearFlag(MachineInstr::NoSWrap);
    Add->clearFlag(MachineInstr::NoUWrap);
    MRI.replaceRegWith(Slot, Addr);
    Div.eraseFromParent();
    return true;
  }
};

class McasmSlotIV final : public MachineFunctionPass {
public:
  static char ID;
  McasmSlotIV() : MachineFunctionPass(ID) {}
  StringRef getPassName() const override {
    return "Mcasm slot address induction";
  }
  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.setPreservesCFG();
    AU.addRequired<MachineDominatorTreeWrapperPass>();
    AU.addRequired<MachineLoopInfoWrapperPass>();
    MachineFunctionPass::getAnalysisUsage(AU);
  }
  bool runOnMachineFunction(MachineFunction &MF) override {
    MachineRegisterInfo &MRI = MF.getRegInfo();
    if (!EnableSlotIV || !MRI.isSSA() || skipFunction(MF.getFunction()))
      return false;
    auto &MLI = getAnalysis<MachineLoopInfoWrapperPass>().getLI();
    auto &MDT = getAnalysis<MachineDominatorTreeWrapperPass>().getDomTree();
    const auto &TII = *MF.getSubtarget().getInstrInfo();
    bool Changed = false;
    QuotientMap Quotients;
    // Promotion may erase the first non-PHI, invalidating phis().end().
    for (MachineBasicBlock &BB : MF)
      for (MachineInstr &Phi : BB) {
        if (!Phi.isPHI())
          break;
        Changed |= SlotPlan(MRI, MLI, MDT).promote(Phi, TII, Quotients);
      }
    for (MachineBasicBlock &BB : MF)
      for (MachineInstr &MI : make_early_inc_range(BB))
        if (isSlotDivision(MI))
          Changed |= SlotPlan(MRI, MLI, MDT).foldIndex(MI, TII, Quotients);
    return Changed;
  }
};
char McasmSlotIV::ID = 0;
} // namespace

Pass *llvm::createMcasmSlotIVPass() { return new McasmSlotIV(); }
