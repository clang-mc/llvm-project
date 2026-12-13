; RUN: llc -mtriple=mcasm -verify-machineinstrs %s -o - | FileCheck %s

@R0 = global i32 17
@rsp = global i32 23
@x15 = global i32 42
@q = global ptr @R0

define i32 @read() {
  %x = load volatile i32, ptr @rsp
  %y = load volatile i32, ptr @x15
  %z = add i32 %x, %y
  ret i32 %z
}

; CHECK-LABEL: cinit
; CHECK: mov r1, __mcasm_data_5230
; CHECK-LABEL: read:
; CHECK: __mcasm_data_727370
; CHECK: __mcasm_data_783135
; CHECK: static __mcasm_data_5230
; CHECK: static __mcasm_data_727370
; CHECK: static __mcasm_data_783135
