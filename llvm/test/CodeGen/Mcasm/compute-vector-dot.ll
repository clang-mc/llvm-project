; RUN: llc -mtriple=mcasm -O2 -mcasm-compute-blocks -verify-machineinstrs -o - %s | FileCheck %s
; RUN: llc -mtriple=mcasm -O2 -mcasm-compute-blocks -mcasm-const-matrix=false -verify-machineinstrs -o - %s | FileCheck %s --check-prefix=OFF --implicit-check-not=vdot --implicit-check-not=vset
; RUN: llc -mtriple=mcasm -O2 -verify-machineinstrs -o - %s | FileCheck %s --check-prefix=OFF --implicit-check-not=vdot --implicit-check-not=vset

target datalayout = "e-p:32:32-i8:8:8-i16:16:16-i32:32:32-i64:32-f32:32-f64:32-a:0:32-n32"
target triple = "mcasm"

@weights = internal constant [2 x [4 x i32]] [[4 x i32] [i32 -1, i32 2, i32 3, i32 4], [4 x i32] [i32 5, i32 6, i32 0, i32 -8]], align 4
declare i32 @llvm.vector.reduce.add.v4i32(<4 x i32>)
declare void @clobber()

; OFF-LABEL: indexed:
; CHECK-LABEL: indexed:
; CHECK: vset 0,
; CHECK: vset 3,
; CHECK: vdot {{[a-z0-9]+}}, {{[a-z0-9]+}}, 0, 4, [-1,2,3,4,5,6,0,-8]
define i32 @indexed(ptr %x, i32 %i) {
  %p = getelementptr inbounds [4 x i32], ptr @weights, i32 %i
  %w = load <4 x i32>, ptr %p, align 4
  %v = load <4 x i32>, ptr %x, align 4
  %m = mul <4 x i32> %w, %v
  %s = call i32 @llvm.vector.reduce.add.v4i32(<4 x i32> %m)
  ret i32 %s
}

; CHECK-LABEL: fixed:
; CHECK: vdot {{.*}}, 0, 4, [5,6,0,-8]
define i32 @fixed(ptr %x) {
  %p = getelementptr inbounds [4 x i32], ptr @weights, i32 1
  %w = load <4 x i32>, ptr %p, align 4
  %v = load <4 x i32>, ptr %x, align 4
  %m = mul <4 x i32> %v, %w
  %s = call i32 @llvm.vector.reduce.add.v4i32(<4 x i32> %m)
  ret i32 %s
}

; A call may overwrite every score in the private vector bank.
; CHECK-LABEL: across_call:
; CHECK-NOT: vset
; CHECK: call clobber
; CHECK-NOT: vdot
; CHECK: ret
define i32 @across_call(ptr %x) {
  %v = load <4 x i32>, ptr %x, align 4
  call void @clobber()
  %w = load <4 x i32>, ptr @weights, align 4
  %m = mul <4 x i32> %v, %w
  %s = call i32 @llvm.vector.reduce.add.v4i32(<4 x i32> %m)
  ret i32 %s
}

; Neither operand has a definitive constant initializer.
; CHECK-LABEL: dynamic:
; CHECK-NOT: vdot
; CHECK-NOT: vset
; CHECK: ret
define i32 @dynamic(ptr %x, ptr %y) {
  %v = load <4 x i32>, ptr %x, align 4
  %w = load <4 x i32>, ptr %y, align 4
  %m = mul <4 x i32> %w, %v
  %s = call i32 @llvm.vector.reduce.add.v4i32(<4 x i32> %m)
  ret i32 %s
}
