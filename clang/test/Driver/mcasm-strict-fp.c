// RUN: %clang --target=mcasm -O2 -ffp-model=strict -Xclang-mc --mc-version=26.3 -S -emit-llvm %s -o - 2>&1 | FileCheck %s --check-prefix=IR
// RUN: %clang --target=mcasm -O2 -frounding-math -Xclang-mc --mc-version=26.3 -S -emit-llvm %s -o - 2>&1 | FileCheck %s --check-prefix=ROUND
// RUN: %clang --target=mcasm -O2 -ffp-model=strict -Xclang-mc --mc-version=26.3 -S %s -o - 2>&1 | FileCheck %s --check-prefix=SOFT
// Precise only changes contractions. Rounding and exception flags set by
// strict remain in effect until the user also overrides them.
// RUN: %clang --target=mcasm -O2 -ffp-model=strict -ffp-model=precise -Xclang-mc --mc-version=26.3 -S -emit-llvm %s -o - 2>&1 | FileCheck %s --check-prefix=ROUND
// RUN: %clang --target=mcasm -O2 -ffp-model=precise -Xclang-mc --mc-version=26.3 -S -emit-llvm %s -o - 2>&1 | FileCheck %s --check-prefix=PRECISE
// RUN: %clang --target=mcasm -O2 -ffp-model=strict -ffp-model=precise -fno-rounding-math -fno-trapping-math -Xclang-mc --mc-version=26.3 -S -emit-llvm %s -o - 2>&1 | FileCheck %s --check-prefix=PRECISE

// IR: warning: mcasm preserves constrained floating-point operations
// IR: @llvm.experimental.constrained.fmul.f32
// IR: @llvm.experimental.constrained.fadd.f32
// IR: attributes #0 = {{.*}}strictfp
// ROUND: @llvm.experimental.constrained.{{fmul|fmuladd}}.f32
// ROUND-SAME: !"round.dynamic"
// SOFT-LABEL: affine:
// SOFT-NOT: compute
// SOFT: call __mulsf3
// SOFT: call __addsf3
// SOFT-NOT: compute
// SOFT: ret
// PRECISE-NOT: mcasm preserves constrained
// PRECISE: define {{.*}}@affine(
// PRECISE-NOT: constrained.
// PRECISE: ret float
float affine(float x, float y, float z) { return x * y + z; }
