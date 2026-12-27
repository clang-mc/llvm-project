; RUN: llc -mtriple=mcasm -O2 -verify-machineinstrs < %s | FileCheck %s
; RUN: llc -mtriple=mcasm -O0 -verify-machineinstrs < %s | FileCheck %s

; These use the same split-register ABI as ordinary i64 arguments/results.

; CHECK-LABEL: sitofp_sf:
; CHECK: {{call|jmp}} __floatdisf
define float @sitofp_sf(i64 %x) {
  %r = sitofp i64 %x to float
  ret float %r
}

; CHECK-LABEL: fptosi_sf:
; CHECK: {{call|jmp}} __fixsfdi
define i64 @fptosi_sf(float %x) {
  %r = fptosi float %x to i64
  ret i64 %r
}

; CHECK-LABEL: uitofp_sf:
; CHECK: {{call|jmp}} __floatundisf
define float @uitofp_sf(i64 %x) {
  %r = uitofp i64 %x to float
  ret float %r
}

; CHECK-LABEL: fptoui_sf:
; CHECK: {{call|jmp}} __fixunssfdi
define i64 @fptoui_sf(float %x) {
  %r = fptoui float %x to i64
  ret i64 %r
}

; CHECK-LABEL: sitofp_df:
; CHECK: {{call|jmp}} __floatdidf
define double @sitofp_df(i64 %x) {
  %r = sitofp i64 %x to double
  ret double %r
}

; CHECK-LABEL: fptosi_df:
; CHECK: {{call|jmp}} __fixdfdi
define i64 @fptosi_df(double %x) {
  %r = fptosi double %x to i64
  ret i64 %r
}

; CHECK-LABEL: uitofp_df:
; CHECK: {{call|jmp}} __floatundidf
define double @uitofp_df(i64 %x) {
  %r = uitofp i64 %x to double
  ret double %r
}

; CHECK-LABEL: fptoui_df:
; CHECK: {{call|jmp}} __fixunsdfdi
define i64 @fptoui_df(double %x) {
  %r = fptoui double %x to i64
  ret i64 %r
}
