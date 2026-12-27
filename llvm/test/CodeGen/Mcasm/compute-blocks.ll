; RUN: llc -mtriple=mcasm -O2 -mcasm-compute-blocks -verify-machineinstrs -o - %s | FileCheck %s
; RUN: llc -mtriple=mcasm -O2 -verify-machineinstrs -o - %s | FileCheck %s --check-prefix=OFF --implicit-check-not="compute "
; RUN: llc -mtriple=mcasm -O0 -mcasm-compute-blocks -verify-machineinstrs -o - %s | FileCheck %s --check-prefix=OFF --implicit-check-not="compute "
target triple = "mcasm"

; OFF-LABEL: clip:
; CHECK-LABEL: clip:
; CHECK: compute rax {
; CHECK-NEXT: sdiv %0, r0, r1
; CHECK-NEXT: max %1, %0, 0
; CHECK-NEXT: min %2, %1, 255
; CHECK-NEXT: yield %2
; CHECK-NEXT: }
; CHECK-NEXT: ret
define i32 @clip(i32 %x, i32 %y) {
  %q = sdiv i32 %x, %y
  %m = call i32 @llvm.smax.i32(i32 %q, i32 0)
  %r = call i32 @llvm.umin.i32(i32 %m, i32 255)
  ret i32 %r
}

; CHECK-LABEL: scale:
; CHECK: compute rax {
; CHECK-NEXT: itof %0, r0
; CHECK-NEXT: fmul %1, %0, 0.25f
; CHECK-NEXT: ftoi %2, %1
; CHECK-NEXT: yield %2
define i32 @scale(i32 %x) {
  %a = sitofp i32 %x to float
  %b = fmul float %a, 0.25
  %r = fptosi float %b to i32
  ret i32 %r
}

; A defined fptosi of a product excludes NaN and infinity in both operands.
; Decode the ABI bits and keep the product inside the conversion.
; CHECK-LABEL: bits:
; CHECK: compute rax {
; CHECK-NEXT: fdec %0, r0
; CHECK-NEXT: fmul %1, %0, 0.25f
; CHECK-NEXT: ftoi %2, %1
; CHECK-NEXT: yield %2
; CHECK-NEXT: }
; CHECK-NEXT: ret
define i32 @bits(float %x) {
  %b = fmul float %x, 0.25
  %r = fptosi float %b to i32
  ret i32 %r
}

; CHECK-LABEL: dot:
; CHECK: compute rax {
; CHECK: floor_div %0, {{r[01]}}, 16777216
; CHECK: floor_mod %1, %0, 256
; CHECK: mul
; CHECK: yield %20
; CHECK-NEXT: }
; CHECK-NEXT: ret
define i32 @dot(i32 %x, i32 %y) {
  %a = bitcast i32 %x to <4 x i8>
  %b = bitcast i32 %y to <4 x i8>
  %p = zext <4 x i8> %a to <4 x i32>
  %q = zext <4 x i8> %b to <4 x i32>
  %m = mul <4 x i32> %p, %q
  %r = call i32 @llvm.vector.reduce.add.v4i32(<4 x i32> %m)
  ret i32 %r
}

; Repack with a signed high byte to keep intermediate values in range.
; CHECK-LABEL: sat4:
; CHECK: compute rax {
; CHECK: min %5, %4, 255
; CHECK: sub %8, %7, 128
; CHECK: yield %30
; CHECK-NEXT: }
; CHECK-NEXT: ret
define i32 @sat4(i32 %x, i32 %y) {
  %a = bitcast i32 %x to <4 x i8>
  %b = bitcast i32 %y to <4 x i8>
  %p = call <4 x i8> @llvm.uadd.sat.v4i8(<4 x i8> %a, <4 x i8> %b)
  %r = bitcast <4 x i8> %p to i32
  ret i32 %r
}

; A signed no-wrap fact is sufficient even without masks.
; CHECK-LABEL: affine:
; CHECK: compute rax {
; CHECK-NEXT: mul %0,
; CHECK-NEXT: add %1,
; CHECK-NEXT: max %2, %1, 0
; CHECK-NEXT: min %3, %2, 255
define i32 @affine(i32 %x, i32 %y, i32 %z) {
  %p = mul nsw i32 %x, %y
  %q = add nsw i32 %p, %z
  %m = call i32 @llvm.smax.i32(i32 %q, i32 0)
  %r = call i32 @llvm.umin.i32(i32 %m, i32 255)
  ret i32 %r
}

; A potentially wrapping input must remain a real register use.
; CHECK-LABEL: cut:
; CHECK: add [[REG:[a-z0-9]+]], 1234
; CHECK: compute rax {
; CHECK-NEXT: max %0, [[REG]], 0
; CHECK-NEXT: min %1, %0, 255
define i32 @cut(i32 %x) {
  %q = add nuw i32 %x, 1234
  %m = call i32 @llvm.smax.i32(i32 %q, i32 0)
  %r = call i32 @llvm.umin.i32(i32 %m, i32 255)
  ret i32 %r
}

; CHECK-LABEL: ratio:
; CHECK: compute rax {
; CHECK: fdiv %{{[0-9]+}},
; CHECK-NEXT: ftoi
define i32 @ratio(i32 %x, i32 %y) {
  %a = and i32 %x, 65535
  %b = and i32 %y, 255
  %c = add i32 %b, 1
  %f = uitofp i32 %a to float
  %g = uitofp i32 %c to float
  %q = fdiv float %f, %g
  %r = fptoui float %q to i32
  ret i32 %r
}

; CHECK-LABEL: wrap:
; CHECK-NOT: compute
; CHECK: ret
define i32 @wrap(i32 %x, i32 %y) {
  %p = mul i32 %x, 5
  %r = add i32 %p, %y
  ret i32 %r
}

; CHECK-LABEL: cheap:
; CHECK-NOT: compute
; CHECK: ret
define i32 @cheap(i32 %x) {
  %a = and i32 %x, 255
  %r = add i32 %a, 1
  ret i32 %r
}

declare i32 @llvm.smax.i32(i32, i32)
declare i32 @llvm.umin.i32(i32, i32)
declare i32 @llvm.vector.reduce.add.v4i32(<4 x i32>)
declare <4 x i8> @llvm.uadd.sat.v4i8(<4 x i8>, <4 x i8>)
