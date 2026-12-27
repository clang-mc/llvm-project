; RUN: llc -mtriple=mcasm -O2 -verify-machineinstrs -print-regusage < %s -o %t 2>&1 | FileCheck %s --check-prefix=USAGE
; RUN: llc -mtriple=mcasm -O2 -verify-machineinstrs < %s | FileCheck %s
; RUN: llc -mtriple=mcasm -O2 -mcasm-compute-blocks -verify-machineinstrs < %s | FileCheck %s
; RUN: llc -mtriple=mcasm -O2 -enable-ipra=false -verify-machineinstrs < %s | FileCheck %s --check-prefix=ABI
; RUN: llc -mtriple=mcasm -O0 -verify-machineinstrs -stop-after=finalize-isel < %s | FileCheck %s --check-prefix=MIR

; A frame adjusts rsp. Realignment also uses x14 and x15 outside the generic
; callee-save list. None of those registers changes across the call.
; USAGE-DAG: leaf Clobbered Registers: $rax{{ *$}}
define internal i32 @leaf(i32 %x) noinline {
  %slot = alloca i32, align 32
  store volatile i32 %x, ptr %slot, align 32
  %v = load volatile i32, ptr %slot, align 32
  ret i32 %v
}

; USAGE-DAG: tail_only Clobbered Registers: $rax{{ *$}}
; CHECK-LABEL: tail_only:
; CHECK: jmp leaf
define internal i32 @tail_only(i32 %x) noinline {
  %v = tail call i32 @leaf(i32 %x)
  ret i32 %v
}

; The tail-only bridge must propagate the narrower mask to its own caller.
; CHECK-LABEL: across_tail:
; CHECK-NOT: rsp
; CHECK: call tail_only
; CHECK-NEXT: add rax, r1
; CHECK-NEXT: ret
; ABI-LABEL: across_tail:
; ABI: sub rsp,
; ABI: call tail_only
; ABI: add rsp,
define i32 @across_tail(i32 %x, i32 %keep) {
  %v = call i32 @tail_only(i32 %x)
  %r = add i32 %v, %keep
  ret i32 %r
}

define internal i64 @wide(i64 %x) noinline {
  ret i64 %x
}

; USAGE-DAG: wide_bridge Clobbered Registers: $rax $t0{{ *$}}
define internal i64 @wide_bridge(i64 %x) noinline {
  %v = tail call i64 @wide(i64 %x)
  ret i64 %v
}

; CHECK-LABEL: across_wide:
; CHECK-NOT: rsp
; CHECK: call wide_bridge
; CHECK: add rax, t0
; CHECK: add rax, r2
; CHECK: ret
; MIR-LABEL: name: across_wide
; MIR: PseudoCALL @wide_bridge, csr_mcasm_32, implicit $rsp, implicit $r0, implicit $r1, implicit-def $rax, implicit-def $t0
define i32 @across_wide(i64 %x, i32 %keep) {
  %v = call i64 @wide_bridge(i64 %x)
  %lo = trunc i64 %v to i32
  %shift = lshr i64 %v, 32
  %hi = trunc i64 %shift to i32
  %both = add i32 %lo, %hi
  %r = add i32 %both, %keep
  ret i32 %r
}

; The assembler may replace a non-local body. Use ABI preservation even for a
; visible definition with no IR side effects, and for interposable definitions.
; USAGE-DAG: visible Clobbered Registers: {{.*}}$f0 {{.*}}$r1 {{.*}}$t7
define dso_local i32 @visible(i32 %x) noinline {
  ret i32 %x
}

; USAGE-DAG: replaceable Clobbered Registers: {{.*}}$f0 {{.*}}$r1 {{.*}}$t7
define weak i32 @replaceable(i32 %x) noinline {
  ret i32 %x
}

; CHECK-LABEL: across_visible:
; CHECK: mov [[SAVE:x[0-9]+]], r1
; CHECK: call visible
; CHECK: call replaceable
; CHECK: add rax, [[SAVE]]
define i32 @across_visible(i32 %x, i32 %keep) {
  %a = call i32 @visible(i32 %x)
  %b = call i32 @replaceable(i32 %a)
  %r = add i32 %b, %keep
  ret i32 %r
}

; Mcasm has no indirect jump. An indirect tail candidate still needs the
; conservative CALLD mask and an ordinary return, including at -O0.
; CHECK-LABEL: indirect_tail:
; CHECK: calld
; CHECK: ret
; MIR-LABEL: name: indirect_tail
; MIR: CALLD32r {{.*}}csr_mcasm_32, implicit $rsp, implicit $r0, implicit-def $rax
define i32 @indirect_tail(i32 %x, ptr %p) {
  %v = tail call i32 %p(i32 %x)
  ret i32 %v
}

; A recursive edge has no previously collected precise mask.
; CHECK-LABEL: recur:
; CHECK: mov [[N:x[0-9]+]], r0
; CHECK: call recur
; CHECK: add rax, [[N]]
define internal i32 @recur(i32 %n) noinline {
  %stop = icmp eq i32 %n, 0
  br i1 %stop, label %end, label %step
step:
  %a = sub i32 %n, 1
  %v = call i32 @recur(i32 %a)
  %r = add i32 %v, %n
  ret i32 %r
end:
  ret i32 0
}

define i32 @enter(i32 %n) {
  %v = call i32 @recur(i32 %n)
  ret i32 %v
}
