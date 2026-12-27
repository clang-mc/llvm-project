; RUN: llc -mtriple=mcasm -O2 -verify-machineinstrs %s -o - | FileCheck %s

; A clean arm dominated by the common save point (part -> out) still
; needs to restore the frame. It should not prevent the independent
; simple -> out path from bypassing the prologue altogether.
; CHECK-LABEL: nested:
; CHECK-NOT: rsp
; CHECK: jle {{.*}}, [[QUICK:\.LBB[0-9_]+]]
; CHECK: sub rsp,
; CHECK: jz {{.*}}, [[RESTORE:\.LBB[0-9_]+]]
; CHECK: call a
; CHECK: [[QUICK]]:
; CHECK-NOT: rsp
; CHECK: ret
; CHECK: call b
; CHECK: [[RESTORE]]:
; CHECK: add rsp,
; CHECK-NEXT: ret

declare i32 @a(i32)
declare i32 @b(i32)

define i32 @nested(i32 %x, i32 %k, i32 %w) {
entry:
  %quick = icmp slt i32 %x, 0
  br i1 %quick, label %simple, label %normal
simple:
  %r0 = add i32 %k, 9
  br label %out
normal:
  %middle = icmp slt i32 %x, 2
  br i1 %middle, label %part, label %high
part:
  %skip = icmp eq i32 %w, 0
  br i1 %skip, label %out, label %low
low:
  %f = call i32 @a(i32 %x)
  %r1 = add i32 %f, %k
  br label %out
high:
  %g = call i32 @b(i32 %w)
  %r2 = sub i32 %g, %k
  br label %out
out:
  %r = phi i32 [ %r0, %simple ], [ %k, %part ], [ %r1, %low ], [ %r2, %high ]
  ret i32 %r
}
