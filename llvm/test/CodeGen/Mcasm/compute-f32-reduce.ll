; RUN: llc -mtriple=mcasm -O2 -mcasm-compute-blocks -verify-machineinstrs -o - %s | FileCheck %s
; RUN: llc -mtriple=mcasm -O2 -mcasm-compute-blocks -stop-after=stack-protector -o - %s | FileCheck %s --check-prefix=IR
; RUN: llc -mtriple=mcasm -O2 -mcasm-compute-blocks -stop-before=early-tailduplication -o - %s | FileCheck %s --check-prefix=MIR
; RUN: llc -mtriple=mcasm -O2 -mcasm-compute-blocks -regalloc=fast -verify-machineinstrs -o - %s | FileCheck %s --check-prefix=SPILL
; RUN: llc -mtriple=mcasm -O2 -mcasm-compute-blocks -mcasm-compute-f32=false -verify-machineinstrs -o - %s | FileCheck %s --check-prefix=OFF --implicit-check-not=fmov --implicit-check-not=fenc
; RUN: llc -mtriple=mcasm -O1 -mcasm-compute-blocks -verify-machineinstrs -o - %s | FileCheck %s --check-prefix=OFF --implicit-check-not=fmov --implicit-check-not=fenc
target triple = "mcasm"

declare float @llvm.fmuladd.f32(float, float, float)

; The empty path neither touches the inputs nor sets up a frame. The native
; recurrence reads the allocated FPR as an operand of the block that writes
; it. Its only encodings are on disjoint exit edges.
; CHECK-LABEL: dot:
; CHECK-NOT: rsp
; CHECK-NOT: [
; CHECK-NOT: fmov
; CHECK: jz r2, [[ZERO:\.LBB[0-9_]+]]
; CHECK-NOT: rsp
; CHECK: fmov [[ACC:f[0-7]]], 0f
; CHECK: [[HEAD:\.LBB[0-9_]+]]:
; CHECK-NOT: rsp
; CHECK-NOT: fenc
; CHECK: jg {{[rt][0-9]+}}, 352, [[BAIL:\.LBB[0-9_]+]]
; CHECK: compute [[ACC]] {
; CHECK-NEXT: fdec %0,
; CHECK-NEXT: fdec %1,
; CHECK-NEXT: fmul %2, %0, %1
; CHECK-NEXT: fadd %3, [[ACC]], %2
; CHECK-NEXT: yield %3
; CHECK-NOT: fenc
; CHECK: jnz {{[rt][0-9]+}}, [[HEAD]]
; CHECK: fenc rax, [[ACC]]
; CHECK-NEXT: ret
; CHECK: [[ZERO]]:
; CHECK-NEXT: mov rax, 0
; CHECK-NEXT: ret
; CHECK: [[BAIL]]:
; CHECK-NOT: fdec
; CHECK: fenc {{[rt][0-9]+}}, [[ACC]]
; CHECK: call __mulsf3
; CHECK: call __addsf3
;
; The two values of the first failing pair feed software arithmetic
; directly. Only subsequent iterations run the cloned load prefix.
; IR-LABEL: define float @dot(
; IR-NOT: load float
; IR: br i1 %empty
; IR: %x = load float
; IR-NEXT: %y = load float
; IR: [[X:%[0-9]+]] = freeze float %x
; IR: [[Y:%[0-9]+]] = freeze float %y
; IR: icmp sle i32 {{.*}}, 352
; IR: br i1 {{.*}}, label %reduce.f32, label %reduce.bail
; IR: reduce.f32:
; IR-NEXT: [[P:%[0-9]+]] = fmul nnan ninf float [[X]], [[Y]]
; IR-NEXT: {{.*}} = fadd nnan ninf float %sum, [[P]]
; IR: br i1 %more, label %loop, label %reduce.exit, !llvm.loop !
; IR: reduce.bail:
; IR-NEXT: br label %reduce.soft
; IR: reduce.soft:
; IR-NEXT: %soft.acc = phi float [ %sum, %reduce.bail ], [ %s, %reduce.reload ]
; IR: [[CX:%[0-9]+]] = phi float [ [[X]], %reduce.bail ], [ [[NX:%[0-9]+]], %reduce.reload ]
; IR: [[CY:%[0-9]+]] = phi float [ [[Y]], %reduce.bail ], [ [[NY:%[0-9]+]], %reduce.reload ]
; IR-NEXT: %prod = fmul float [[CX]], [[CY]]
; IR-NEXT: %s = fadd float %soft.acc, %prod
; IR-NOT: load float
; IR: br i1 {{.*}}, label %reduce.reload, label %reduce.join
; IR: reduce.reload:
; IR: [[NX]] = load float
; IR: [[NY]] = load float
; IR: br label %reduce.soft
; IR: reduce.join:
; IR: %reduce.result = phi float
;
; MIR-LABEL: name: dot
; MIR: [[INIT:%[0-9]+]]:fpr32 = FMOV32rz
; MIR: [[ACC:%[0-9]+]]:fpr32 = PHI [[INIT]], {{%bb.[0-9]+}}, [[NEXT:%[0-9]+]],
; MIR-NOT: FENC32rr
; MIR: [[NEXT]]:fpr32 = COMPUTE_NATIVE {{.*}}[[ACC]]
; MIR: FENC32rr [[NEXT]]
; MIR: FENC32rr [[ACC]]
;
; Fast allocation deliberately splits inter-block ranges. Keep a legal
; conversion at each actual spill/reload, using an ordinary private slot.
; SPILL-LABEL: dot:
; SPILL: fmov [[INIT:f[0-7]]], 0f
; SPILL-NEXT: fenc [[TMP:t[0-7]]], [[INIT]]
; SPILL-NEXT: mov [rsp{{[^]]*}}], [[TMP]]
; SPILL: mov [[R:t[0-7]]], [rsp{{[^]]*}}]
; SPILL-NEXT: fdec [[A:f[0-7]]], [[R]]
; SPILL: compute [[A]] {
; SPILL: fadd
; SPILL: fenc
;
; OFF-LABEL: dot:
; OFF: call __mulsf3
; OFF: call __addsf3
define float @dot(ptr %a, ptr %b, i32 %n) {
entry:
  %empty = icmp eq i32 %n, 0
  br i1 %empty, label %exit, label %loop
loop:
  %i = phi i32 [ 0, %entry ], [ %next, %loop ]
  %sum = phi float [ 0.0, %entry ], [ %s, %loop ]
  %px = getelementptr inbounds float, ptr %a, i32 %i
  %x = load float, ptr %px, align 4
  %py = getelementptr inbounds float, ptr %b, i32 %i
  %y = load float, ptr %py, align 4
  %prod = fmul float %x, %y
  %s = fadd float %sum, %prod
  %next = add nuw i32 %i, 1
  %more = icmp ne i32 %next, %n
  br i1 %more, label %loop, label %exit, !llvm.loop !0
exit:
  %r = phi float [ 0.0, %entry ], [ %s, %loop ]
  ret float %r
}

; An exponent of 176 bounds the magnitude by 2^50. No guard or
; encoder is needed for the carried sum inside the loop.
; CHECK-LABEL: sumsq:
; CHECK-NOT: rsp
; CHECK: jz r1,
; CHECK: fmov [[A:f[0-7]]], 0f
; CHECK: floor_div %0, {{.*}}, 8388608
; CHECK-NEXT: floor_mod %1, %0, 256
; CHECK: jg {{[rt][0-9]+}}, 176,
; CHECK: compute [[A]] {
; CHECK-NEXT: fdec %0,
; CHECK-NEXT: fmul %1, %0, %0
; CHECK-NEXT: fadd %2, %1, [[A]]
; CHECK-NEXT: yield %2
; CHECK-NOT: fenc
; CHECK: jnz
; CHECK: fenc rax, [[A]]
; IR-LABEL: define float @sumsq(
; IR: br i1 {{.*}}, label %reduce.f32, label %reduce.check.tail
; IR: reduce.check.tail:
; IR: icmp ult i32 {{.*}}, 8
; IR: icmp sle i32 {{.*}}, 188
; IR: br i1 {{.*}}, label %reduce.f32, label %reduce.bail
; MIR-LABEL: name: sumsq
; MIR: :fpr32 = PHI
; MIR: :fpr32 = COMPUTE_NATIVE
; OFF-LABEL: sumsq:
; OFF: call __mulsf3
define float @sumsq(ptr %a, i32 noundef %n) {
entry:
  %empty = icmp eq i32 %n, 0
  br i1 %empty, label %exit, label %loop
loop:
  %i = phi i32 [ 0, %entry ], [ %next, %loop ]
  %sum = phi float [ 0.0, %entry ], [ %s, %loop ]
  %px = getelementptr inbounds float, ptr %a, i32 %i
  %x = load float, ptr %px, align 4
  %s = call float @llvm.fmuladd.f32(float %x, float %x, float %sum)
  %next = add nuw i32 %i, 1
  %done = icmp eq i32 %next, %n
  br i1 %done, label %exit, label %loop
exit:
  %r = phi float [ 0.0, %entry ], [ %s, %loop ]
  ret float %r
}

; Leave an extra exponent bit for the subtraction before squaring.
; CHECK-LABEL: dist:
; CHECK-NOT: rsp
; CHECK: jz r2,
; CHECK: fmov [[A:f[0-7]]], 0f
; CHECK: jg {{[rt][0-9]+}}, 175,
; CHECK: compute [[A]] {
; CHECK-NEXT: fdec %0,
; CHECK-NEXT: fdec %1,
; CHECK-NEXT: fsub %2, %0, %1
; CHECK-NEXT: fmul %3, %2, %2
; CHECK-NEXT: fadd %4, %3, [[A]]
; CHECK-NOT: fenc
; CHECK: jnz
; CHECK: fenc rax, [[A]]
; CHECK: call __subsf3
; CHECK: call __mulsf3
; CHECK: call __addsf3
; MIR-LABEL: name: dist
; MIR: :fpr32 = PHI
; MIR: :fpr32 = COMPUTE_NATIVE
; OFF-LABEL: dist:
; OFF: call __subsf3
define float @dist(ptr %a, ptr %b, i32 %n) {
entry:
  %empty = icmp eq i32 %n, 0
  br i1 %empty, label %exit, label %loop
loop:
  %i = phi i32 [ 0, %entry ], [ %next, %loop ]
  %sum = phi float [ 0.0, %entry ], [ %s, %loop ]
  %px = getelementptr inbounds float, ptr %a, i32 %i
  %x = load float, ptr %px, align 4
  %py = getelementptr inbounds float, ptr %b, i32 %i
  %y = load float, ptr %py, align 4
  %diff = fsub float %x, %y
  %s = call float @llvm.fmuladd.f32(float %diff, float %diff, float %sum)
  %next = add nuw i32 %i, 1
  %done = icmp eq i32 %next, %n
  br i1 %done, label %exit, label %loop
exit:
  %r = phi float [ 0.0, %entry ], [ %s, %loop ]
  ret float %r
}

; The whole recurrence amortizes even a single binary operation.
; CHECK-LABEL: sum:
; CHECK-NOT: rsp
; CHECK: jz r1,
; CHECK: fmov [[A:f[0-7]]], 0f
; CHECK: jg {{[rt][0-9]+}}, 226,
; CHECK: compute [[A]] {
; CHECK-NEXT: fdec %0,
; CHECK-NEXT: fadd %1, [[A]], %0
; CHECK-NEXT: yield %1
; CHECK-NOT: fenc
; CHECK: jnz
; CHECK: fenc rax, [[A]]
; CHECK: call __addsf3
define float @sum(ptr %a, i32 %n) {
entry:
  %empty = icmp eq i32 %n, 0
  br i1 %empty, label %exit, label %loop
loop:
  %i = phi i32 [ 0, %entry ], [ %next, %loop ]
  %sum = phi float [ 0.0, %entry ], [ %s, %loop ]
  %px = getelementptr inbounds float, ptr %a, i32 %i
  %x = load float, ptr %px, align 4
  %s = fadd float %sum, %x
  %next = add nuw i32 %i, 1
  %done = icmp eq i32 %next, %n
  br i1 %done, label %exit, label %loop
exit:
  %r = phi float [ 0.0, %entry ], [ %s, %loop ]
  ret float %r
}

; CHECK-LABEL: negsum:
; CHECK-NOT: rsp
; CHECK: jz r1,
; CHECK: fmov [[A:f[0-7]]], 0f
; CHECK: jg {{[rt][0-9]+}}, 226,
; CHECK: compute [[A]] {
; CHECK-NEXT: fdec %0,
; CHECK-NEXT: fsub %1, [[A]], %0
; CHECK-NEXT: yield %1
; CHECK-NOT: fenc
; CHECK: jnz
; CHECK: fenc rax, [[A]]
; CHECK: call __subsf3
define float @negsum(ptr %a, i32 %n) {
entry:
  %empty = icmp eq i32 %n, 0
  br i1 %empty, label %exit, label %loop
loop:
  %i = phi i32 [ 0, %entry ], [ %next, %loop ]
  %sum = phi float [ 0.0, %entry ], [ %s, %loop ]
  %px = getelementptr inbounds float, ptr %a, i32 %i
  %x = load float, ptr %px, align 4
  %s = fsub float %sum, %x
  %next = add nuw i32 %i, 1
  %done = icmp eq i32 %next, %n
  br i1 %done, label %exit, label %loop
exit:
  %r = phi float [ 0.0, %entry ], [ %s, %loop ]
  ret float %r
}

!0 = distinct !{!0, !1}
!1 = !{!"llvm.loop.mustprogress"}
