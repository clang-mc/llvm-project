; RUN: llc -mtriple=mcasm -O2 -verify-machineinstrs -o - %s | FileCheck %s
target triple = "mcasm"

declare i32 @other(i32)

; Both exiting blocks share a post-dominator. Encountering the same
; join twice must not force the save onto the zero-trip edge.
; CHECK-LABEL: two_exits:
; CHECK-NOT: rsp
; CHECK: jz r0, [[EMPTY:\.LBB[0-9_]+]]
; CHECK: sub rsp,
; CHECK: call other
; CHECK: [[EMPTY]]:
; CHECK-NEXT: mov rax, 0
; CHECK-NEXT: ret
; CHECK: add rsp,
; CHECK-NEXT: ret
define i32 @two_exits(i32 %n, i32 %v) {
entry:
  %empty = icmp eq i32 %n, 0
  br i1 %empty, label %skip, label %loop
skip:
  ret i32 0
loop:
  %i = phi i32 [ %n, %entry ], [ %next, %step ]
  %sum = phi i32 [ %v, %entry ], [ %add, %step ]
  %x = call i32 @other(i32 %i)
  %stop = icmp eq i32 %x, 0
  br i1 %stop, label %early, label %step
step:
  %next = add i32 %i, -1
  %add = add i32 %x, %sum
  %done = icmp eq i32 %next, 0
  br i1 %done, label %finish, label %loop
early:
  %short = sub i32 %sum, 1
  br label %finish
finish:
  %r = phi i32 [ %short, %early ], [ %add, %step ]
  ret i32 %r
}

; Every address in this stream comes from a single ordinary argument.
; Only the call on the uncommon exit needs a frame.
; CHECK-LABEL: stream:
; CHECK-NOT: rsp
; CHECK: mov rax, [
; CHECK-NEXT: jz rax, [[COLD:\.LBB[0-9_]+]]
; CHECK-NOT: rsp
; CHECK: ret
; CHECK: [[COLD]]:
; CHECK-NEXT: sub rsp,
; CHECK: call other
; CHECK: add rsp,
; CHECK-NEXT: ret
define i32 @stream(ptr %base, i32 %n) {
entry:
  %empty = icmp eq i32 %n, 0
  br i1 %empty, label %skip, label %loop
skip:
  ret i32 0
loop:
  %p = phi ptr [ %base, %entry ], [ %ptr, %step ]
  %i = phi i32 [ %n, %entry ], [ %next, %step ]
  %x = load i32, ptr %p, align 4
  %stop = icmp eq i32 %x, 0
  br i1 %stop, label %cold, label %step, !prof !0
step:
  %ptr = getelementptr i32, ptr %p, i32 1
  %next = add i32 %i, -1
  %done = icmp eq i32 %next, 0
  br i1 %done, label %finish, label %loop
finish:
  ret i32 %x
cold:
  %v = call i32 @other(i32 %i)
  %r = add i32 %v, %n
  ret i32 %r
}

; A pointer originating at a by-value copy still has to be treated as
; a potential stack access, even through the same induction PHI.
; CHECK-LABEL: by_copy:
; CHECK: sub rsp,
; CHECK: mov rax, [
; CHECK: call other
define i32 @by_copy(ptr byval([8 x i32]) align 4 %base, i32 %n) {
entry:
  %empty = icmp eq i32 %n, 0
  br i1 %empty, label %skip, label %loop
skip:
  ret i32 0
loop:
  %p = phi ptr [ %base, %entry ], [ %ptr, %step ]
  %i = phi i32 [ %n, %entry ], [ %next, %step ]
  %x = load i32, ptr %p, align 4
  %stop = icmp eq i32 %x, 0
  br i1 %stop, label %cold, label %step, !prof !0
step:
  %ptr = getelementptr i32, ptr %p, i32 1
  %next = add i32 %i, -1
  %done = icmp eq i32 %next, 0
  br i1 %done, label %finish, label %loop
finish:
  ret i32 %x
cold:
  %v = call i32 @other(i32 %i)
  %r = add i32 %v, %n
  ret i32 %r
}

; A non-returning loop has no exit blocks to post-dominate. The pass
; must not ask the post-dominator tree for a join of an empty set.
; CHECK-LABEL: no_exit:
; CHECK: call other
; CHECK-NOT: ret
; CHECK: jmp
define void @no_exit(i32 %n) {
entry:
  br label %loop
loop:
  %i = phi i32 [ %n, %entry ], [ %next, %loop ]
  %v = call i32 @other(i32 %i)
  %next = add i32 %i, %v
  br label %loop
}

!0 = !{!"branch_weights", i32 1, i32 1000}
