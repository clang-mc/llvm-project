; RUN: llc -mtriple=mcasm -O2 -mcasm-compute-blocks -stop-after=stack-protector -o - %s | FileCheck %s --implicit-check-not="reduce.f32"
target triple = "mcasm"

declare float @llvm.fmuladd.f32(float, float, float)
declare float @llvm.fma.f32(float, float, float)

; A store can alias a later load. Do not version the memory effects.
; CHECK-LABEL: define float @store(
; CHECK: store float %s, ptr %out
define float @store(ptr %a, ptr %out, i32 %n) {
entry:
  br label %loop
loop:
  %i = phi i32 [ 0, %entry ], [ %next, %loop ]
  %sum = phi float [ 0.0, %entry ], [ %s, %loop ]
  %px = getelementptr inbounds float, ptr %a, i32 %i
  %x = load float, ptr %px, align 4
  %s = call float @llvm.fmuladd.f32(float %x, float %x, float %sum)
  store float %s, ptr %out, align 4
  %next = add nuw i32 %i, 1
  %done = icmp eq i32 %next, %n
  br i1 %done, label %exit, label %loop
exit:
  ret float %s
}

; A -0 seed is outside the induction invariant.
; CHECK-LABEL: define float @seedsign(
; CHECK: %sum = phi float [ -0.000000e+00,
define float @seedsign(ptr %a, i32 %n) {
entry:
  br label %loop
loop:
  %i = phi i32 [ 0, %entry ], [ %next, %loop ]
  %sum = phi float [ -0.0, %entry ], [ %s, %loop ]
  %px = getelementptr inbounds float, ptr %a, i32 %i
  %x = load float, ptr %px, align 4
  %s = call float @llvm.fmuladd.f32(float %x, float %x, float %sum)
  %next = add nuw i32 %i, 1
  %done = icmp eq i32 %next, %n
  br i1 %done, label %exit, label %loop
exit:
  ret float %s
}

; CHECK-LABEL: define float @volatile_input(
; CHECK: load volatile float
; CHECK-NEXT: {{.*}} = call float @llvm.fmuladd.f32
define float @volatile_input(ptr %a, i32 %n) {
entry:
  br label %loop
loop:
  %i = phi i32 [ 0, %entry ], [ %next, %loop ]
  %sum = phi float [ 0.0, %entry ], [ %s, %loop ]
  %px = getelementptr inbounds float, ptr %a, i32 %i
  %x = load volatile float, ptr %px, align 4
  %s = call float @llvm.fmuladd.f32(float %x, float %x, float %sum)
  %next = add nuw i32 %i, 1
  %done = icmp eq i32 %next, %n
  br i1 %done, label %exit, label %loop
exit:
  ret float %s
}

; Single-rounding FMA must retain its semantics.
; CHECK-LABEL: define float @fused(
; CHECK: call float @llvm.fma.f32
define float @fused(ptr %a, i32 %n) {
entry:
  br label %loop
loop:
  %i = phi i32 [ 0, %entry ], [ %next, %loop ]
  %sum = phi float [ 0.0, %entry ], [ %s, %loop ]
  %px = getelementptr inbounds float, ptr %a, i32 %i
  %x = load float, ptr %px, align 4
  %s = call float @llvm.fma.f32(float %x, float %x, float %sum)
  %next = add nuw i32 %i, 1
  %done = icmp eq i32 %next, %n
  br i1 %done, label %exit, label %loop
exit:
  ret float %s
}

; CHECK-LABEL: define float @strict(
; CHECK: %term = fmul float
; CHECK-NEXT: %s = fadd float
define float @strict(ptr %a, i32 %n) strictfp {
entry:
  br label %loop
loop:
  %i = phi i32 [ 0, %entry ], [ %next, %loop ]
  %sum = phi float [ 0.0, %entry ], [ %s, %loop ]
  %px = getelementptr inbounds float, ptr %a, i32 %i
  %x = load float, ptr %px, align 4
  %term = fmul float %x, %x
  %s = fadd float %sum, %term
  %next = add nuw i32 %i, 1
  %done = icmp eq i32 %next, %n
  br i1 %done, label %exit, label %loop
exit:
  ret float %s
}

; A right-hand accumulator can give -0 on the first iteration.
; CHECK-LABEL: define float @reverse_sub(
; Keep the ordinary scalar guard, including the negative-zero fallback.
; CHECK: [[X:%.*]] = freeze float %x
; CHECK: [[BITS:%.*]] = bitcast float [[X]] to i32
; CHECK: [[POSZERO:%.*]] = icmp ne i32 [[BITS]], -2147483648
; CHECK: [[ACC:%.*]] = freeze float %sum
; CHECK: [[SAFE:%.*]] = and i1 {{.*}}, [[POSZERO]]
; CHECK: br i1 [[SAFE]], label %compute.f32, label %soft.f32
; CHECK: fsub nnan ninf float [[X]], [[ACC]]
; CHECK: soft.f32:
; CHECK: [[SLOW:%.*]] = fsub float [[X]], [[ACC]]
; CHECK: %s = phi float {{.*}}[ [[SLOW]], %soft.f32 ]
define float @reverse_sub(ptr %a, i32 %n) {
entry:
  br label %loop
loop:
  %i = phi i32 [ 0, %entry ], [ %next, %loop ]
  %sum = phi float [ 0.0, %entry ], [ %s, %loop ]
  %px = getelementptr inbounds float, ptr %a, i32 %i
  %x = load float, ptr %px, align 4
  %s = fsub float %x, %sum
  %next = add nuw i32 %i, 1
  %done = icmp eq i32 %next, %n
  br i1 %done, label %exit, label %loop
exit:
  ret float %s
}
