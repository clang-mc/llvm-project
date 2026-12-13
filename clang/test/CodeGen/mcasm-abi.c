// RUN: %clang_cc1 -triple mcasm -emit-llvm -o - %s | FileCheck %s

_Static_assert(__MCASM_ABI_VERSION__ == 2, "ABI version");
_Static_assert(__CHAR_BIT__ == 8 && sizeof(short) == 2 && sizeof(int) == 4, "integer ABI");
_Static_assert(sizeof(void *) == 4 && _Alignof(long long) == 4, "ILP32");
_Static_assert(_Alignof(short) == 2 && _Alignof(char) == 1, "subword alignment");
struct mixed { char a; short b; int c; };
_Static_assert(__builtin_offsetof(struct mixed, b) == 2 && sizeof(struct mixed) == 8, "layout");

// CHECK: target datalayout = "e-p:32:32-i8:8:8-i16:16:16-i32:32:32-i64:32-f32:32-f64:32-a:0:32-n32"
// CHECK: !{i32 1, !"mcasm-c-abi", i32 2}
