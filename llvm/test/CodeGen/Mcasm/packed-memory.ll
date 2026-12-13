; RUN: llc -mtriple=mcasm -O0 -verify-machineinstrs %s -o - | FileCheck %s
; RUN: llc -mtriple=mcasm -O2 -verify-machineinstrs %s -o - | FileCheck %s

; CHECK: cabi 2
; CHECK-LABEL: seven:
; CHECK: call use
; CHECK-LABEL: unaligned:
; CHECK: ret
; CHECK-LABEL: copy:
; CHECK: ret
; CHECK-LABEL: dynamic:
; CHECK: mov [rsp], x15
; CHECK: mov x15, rsp
; CHECK: mov [rsp+1], x14
; CHECK: div x14, 2
; CHECK: mul x14, 2
; CHECK: call use
; CHECK: mov rsp, x15
; CHECK: mov x14, [rsp+1]
; CHECK: mov x15, [rsp]
; CHECK: static bytes [1145258561, 0]
; CHECK: static halves [131073, 262147]

@bytes = global [5 x i8] c"ABCD\00", align 4
@halves = global [4 x i16] [i16 1, i16 2, i16 3, i16 4], align 4
declare void @use(ptr)
declare void @llvm.memset.p0.i32(ptr, i8, i32, i1 immarg)
declare void @llvm.memcpy.p0.p0.i32(ptr, ptr, i32, i1 immarg)

define void @seven() {
  %p = alloca [7 x i8], align 1
  call void @llvm.memset.p0.i32(ptr align 1 %p, i8 0, i32 7, i1 false)
  call void @use(ptr %p)
  ret void
}

define i32 @unaligned(ptr %p, ptr %q) {
  %v = load volatile i32, ptr %p, align 1
  store volatile i32 %v, ptr %q, align 2
  ret i32 %v
}

define void @copy(ptr %p, ptr %q) {
  call void @llvm.memcpy.p0.p0.i32(ptr align 1 %p, ptr align 1 %q, i32 4, i1 false)
  ret void
}

; Distinct declarations must survive name sanitization and address fixups.
; CHECK: static str [1]
; CHECK: static __mcasm_data_2e737472 [2]
; CHECK: static __mcasm_data_5f5f6d6361736d5f646174615f3265373337343732 [3]
@str = global i32 1
@.str = private constant i32 2
@__mcasm_data_2e737472 = global i32 3

define void @dynamic(i32 %n) {
  %fixed = alloca [7 x i8], align 8
  %vla = alloca i8, i32 %n, align 4
  call void @use(ptr %vla)
  call void @use(ptr %fixed)
  ret void
}
