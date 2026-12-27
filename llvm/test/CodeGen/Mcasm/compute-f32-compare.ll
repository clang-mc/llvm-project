; RUN: llc -mtriple=mcasm -O2 -mcasm-compute-blocks -verify-machineinstrs < %s | FileCheck %s
; RUN: llc -mtriple=mcasm -O2 -mcasm-compute-blocks -mcasm-compute-f32=false -verify-machineinstrs < %s | FileCheck %s --check-prefix=SOFT
; RUN: llc -mtriple=mcasm -O2 -verify-machineinstrs < %s | FileCheck %s --check-prefix=SOFT

; The sign/magnitude key maps both zeros to zero. The extra conditions
; reject NaNs outside the inclusive [-inf,+inf] interval.
; CHECK-LABEL: ordered_lt:
; CHECK-NOT: call
; CHECK: compute
; CHECK: mul {{.*}}, 2147483647
; CHECK: sub
; CHECK: compute
; CHECK: mov rax, 0
; CHECK-NEXT: inline execute if score [[X:r[0-9]+]] vm_regs < [[Y:r[0-9]+]] vm_regs if score [[X]] vm_regs matches -2139095040.. if score [[Y]] vm_regs matches ..2139095040 run scoreboard players set rax vm_regs 1
; CHECK-NEXT: ret
; SOFT-LABEL: ordered_lt:
; SOFT: call __ltsf2
define i32 @ordered_lt(float %x, float %y) {
  %p = fcmp olt float %x, %y
  %r = zext i1 %p to i32
  ret i32 %r
}

; Unordered comparisons reverse the default, including when a NaN fails
; an early predicate. The output must not reuse a live input on init.
; CHECK-LABEL: unordered_ge:
; CHECK: mov rax, 1
; CHECK-NEXT: inline execute if score {{.*}} run scoreboard players set rax vm_regs 0
; CHECK-NEXT: ret
define i32 @unordered_ge(float %x, float %y) {
  %p = fcmp uge float %x, %y
  %r = zext i1 %p to i32
  ret i32 %r
}

; CHECK-LABEL: choose:
; CHECK: mov rax, 77
; CHECK-NEXT: inline execute if score {{.*}} run scoreboard players operation rax vm_regs = {{.*}} vm_regs
; CHECK-NEXT: ret
define i32 @choose(float %x, float %y, i32 %v) {
  %p = fcmp ole float %x, %y
  %r = select i1 %p, i32 %v, i32 77
  ret i32 %r
}

; CHECK-LABEL: strict:
; CHECK-NOT: compute
; CHECK: call __ltsf2
define i32 @strict(float %x, float %y) strictfp {
  %p = call i1 @llvm.experimental.constrained.fcmp.f32(float %x, float %y, metadata !"olt", metadata !"fpexcept.strict") strictfp
  %r = zext i1 %p to i32
  ret i32 %r
}
