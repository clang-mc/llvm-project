; RUN: opt -passes='mcasm-compute-math,internalize,default<O2>,globaldce' -internalize-public-api-list=main %s -o %t.bc
; RUN: llc -o - %t.bc | FileCheck %s --check-prefix=NATIVE
; RUN: opt -passes='internalize,default<O2>,globaldce' -internalize-public-api-list=main %s -o %t.soft.bc
; RUN: llc -o - %t.soft.bc | FileCheck %s --check-prefix=SOFT
; RUN: opt -passes='mcasm-compute-math,internalize,globaldce' %s -o %t.empty.bc
; RUN: llc -o - %t.empty.bc | FileCheck %s --check-prefix=UNUSED
; RUN: opt -passes='mcasm-compute-math,internalize,globaldce' -internalize-public-api-list=roots,remainder,wide %s -o %t.intrinsics.bc
; RUN: llc -verify-machineinstrs -o - %t.intrinsics.bc | FileCheck %s --check-prefix=BUILTIN
;
; NATIVE: #include "_ll_std"
; NATIVE-NOT: sinf:
; NATIVE-LABEL: main:
; NATIVE: {{(call|jmp)}} sinf
; NATIVE: #include "compute_26_3/mathf.mch"
; SOFT-NOT: compute_26_3
; SOFT-LABEL: main:
; SOFT-NOT: sinf
; UNUSED: #include "_ll_std"
; UNUSED-NOT: compute_26_3
; BUILTIN-LABEL: roots:
; BUILTIN: call sqrtf
; BUILTIN-LABEL: remainder:
; BUILTIN: call fmodf
; BUILTIN-LABEL: wide:
; BUILTIN: call sqrt
; BUILTIN: call fmod
; BUILTIN: #include "compute_26_3/mathf.mch"

target triple = "mcasm"
define float @fabsf(float %x) { ret float %x }
define float @truncf(float %x) { ret float %x }
define float @floorf(float %x) { ret float %x }
define float @ceilf(float %x) { ret float %x }
define float @roundf(float %x) { ret float %x }
define float @sqrtf(float %x) { ret float %x }
define float @sinf(float %x) { ret float %x }
define float @cosf(float %x) { ret float %x }
define float @tanf(float %x) { ret float %x }
define float @expf(float %x) { ret float %x }
define float @powf(float %x, float %y) { ret float %x }
define float @fmodf(float %x, float %y) { ret float %x }

define i32 @main(i32 %bits) {
  %x = bitcast i32 %bits to float
  %r = call float @sinf(float %x)
  %v = bitcast float %r to i32
  ret i32 %v
}

; All calls here are synthesized by the backend after the original library
; declarations have been removed by global DCE.
declare float @llvm.sqrt.f32(float)
declare double @llvm.sqrt.f64(double)

define float @roots(float %x) {
  %r = call float @llvm.sqrt.f32(float %x)
  ret float %r
}

define float @remainder(float %x, float %y) {
  %r = frem float %x, %y
  ret float %r
}

define double @wide(double %x, double %y) {
  %root = call double @llvm.sqrt.f64(double %x)
  %r = frem double %root, %y
  ret double %r
}
