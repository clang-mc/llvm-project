; RUN: llc -mtriple=mcasm -O3 -verify-machineinstrs -o - %s | FileCheck %s --check-prefixes=CHECK,OPT
; RUN: llc -mtriple=mcasm -O0 -verify-machineinstrs -o - %s | FileCheck %s --check-prefixes=CHECK,FAST
; RUN: llc -mtriple=mcasm -O2 -stop-after=stack-protector -o - %s | FileCheck %s --check-prefix=IR

; CHECK-LABEL: sel_i32:
; CHECK: mov rax, r2
; CHECK-NEXT: inline execute unless score r0 vm_regs matches 0.. run scoreboard players operation rax vm_regs = r1 vm_regs
; CHECK-NEXT: ret
define i32 @sel_i32(i32 %x, i32 %a, i32 %b) {
  %c = icmp slt i32 %x, 0
  %r = select i1 %c, i32 %a, i32 %b
  ret i32 %r
}

; CHECK-LABEL: sel_reg:
; CHECK: mov rax, r3
; CHECK-NEXT: inline execute if score r0 vm_regs < r1 vm_regs run scoreboard players operation rax vm_regs = r2 vm_regs
; CHECK-NEXT: ret
define i32 @sel_reg(i32 %x, i32 %y, i32 %a, i32 %b) {
  %c = icmp slt i32 %x, %y
  %r = select i1 %c, i32 %a, i32 %b
  ret i32 %r
}

; The literal belongs in the conditional write, even on the false path.
; CHECK-LABEL: sel_invert:
; CHECK: mov rax, r2
; CHECK-NEXT: inline execute unless score r0 vm_regs = r1 vm_regs run scoreboard players set rax vm_regs -2147483648
; CHECK-NEXT: ret
define i32 @sel_invert(i32 %x, i32 %y, i32 %a) {
  %c = icmp eq i32 %x, %y
  %r = select i1 %c, i32 %a, i32 -2147483648
  ret i32 %r
}

; CHECK-LABEL: sel_unsigned:
; OPT: mov rax, r0
; OPT-NEXT: add r0, -2147483648
; OPT-NEXT: inline execute unless score r0 vm_regs matches -2147483623.. run scoreboard players set rax vm_regs 2147483647
; OPT-NEXT: ret
define i32 @sel_unsigned(i32 %x) {
  %c = icmp ult i32 %x, 25
  %r = select i1 %c, i32 2147483647, i32 %x
  ret i32 %r
}

; The first write may overwrite its own predicate. The next test must
; use the updated score, without a scratch register or a materialized bool.
; CHECK-LABEL: sel_overlap:
; CHECK: mov rax, r3
; CHECK-NEXT: inline execute if score r0 vm_regs < r1 vm_regs run scoreboard players set r0 vm_regs 24
; CHECK-NEXT: inline execute if score r0 vm_regs < r1 vm_regs run scoreboard players set rax vm_regs 13
; CHECK-NEXT: sub rax, r0
; CHECK-NEXT: ret
define i32 @sel_overlap(i32 %x, i32 %y, i32 %unused, i32 %b) {
  %c = icmp slt i32 %x, %y
  %t = select i1 %c, i32 24, i32 %x
  %d = icmp slt i32 %t, %y
  %w = select i1 %d, i32 13, i32 %b
  %r = sub i32 %w, %t
  ret i32 %r
}

; CHECK-LABEL: sel_same:
; CHECK: mov rax, r1
; CHECK-NEXT: ret
define i32 @sel_same(i32 %x, i32 %y) {
  %c = icmp eq i32 %x, %y
  %r = select i1 %c, i32 %x, i32 %y
  ret i32 %r
}

; A retained branch must not turn a poison select condition into immediate UB.
; IR-LABEL: define i32 @sel_quotient(
; IR: [[COND:%.*]] = freeze i1 %c
; IR-NEXT: br i1 [[COND]],
; OPT-LABEL: sel_quotient:
; OPT-NOT: div
; OPT: {{jl|jge}} r0, r1,
; OPT: div
define i32 @sel_quotient(i32 %x, i32 %y, i32 %a, i32 %b) {
  %c = icmp slt i32 %x, %y
  %t = sdiv i32 %a, 29
  %r = select i1 %c, i32 %t, i32 %b
  ret i32 %r
}

; Indices 5 and 6 are on the stack after three double-word arguments.
; OPT-LABEL: sel_stack:
; OPT-NOT: [rsp
; OPT: {{jl|jge}} r0, r1,
; OPT-DAG: mov rax, [rsp+1]
; OPT-DAG: mov rax, [rsp]
define i32 @sel_stack(i32 %x, i32 %y, i64 %p, i64 %q, i64 %s, i32 %a, i32 %b) {
  %c = icmp slt i32 %x, %y
  %r = select i1 %c, i32 %a, i32 %b
  ret i32 %r
}

; CHECK-LABEL: sel_i64:
; OPT: {{jl|jge}} r0, r1,
; FAST-NOT: [rsp
; FAST: inline execute if score r0 vm_regs < r1 vm_regs run scoreboard players operation rax vm_regs = r2 vm_regs
; FAST-NEXT: inline execute if score r0 vm_regs < r1 vm_regs run scoreboard players operation t0 vm_regs = r3 vm_regs
; FAST-NEXT: ret
define i64 @sel_i64(i32 %x, i32 %y, i64 %a, i64 %b) {
  %c = icmp slt i32 %x, %y
  %r = select i1 %c, i64 %a, i64 %b
  ret i64 %r
}

declare i32 @unknown(i32)

; Compare inputs and the old destination survive an opaque call.
; OPT-LABEL: sel_after_call:
; OPT: sub rsp,
; OPT-DAG: mov [[X:x[0-9]+]], r0
; OPT-DAG: mov [[Y:x[0-9]+]], r1
; OPT-DAG: mov [[OLD:x[0-9]+]], r3
; OPT: call unknown
; OPT: inline execute if score [[X]] vm_regs < [[Y]] vm_regs run scoreboard players operation [[OLD]] vm_regs = [[X]] vm_regs
; OPT: add rax, [[OLD]]
; OPT: add rsp,
define i32 @sel_after_call(i32 %x, i32 %y, i32 %a, i32 %b) {
  %u = call i32 @unknown(i32 %a)
  %c = icmp slt i32 %x, %y
  %v = select i1 %c, i32 %x, i32 %b
  %r = add i32 %v, %u
  ret i32 %r
}
