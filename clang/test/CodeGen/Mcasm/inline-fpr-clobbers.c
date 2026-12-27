// RUN: %clang_cc1 -triple mcasm -emit-llvm -o - %s | FileCheck %s

// CHECK-LABEL: define {{.*}}void @clobber_fprs(
// CHECK: call void asm sideeffect "", "~{f0},~{f1},~{f2},~{f3},~{f4},~{f5},~{f6},~{f7},~{memory}"
void clobber_fprs(void) {
  __asm__ volatile("" ::: "f0", "f1", "f2", "f3", "f4", "f5", "f6", "f7", "memory");
}
