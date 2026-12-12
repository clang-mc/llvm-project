; RUN: llc -mtriple=mcasm -o - %s | FileCheck %s

define i32 @ult(i32 %a, i32 %b) {
; CHECK-LABEL: ult:
; CHECK-DAG: add r0, -2147483648
; CHECK-DAG: add r1, -2147483648
; CHECK: mov rax, 1
; CHECK: jl r0, r1, [[DONE:[.a-zA-Z0-9_]+]]
; CHECK: mov rax, 0
; CHECK: [[DONE]]:
; CHECK-NOT: call
; CHECK: ret
entry:
  %cmp = icmp ult i32 %a, %b
  %z = zext i1 %cmp to i32
  ret i32 %z
}
