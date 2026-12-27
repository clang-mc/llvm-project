; RUN: llc -mtriple=mcasm -O2 -mcasm-compute-blocks -verify-machineinstrs -o - %s | FileCheck %s
; RUN: llc -mtriple=mcasm -O2 -verify-machineinstrs -o - %s | FileCheck %s --check-prefix=OFF --implicit-check-not="compute "
; RUN: llc -mtriple=mcasm -O2 -mcasm-compute-blocks -mcasm-compute-f32=false -verify-machineinstrs -o - %s | FileCheck %s --check-prefix=OFF --implicit-check-not="compute "
; RUN: llc -mtriple=mcasm -O0 -mcasm-compute-blocks -verify-machineinstrs -o - %s | FileCheck %s --check-prefix=OFF --implicit-check-not="compute "

; The numeric conversion is the only rounded operation. Encoding is a
; bit transfer, including for INT_MAX which rounds up to 2^31.
; OFF-LABEL: cast_si:
; OFF: call __floatsisf
; CHECK-LABEL: cast_si:
; CHECK: compute [[F:f[0-7]]] {
; CHECK-NEXT: itof %0, r0
; CHECK-NEXT: yield %0
; CHECK-NEXT: }
; CHECK-NEXT: fenc rax, [[F]]
; CHECK-NEXT: ret
define float @cast_si(i32 %x) {
  %a = sitofp i32 %x to float
  ret float %a
}

; A rounded signed cast plus 2^32 would give a wrong tie for 0x80000081.
; Split first and let only the final addition round.
; OFF-LABEL: cast_ui:
; OFF: call __floatunsisf
; CHECK-LABEL: cast_ui:
; CHECK: compute [[U:f[0-7]]] {
; CHECK-NEXT: floor_div %0, r0, 65536
; CHECK-NEXT: floor_mod %1, %0, 65536
; CHECK-NEXT: itof %2, %1
; CHECK-NEXT: floor_mod %3, r0, 65536
; CHECK-NEXT: itof %4, %3
; CHECK-NEXT: fmul %5, %2, 65536f
; CHECK-NEXT: fadd %6, %5, %4
; CHECK-NEXT: yield %6
; CHECK-NEXT: }
; CHECK-NEXT: fenc rax, [[U]]
; CHECK-NEXT: ret
define float @cast_ui(i32 %x) {
  %a = uitofp i32 %x to float
  ret float %a
}

; CHECK-LABEL: cast_nneg:
; CHECK: compute [[N:f[0-7]]] {
; CHECK-NEXT: itof %0, r0
; CHECK-NEXT: yield %0
; CHECK-NEXT: }
; CHECK-NEXT: fenc rax, [[N]]
define float @cast_nneg(i32 %x) {
  %a = uitofp nneg i32 %x to float
  ret float %a
}

; Extract the exponent and signed significand directly. Signed division
; truncates toward zero. Both pow exponents must be bounded.
; OFF-LABEL: cast_fs:
; OFF: call __fixsfsi
; CHECK-LABEL: cast_fs:
; CHECK: compute rax {
; CHECK-NEXT: floor_div %0, r0, 8388608
; CHECK-NEXT: floor_mod %1, %0, 256
; CHECK-NEXT: floor_mod %2, r0, 8388608
; CHECK-NEXT: add %3, %2, 8388608
; CHECK-NEXT: min %4, r0, 1
; CHECK-NEXT: max %5, %4, -1
; CHECK-NEXT: mul %6, %3, %5
; CHECK: min %11, %8, 24
; CHECK-NEXT: pow %12, 2, %11
; CHECK-NEXT: min %13, %10, 8
; CHECK-NEXT: pow %14, 2, %13
; CHECK-NEXT: sdiv %15, %6, %12
; CHECK-NEXT: mul %16, %15, %14
; CHECK-NEXT: yield %16
; CHECK-NEXT: }
; CHECK-NEXT: ret
define i32 @cast_fs(float %x) {
  %a = fptosi float %x to i32
  ret i32 %a
}

; Negative fractions round to zero. For x >= 2^31 subtract the bias
; from the significand first so even 0x4f7fffff produces a legal score.
; OFF-LABEL: cast_fu:
; OFF: call __fixunssfsi
; CHECK-LABEL: cast_fu:
; CHECK: compute rax {
; CHECK-NEXT: floor_div %0, r0, 8388608
; CHECK-NEXT: floor_mod %1, r0, 8388608
; CHECK-NEXT: add %2, %1, 8388608
; CHECK-NEXT: max %3, r0, 0
; CHECK-NEXT: floor_div %4, %3, 1325400064
; CHECK-NEXT: mul %5, %4, 16777216
; CHECK-NEXT: sub %6, %2, %5
; CHECK: sdiv %15, %6, %12
; CHECK-NEXT: mul %16, %15, %14
; CHECK-NEXT: yield %16
; CHECK-NEXT: }
; CHECK-NEXT: ret
define i32 @cast_fu(float %x) {
  %a = fptoui float %x to i32
  ret i32 %a
}

; A load supplies the same raw ABI bits. Do not introduce an FPR or a
; second load just because the word appears in several provider operands.
; CHECK-LABEL: cast_load:
; CHECK: mov [[BITS:r[0-9]+]], [
; CHECK-NEXT: compute rax {
; CHECK-NEXT: floor_div %0, [[BITS]], 8388608
; CHECK: floor_mod %2, [[BITS]], 8388608
; CHECK: min %4, [[BITS]], 1
; CHECK: ret
define i32 @cast_load(ptr %p) {
  %x = load volatile float, ptr %p, align 4
  %r = fptosi float %x to i32
  ret i32 %r
}

; Preserve the rounding in the intermediate float without an ABI roundtrip.
; CHECK-LABEL: cast_roundtrip:
; CHECK: compute rax {
; CHECK-NEXT: itof %0, r0
; CHECK-NEXT: ftoi %1, %0
; CHECK-NEXT: yield %1
; CHECK-NEXT: }
; CHECK-NEXT: ret
define i32 @cast_roundtrip(i32 %x) {
  %v = sitofp i32 %x to float
  %r = fptosi float %v to i32
  ret i32 %r
}

; No range diamond, zero-sign repair, or fenc/fdec pair between arithmetic
; and a cast whose defined result already guarantees finiteness.
; CHECK-LABEL: cast_product:
; CHECK-NOT: call
; CHECK-NOT: fenc
; CHECK: compute rax {
; CHECK-NEXT: fdec %0, r0
; CHECK-NEXT: fmul %1, %0, 3.5f
; CHECK-NEXT: fadd %2, %1, -2f
; CHECK-NEXT: ftoi %3, %2
; CHECK-NEXT: yield %3
; CHECK-NEXT: }
; CHECK-NEXT: ret
define i32 @cast_product(float %x) {
  %p = fmul float %x, 3.5
  %v = fadd float %p, -2.0
  %r = fptosi float %v to i32
  ret i32 %r
}

; For a computed value, obtain the high bit from trunc(x / 2^31).
; CHECK-LABEL: cast_scaled:
; CHECK: compute rax {
; CHECK: fmul %2, %1, 4.65661287E-10f
; CHECK-NEXT: ftrunc %3, %2
; CHECK-NEXT: fmul %4, %3, 4.2949673E+9f
; CHECK-NEXT: fsub %5, %1, %4
; CHECK-NEXT: ftoi %6, %5
; CHECK-NEXT: yield %6
define i32 @cast_scaled(float %x) {
  %v = fmul float %x, 3.5
  %r = fptoui float %v to i32
  ret i32 %r
}

; A finite quotient implies a finite numerator. Here the denominator is
; explicitly finite and nonzero, so the entire cast can be selected.
; CHECK-LABEL: cast_div_const:
; CHECK: compute rax {
; CHECK-NEXT: fdec %0, r0
; CHECK-NEXT: fdiv %1, %0, 3f
; CHECK-NEXT: ftoi %2, %1
; CHECK-NEXT: yield %2
define i32 @cast_div_const(float %x) {
  %q = fdiv float %x, 3.0
  %v = fptosi float %q to i32
  ret i32 %v
}

; An infinite divisor can give a perfectly defined zero. Do not assume
; the divisor is finite just because the conversion result is defined.
; CHECK-LABEL: cast_quotient:
; CHECK: call __divsf3
; CHECK: compute rax {
; CHECK-NEXT: fdec %0, rax
; CHECK-NEXT: ftoi %1, %0
define i32 @cast_quotient(float %x, float %y) {
  %q = fdiv float %x, %y
  %v = fptosi float %q to i32
  ret i32 %v
}

; CHECK-LABEL: cast_strict:
; CHECK-NOT: compute
; CHECK: call __floatsisf
define float @cast_strict(i32 %x) strictfp {
  %v = sitofp i32 %x to float
  ret float %v
}

; CHECK-LABEL: cast_denormal:
; CHECK-NOT: compute
; CHECK: call __fixsfsi
define i32 @cast_denormal(float %x) denormal_fpenv(ieee, float: preservesign) {
  %v = fptosi float %x to i32
  ret i32 %v
}

declare float @llvm.experimental.constrained.uitofp.f32.i32(i32, metadata, metadata)
; CHECK-LABEL: cast_constrained:
; CHECK-NOT: compute
; CHECK: call __floatunsisf
define float @cast_constrained(i32 %x) strictfp {
  %v = call float @llvm.experimental.constrained.uitofp.f32.i32(
      i32 %x, metadata !"round.towardzero", metadata !"fpexcept.strict")
  ret float %v
}

declare i32 @llvm.fptoui.sat.i32.f32(float)
; CHECK-LABEL: cast_saturating:
; CHECK: call __fixunssfsi
define i32 @cast_saturating(float %x) {
  %v = call i32 @llvm.fptoui.sat.i32.f32(float %x)
  ret i32 %v
}
