; RUN: llc -mtriple=mcasm -O0 -verify-machineinstrs -o - %s | FileCheck %s
; RUN: llc -mtriple=mcasm -O2 -mcasm-compute-blocks -verify-machineinstrs -o - %s | FileCheck %s
;
; Clang produces these intrinsics before linking. Even nsz permits NaNs, so
; minnum/maxnum still need the libc semantics for a single NaN argument.

declare float @llvm.minnum.f32(float, float)
declare float @llvm.maxnum.f32(float, float)
declare double @llvm.minnum.f64(double, double)
declare double @llvm.maxnum.f64(double, double)
declare float @llvm.atan2.f32(float, float)
declare float @llvm.asin.f32(float)
declare float @llvm.acos.f32(float)

define float @min32(float %x, float %y) {
; CHECK-LABEL: min32:
; CHECK: call fminf{{$}}
  %r = call float @llvm.minnum.f32(float %x, float %y)
  ret float %r
}

define float @max32(float %x, float %y) {
; CHECK-LABEL: max32:
; CHECK: call fmaxf{{$}}
  %r = call nsz float @llvm.maxnum.f32(float %x, float %y)
  ret float %r
}

define double @min64(double %x, double %y) {
; CHECK-LABEL: min64:
; CHECK-NOT: __truncdfsf2
; CHECK: call fmin{{$}}
; CHECK-NOT: __extendsfdf2
  %r = call double @llvm.minnum.f64(double %x, double %y)
  ret double %r
}

define double @max64(double %x, double %y) {
; CHECK-LABEL: max64:
; CHECK-NOT: __truncdfsf2
; CHECK: call fmax{{$}}
; CHECK-NOT: __extendsfdf2
  %r = call double @llvm.maxnum.f64(double %x, double %y)
  ret double %r
}

define float @atan2_32(float %y, float %x) {
; CHECK-LABEL: atan2_32:
; CHECK: call atan2f{{$}}
  %r = call float @llvm.atan2.f32(float %y, float %x)
  ret float %r
}

define float @asin32(float %x) {
; CHECK-LABEL: asin32:
; CHECK: call asinf{{$}}
  %r = call float @llvm.asin.f32(float %x)
  ret float %r
}

define float @acos32(float %x) {
; CHECK-LABEL: acos32:
; CHECK: call acosf{{$}}
  %r = call float @llvm.acos.f32(float %x)
  ret float %r
}
