; RUN: llc -mtriple=mcasm -O2 -verify-machineinstrs < %s | FileCheck %s
; RUN: llc -mtriple=mcasm -O2 -verify-machineinstrs -enable-shrink-wrap=false < %s | FileCheck %s --check-prefix=ENTRY

declare i32 @other(i32)

; CHECK-LABEL: empty:
; CHECK-NOT: rsp
; CHECK: ret
define void @empty() {
  ret void
}

; A single shared return in IR must not force a spill or even an argument
; copy on the entry edge. The other path still saves its live-across-call xN.
; CHECK-LABEL: early:
; CHECK-NOT: rsp
; CHECK-NOT: mov
; CHECK: jz r0, [[EXIT:\.LBB[0-9_]+]]
; CHECK: sub rsp,
; CHECK: mov [rsp], [[SAVE:x[0-9]+]]
; CHECK: call other
; CHECK: mov [[SAVE]], [rsp]
; CHECK: add rsp,
; CHECK: ret
; CHECK: [[EXIT]]:
; CHECK-NOT: rsp
; CHECK: mov rax, r1
; CHECK-NEXT: ret
; ENTRY-LABEL: early:
; ENTRY: sub rsp,
; ENTRY: j{{n?z}}
define i32 @early(i32 %n, i32 %v) {
entry:
  %skip = icmp eq i32 %n, 0
  br i1 %skip, label %exit, label %work, !prof !0
work:
  %t = call i32 @other(i32 %n)
  %r = add i32 %t, %v
  br label %exit
exit:
  %value = phi i32 [ %v, %entry ], [ %r, %work ]
  ret i32 %value
}

; A plain local object can be shrink-wrapped without callee saves.
; CHECK-LABEL: local_frame:
; CHECK-NOT: rsp
; CHECK: jz r0, [[EMPTY:\.LBB[0-9_]+]]
; CHECK: sub rsp,
; CHECK: mov [rsp],
; CHECK: add rsp,
; CHECK: ret
; CHECK: [[EMPTY]]:
; CHECK-NOT: rsp
; CHECK: mov rax, 0
; CHECK-NEXT: ret
define i32 @local_frame(i32 %n) {
entry:
  %slot = alloca i32, align 4
  %skip = icmp eq i32 %n, 0
  br i1 %skip, label %exit, label %work, !prof !0
work:
  store volatile i32 %n, ptr %slot, align 4
  %t = load volatile i32, ptr %slot, align 4
  br label %exit
exit:
  %value = phi i32 [ 0, %entry ], [ %t, %work ]
  ret i32 %value
}

; The shared side effect cannot be bypassed by an early return.
; CHECK-LABEL: observable_exit:
; CHECK: call other
; CHECK: mov [{{[rtx][0-9]+}}], rax
; CHECK: ret
define i32 @observable_exit(i32 %n, ptr %out) {
entry:
  %skip = icmp eq i32 %n, 0
  br i1 %skip, label %exit, label %work, !prof !0
work:
  %t = call i32 @other(i32 %n)
  br label %exit
exit:
  %value = phi i32 [ 0, %entry ], [ %t, %work ]
  store volatile i32 %value, ptr %out, align 4
  ret i32 %value
}

!0 = !{!"branch_weights", i32 1, i32 100}
