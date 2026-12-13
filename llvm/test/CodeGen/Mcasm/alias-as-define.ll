; RUN: llc -mtriple=mcasm -filetype=asm %s -o - | FileCheck %s
; RUN: llc -mtriple=mcasm -O0 -verify-machineinstrs -mcasm-anonymize-static-data %s -o - | FileCheck %s

define i32 @__ledf2(i32 %a, i32 %b) {
entry:
  ret i32 0
}

@__cmpdf2 = alias i32 (i32, i32), ptr @__ledf2

@add = alias i32 (i32, i32), ptr @__ledf2
@callback = global ptr @add
@data = global i32 12
@data_alias = alias i32, ptr @data
@ref = global ptr @data_alias

define ptr @address() {
  ret ptr @__cmpdf2
}

define i32 @foo(i32 %x, i32 %y) {
entry:
  %r = call i32 @__cmpdf2(i32 %x, i32 %y)
  ret i32 %r
}

; CHECK: #define __cmpdf2 __ledf2
; CHECK-NOT: __cmpdf2 = __ledf2
; CHECK-NOT: #define add
; CHECK-NOT: #define data_alias
; CHECK-LABEL: cinit
; CHECK: movd r1, __ledf2
; CHECK-NEXT: mov [r0], r1
; CHECK: mov r1, [[DATA:[a-zA-Z0-9_]+]]
; CHECK-NEXT: mul r1, 4
; CHECK-LABEL: address:
; CHECK: movd rax, __ledf2
; CHECK: call __ledf2
; CHECK: static [[DATA]] {{.*}}[12]
