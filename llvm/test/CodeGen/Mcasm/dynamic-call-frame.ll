; RUN: llc -mtriple=mcasm -O2 -verify-machineinstrs %s -o - | FileCheck %s

declare i32 @last(i32, i32, i32, i32, i32, i32, i32, i32, i32)

define i32 @test(i32 %n) {
  %x = call i32 @last(i32 3, i32 2, i32 3, i32 4, i32 5, i32 6, i32 7, i32 8, i32 %n)
  %buf = alloca i32, i32 %n, align 4
  store volatile i32 33, ptr %buf
  %y = load volatile i32, ptr %buf
  %z = call i32 @last(i32 %x, i32 2, i32 3, i32 4, i32 5, i32 6, i32 7, i32 8, i32 %y)
  ret i32 %z
}

; CHECK-LABEL: test:
; CHECK: sub rsp, 1
; CHECK: mov [[A:[a-z0-9]+]], rsp
; CHECK: mul [[A]], 4
; CHECK: call last
; CHECK: sub rsp, 1
; CHECK: mov [[B:[a-z0-9]+]], rsp
; CHECK: mul [[B]], 4
; CHECK: call last
