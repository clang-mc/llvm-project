; RUN: llc -mtriple=mcasm -O0 -verify-machineinstrs -o - %s | FileCheck %s
; RUN: llc -mtriple=mcasm -O2 -mcasm-compute-blocks -verify-machineinstrs -o - %s | FileCheck %s
target triple = "mcasm"

declare float @llvm.fma.f32(float, float, float)
declare double @llvm.fma.f64(double, double, double)
declare float @llvm.experimental.constrained.fma.f32(float, float, float, metadata, metadata)
declare double @llvm.experimental.constrained.fma.f64(double, double, double, metadata, metadata)
declare float @llvm.fmuladd.f32(float, float, float)

; CHECK-LABEL: fused32:
; CHECK-NOT: __mulsf3
; CHECK-NOT: fmul
; CHECK: call fmaf{{$}}
; CHECK-NOT: __addsf3
; CHECK: ret
define float @fused32(float %x, float %y, float %z) {
  %r = call float @llvm.fma.f32(float %x, float %y, float %z)
  ret float %r
}

; CHECK-LABEL: fused64:
; CHECK-NOT: __muldf3
; CHECK-NOT: __truncdfsf2
; CHECK: call fma{{$}}
; CHECK-NOT: __adddf3
; CHECK: ret
define double @fused64(double %x, double %y, double %z) {
  %r = call double @llvm.fma.f64(double %x, double %y, double %z)
  ret double %r
}

; CHECK-LABEL: strict32:
; CHECK-NOT: __mulsf3
; CHECK: call fmaf{{$}}
; CHECK-NOT: __addsf3
; CHECK: ret
define float @strict32(float %x, float %y, float %z) strictfp {
  %r = call float @llvm.experimental.constrained.fma.f32(float %x, float %y, float %z, metadata !"round.dynamic", metadata !"fpexcept.strict")
  ret float %r
}

; CHECK-LABEL: strict64:
; CHECK-NOT: __muldf3
; CHECK: call fma{{$}}
; CHECK-NOT: __adddf3
; CHECK: ret
define double @strict64(double %x, double %y, double %z) strictfp {
  %r = call double @llvm.experimental.constrained.fma.f64(double %x, double %y, double %z, metadata !"round.dynamic", metadata !"fpexcept.strict")
  ret double %r
}

; CHECK-LABEL: optional:
; CHECK-NOT: call fmaf
; CHECK: call __mulsf3
; CHECK: call __addsf3
define float @optional(float %x, float %y, float %z) {
  %r = call float @llvm.fmuladd.f32(float %x, float %y, float %z)
  ret float %r
}
