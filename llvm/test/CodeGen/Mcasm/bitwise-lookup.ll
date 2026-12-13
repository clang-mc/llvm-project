; RUN: llc -mtriple=mcasm -O2 -verify-machineinstrs -o - %s | FileCheck %s --implicit-check-not=__bit_
; RUN: llc -mtriple=mcasm -O1 -verify-machineinstrs -o - %s | FileCheck %s --check-prefix=SMALL --implicit-check-not=__bit_
; RUN: llc -mtriple=mcasm -O0 -verify-machineinstrs -o - %s | FileCheck %s --check-prefix=SMALL --implicit-check-not=__bit_
; RUN: opt -codegen-opt-level=2 -passes="print<cost-model>" -disable-output %s 2>&1 | FileCheck %s --check-prefix=COST

target datalayout = "e-p:32:32-i8:8:8-i16:16:16-i32:32:32-i64:32-f32:32-f64:32-a:0:32-n32"
target triple = "mcasm"

; The three operations share one intersection, even for reversed operands.
; Values live across it do not require a stack frame.
; CHECK-LABEL: shared:
; CHECK-NOT: rsp
; CHECK: call __mcasm_and_255
; CHECK-NOT: call
; CHECK-NOT: rsp
; CHECK: ret
; SMALL-LABEL: shared:
; SMALL: call __mcasm_and_255
define i32 @shared(i32 %x, i32 %y) {
  %a = and i32 %x, %y
  %o = or i32 %y, %x
  %d = xor i32 %x, %y
  %m = mul i32 %a, 3
  %n = mul i32 %o, 11
  %s = add i32 %m, %n
  %r = add i32 %s, %d
  ret i32 %r
}

; A single nibble uses just the macro with a packed index. Keep the mask
; on a partially observed digit, and scale a high digit back into place.
; CHECK-LABEL: nibble:
; CHECK-NOT: call
; CHECK-COUNT-2: rem {{.*}}, 16
; CHECK: inline execute store result storage std:vm bitand.idx
; CHECK-NEXT: inline function std:_internal/bit_and_nibble
; CHECK-NOT: call
; CHECK: ret
define i32 @nibble(i32 %x, i32 %y) {
  %v = and i32 %x, %y
  %r = and i32 %v, 15
  ret i32 %r
}

; CHECK-LABEL: two_bits:
; CHECK: inline function std:_internal/bit_and_nibble
; CHECK: rem {{.*}}, 4
; CHECK: ret
define i32 @two_bits(i32 %x, i32 %y) {
  %v = and i32 %x, %y
  %r = and i32 %v, 3
  ret i32 %r
}

; CHECK-LABEL: top_digit:
; CHECK-COUNT-2: div {{.*}}, 268435456
; CHECK: inline function std:_internal/bit_and_nibble
; CHECK: mul {{.*}}, 268435456
; CHECK: ret
define i32 @top_digit(i32 %x, i32 %y) {
  %v = and i32 %x, %y
  %r = and i32 %v, -268435456
  ret i32 %r
}

; Only the low two digits can contribute.
; COST: cost of 34 for instruction: {{.*}}and i32 %lo, %y
; CHECK-LABEL: byte_and:
; CHECK: call __mcasm_and_3
; CHECK-NOT: rem
; CHECK: ret
define i32 @byte_and(i32 %x, i32 %y) {
  %lo = and i32 %x, 255
  %r = and i32 %lo, %y
  ret i32 %r
}

; The high three digits survive. The signed floor quotient needs no correction.
; CHECK-LABEL: high:
; CHECK: call __mcasm_and_224
; CHECK: div {{.*}}, 1048576
define i32 @high(i32 %x, i32 %y) {
  %v = and i32 %x, %y
  %r = ashr i32 %v, 20
  ret i32 %r
}

; A partial digit must keep its final mask.
; CHECK-LABEL: partial:
; CHECK: call __mcasm_and_3
; CHECK: rem {{.*}}, 128
define i32 @partial(i32 %x, i32 %y) {
  %v = and i32 %x, %y
  %r = and i32 %v, 127
  ret i32 %r
}

; Only the top and bottom digits survive. Advance over the entire gap.
; CHECK-LABEL: gap:
; CHECK: call __mcasm_and_129
define i32 @gap(i32 %x, i32 %y) {
  %v = and i32 %x, %y
  %r = and i32 %v, -268435441
  ret i32 %r
}

; Capture the overlap before the shift becomes arithmetic.
; CHECK-LABEL: xorshift:
; CHECK: call __mcasm_and_15
; CHECK: sub
define i32 @xorshift(i32 %x) {
  %s = lshr i32 %x, 17
  %r = xor i32 %s, %x
  ret i32 %r
}

; Complementary masks need two intersections and a plain add.
; CHECK-LABEL: choose:
; CHECK-COUNT-2: call __mcasm_and_255
; CHECK-NOT: call
; CHECK: add
; CHECK: ret
define i32 @choose(i32 %a, i32 %b, i32 %c) {
  %l = and i32 %a, %b
  %n = xor i32 %a, -1
  %r = and i32 %n, %c
  %v = or disjoint i32 %l, %r
  ret i32 %v
}

; CHECK-LABEL: fragmented:
; CHECK: call __mcasm_and_255
define i32 @fragmented(i32 %x) {
  %r = xor i32 %x, 1431655765
  ret i32 %r
}

; COST: cost of 118 for instruction: {{.*}}xor i32 %x, %y
; CHECK-LABEL: compact:
; CHECK: call __mcasm_and_255
define i32 @compact(i32 %x, i32 %y) minsize {
  %r = xor i32 %x, %y
  ret i32 %r
}

; The equality of two i64 values needs only two i32 comparisons. Comparing
; a sum of raw differences with zero would be wrong on cancellation.
; CHECK-LABEL: wide_eq:
; CHECK-NOT: call
; CHECK-COUNT-2: inline execute store success score {{.*}} vm_regs unless score {{.*}} vm_regs =
; CHECK: add
; CHECK-NOT: call
; CHECK: ret
define i32 @wide_eq(i64 %x, i64 %y) {
  %eq = icmp eq i64 %x, %y
  %r = zext i1 %eq to i32
  ret i32 %r
}

; CHECK-LABEL: sign_only:
; CHECK-NOT: call
; CHECK: mul
; CHECK-NOT: call
; CHECK: ret
define i32 @sign_only(i32 %x, i32 %y) {
  %a = and i32 %x, %y
  %r = lshr i32 %a, 31
  ret i32 %r
}

; A sign mask is zero or -1. Multiplication implements the intersection.
; CHECK-LABEL: flip_word:
; CHECK-NOT: call
; CHECK: mul
; CHECK-NOT: call
; CHECK: ret
define i32 @flip_word(i32 %x, i32 %y) {
  %mask = ashr i32 %x, 31
  %r = xor i32 %mask, %y
  ret i32 %r
}

; CHECK-LABEL: low_or:
; CHECK-NOT: call
; CHECK: mul
; CHECK: sub
; CHECK-NOT: call
; CHECK: ret
define i32 @low_or(i32 %x, i32 %y) {
  %a = or i32 %x, %y
  %r = and i32 %a, 1
  ret i32 %r
}

; A second consumer still needs all digits.
; CHECK-LABEL: multi_use:
; CHECK: call __mcasm_and_255
; CHECK-NOT: call
; CHECK: ret
define i32 @multi_use(i32 %x, i32 %y) {
  %a = and i32 %x, %y
  %hi = lshr i32 %a, 24
  %r = add i32 %a, %hi
  ret i32 %r
}

; CHECK: #ifndef __mcasm_and_255_defined
; CHECK-LABEL: __mcasm_and_255:
; CHECK: mov t6, 16
; CHECK-COUNT-8: inline function std:_internal/bit_and_nibble with storage std:vm bitand
; CHECK-NOT: bit_and_nibble
; CHECK: ret
; CHECK-NOT: __mcasm_and_255:
; CHECK-LABEL: __mcasm_and_3:
; CHECK-COUNT-2: inline function std:_internal/bit_and_nibble
; CHECK-NOT: bit_and_nibble
; CHECK: ret
; CHECK-LABEL: __mcasm_and_129:
; CHECK: div t4, 268435456
; CHECK: div t5, 268435456
; CHECK: ret

; At low optimization levels share one full-width implementation.
; SMALL-LABEL: __mcasm_and_255:
; SMALL-COUNT-8: inline function std:_internal/bit_and_nibble
; SMALL-NOT: __mcasm_and_
