; RUN: llc -mtriple=mcasm -O2 -verify-machineinstrs -stop-after=virtregrewriter -o - %s | FileCheck %s --check-prefix=ALLOC
; RUN: llc -mtriple=mcasm -O2 -verify-machineinstrs -stop-after=prologepilog -o - %s | FileCheck %s --check-prefix=FRAME
; RUN: llc -mtriple=mcasm -O2 -verify-machineinstrs -o - %s | FileCheck %s --check-prefix=ASM

declare i32 @f(i32)

; Callee saves keep their stack identity and size through FI elimination.
; FRAME-LABEL: name: keep
; FRAME: MOV32mr $rsp, 1, $noreg, 0, $noreg, {{.*}} :: (store (s32) into %stack.[[SLOT:[0-9]+]])
; FRAME: PseudoCALL
; FRAME: MOV32rm $rsp, 1, $noreg, 0, $noreg :: (load (s32) from %stack.[[SLOT]])
; ASM-LABEL: keep:
; ASM: mov [rsp], {{.*}} // 4-byte Spill
; ASM: call f
; ASM: mov {{.*}}, [rsp] // 4-byte Reload
define i32 @keep(i32 %x) {
  %y = call i32 @f(i32 %x)
  %r = sub i32 %x, %y
  ret i32 %r
}

; Twenty live arguments cross the call, but only sixteen registers are
; callee-saved. Reload immutable stack words directly instead of spilling them.
; ALLOC-LABEL: name: use20
; ALLOC: stack: []
; ALLOC: PseudoCALL
; ALLOC: MOV32rm %fixed-stack.
; ALLOC-NOT: MOV32mr %stack.
; ALLOC: RET
define i32 @use20(i32 %a, i32 %b, i32 %c, i32 %d, i32 %e, i32 %f,
                  i32 %g, i32 %h, i32 %i, i32 %j, i32 %k, i32 %l,
                  i32 %m, i32 %n, i32 %o, i32 %p, i32 %q, i32 %r,
                  i32 %s, i32 %t) {
  %z = call i32 @f(i32 107)
  %v1 = add i32 %a, %b
  %v2 = add i32 %v1, %c
  %v3 = add i32 %v2, %d
  %v4 = add i32 %v3, %e
  %v5 = add i32 %v4, %f
  %v6 = add i32 %v5, %g
  %v7 = add i32 %v6, %h
  %v8 = add i32 %v7, %i
  %v9 = add i32 %v8, %j
  %v10 = add i32 %v9, %k
  %v11 = add i32 %v10, %l
  %v12 = add i32 %v11, %m
  %v13 = add i32 %v12, %n
  %v14 = add i32 %v13, %o
  %v15 = add i32 %v14, %p
  %v16 = add i32 %v15, %q
  %v17 = add i32 %v16, %r
  %v18 = add i32 %v17, %s
  %v19 = add i32 %v18, %t
  %result = add i32 %v19, %z
  ret i32 %result
}

; A tail call overwrites incoming slots with outgoing arguments. A late
; reload from the old argument area would silently undo the permutation.
; ALLOC-LABEL: name: tail20
; ALLOC: MOV32mr %fixed-stack.
; ALLOC-NOT: MOV32rm %fixed-stack.
; ALLOC: PseudoTAIL @use20
define i32 @tail20(i32 %a, i32 %b, i32 %c, i32 %d, i32 %e, i32 %f,
                   i32 %g, i32 %h, i32 %i, i32 %j, i32 %k, i32 %l,
                   i32 %m, i32 %n, i32 %o, i32 %p, i32 %q, i32 %r,
                   i32 %s, i32 %t) {
  %z = call i32 @f(i32 %a)
  %result = musttail call i32 @use20(
      i32 %t, i32 %s, i32 %r, i32 %q, i32 %p, i32 %o, i32 %n,
      i32 %m, i32 %l, i32 %k, i32 %j, i32 %i, i32 %h, i32 %g,
      i32 %f, i32 %e, i32 %d, i32 %c, i32 %b, i32 %z)
  ret i32 %result
}
