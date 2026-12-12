; RUN: opt -passes=slp-vectorizer -slp-threshold=-1000 -S %s | FileCheck %s
;
; Even with an artificially favorable threshold, keep the two scalar
; range checks from compiler-rt's double addition in scalar registers.
; Mcasm has no vector register file.

target datalayout = "e-p:32:32-i8:8:8-i16:16:16-i32:32:32-i64:32-f32:32-f64:32-a:0:32-n32"
target triple = "mcasm"

declare double @llvm.fabs.f64(double)

; CHECK-LABEL: define i1 @softfp(
; CHECK-NOT: <2 x
; CHECK-COUNT-2: icmp ult i64
; CHECK-NOT: <2 x
; CHECK: ret i1
define i1 @softfp(double %x, double %y) {
  %a = call double @llvm.fabs.f64(double %x)
  %b = call double @llvm.fabs.f64(double %y)
  %i = bitcast double %a to i64
  %j = bitcast double %b to i64
  %p = add nsw i64 %i, -9218868437227405312
  %q = add nsw i64 %j, -9218868437227405312
  %m = icmp ult i64 %p, -9218868437227405311
  %n = icmp ult i64 %q, -9218868437227405311
  %s = select i1 %m, i1 true, i1 %n
  ret i1 %s
}
