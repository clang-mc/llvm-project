; RUN: llc -mtriple=mcasm -O2 -verify-machineinstrs -o - %s | FileCheck %s --implicit-check-not=call --implicit-check-not=rem

; CHECK-LABEL: cmp_eq:
; CHECK: inline execute store success score rax vm_regs if score r0 vm_regs = r1 vm_regs
; CHECK-NEXT: ret
define i32 @cmp_eq(i32 %a, i32 %b) {
  %c = icmp eq i32 %a, %b
  %r = zext i1 %c to i32
  ret i32 %r
}

; CHECK-LABEL: cmp_ne:
; CHECK: inline execute store success score rax vm_regs unless score r0 vm_regs = r1 vm_regs
; CHECK-NEXT: ret
define i32 @cmp_ne(i32 %a, i32 %b) {
  %c = icmp ne i32 %a, %b
  %r = zext i1 %c to i32
  ret i32 %r
}

; CHECK-LABEL: cmp_slt:
; CHECK: inline execute store success score rax vm_regs if score r0 vm_regs < r1 vm_regs
; CHECK-NEXT: ret
define i32 @cmp_slt(i32 %a, i32 %b) {
  %c = icmp slt i32 %a, %b
  %r = zext i1 %c to i32
  ret i32 %r
}

; CHECK-LABEL: cmp_sgt:
; CHECK: inline execute store success score rax vm_regs if score r0 vm_regs > r1 vm_regs
; CHECK-NEXT: ret
define i32 @cmp_sgt(i32 %a, i32 %b) {
  %c = icmp sgt i32 %a, %b
  %r = zext i1 %c to i32
  ret i32 %r
}

; CHECK-LABEL: cmp_sle:
; CHECK: inline execute store success score rax vm_regs if score r0 vm_regs <= r1 vm_regs
; CHECK-NEXT: ret
define i32 @cmp_sle(i32 %a, i32 %b) {
  %c = icmp sle i32 %a, %b
  %r = zext i1 %c to i32
  ret i32 %r
}

; CHECK-LABEL: cmp_sge:
; CHECK: inline execute store success score rax vm_regs if score r0 vm_regs >= r1 vm_regs
; CHECK-NEXT: ret
define i32 @cmp_sge(i32 %a, i32 %b) {
  %c = icmp sge i32 %a, %b
  %r = zext i1 %c to i32
  ret i32 %r
}

; CHECK-LABEL: imm_eq:
; CHECK: inline execute store success score rax vm_regs if score r0 vm_regs matches -2147483648
; CHECK-NEXT: ret
define i32 @imm_eq(i32 %a) {
  %c = icmp eq i32 %a, -2147483648
  %r = zext i1 %c to i32
  ret i32 %r
}

; CHECK-LABEL: imm_ne:
; CHECK: inline execute store success score rax vm_regs unless score r0 vm_regs matches 2147483647
; CHECK-NEXT: ret
define i32 @imm_ne(i32 %a) {
  %c = icmp ne i32 %a, 2147483647
  %r = zext i1 %c to i32
  ret i32 %r
}

; CHECK-LABEL: imm_slt:
; CHECK: inline execute store success score rax vm_regs unless score r0 vm_regs matches -7..
; CHECK-NEXT: ret
define i32 @imm_slt(i32 %a) {
  %c = icmp slt i32 %a, -7
  %r = zext i1 %c to i32
  ret i32 %r
}

; CHECK-LABEL: imm_sgt:
; CHECK: inline execute store success score rax vm_regs unless score r0 vm_regs matches ..16
; CHECK-NEXT: ret
define i32 @imm_sgt(i32 %a) {
  %c = icmp sgt i32 %a, 16
  %r = zext i1 %c to i32
  ret i32 %r
}

; CHECK-LABEL: imm_sle:
; CHECK: inline execute store success score rax vm_regs unless score r0 vm_regs matches -41..
; CHECK-NEXT: ret
define i32 @imm_sle(i32 %a) {
  %c = icmp sle i32 %a, -42
  %r = zext i1 %c to i32
  ret i32 %r
}

; CHECK-LABEL: imm_sge:
; CHECK: inline execute store success score rax vm_regs unless score r0 vm_regs matches ..1233
; CHECK-NEXT: ret
define i32 @imm_sge(i32 %a) {
  %c = icmp sge i32 %a, 1234
  %r = zext i1 %c to i32
  ret i32 %r
}
