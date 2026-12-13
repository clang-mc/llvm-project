; RUN: not llc -mtriple=mcasm -O2 %s -o - 2>&1 | FileCheck %s
; CHECK: mcasm: cannot lower this musttail call to a local jump

define i32 @dispatch(ptr %fn, i32 %x) {
  %r = musttail call i32 %fn(ptr %fn, i32 %x)
  ret i32 %r
}
