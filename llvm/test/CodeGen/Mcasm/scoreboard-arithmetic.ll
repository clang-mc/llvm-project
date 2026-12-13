; RUN: llc -mtriple=mcasm -verify-machineinstrs -o - %s | FileCheck %s --implicit-check-not=call
; RUN: opt -passes="print<cost-model>" -disable-output %s 2>&1 | FileCheck %s --check-prefix=COST

target datalayout = "e-p:32:32-i8:8:8-i16:16:16-i32:32:32-i64:32-f32:32-f64:32-a:0:32-n32"
target triple = "mcasm"

; COST: cost of 1 for instruction: {{.*}}and i32 %b, 65535
; COST: cost of 1 for instruction: {{.*}}or disjoint i32
; CHECK-LABEL: pack:
; CHECK-DAG: rem {{.*}}, 65536
; CHECK-DAG: mul {{.*}}, 65536
; CHECK: add
define i32 @pack(i32 %a, i32 %b) {
  %hi = shl i32 %a, 16
  %lo = and i32 %b, 65535
  %v = or disjoint i32 %hi, %lo
  ret i32 %v
}

; COST: cost of 1 for instruction: {{.*}}xor i32 %hi, %lo
; CHECK-LABEL: pack_xor:
; CHECK: add
define i32 @pack_xor(i32 %a, i32 %b) {
  %hi = and i32 %a, -256
  %lo = and i32 %b, 255
  %v = xor i32 %hi, %lo
  ret i32 %v
}

; One common bit requires a carry correction.
; CHECK-LABEL: overlap:
; CHECK: mul
; CHECK: sub
define i32 @overlap(i32 %a, i32 %b) {
  %flag = and i32 %a, 256
  %v = or i32 %b, %flag
  ret i32 %v
}

; CHECK-LABEL: sign_xor:
; CHECK: add
define i32 @sign_xor(i32 %a, i32 %b) {
  %v = xor i32 %a, %b
  %result = and i32 %v, -2147483648
  ret i32 %result
}

; CHECK-LABEL: toggle:
; CHECK: add {{.*}}, -2147483648
define i32 @toggle(i32 %x) {
  %v = xor i32 %x, -2147483648
  ret i32 %v
}

; CHECK-LABEL: one_bit_shift:
; CHECK: mul
define i32 @one_bit_shift(i32 %x, i32 %n) {
  %bit = and i32 %n, 1
  %v = shl i32 %x, %bit
  ret i32 %v
}

; A logical shift must clear the sign extension of floor division.
; CHECK-LABEL: logical:
; CHECK: div [[Q:r[a-z0-9]+]], 256
; CHECK-NEXT: rem [[Q]], 16777216
define i32 @logical(i32 %x) {
  %v = lshr i32 %x, 8
  ret i32 %v
}

; CHECK-LABEL: quotient:
; CHECK: div {{.*}}, 2
; CHECK: div {{.*}}, r
; CHECK: mul
; CHECK: sub
define i32 @quotient(i32 %a, i32 %b) {
  %v = udiv i32 %a, %b
  ret i32 %v
}

; CHECK-LABEL: residual:
; CHECK: div {{.*}}, r
; CHECK: sub
define i32 @residual(i32 %a, i32 %b) {
  %v = urem i32 %a, %b
  ret i32 %v
}

; CHECK-LABEL: small_residual:
; CHECK-NOT: div
; CHECK: rem {{.*}}, r
define i32 @small_residual(i32 %a, i32 %b) {
  %x = and i32 %a, 65535
  %y = and i32 %b, 65535
  %v = urem i32 %x, %y
  ret i32 %v
}

; CHECK-LABEL: wide_mul:
; CHECK: rem {{.*}}, 65536
; CHECK: mul
; CHECK: div {{.*}}, 65536
define i64 @wide_mul(i64 %x, i64 %y) {
  %v = mul i64 %x, %y
  ret i64 %v
}

; CHECK-LABEL: signed_high:
; CHECK: div {{.*}}, 65536
; CHECK: mul
define i32 @signed_high(i32 %x, i32 %y) {
  %a = sext i32 %x to i64
  %b = sext i32 %y to i64
  %v = mul i64 %a, %b
  %h = lshr i64 %v, 32
  %r = trunc i64 %h to i32
  ret i32 %r
}

; CHECK-LABEL: scaled_product:
; CHECK: rem {{.*}}, 32768
; CHECK: mul
; CHECK: div {{.*}}, 32768
define i32 @scaled_product(i32 %a, i32 %b) {
  %x = and i32 %a, 16777215
  %y = and i32 %b, 16777215
  %ax = zext i32 %x to i64
  %by = zext i32 %y to i64
  %p = mul i64 %ax, %by
  %h = lshr i64 %p, 23
  %r = trunc i64 %h to i32
  ret i32 %r
}

; Full-width inputs must use the general carry propagation path.
; CHECK-LABEL: full_product:
; CHECK: rem {{.*}}, 65536
define i32 @full_product(i32 %a, i32 %b) {
  %ax = zext i32 %a to i64
  %by = zext i32 %b to i64
  %p = mul i64 %ax, %by
  %h = lshr i64 %p, 23
  %r = trunc i64 %h to i32
  ret i32 %r
}

declare i32 @llvm.ctlz.i32(i32, i1 immarg)
declare i32 @llvm.cttz.i32(i32, i1 immarg)
declare i32 @llvm.ctpop.i32(i32)

; CHECK-LABEL: leading:
; CHECK: div
define i32 @leading(i32 %x) {
  %v = call i32 @llvm.ctlz.i32(i32 %x, i1 false)
  ret i32 %v
}

; CHECK-LABEL: trailing:
; CHECK: rem {{.*}}, 65536
; CHECK: div
define i32 @trailing(i32 %x) {
  %v = call i32 @llvm.cttz.i32(i32 %x, i1 false)
  ret i32 %v
}

; CHECK-LABEL: population:
; CHECK: div {{.*}}, 2
; CHECK: sub
define i32 @population(i32 %x) {
  %v = call i32 @llvm.ctpop.i32(i32 %x)
  ret i32 %v
}

; The shift and mask fit within the original word. Sign extension is
; discarded by the remainder, so there is no logical-shift correction.
; CHECK-LABEL: field:
; CHECK: div [[FIELD:r[a-z0-9]+]], 131072
; CHECK-NEXT: rem [[FIELD]], 64
define i32 @field(i32 %x) {
  %bits = lshr i32 %x, 17
  %r = and i32 %bits, 63
  ret i32 %r
}

; The mask extends past bit 31. A negative input must still shift in zeros.
; CHECK-LABEL: edge_field:
; CHECK: div {{.*}}, 134217728
; CHECK: rem {{.*}}, 32
define i32 @edge_field(i32 %x) {
  %bits = lshr i32 %x, 27
  %r = and i32 %bits, 63
  ret i32 %r
}

; Dense byte masks are covered by bitwise-lookup.ll. Two isolated bits
; still use small products without a call.
; CHECK-LABEL: sparse_and:
; CHECK: rem {{.*}}, 2
; CHECK: mul
; CHECK: add
define i32 @sparse_and(i32 %x, i32 %y) {
  %sparse = and i32 %x, 257
  %r = and i32 %sparse, %y
  ret i32 %r
}

; CHECK-LABEL: wide_add:
; CHECK: add
; CHECK: inline execute store success score {{.*}} vm_regs if score {{.*}} vm_regs <
; CHECK: add
define i64 @wide_add(i64 %x, i64 %y) {
  %r = add i64 %x, %y
  ret i64 %r
}

; CHECK-LABEL: wide_sub:
; CHECK: sub
; CHECK: inline execute store success score {{.*}} vm_regs if score {{.*}} vm_regs <
; CHECK: sub
define i64 @wide_sub(i64 %x, i64 %y) {
  %r = sub i64 %x, %y
  ret i64 %r
}

; Signed LLVM division rounds toward zero. For example 1 / -3 == 0 and
; 1 % -3 == 1, while the scoreboard produces -1 and -2 respectively.
; CHECK-LABEL: signed_div:
; CHECK: rem
; CHECK: div
; CHECK: mul
; CHECK: add
define i32 @signed_div(i32 %a, i32 %b) {
  %v = sdiv i32 %a, %b
  ret i32 %v
}

; CHECK-LABEL: signed_rem:
; CHECK: rem
; CHECK: div
; CHECK: mul
; CHECK: sub
define i32 @signed_rem(i32 %a, i32 %b) {
  %v = srem i32 %a, %b
  ret i32 %v
}

; CHECK-LABEL: signed_const:
; CHECK: mul {{.*}}, 9
; CHECK: sub
; CHECK: div {{.*}}, 10
define i32 @signed_const(i32 %x) {
  %v = sdiv i32 %x, 10
  ret i32 %v
}

; CHECK-LABEL: signed_exact:
; CHECK-NOT: rem
; CHECK: div {{.*}}, r
; CHECK-NOT: mul
; CHECK: ret
define i32 @signed_exact(i32 %x, i32 %y) {
  %v = sdiv exact i32 %x, %y
  ret i32 %v
}
