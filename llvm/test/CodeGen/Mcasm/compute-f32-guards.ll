; RUN: llc -mtriple=mcasm -mcasm-compute-blocks -O2 -stop-after=stack-protector -o - %s | FileCheck %s
target triple = "mcasm"

; Keep the guard after both the early edge and the input load. Reuse one
; frozen value in the guard, both arithmetic arms and the zero-sign repair.
; CHECK-LABEL: define float @conditional(
; CHECK-NOT: freeze
; CHECK: br i1 %skip, label %done, label %body
; CHECK: body:
; CHECK-NEXT: %x = load float, ptr %ptr
; CHECK-NEXT: [[X:%[^ ]+]] = freeze float %x
; CHECK-NEXT: [[XBITS:%[^ ]+]] = bitcast float [[X]] to i32
; CHECK: br i1 {{.*}}, label %compute.f32, label %soft.f32
; CHECK: compute.f32:
; CHECK-NEXT: {{.*}} = fmul nnan ninf float [[X]],
; CHECK-NEXT: {{.*}} = fadd nnan ninf float
; CHECK: soft.f32:
; CHECK-NEXT: {{.*}} = fmul float [[X]],
; CHECK-NEXT: {{.*}} = fadd float
; CHECK: sign.f32:
; CHECK: bitcast float [[X]] to i32
; CHECK: phi float
; CHECK-NOT: load float
; CHECK: done:
; CHECK: phi float
define float @conditional(i1 %skip, ptr %ptr, float %y, float %z, ptr %out) {
entry:
  br i1 %skip, label %done, label %body
body:
  %x = load float, ptr %ptr
  %p = fmul float %x, %y
  %s = fadd float %p, %z
  br label %done
done:
  %r = phi float [ %z, %entry ], [ %s, %body ]
  store float %r, ptr %out
  ret float %r
}

; No second evaluation of a shared producer or unguarded change of bits.
; CHECK-LABEL: define float @shared(
; CHECK-NOT: compute.f32
; CHECK: %p = fmul float
; CHECK: bitcast float %p to i32
; CHECK: store i32
; CHECK: %s = fadd float %p, %z
; CHECK-NEXT: ret
define float @shared(float %x, float %y, float %z, ptr %out) {
  %p = fmul float %x, %y
  %b = bitcast float %p to i32
  store i32 %b, ptr %out
  %s = fadd float %p, %z
  ret float %s
}

; CHECK-LABEL: define float @volatile_input(
; CHECK: load volatile float
; CHECK-NOT: compute.f32
; CHECK: ret
define float @volatile_input(ptr %ptr, float %y, float %z) {
  %x = load volatile float, ptr %ptr
  %p = fmul float %x, %y
  %r = fadd float %p, %z
  ret float %r
}

; CHECK-LABEL: define float @callback_input(
; CHECK: call float @get()
; CHECK-NOT: compute.f32
; CHECK: ret
define float @callback_input(float %y, float %z) {
  %x = call float @get()
  %p = fmul float %x, %y
  %r = fadd float %p, %z
  ret float %r
}

; CHECK-LABEL: define float @interleaved(
; CHECK: fmul float
; CHECK-NEXT: call void @action()
; CHECK-NEXT: %r = fadd float
; CHECK-NOT: compute.f32
; CHECK: ret
define float @interleaved(float %x, float %y, float %z) {
  %p = fmul float %x, %y
  call void @action()
  %r = fadd float %p, %z
  ret float %r
}

; CHECK-LABEL: define float @no_contract(
; CHECK-NOT: compute.f32
; CHECK: call float @llvm.fma.f32
; CHECK-NEXT: ret
define float @no_contract(float %x, float %y, float %z) {
  %r = call float @llvm.fma.f32(float %x, float %y, float %z)
  ret float %r
}

; CHECK-LABEL: define float @non_ieee(
; CHECK-NOT: compute.f32
; CHECK: ret
define float @non_ieee(float %x, float %y, float %z) denormal_fpenv(ieee, float: preservesign) {
  %p = fmul float %x, %y
  %r = fadd float %p, %z
  ret float %r
}

; The old fixed 2^60 bound could overflow the second product. All three
; operands can instead be bounded by 2^42 (biased exponent <= 168).
; CHECK-LABEL: define float @triple_product(
; CHECK: icmp sle i32 {{.*}}, 168
; CHECK-NEXT: br i1 {{.*}}, label %compute.f32, label %soft.f32
; CHECK: compute.f32:
; CHECK: fmul nnan ninf float
; CHECK-NEXT: fmul nnan ninf float
; CHECK: soft.f32:
; CHECK: fmul float
; CHECK-NEXT: fmul float
; CHECK: ret
define float @triple_product(float %x, float %y, float %z) {
  %p = fmul float %x, %y
  %r = fmul float %p, %z
  ret float %r
}

; Even with the input bounded by one this intermediate exceeds 2^127.
; CHECK-LABEL: define float @too_large(
; CHECK-NOT: compute.f32
; CHECK: ret
define float @too_large(float %x) {
  %p = fmul float %x, 0x47E0000000000000
  %r = fmul float %p, 2.000000e+00
  ret float %r
}

; DAG sharing must not lead to exponentially large provider trees.
; CHECK-LABEL: define float @repeated(
; CHECK-NOT: compute.f32
; CHECK: ret
define float @repeated(float %x, float %y) {
  %p = fmul float %x, %y
  %q = fadd float %p, %p
  %s = fadd float %q, %q
  %t = fadd float %s, %s
  %r = fadd float %t, %t
  ret float %r
}

; An empty function needs no register bank or frame setup.
; CHECK-LABEL: define void @empty(
; CHECK-NEXT: ret void
define void @empty() {
  ret void
}

declare void @action()
declare float @get()
declare float @llvm.fma.f32(float, float, float)
