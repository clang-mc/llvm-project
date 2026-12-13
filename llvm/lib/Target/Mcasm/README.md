# Mcasm 后端与 C ABI v2

Mcasm 是 clang-mc 数据包工具链使用的 32 位 LLVM 目标。Clang 产生的 LLVM IR 使用普通字节地址。后端通过 SelectionDAG 生成 Mcasm 文本，交由配套的 clang-mc 汇编器和运行库生成数据包。`-O0` 也走 SelectionDAG。

## 构建和验证

在 llvm-project 根目录配置独立构建目录。以下命令假定使用 Ninja、Release 配置和单配置输出路径。

```sh
cmake -S llvm -B build-mcasm -G Ninja -DCMAKE_BUILD_TYPE=Release -DLLVM_ENABLE_PROJECTS=clang -DLLVM_TARGETS_TO_BUILD=Mcasm
cmake --build build-mcasm --target clang llc opt llvm-link FileCheck not split-file llvm-as llvm-dis count
python build-mcasm/bin/llvm-lit.py -v --timeout=10 llvm/test/CodeGen/Mcasm clang/test/CodeGen/mcasm-abi.c
build-mcasm/bin/clang -target mcasm -S -O2 -mllvm -verify-machineinstrs input.c -o output.mcasm
```

使用配套的 [clang-mc](https://github.com/clang-mc/clang-mc) 编译器资源和目标头文件。更新 ABI 后依次执行其 `src/resources` 中的 `build_compiler-rt.sh`、`build_libc.sh`、`build_libmc.sh`、`build_crt.sh`，在仓库根目录执行 `xmake`，并重新编译全部 C 输入。完整 LTO 依赖同版本的运行库位码、`llvm-link` 和 `opt`。运行时差分测试入口为该仓库的 `tests/run_memory_abi_tests.py`。

## 地址与表示

[共享定义](../../../include/llvm/TargetParser/McasmABI.h) 供 Clang、Triple 和 TargetMachine 使用。小端 ILP32 的 DataLayout 为

```text
e-p:32:32-i8:8:8-i16:16:16-i32:32:32-i64:32-f32:32-f64:32-a:0:32-n32
```

| C 对象 | 大小和自然对齐，单位为字节 |
| --- | --- |
| `_Bool`、`char` | 1、1 |
| `short` | 2、2 |
| `int`、`long`、`float`、指针 | 4、4 |
| `long long`、`double` | 8、4 |

- 数据指针、GEP、字段偏移、栈对象大小和指针整数转换使用字节。物理内存操作数、`rsp` 和 `shp` 使用槽号。地址 `p` 对应槽 `p / 4`，起始位为 `8 * (p % 4)`。例如字符 ABCD 的四个字节组成槽 `0x44434241`。C 字符串的末尾零还需要一个字节。
- C 包的槽 0 保留，栈位于 `[1, 0x4000)`，静态区位于 `[0x4000, 0x20000)`，分配器使用 `[0x20000, 0x800000)`。函数指针采用 `movd` 分配的不透明编号，0 为空函数指针。
- Clang 定义 `__MCASM_ABI_VERSION__`，在 IR 中记录 `mcasm-c-abi`，后端输出 `cabi 2`。版本冲突会报错。无标记的旧 C 汇编与手写汇编无法可靠区分。不要只给旧文件补标记。

## 访存和初始化

`McasmISelLowering.cpp` 按真实对齐拆分访问。目标节点 `SLOT_LOAD`、`SLOT_STORE` 和 `SLOT_UPDATE` 携带访存链。对齐的 i32 直接访问一个槽。窄写入在 DAG 排序后、寄存器分配前展开为读改写，保留相邻字节。把未对齐的通用 i32 访问重新放回合法化流程可能导致拆分和扩宽循环。`volatile` 保留操作次序，跨槽和部分写入没有原子性保证。

`McasmAsmPrinter.cpp` 按 DataLayout 打包静态槽。数据符号地址为 `槽号 * 4 + 字节偏移`。每份输入都能提供 `cinit`，包括没有 `main` 的库。汇编器在放置全部输入的静态数据和对齐填充后执行指针修正，再启动程序。

## 调用与栈

前八个参数字使用 `r0` 到 `r7`，其余字在入口 `[rsp]` 起连续排列。32 位结果位于 `rax`，64 位结果的高字位于 `t0`。`x0` 到 `x15` 由被调方保存。`call` 本身不调整 `rsp`。栈初始值为 16384，栈帧和调用区调节量由字节换算成整槽。变长栈或高对齐局部对象需要稳定帧基址。

带 `byval` 的结构体实参由调用方在自己的帧内按声明的大小和对齐复制，传给被调方的是副本的字节地址。大对象的复制可以调用 `memcpy`，因此先复制再准备出栈参数，携带 `byval` 的调用不走尾调用。带 `sret` 的指针仍指向调用方指定的返回缓冲区。

可变参数由被调方保存尚未消耗的参数寄存器，保存区紧接来访栈参数。调用方无需复制寄存器参数。`va_list` 是字节指针，每个参数字前进 4 字节。内联命令调用的函数若覆盖固定寄存器，必须在约束中声明，包括用 `rax` 返回的 VM 辅助函数。

项目遵循 LLVM 的 Apache License 2.0 with LLVM Exceptions。
