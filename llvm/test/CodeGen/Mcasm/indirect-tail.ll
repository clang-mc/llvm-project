; RUN: llc -mtriple=mcasm -O2 -verify-machineinstrs %s -o - | FileCheck %s

define i32 @invoke(ptr %fn, i32 %x) {
  %r = tail call i32 %fn(i32 %x)
  ret i32 %r
}

; CHECK-LABEL: invoke:
; CHECK-NOT: jmpd
; CHECK: calld
; CHECK: ret
