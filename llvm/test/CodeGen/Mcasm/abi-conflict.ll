; RUN: not llc -mtriple=mcasm -filetype=asm %s -o - 2>&1 | FileCheck %s
; CHECK: mcasm: incompatible C ABI, recompile all inputs

!llvm.module.flags = !{!0}
!0 = !{i32 1, !"mcasm-c-abi", i32 1}

define i32 @f() {
  ret i32 0
}
