; RUN: llc -mtriple=mcasm -o - %s | FileCheck %s

define i32 @ult(i32 %a, i32 %b) {
; CHECK-LABEL: ult:
; CHECK-DAG: add r0, -2147483648
; CHECK-DAG: add r1, -2147483648
; CHECK: inline execute store success score rax vm_regs if score r0 vm_regs < r1 vm_regs
; CHECK-NEXT: ret
entry:
  %cmp = icmp ult i32 %a, %b
  %z = zext i1 %cmp to i32
  ret i32 %z
}
