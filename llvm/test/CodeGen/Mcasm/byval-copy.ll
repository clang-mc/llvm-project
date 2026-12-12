; RUN: llc -mtriple=mcasm -O0 -verify-machineinstrs %s -o - | FileCheck %s
; RUN: llc -mtriple=mcasm -O2 -verify-machineinstrs %s -o - | FileCheck %s
;
; A large copy can call memcpy. It must happen before the outgoing stack
; argument (the ninth word) is stored and the argument registers are set.
; CHECK-LABEL: forward:
; CHECK: call memcpy
; CHECK: call consume
; CHECK: ret
declare void @consume(ptr, i32, i32, i32, i32, i32, i32, i32, ptr byval([128 x i8]) align 4)

define void @forward(ptr %src) {
  tail call void @consume(ptr %src, i32 1, i32 2, i32 3, i32 4, i32 5, i32 6, i32 7, ptr byval([128 x i8]) align 4 %src)
  ret void
}
