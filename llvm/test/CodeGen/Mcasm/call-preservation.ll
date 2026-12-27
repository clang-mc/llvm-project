; RUN: llc -mtriple=mcasm -O2 -verify-machineinstrs < %s | FileCheck %s
; RUN: llc -mtriple=mcasm -O2 -enable-ipra=false -verify-machineinstrs < %s | FileCheck %s --check-prefix=ABI
; RUN: llc -mtriple=mcasm -O2 -stop-after=finalize-isel -verify-machineinstrs < %s | FileCheck %s --check-prefix=MASK

declare i32 @unknown(i32)

define internal i32 @leaf(i32 %n) noinline {
  %v = add i32 %n, 5
  ret i32 %v
}

define internal i32 @nested(i32 %n) noinline {
  %v = call i32 @leaf(i32 %n)
  %r = add i32 %v, 6
  ret i32 %r
}

; The second argument survives a chain of calls with known clobbers.
; CHECK-LABEL: keep_local:
; CHECK-NOT: rsp
; CHECK: call nested
; CHECK-NEXT: add rax, r1
; CHECK-NEXT: ret
; ABI-LABEL: keep_local:
; ABI: sub rsp,
; ABI: call nested
; ABI: add rsp,
; MASK-LABEL: name: keep_local
; MASK: PseudoCALL {{.*}}@nested, csr_mcasm_32
define i32 @keep_local(i32 %n, i32 %value) {
  %v = call i32 @nested(i32 %n)
  %r = add i32 %v, %value
  ret i32 %r
}

; Externally supplied bodies and inline commands cannot be analyzed.
; CHECK-LABEL: keep_external:
; CHECK: sub rsp,
; CHECK: mov [[SAVED:x[0-9]+]], r1
; CHECK: call unknown
; CHECK: add rax, [[SAVED]]
; CHECK: add rsp,
define i32 @keep_external(i32 %n, i32 %value) {
  %v = call i32 @unknown(i32 %n)
  %r = add i32 %v, %value
  ret i32 %r
}

define internal i32 @opaque(i32 %n) noinline {
  call void asm sideeffect "inline say opaque", ""()
  ret i32 %n
}

; CHECK-LABEL: keep_opaque:
; CHECK: sub rsp,
; CHECK: call opaque
; CHECK: add rsp,
define i32 @keep_opaque(i32 %n, i32 %value) {
  %v = call i32 @opaque(i32 %n)
  %r = add i32 %v, %value
  ret i32 %r
}

; MASK-LABEL: name: tail
; MASK: {{[A-Za-z0-9_]+}} @unknown, csr_mcasm_32
define i32 @tail(i32 %n) {
  %v = tail call i32 @unknown(i32 %n)
  ret i32 %v
}

; MASK-LABEL: name: indirect
; MASK: {{.*}}csr_mcasm_32
; CHECK-LABEL: indirect:
; CHECK: sub rsp,
; CHECK: calld
; CHECK: add rsp,
define i32 @indirect(i32 %n, i32 %value, ptr %callee) {
  %v = call i32 %callee(i32 %n)
  %r = add i32 %v, %value
  ret i32 %r
}
