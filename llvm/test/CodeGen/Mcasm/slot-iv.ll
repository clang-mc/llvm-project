; RUN: llc -mtriple=mcasm -O2 -verify-machineinstrs %s -o - | FileCheck %s
; RUN: llc -mtriple=mcasm -O2 -mcasm-compute-blocks -verify-machineinstrs %s -o - | FileCheck %s --check-prefixes=CHECK,FP
; RUN: llc -mtriple=mcasm -O2 -mcasm-slot-iv=false -verify-machineinstrs %s -o - | FileCheck %s --check-prefix=OFF
; RUN: llc -mtriple=mcasm -O2 -disable-lsr -verify-machineinstrs %s -o - | FileCheck %s --check-prefix=INDEX
; RUN: llc -mtriple=mcasm -O2 -regalloc=fast -verify-machineinstrs %s -o - | FileCheck %s --check-prefix=FAST
target triple = "mcasm"

; Aligned loads and stores must stay behind the zero-trip guard and keep
; their order even when dst and src overlap. Use opposite signed strides.
; CHECK-LABEL: move_stride:
; CHECK-NOT: div
; CHECK: jz r2, [[ZERO:\.LBB[0-9_]+]]
; CHECK-DAG: div r1, 4
; CHECK-DAG: div r0, 4
; CHECK: [[LP:\.LBB[0-9_]+]]:
; CHECK-NOT: div
; CHECK: mov [[T:r[0-9]+]], [r1]
; CHECK-NEXT: mov [r0], [[T]]
; CHECK-DAG: add r1, 3
; CHECK-DAG: add r0, -1
; CHECK: jnz {{.*}}, [[LP]]
; CHECK: [[ZERO]]:
; CHECK-NEXT: ret
; FAST-LABEL: move_stride:
; FAST-NOT: div
; FAST: Inner Loop Header
; FAST: div
; FAST: div
; OFF-LABEL: move_stride:
; OFF: Inner Loop Header
; OFF: div
; OFF: div
; OFF-DAG: add r1, 12
; OFF-DAG: add r0, -4
define void @move_stride(ptr %dst, ptr %src, i32 %n) {
entry:
  %zero = icmp eq i32 %n, 0
  br i1 %zero, label %exit, label %pre
pre:
  br label %loop
loop:
  %p = phi ptr [ %src, %pre ], [ %nextp, %loop ]
  %q = phi ptr [ %dst, %pre ], [ %nextq, %loop ]
  %i = phi i32 [ %n, %pre ], [ %next, %loop ]
  %x = load i32, ptr %p, align 4
  store i32 %x, ptr %q, align 4
  %nextp = getelementptr i8, ptr %p, i32 12
  %nextq = getelementptr i8, ptr %q, i32 -4
  %next = add i32 %i, -1
  %more = icmp ne i32 %next, 0
  br i1 %more, label %loop, label %exit
exit:
  ret void
}

; The loop counter remains an ordinary i32. Parallel arrays address the
; same base word with a constant displacement.
; CHECK-LABEL: pair:
; CHECK: div [[BASE:r[0-9]+]], 4
; CHECK: Inner Loop Header
; CHECK-NOT: div
; CHECK: mov {{\[}}[[BASE]]-8],
; CHECK: mov {{\[}}[[BASE]]], 7
; CHECK: add [[BASE]], 1
define void @pair(ptr %out, i32 %n) {
entry:
  %zero = icmp eq i32 %n, 0
  br i1 %zero, label %exit, label %pre
pre:
  br label %loop
loop:
  %i = phi i32 [ 0, %pre ], [ %next, %loop ]
  %p = getelementptr i32, ptr %out, i32 %i
  %q = getelementptr i32, ptr %p, i32 8
  store i32 %i, ptr %p, align 4
  store i32 7, ptr %q, align 4
  %next = add nuw i32 %i, 1
  %more = icmp ne i32 %next, %n
  br i1 %more, label %loop, label %exit
exit:
  ret void
}

; A native reduction and its software continuation must agree on the
; address unit, even when the first exceptional input is the last.
; FP-LABEL: squares:
; FP-NOT: div
; FP: jz r1,
; FP: div [[PTR:r[0-9]+]], 4
; FP: Inner Loop Header
; FP: mov {{.*}}, {{\[}}[[PTR]]]
; FP: add [[PTR]], 1
; FP: compute f
; FP: call __mulsf3
; FP: call __addsf3
; FP-NOT: div
; FP: mov {{.*}}, {{\[}}[[COLD:r[0-9]+]]]
; FP: add [[COLD]], 1
; FP: ret
define float @squares(ptr %a, i32 %n) {
entry:
  %empty = icmp eq i32 %n, 0
  br i1 %empty, label %exit, label %loop
loop:
  %i = phi i32 [ 0, %entry ], [ %next, %loop ]
  %sum = phi float [ 0.0, %entry ], [ %s, %loop ]
  %px = getelementptr inbounds float, ptr %a, i32 %i
  %x = load float, ptr %px, align 4
  %xx = fmul float %x, %x
  %s = fadd float %sum, %xx
  %next = add nuw i32 %i, 1
  %more = icmp ne i32 %next, %n
  br i1 %more, label %loop, label %exit
exit:
  %r = phi float [ 0.0, %entry ], [ %s, %loop ]
  ret float %r
}

; The quotient is also used as ordinary integer data.
; CHECK-LABEL: mixed_scalar:
; CHECK: Inner Loop Header
; CHECK: div [[SLOT:r[0-9]+]], 4
; CHECK: mov {{.*}}, {{\[}}[[SLOT]]]
; CHECK: add {{.*}}, [[SLOT]]
; CHECK: add r0, 4
define i32 @mixed_scalar(i32 %x, i32 %n) {
entry:
  br label %loop
loop:
  %i = phi i32 [ %x, %entry ], [ %next, %loop ]
  %m = phi i32 [ %n, %entry ], [ %left, %loop ]
  %s = phi i32 [ 0, %entry ], [ %t, %loop ]
  %ptr = inttoptr i32 %i to ptr
  %y = load i32, ptr %ptr, align 4
  %q = ashr i32 %i, 2
  %v = add i32 %q, %y
  %t = add i32 %v, %s
  %next = add i32 %i, 4
  %left = add i32 %m, -1
  %more = icmp ne i32 %left, 0
  br i1 %more, label %loop, label %exit
exit:
  ret i32 %t
}

; Escaping the byte pointer on a cold edge forbids unit substitution.
; CHECK-LABEL: escape:
; CHECK: Inner Loop Header
; CHECK: div
; CHECK: add r0, 4
; CHECK: mov rax, r0
define ptr @escape(ptr %p, i32 %n) {
entry:
  br label %loop
loop:
  %a = phi ptr [ %p, %entry ], [ %next, %step ]
  %i = phi i32 [ %n, %entry ], [ %left, %step ]
  %x = load i32, ptr %a, align 4
  %found = icmp eq i32 %x, -1
  br i1 %found, label %hit, label %step
step:
  %next = getelementptr i8, ptr %a, i32 4
  %left = add i32 %i, -1
  %more = icmp ne i32 %left, 0
  br i1 %more, label %loop, label %miss
hit:
  ret ptr %a
miss:
  ret ptr null
}

; A packed word can span two physical slots.
; CHECK-LABEL: packed:
; CHECK: Inner Loop Header
; CHECK: div {{.*}}, 4
; CHECK: add r0, 4
define i32 @packed(ptr %p, i32 %n) {
entry:
  br label %loop
loop:
  %a = phi ptr [ %p, %entry ], [ %next, %loop ]
  %i = phi i32 [ %n, %entry ], [ %left, %loop ]
  %sum = phi i32 [ 0, %entry ], [ %s, %loop ]
  %x = load i32, ptr %a, align 1
  %s = add i32 %sum, %x
  %next = getelementptr i8, ptr %a, i32 4
  %left = add i32 %i, -1
  %more = icmp ne i32 %left, 0
  br i1 %more, label %loop, label %exit
exit:
  ret i32 %s
}

; Valid addresses occur every fourth iteration. The byte IV wraps in
; between them, so dividing the initial value and the step would be wrong.
; CHECK-LABEL: sparse_wrap:
; CHECK-DAG: add r0, 1073741824
; CHECK-DAG: div {{.*}}, 4
define i32 @sparse_wrap(i32 %base, i32 %n) {
entry:
  br label %loop
loop:
  %x = phi i32 [ %base, %entry ], [ %next, %step ]
  %i = phi i32 [ 0, %entry ], [ %inc, %step ]
  %s = phi i32 [ 0, %entry ], [ %r, %step ]
  %low = and i32 %i, 3
  %take = icmp eq i32 %low, 0
  br i1 %take, label %read, label %step
read:
  %p = inttoptr i32 %x to ptr
  %v = load i32, ptr %p, align 4
  %t = add i32 %v, %s
  br label %step
step:
  %r = phi i32 [ %s, %loop ], [ %t, %read ]
  %next = add i32 %x, 1073741824
  %inc = add i32 %i, 1
  %more = icmp ne i32 %inc, %n
  br i1 %more, label %loop, label %exit
exit:
  ret i32 %r
}

; Keep the index in the original unit when it is also stored as data.
; INDEX-LABEL: index_word:
; INDEX-NOT: div
; INDEX: jz r1,
; INDEX: div r0, 4
; INDEX: Inner Loop Header
; INDEX-NOT: mul
; INDEX-NOT: div
; INDEX: add [[ADDR:r[0-9]+]], [[I:r[0-9]+]]
; INDEX-NEXT: mov {{\[}}[[ADDR]]], [[I]]
; INDEX-NEXT: add [[I]], 1
define void @index_word(ptr %p, i32 %n) {
entry:
  %zero = icmp eq i32 %n, 0
  br i1 %zero, label %exit, label %pre
pre:
  br label %loop
loop:
  %i = phi i32 [ 0, %pre ], [ %next, %loop ]
  %a = getelementptr i32, ptr %p, i32 %i
  store i32 %i, ptr %a, align 4
  %next = add nuw i32 %i, 1
  %more = icmp ne i32 %next, %n
  br i1 %more, label %loop, label %exit
exit:
  ret void
}
