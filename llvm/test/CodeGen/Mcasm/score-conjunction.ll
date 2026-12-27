; RUN: llc -mtriple=mcasm -O2 -verify-machineinstrs < %s | FileCheck %s --implicit-check-not=bit_and --implicit-check-not=rem

; An early failed condition skips the rest of execute. Give the result
; an explicit fallback instead of chaining execute store success.
; CHECK-LABEL: both:
; CHECK: mov rax, 0
; CHECK-NEXT: inline execute if score r0 vm_regs < r1 vm_regs if score r2 vm_regs matches 5.. run scoreboard players set rax vm_regs 1
; CHECK-NEXT: ret
define i32 @both(i32 %x, i32 %y, i32 %z) {
  %a = icmp slt i32 %x, %y
  %b = icmp sge i32 %z, 5
  %c = and i1 %a, %b
  %r = zext i1 %c to i32
  ret i32 %r
}

; CHECK-LABEL: either:
; CHECK-DAG: add r1, -2147483648
; CHECK-DAG: add r2, -2147483648
; CHECK-DAG: mov rax, 1
; CHECK: inline execute unless score r0 vm_regs matches 3 if score r1 vm_regs >= r2 vm_regs run scoreboard players set rax vm_regs 0
; CHECK-NEXT: ret
define i32 @either(i32 %x, i32 %y, i32 %z) {
  %a = icmp eq i32 %x, 3
  %b = icmp ult i32 %y, %z
  %c = or i1 %a, %b
  %r = zext i1 %c to i32
  ret i32 %r
}

; A signed immediate branch is not a register/register comparison. Branch
; placement is free to invert the test, without loading the constant.
; CHECK-LABEL: guard:
; CHECK-NOT: mov
; CHECK: j{{[a-z]+}} r0, {{-?[0-9]+}}, .LBB
define i32 @guard(i32 %x) {
  %a = icmp slt i32 %x, 377
  br i1 %a, label %exit, label %work
work:
  %y = call i32 @effect(i32 %x)
  ret i32 %y
exit:
  ret i32 0
}
declare i32 @effect(i32)
