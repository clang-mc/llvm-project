//===- McasmABI.h - Shared Mcasm C ABI constants ----------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_TARGETPARSER_MCASMABI_H
#define LLVM_TARGETPARSER_MCASMABI_H

namespace llvm::McasmABI {
inline constexpr unsigned Version = 2;
inline constexpr char ModuleFlag[] = "mcasm-c-abi";
// The 26.3 math bundle implements these C symbols with the regular float ABI.
inline constexpr const char *ComputeMath[] = {
    "fabsf", "truncf", "floorf", "ceilf", "roundf", "sqrtf",
    "sinf",  "cosf",   "tanf",   "expf",  "powf",   "fmodf"};
inline constexpr char DataLayout[] =
    "e-p:32:32-i8:8:8-i16:16:16-i32:32:32-i64:32-f32:32-f64:32-a:0:32-n32";
} // namespace llvm::McasmABI

#endif
