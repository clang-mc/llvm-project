; RUN: llc -mtriple=mcasm -O0 -verify-machineinstrs -stop-after=finalize-isel < %s | FileCheck %s --check-prefix=MIR
; RUN: llc -mtriple=mcasm -O2 -verify-machineinstrs < %s | FileCheck %s

; f32 still travels as an integer word. Named native registers are valid in
; clobber lists even though FPR32 is not a legal class for a C float input.
; MIR-LABEL: name: explicit
; MIR: INLINEASM
; MIR-SAME: implicit-def early-clobber $f0
; MIR-SAME: implicit-def early-clobber $f7
; MIR-SAME: implicit-def early-clobber $r1
; MIR-SAME: implicit-def early-clobber $x0
; CHECK-LABEL: explicit:
; CHECK: mov [rsp], x0
; CHECK: mov [[SAVED:[a-z0-9]+]], r1
; CHECK: inline scoreboard players set r1 vm_regs 99
; CHECK: add [[SAVED]], r0
; CHECK: mov x0, [rsp]
; CHECK: ret
define internal i32 @explicit(i32 %x, i32 %keep) noinline {
  call void asm sideeffect "inline scoreboard players set r1 vm_regs 99", "~{f0},~{f7},~{r1},~{x0},~{memory}"()
  %r = add i32 %keep, %x
  ret i32 %r
}

; Opaque inline commands prevent IPRA from assuming any volatile register
; survives the call, including registers outside the explicit clobber list.
; CHECK-LABEL: caller:
; CHECK: mov [[KEEP:x[0-9]+]], r2
; CHECK: call explicit
; CHECK: add rax, [[KEEP]]
define i32 @caller(i32 %x, i32 %y, i32 %keep) {
  %v = call i32 @explicit(i32 %x, i32 %y)
  %r = add i32 %v, %keep
  ret i32 %r
}
