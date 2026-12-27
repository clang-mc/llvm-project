; RUN: llc -mtriple=mcasm -O2 -verify-machineinstrs %s -o - | FileCheck %s --check-prefixes=CHECK,SOFT
; RUN: llc -mtriple=mcasm -O2 -mcasm-compute-blocks -verify-machineinstrs %s -o - | FileCheck %s --check-prefixes=CHECK,NATIVE
; RUN: llc -mtriple=mcasm -O2 -stop-after=stack-protector %s -o - | FileCheck %s --check-prefix=IR
; RUN: llc -mtriple=mcasm -O0 -stop-after=stack-protector %s -o - | FileCheck %s --check-prefix=O0
; RUN: opt -mtriple=mcasm -passes='print<cost-model>' -cost-kind=size-latency -disable-output %s 2>&1 | FileCheck %s --check-prefix=COST

declare float @llvm.fmuladd.f32(float, float, float)
declare float @llvm.experimental.constrained.fadd.f32(float, float, metadata, metadata)

; An i1 argument need not have any local compare. Freeze a potentially
; poison select condition and keep the entire DAG in the live arm.
; CHECK-LABEL: bypass:
; CHECK-NOT: rsp
; CHECK-NOT: call
; CHECK-NOT: compute
; CHECK: j{{n?}}z
; SOFT: call __mulsf3
; SOFT: call __addsf3
; NATIVE: compute f
; NATIVE: fenc
; IR-LABEL: define float @bypass(
; IR: [[SAFE:%.*]] = freeze i1 %run
; IR-NEXT: br i1 [[SAFE]],
; IR: call float @llvm.fmuladd.f32
; O0-LABEL: define float @bypass(
; O0: select i1 %run
; COST: cost of 4 for instruction: {{.*}}call float @llvm.fmuladd.f32
; COST: cost of 1 for instruction: {{.*}}select i1
define float @bypass(i1 %run, float %x, float %y, float %z) {
  %m = call float @llvm.fmuladd.f32(float %x, float %y, float %z)
  %s = select i1 %run, float %m, float 0.0
  ret float %s
}

; A repeated operand in one private arm is not shared with the bypass.
; CHECK-LABEL: square:
; CHECK-NOT: rsp
; CHECK-NOT: call
; CHECK-NOT: compute
; CHECK: j{{n?}}z
; SOFT: call __subsf3
; SOFT: call __mulsf3
; NATIVE: compute f
; NATIVE: fsub
; NATIVE: fmul
; NATIVE: fenc
; COST: cost of 4 for instruction: {{.*}}fsub float
define float @square(i32 %n, float %x, float %y) {
  %d = fsub float %x, %y
  %skip = icmp eq i32 %n, 0
  %p = fmul float %d, %d
  %r = select i1 %skip, float 0.0, float %p
  ret float %r
}

; CHECK-LABEL: narrow:
; CHECK-NOT: rsp
; CHECK-NOT: call
; CHECK: j{{n?}}z
; CHECK: call __fixdfsi
; COST: cost of 4 for instruction: {{.*}}fptosi double
define i32 @narrow(i1 %run, double %x) {
  %n = fptosi double %x to i32
  %s = select i1 %run, i32 %n, i32 7
  ret i32 %s
}

; The visible select arm is just a cheap zext.
; IR-LABEL: define i32 @wrapped(
; IR: br i1
; IR: fcmp
; IR: zext
; COST: cost of 4 for instruction: {{.*}}fcmp
define i32 @wrapped(i1 %run, float %x, float %y) {
  %cmp = fcmp oge float %x, %y
  %b = zext i1 %cmp to i32
  %s = select i1 %run, i32 %b, i32 7
  ret i32 %s
}

; A direct predicated score write is cheap even with biased weights.
; CHECK-LABEL: cheap:
; CHECK-NOT: j{{n?}}z
; CHECK: inline execute
; CHECK-NEXT: ret
define i32 @cheap(i32 %n, i32 %yes, i32 %no) {
  %run = icmp ne i32 %n, 0
  %s = select i1 %run, i32 %yes, i32 %no, !prof !0
  ret i32 %s
}

; IR-LABEL: define float @must_load(
; IR: load volatile float
; IR: br i1
; IR: fadd float
define float @must_load(i1 %run, ptr %p, float %y) {
  %x = load volatile float, ptr %p
  %t = fadd float %x, %y
  %s = select i1 %run, float %t, float 0.0
  ret float %s
}

; IR-LABEL: define float @shared(
; IR: fadd float
; IR: store float
; IR: select i1
define float @shared(i1 %run, float %x, float %y, ptr %p) {
  %t = fadd float %x, %y
  store float %t, ptr %p
  %s = select i1 %run, float %t, float 0.0
  ret float %s
}

; IR-LABEL: define float @strict(
; IR: call float @llvm.experimental.constrained.fadd.f32
; IR: select i1
define float @strict(i1 %run, float %x, float %y) strictfp {
  %t = call float @llvm.experimental.constrained.fadd.f32(float %x, float %y, metadata !"round.dynamic", metadata !"fpexcept.strict") strictfp
  %s = select i1 %run, float %t, float 0.0
  ret float %s
}

; IR-LABEL: define float @small(
; IR: fmul float
; IR: select i1
define float @small(i1 %run, float %x, float %y) optsize {
  %t = fmul float %x, %y
  %s = select i1 %run, float %t, float 0.0
  ret float %s
}

!0 = !{!"branch_weights", i32 999, i32 1}
