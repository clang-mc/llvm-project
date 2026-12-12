; RUN: llc -mtriple=mcasm -verify-machineinstrs -o - %s | FileCheck %s --implicit-check-not=call
;
; Two positive factors cover the entire 0..31 range without ever using
; a negative divisor, even when the combined scale is 0x80000000.

; CHECK-LABEL: ashr32:
; CHECK: mul {{.*}}, 65535
; CHECK: div {{.*}}, r
; CHECK: div {{.*}}, r
define i32 @ashr32(i32 %x, i32 %n) {
  %r = ashr i32 %x, %n
  ret i32 %r
}

; CHECK-LABEL: lshr32:
; CHECK: mov {{.*}}, -2147483648
; CHECK: div {{.*}}, r
; CHECK: mul
define i32 @lshr32(i32 %x, i32 %n) {
  %r = lshr i32 %x, %n
  ret i32 %r
}

; CHECK-LABEL: low_bits:
; CHECK: div {{.*}}, r
; CHECK: mul
; CHECK: sub
define i32 @low_bits(i32 %x, i32 %n) {
  %high = shl i32 -1, %n
  %low = xor i32 %high, -1
  %r = and i32 %x, %low
  ret i32 %r
}

; CHECK-LABEL: one_bit:
; CHECK: div {{.*}}, r
; CHECK: rem {{.*}}, 2
; CHECK: mul
define i32 @one_bit(i32 %x, i32 %n) {
  %bit = shl i32 1, %n
  %r = and i32 %x, %bit
  ret i32 %r
}

; CHECK-LABEL: shl64:
; CHECK-DAG: div {{.*}}, 32
; CHECK-DAG: mul {{.*}}, 65535
; CHECK: mul
define i64 @shl64(i64 %x, i64 %n) {
  %r = shl i64 %x, %n
  ret i64 %r
}

; CHECK-LABEL: lshr64:
; CHECK-DAG: div {{.*}}, 32
; CHECK-DAG: mul {{.*}}, 65535
; CHECK-DAG: div {{.*}}, r
; CHECK: mul {{.*}}, r
define i64 @lshr64(i64 %x, i64 %n) {
  %r = lshr i64 %x, %n
  ret i64 %r
}

; CHECK-LABEL: ashr64:
; CHECK-DAG: div {{.*}}, 32
; CHECK-DAG: mul {{.*}}, 65535
; CHECK-DAG: div {{.*}}, r
; CHECK: mul {{.*}}, r
define i64 @ashr64(i64 %x, i64 %n) {
  %r = ashr i64 %x, %n
  ret i64 %r
}

declare i32 @llvm.fshl.i32(i32, i32, i32)
declare i32 @llvm.fshr.i32(i32, i32, i32)

; CHECK-LABEL: rotate_left:
; CHECK: div {{.*}}, r
; CHECK: add
define i32 @rotate_left(i32 %x, i32 %n) {
  %r = call i32 @llvm.fshl.i32(i32 %x, i32 %x, i32 %n)
  ret i32 %r
}

; CHECK-LABEL: rotate_const:
; CHECK-DAG: mul {{.*}}, 128
; CHECK-DAG: div {{.*}}, 33554432
; CHECK: add
define i32 @rotate_const(i32 %x) {
  %r = call i32 @llvm.fshl.i32(i32 %x, i32 %x, i32 7)
  ret i32 %r
}

; CHECK-LABEL: join_right:
; CHECK: mov {{.*}}, -2147483648
; CHECK: div {{.*}}, r
; CHECK: mul
; CHECK: sub rax,
define i32 @join_right(i32 %x, i32 %y, i32 %n) {
  %r = call i32 @llvm.fshr.i32(i32 %x, i32 %y, i32 %n)
  ret i32 %r
}
