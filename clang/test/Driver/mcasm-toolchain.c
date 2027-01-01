// RUN: %clang --target=mcasm -O2 -S %s -Xclang-mc --mc-version -Xclang-mc 26.3 -### 2>&1 | FileCheck %s --check-prefix=BLOCKS --implicit-check-not=unused-command-line-argument
// RUN: %clang --target=mcasm -O2 -flto %s -Xclang-mc --mc-version=26.3 -### 2>&1 | FileCheck %s --check-prefix=LTO-BLOCKS
// RUN: %clang --target=mcasm -O2 -S %s -Xclang-mc --mc-version -Xclang-mc 1.21.4 -### 2>&1 | FileCheck %s --check-prefix=OLD-MC --implicit-check-not=unused-command-line-argument
// BLOCKS: "-mllvm" "-mcasm-compute-blocks"
// LTO-BLOCKS: "-mllvm" "-mcasm-compute-blocks"
// LTO-BLOCKS: "-codegen-opt-level=2" "-mcasm-compute-blocks"
// LTO-BLOCKS: "-x" "ir"
// LTO-BLOCKS-SAME: "-mllvm" "-mcasm-compute-blocks"
// LTO-BLOCKS: "--mc-version" "26.3"
// OLD-MC: "-cc1"
// OLD-MC-NOT: "-mcasm-compute-blocks"

// RUN: %clang --target=mcasm -S %s -### 2>&1 | FileCheck %s --check-prefix=S
// RUN: %clang --target=mcasm -c %s -### 2>&1 | FileCheck %s --check-prefix=C
// RUN: %clang --target=mcasm %s -### 2>&1 | FileCheck %s --check-prefix=LINK
// RUN: %clang --target=mcasm %s -o demo -### 2>&1 | FileCheck %s --check-prefix=OUT
// RUN: %clang --target=mcasm %s -Xclang-mc --namespace -Xclang-mc ns:test -### 2>&1 | FileCheck %s --check-prefix=XMC --implicit-check-not=unused-command-line-argument
// RUN: %clang --target=mcasm -nostdlib -S %s -### 2>&1 | FileCheck %s --check-prefix=NOSTDLIB
// RUN: %clang --target=mcasm -ffreestanding -S %s -### 2>&1 | FileCheck %s --check-prefix=FREESTANDING
// RUN: %clang --target=mcasm -S %s -### 2>&1 | FileCheck %s --check-prefix=HOSTED
// RUN: %clang --target=mcasm -flto %s -### 2>&1 | FileCheck %s --check-prefix=LTO
// RUN: %clang --target=mcasm -flto %s -o demo -### 2>&1 | FileCheck %s --check-prefix=LTO-OUT
// RUN: %clang --target=mcasm -flto %s -Xclang-mc --namespace -Xclang-mc ns:test -### 2>&1 | FileCheck %s --check-prefix=LTO-XMC --implicit-check-not=unused-command-line-argument
// RUN: %clang --target=mcasm -flto -S %s %s -### 2>&1 | FileCheck %s --check-prefix=LTO-S
// RUN: %clang --target=mcasm -flto -nostdlib %s -### 2>&1 | FileCheck %s --check-prefix=LTO-NOSTDLIB
// RUN: not %clang --target=mcasm -flto=thin %s 2>&1 | FileCheck %s --check-prefix=THIN-ERR
// RUN: %clang --target=mcasm %s -O0 -### 2>&1 | FileCheck %s --check-prefix=MCO0
// RUN: %clang --target=mcasm %s -O -### 2>&1 | FileCheck %s --check-prefix=MCO1
// RUN: %clang --target=mcasm %s -O1 -### 2>&1 | FileCheck %s --check-prefix=MCO1
// RUN: %clang --target=mcasm %s -Os -### 2>&1 | FileCheck %s --check-prefix=MCO1
// RUN: %clang --target=mcasm %s -Oz -### 2>&1 | FileCheck %s --check-prefix=MCO1
// RUN: %clang --target=mcasm %s -O2 -### 2>&1 | FileCheck %s --check-prefix=MCO2
// RUN: %clang --target=mcasm %s -O3 -### 2>&1 | FileCheck %s --check-prefix=MCO2
// RUN: %clang --target=mcasm %s -O4 -### 2>&1 | FileCheck %s --check-prefix=MCO2
// RUN: %clang --target=mcasm %s -Ofast -### 2>&1 | FileCheck %s --check-prefix=MCO2
// RUN: %clang --target=mcasm %s -Og -### 2>&1 | FileCheck %s --check-prefix=MCOG
// RUN: %clang --target=mcasm %s -g -### 2>&1 | FileCheck %s --check-prefix=MCG
// RUN: %clang --target=mcasm %s -O3 -g -### 2>&1 | FileCheck %s --check-prefix=MCO2G
// RUN: %clang --target=mcasm %s -### 2>&1 | FileCheck %s --check-prefix=MCNONE

// S: "-cc1"
// S-SAME: "-triple" "mcasm"
// S-SAME: "-S"
// S: "-o" "{{.*\.mcasm}}"
// S-NOT: clang-mc{{(\.exe)?}}"

// C: "-cc1"
// C-SAME: "-triple" "mcasm"
// C-SAME: "-S"
// C: "-o" "{{.*\.mcasm}}"
// C-NOT: clang-mc{{(\.exe)?}}"

// LINK: "-cc1"
// LINK-SAME: "-triple" "mcasm"
// LINK-SAME: "-S"
// LINK: "-o" "{{.*\.mcasm}}"
// LINK: clang-mc{{(\.exe)?}}"
// LINK-SAME: "{{.*\.mcasm}}"
// LINK-SAME: "--build-dir" "[[BUILDDIR:[^"]+]]"
// LINK-SAME: "-o" "a"
// LINK-NOT: "gcc"
// LINK-NOT: "ld"

// OUT: clang-mc{{(\.exe)?}}"
// OUT: "-o" "demo"

// XMC: clang-mc{{(\.exe)?}}"
// XMC: "--namespace" "ns:test"

// NOSTDLIB: "-fmcasm-no-ll-libc"
// NOSTDLIB-NOT: "-fmcasm-no-ll-libmc"

// -ffreestanding suppresses both the libc and libmc auto-includes.
// FREESTANDING: "-fmcasm-no-ll-libc"
// FREESTANDING: "-fmcasm-no-ll-libmc"

// A plain hosted compile keeps both auto-includes.
// HOSTED-NOT: "-fmcasm-no-ll-libc"
// HOSTED-NOT: "-fmcasm-no-ll-libmc"

// LTO: "-cc1"
// LTO-SAME: "-triple" "mcasm"
// LTO-SAME: "-emit-llvm-bc"
// LTO-SAME: "-flto=full"
// LTO: "-o" "{{.*\.bc}}"
// LTO: llvm-link{{(\.exe)?}}"
// LTO-SAME: "-o" "{{.*mcasm-linked.*\.bc}}"
// LTO: opt{{(\.exe)?}}" "{{[^"]*mcasm-linked[^"]*\.bc}}"
// LTO-SAME: "-passes=internalize,default<O{{[0-9]}}>,globaldce"
// LTO-SAME: "-internalize-public-api-list=main,abort,memcpy,memmove,memset,memcmp,__mc_str_begin_rt,__mc_str_append_rt,fabsf,truncf,floorf,ceilf,roundf,sqrtf,sinf,cosf,tanf,expf,powf,fmodf,fminf,fmaxf,fmin,fmax,atan2f,acosf,asinf,fmaf,fma,logf,sqrt,sin,cos,tan,pow,exp,fmod,ceil,floor,trunc,round,log"
// LTO-SAME: "-o" "{{.*mcasm-opt.*\.bc}}"
// LTO: "-cc1"
// LTO-SAME: "-triple" "mcasm"
// LTO-SAME: "-S"
// LTO-SAME: "-x" "ir"
// LTO-SAME: "{{.*mcasm-opt.*\.bc}}"
// LTO-SAME: "-o" "{{.*mcasm-final.*\.mcasm}}"
// LTO: clang-mc{{(\.exe)?}}"
// LTO-SAME: "{{.*mcasm-final.*\.mcasm}}"
// LTO-NOT: "ld"
// LTO-NOT: "gcc"

// LTO-OUT: clang-mc{{(\.exe)?}}"
// LTO-OUT: "-o" "demo"

// LTO-XMC: clang-mc{{(\.exe)?}}"
// LTO-XMC: "--namespace" "ns:test"
// LTO-XMC-NOT: "llvm-link" {{.*}} "--namespace"
// LTO-XMC-NOT: "opt" {{.*}} "--namespace"
// LTO-XMC-NOT: "-cc1" {{.*}} "--namespace"

// LTO-S: llvm-link{{(\.exe)?}}"
// LTO-S: opt{{(\.exe)?}}"
// LTO-S: "-cc1"
// LTO-S-SAME: "-triple" "mcasm"
// LTO-S-SAME: "-S"
// LTO-S-SAME: "-x" "ir"
// LTO-S-SAME: "-o" "{{.*\.mcasm}}"
// LTO-S-NOT: clang-mc{{(\.exe)?}}"

// LTO-NOSTDLIB: "-fmcasm-no-ll-libc"

// THIN-ERR: error: unsupported option '{{.*}}-flto=thin' for target 'mcasm'

// MCO0: clang-mc{{(\.exe)?}}"
// MCO0-SAME: "-O0"

// MCO1: clang-mc{{(\.exe)?}}"
// MCO1-SAME: "-O1"

// MCO2: clang-mc{{(\.exe)?}}"
// MCO2-SAME: "-O2"

// MCOG: clang-mc{{(\.exe)?}}"
// MCOG-SAME: "-O1"
// MCOG-SAME: "-g"

// MCG: clang-mc{{(\.exe)?}}"
// MCG-SAME: "-g"

// MCO2G: clang-mc{{(\.exe)?}}"
// MCO2G-SAME: "-O2"
// MCO2G-SAME: "-g"

// MCNONE: clang-mc{{(\.exe)?}}"
// MCNONE-NOT: "-O
// MCNONE-NOT: "-g"

int foo(void) { return 1; }
