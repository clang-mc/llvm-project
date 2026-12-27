; RUN: opt -mtriple=mcasm -passes='default<O2>' -verify-each -S %s | FileCheck %s
; RUN: opt -mtriple=mcasm -passes='default<O3>' -verify-each -S %s | FileCheck %s
; RUN: opt -mtriple=mcasm -passes='default<O2>' -mcasm-promote-byval=false -S %s | FileCheck %s --check-prefix=DISABLED
; RUN: opt -mtriple=mcasm -passes='default<Os>' -S %s | FileCheck %s --check-prefix=DISABLED

target datalayout = "e-p:32:32-i8:8:8-i16:16:16-i32:32:32-i64:32-f32:32-f64:32-a:0:32-n32"
target triple = "mcasm"

%quad = type {i32, i32, i32, i32}

; The public interface is unchanged. Four fields plus four scalar words
; fit exactly. An i64 in place of one word would force a stack argument.
; CHECK-LABEL: define {{.*}}@entry(ptr {{.*}}byval(%quad)
; CHECK: call fastcc i32 @fits(i32
; CHECK-NOT: byval
; CHECK: call fastcc i64 @too_wide(ptr {{.*}}byval(%quad)
; DISABLED-LABEL: define {{.*}}@entry(
; DISABLED: call fastcc i32 @fits(ptr {{.*}}byval(%quad)
define i64 @entry(ptr byval(%quad) align 4 %p, i32 %a, i32 %b, i32 %c, i32 %d, i64 %n) {
  %r = call i32 @fits(ptr byval(%quad) align 4 %p, i32 %a, i32 %b, i32 %c, i32 %d)
  %s = call i64 @too_wide(ptr byval(%quad) align 4 %p, i32 %a, i32 %b, i32 %c, i64 %n)
  %z = zext i32 %r to i64
  %v = add i64 %z, %s
  ret i64 %v
}

; CHECK-LABEL: define internal fastcc i32 @fits(i32
; CHECK-NOT: load
; CHECK: ret i32
define internal i32 @fits(ptr byval(%quad) align 4 %p, i32 %a, i32 %b, i32 %c, i32 %d) noinline {
  %p1 = getelementptr i32, ptr %p, i32 1
  %p2 = getelementptr i32, ptr %p, i32 2
  %p3 = getelementptr i32, ptr %p, i32 3
  %x0 = load i32, ptr %p
  %x1 = load i32, ptr %p1
  %x2 = load i32, ptr %p2
  %x3 = load i32, ptr %p3
  %v0 = mul i32 %x0, %a
  %v1 = mul i32 %x1, %b
  %v2 = mul i32 %x2, %c
  %v3 = mul i32 %x3, %d
  %t0 = add i32 %v0, %v1
  %t1 = add i32 %v2, %v3
  %r = add i32 %t0, %t1
  ret i32 %r
}

; CHECK-LABEL: define internal fastcc i64 @too_wide(ptr {{.*}}byval(%quad)
define internal i64 @too_wide(ptr byval(%quad) align 4 %p, i32 %a, i32 %b, i32 %c, i64 %n) noinline {
  %p1 = getelementptr i32, ptr %p, i32 1
  %p2 = getelementptr i32, ptr %p, i32 2
  %p3 = getelementptr i32, ptr %p, i32 3
  %x0 = load i32, ptr %p
  %x1 = load i32, ptr %p1
  %x2 = load i32, ptr %p2
  %x3 = load i32, ptr %p3
  %v0 = mul i32 %x0, %a
  %v1 = mul i32 %x1, %b
  %v2 = mul i32 %x2, %c
  %t0 = add i32 %v0, %v1
  %t1 = add i32 %v2, %x3
  %r = add i32 %t0, %t1
  %z = zext i32 %r to i64
  %s = add i64 %n, %z
  ret i64 %s
}
