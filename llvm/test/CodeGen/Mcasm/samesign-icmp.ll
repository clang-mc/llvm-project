; RUN: llc -mtriple=mcasm -o - %s | FileCheck %s

define i32 @br_ugt(i32 %a, i32 %b) {
entry:
  %c = icmp ugt i32 %a, %b
  br i1 %c, label %t, label %f
t:
  ret i32 1
f:
  ret i32 0
}

define i32 @br_samesign_ugt(i32 %a, i32 %b) {
entry:
  %c = icmp samesign ugt i32 %a, %b
  br i1 %c, label %t, label %f
t:
  ret i32 1
f:
  ret i32 0
}

; Unsigned order becomes signed order after toggling both sign bits.
; CHECK-LABEL: br_ugt:
; CHECK-DAG: add r0, -2147483648
; CHECK-DAG: add r1, -2147483648
; CHECK: jle r0, r1,
;
; CHECK-LABEL: br_samesign_ugt:
; CHECK-NOT: -2147483648
; CHECK-NOT: call
; CHECK: jle r0, r1,
