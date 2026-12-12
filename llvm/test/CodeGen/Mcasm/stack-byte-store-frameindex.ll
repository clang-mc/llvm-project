; RUN: llc -mtriple=mcasm -O0 -o - %s | FileCheck %s

%struct.out_t = type { ptr, i32, i32 }

define i32 @main() #0 {
  %ret = alloca i32, align 4
  %buf = alloca [64 x i8], align 1
  %out = alloca %struct.out_t, align 4
  store i32 0, ptr %ret, align 4
  %buf0 = getelementptr inbounds [64 x i8], ptr %buf, i32 0, i32 0
  %out.buf = getelementptr inbounds nuw %struct.out_t, ptr %out, i32 0, i32 0
  store ptr %buf0, ptr %out.buf, align 4
  %out.cap = getelementptr inbounds nuw %struct.out_t, ptr %out, i32 0, i32 1
  store i32 64, ptr %out.cap, align 4
  %out.len = getelementptr inbounds nuw %struct.out_t, ptr %out, i32 0, i32 2
  store i32 0, ptr %out.len, align 4
  %loaded.buf = load ptr, ptr %out.buf, align 4
  store i8 0, ptr %loaded.buf, align 1
  %cap = load i32, ptr %out.cap, align 4
  ret i32 %cap
}

attributes #0 = { noinline nounwind optnone }

; The byte store expands to a word read-modify-write without spills.
; Check that the cap field is addressed relative to the base of the struct
; and is still read through that same pointer after the byte store.
; CHECK-LABEL: main:
; CHECK:      mov [rsp], [[BUF:r[0-9]+]]
; CHECK:      mov [[CAP:r[0-9]+]], rsp
; CHECK-NEXT: add [[CAP]], 4
; CHECK-NEXT: mov {{\[}}[[CAP]]{{\]}}, 64
; CHECK:      mov [[PTR:r[0-9]+]], [rsp]
; CHECK-NEXT: mov [[WORD:r[0-9]+]], {{\[}}[[PTR]]{{\]}}
; CHECK-NEXT: div [[WORD]], 256
; CHECK-NEXT: mul [[WORD]], 256
; CHECK-NEXT: mov {{\[}}[[PTR]]{{\]}}, [[WORD]]
; CHECK:      mov rax, {{\[}}[[CAP]]{{\]}}
