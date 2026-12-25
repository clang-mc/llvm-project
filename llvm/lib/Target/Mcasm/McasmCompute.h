//===-- McasmCompute.h - Native compute selection --------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIB_TARGET_MCASM_MCASMCOMPUTE_H
#define LLVM_LIB_TARGET_MCASM_MCASMCOMPUTE_H

#include <string>

namespace llvm {
class IntrinsicInst;
class MachineInstr;
class SDNode;
class SDValue;
class SelectionDAG;

SDValue tryMcasmCompute(SDNode *Root, SelectionDAG &DAG);
bool isMcasmComputeDot(const IntrinsicInst *II);
std::string formatMcasmCompute(const MachineInstr &MI);
} // namespace llvm

#endif
