// RUN: %clang --target=mcasm -O2 -fno-math-errno -S -emit-llvm %s -o - | FileCheck %s --check-prefix=IR
// RUN: %clang --target=mcasm -O2 -fno-math-errno -ffp-model=strict -S -emit-llvm %s -o - | FileCheck %s --check-prefix=STRICT
// RUN: %clang --target=mcasm -O2 -fno-math-errno -ffp-model=strict -Xclang-mc --mc-version=26.3 -S %s -o - | FileCheck %s --check-prefix=ASM

// IR-LABEL: @fused32(
// IR: call float @llvm.fma.f32(
// STRICT-LABEL: @fused32(
// STRICT: call float @llvm.experimental.constrained.fma.f32(
// STRICT-SAME: !"round.dynamic", metadata !"fpexcept.strict"
// ASM-LABEL: fused32:
// ASM-NOT: __mulsf3
// ASM: call fmaf{{$}}
// ASM-NOT: __addsf3
// ASM: ret
float fused32(float x, float y, float z) {
  return __builtin_fmaf(x, y, z);
}

// IR-LABEL: @fused64(
// IR: call double @llvm.fma.f64(
// STRICT-LABEL: @fused64(
// STRICT: call double @llvm.experimental.constrained.fma.f64(
// STRICT-SAME: !"round.dynamic", metadata !"fpexcept.strict"
// ASM-LABEL: fused64:
// ASM-NOT: __muldf3
// ASM: call fma{{$}}
// ASM-NOT: __adddf3
// ASM: ret
double fused64(double x, double y, double z) {
  return __builtin_fma(x, y, z);
}
