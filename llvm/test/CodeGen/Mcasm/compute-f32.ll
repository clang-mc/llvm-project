; RUN: llc -mtriple=mcasm -O2 -mcasm-compute-blocks -verify-machineinstrs -o - %s | FileCheck %s
; RUN: llc -mtriple=mcasm -O2 -mcasm-compute-blocks -stop-after=finalize-isel -o - %s | FileCheck %s --check-prefix=MIR
; RUN: llc -mtriple=mcasm -O2 -verify-machineinstrs -o - %s | FileCheck %s --check-prefix=OFF --implicit-check-not="compute " --implicit-check-not=fenc
; RUN: llc -mtriple=mcasm -O1 -mcasm-compute-blocks -verify-machineinstrs -o - %s | FileCheck %s --check-prefix=OFF --implicit-check-not="compute " --implicit-check-not=fenc
; RUN: llc -mtriple=mcasm -O2 -mcasm-compute-blocks -mcasm-compute-single=false -verify-machineinstrs -o - %s | FileCheck %s --check-prefix=CHAIN
target triple = "mcasm"

; A numerical conversion and two arithmetic operations fit in one
; expression. Raw i32 inputs need itof, not fdec. No domain guard.
; OFF-LABEL: int_madd:
; CHECK-LABEL: int_madd:
; CHECK-NOT: call
; CHECK: compute [[TMP:f[0-7]]] {
; CHECK-NEXT: itof %0, r0
; CHECK-NEXT: itof %1, r1
; CHECK-NEXT: fmul %2, %0, %1
; CHECK-NEXT: itof %3, r2
; CHECK-NEXT: fadd %4, %2, %3
; CHECK-NEXT: yield %4
; CHECK-NEXT: }
; CHECK-NEXT: fenc rax, [[TMP]]
; CHECK-NEXT: ret
; MIR-LABEL: name: int_madd
; MIR: :gr32, %{{[0-9]+}}:fpr32 = COMPUTE_F32
define float @int_madd(i32 %x, i32 %y, i32 %z) {
  %a = sitofp i32 %x to float
  %b = sitofp i32 %y to float
  %c = sitofp i32 %z to float
  %p = fmul float %a, %b
  %r = fadd float %p, %c
  ret float %r
}

; CHECK-LABEL: int_scale:
; CHECK: itof %0, r0
; CHECK-NEXT: fmul %1, %0, 0.25f
; CHECK-NEXT: yield %1
; CHECK: fenc rax,
; CHECK-NEXT: ret
define float @int_scale(i32 %x) {
  %a = sitofp i32 %x to float
  %r = fmul float %a, 0.25
  ret float %r
}

; Min, max and the unary operations have explicit floating-point opcodes.
; CHECK-LABEL: int_clamp:
; CHECK: itof %0, r0
; CHECK-NEXT: fmax %1, %0, 0f
; CHECK-NEXT: fmin %2, %1, 2f
; CHECK: fenc rax,
; CHECK-NEXT: ret
define float @int_clamp(i32 %x) {
  %a = sitofp i32 %x to float
  %b = call float @llvm.maxnum.f32(float %a, float 0.0)
  %r = call float @llvm.minnum.f32(float %b, float 2.0)
  ret float %r
}

; CHECK-LABEL: neg_abs:
; CHECK: fneg
; CHECK: fabs
; CHECK-NEXT: fsub
; CHECK-NEXT: fadd
; CHECK: fenc rax,
; CHECK-NEXT: ret
define float @neg_abs(i32 %x, i32 %y) {
  %a = sitofp i32 %x to float
  %b = sitofp i32 %y to float
  %c = fneg float %a
  %d = call float @llvm.fabs.f32(float %b)
  %e = fsub float %c, %d
  %r = fadd float %e, 1.0
  ret float %r
}

; Unknown binary32 inputs require finite-domain checks. For separated
; rounding, both the product and the addend must be negative for a -0.
; OFF-LABEL: madd:
; CHECK-LABEL: madd:
; CHECK: floor_div
; CHECK: floor_mod
; CHECK: add {{.*}}, 123
; CHECK-NOT: mov {{.*}}, 377
; CHECK: jg {{[a-z0-9]+}}, 377,
; CHECK: compute [[FP:f[0-7]]] {
; CHECK-NEXT: fdec %0, r0
; CHECK-NEXT: fdec %1, r1
; CHECK-NEXT: fmul %2, %0, %1
; CHECK-NEXT: fdec %3, r2
; CHECK-NEXT: fadd %4, %2, %3
; CHECK-NEXT: yield %4
; CHECK-NEXT: }
; CHECK-NEXT: fenc {{[a-z0-9]+}}, [[FP]]
; CHECK: j{{n?}}z
; CHECK-DAG: call __mulsf3
; CHECK-DAG: call __addsf3
; CHECK-DAG: floor_mod {{.*}}, 2
; CHECK-DAG: mul {{.*}}, -2147483648
; MIR-LABEL: name: madd
; MIR: :gr32, %{{[0-9]+}}:fpr32 = COMPUTE_F32
; MIR: PseudoCALL_extern &__mulsf3, csr_mcasm_32
define float @madd(float %x, float %y, float %z) {
  %r = call float @llvm.fmuladd.f32(float %x, float %y, float %z)
  ret float %r
}

; CHECK-LABEL: length:
; CHECK: compute [[FP:f[0-7]]] {
; CHECK-NEXT: fdec %0, {{r[01]}}
; CHECK-NEXT: fmul %1, %0, %0
; CHECK-NEXT: fdec %2, {{r[01]}}
; CHECK-NEXT: fmul %3, %2, %2
; CHECK-NEXT: fadd %4, %1, %3
; CHECK-NEXT: fsqrt %5, %4
; CHECK-NEXT: yield %5
; CHECK-NEXT: }
; CHECK-NEXT: fenc {{[a-z0-9]+}}, [[FP]]
; CHECK-NOT: sign.f32
; CHECK: ret
define float @length(float %x, float %y) {
  %x2 = fmul float %x, %x
  %y2 = fmul float %y, %y
  %s = fadd float %x2, %y2
  %r = call float @llvm.sqrt.f32(float %s)
  ret float %r
}

; A raw bitcast fixes a bit in the exponent. No guard is required.
; CHECK-LABEL: known_bits:
; CHECK-NOT: soft.f32
; CHECK: fdec
; CHECK-NEXT: fmul
; CHECK-NEXT: fadd
; CHECK: fenc
; CHECK-NEXT: ret
define float @known_bits(i32 %x) {
  %bits = and i32 %x, 1073741823
  %v = bitcast i32 %bits to float
  %p = fmul float %v, %v
  %r = fadd float %p, 1.0
  ret float %r
}

; Explicit finite and zero-sign contracts need no guard or repair.
; CHECK-LABEL: finite_madd:
; CHECK-NOT: floor_div
; CHECK: compute [[FP:f[0-7]]] {
; CHECK: fdec
; CHECK: fmul
; CHECK: fadd
; CHECK: fenc rax, [[FP]]
; CHECK-NEXT: ret
define float @finite_madd(float %x, float %y, float %z) {
  %p = fmul nnan ninf nsz float %x, %y
  %r = fadd nnan ninf nsz float %p, %z
  ret float %r
}

; No signed-zero contract: the same finite arithmetic may return -0.
; CHECK-LABEL: signed_madd:
; CHECK-NOT: compute
; CHECK: call __mulsf3
; CHECK: call __addsf3
define float @signed_madd(float %x, float %y, float %z) {
  %p = fmul nnan ninf float %x, %y
  %r = fadd nnan ninf float %p, %z
  ret float %r
}

; A speculated select must take the empty edge before the range check.
; CHECK-LABEL: optional:
; CHECK-NOT: compute
; CHECK: j{{n?}}z r0,
; CHECK: floor_div
; CHECK: compute f
; CHECK: fenc
define float @optional(i32 %count, float %x, float %y, float %z) {
  %empty = icmp eq i32 %count, 0
  %p = fmul float %x, %y
  %s = fadd float %p, %z
  %r = select i1 %empty, float %z, float %s
  ret float %r
}

; Preserve the original loaded bits for unrelated users. Repeated uses
; of the final arithmetic value share one encoding, including a store.
; CHECK-LABEL: dot2:
; CHECK: compute f
; CHECK: fdec
; CHECK: fmul
; CHECK: fmul
; CHECK: fadd
; CHECK: fenc
; CHECK-NOT: fenc
; CHECK: ret
define i32 @dot2(ptr %a, float %b, float %c, float %d, ptr %out) {
  %x = load float, ptr %a
  %bits = bitcast float %x to i32
  store i32 %bits, ptr %out
  %p = fmul float %x, %b
  %q = fmul float %c, %d
  %s = fadd float %p, %q
  %dst = getelementptr float, ptr %out, i32 1
  store float %s, ptr %dst
  %r = bitcast float %s to i32
  ret i32 %r
}

; For |x|, |y|, |z| < 2^31, all three stages of this polynomial
; are bounded by 2^(4*31+3). A single 2^60 cap used to reject the tree.
; CHECK-LABEL: poly:
; CHECK: floor_div
; CHECK: compute [[PF:f[0-7]]] {
; CHECK: fmul
; CHECK: fadd
; CHECK: fmul
; CHECK: fadd
; CHECK: fmul
; CHECK: fadd
; CHECK: fenc
; CHECK: ret
; CHECK: call __mulsf3
define float @poly(float %x, float %y, float %z) {
  %p = call float @llvm.fmuladd.f32(float %x, float %y, float %z)
  %q = call float @llvm.fmuladd.f32(float %p, float %x, float %y)
  %r = call float @llvm.fmuladd.f32(float %q, float %x, float %z)
  ret float %r
}

; Even one arithmetic operation beats a library call on the usual path.
; A negative zero result from underflow still needs the original sign.
; CHAIN-LABEL: scale_only:
; CHAIN-NOT: compute
; CHAIN: call __mulsf3
; CHECK-LABEL: scale_only:
; CHECK: compute f
; CHECK: fdec
; CHECK: fmul
; CHECK: fenc rax
; CHECK: jz
; CHECK: call __mulsf3
define float @scale_only(float %x) {
  %v = fmul float %x, 0.25
  ret float %v
}

; CHECK-LABEL: raw:
; CHECK-NOT: compute
; CHECK: mov rax, r0
; CHECK-NEXT: ret
define i32 @raw(float %x) {
  %r = bitcast float %x to i32
  ret i32 %r
}

; CHECK-LABEL: strict:
; CHECK-NOT: compute
; CHECK: call __mulsf3
; CHECK: call __addsf3
define float @strict(float %a, float %b, float %c) strictfp {
  %x = fmul float %a, %b
  %r = fadd float %x, %c
  ret float %r
}

; CHECK-LABEL: disabled:
; CHECK-NOT: compute
; CHECK: call __mulsf3
; CHECK: call __addsf3
define float @disabled(float %a, float %b, float %c) noinline optnone {
  %x = fmul float %a, %b
  %r = fadd float %x, %c
  ret float %r
}

declare float @llvm.fmuladd.f32(float, float, float)
declare float @llvm.sqrt.f32(float)
declare float @llvm.minnum.f32(float, float)
declare float @llvm.maxnum.f32(float, float)
declare float @llvm.fabs.f32(float)
