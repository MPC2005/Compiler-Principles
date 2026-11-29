# ToyC：RISC-V64GC 目标代码生成

本项目从标准输入读取 ToyC 源码，经过词法、语法和语义分析，生成 LLVM 风格的中间表示，再输出 RISC-V64GC 汇编。

```text
ToyC 源码 → AST → IR → RISC-V64GC 汇编
```

## 构建

需要 CMake 3.16 或更高版本以及支持 C++11 的编译器：

```bash
cmake -S . -B build
cmake --build build
```

Linux 下生成的程序为 `build/compiler`。

Windows 的部分 MinGW Makefiles 环境可能无法从含中文的路径构建；可使用 WSL 在英文路径构建，或使用支持当前路径的编译器和生成器。

## 输入与输出

`-asm` 模式从标准输入读取 ToyC 源码，将汇编写到标准输出：

```bash
./build/compiler -asm < input.c > output.s
./build/compiler -asm -opt < input.c > optimized.s
```

`-opt` 可与 `-asm` 组合使用，目前会被接受但不执行额外优化。成功时标准输出只包含汇编；编译失败时返回非零状态，诊断写到标准错误。

不带 `-asm` 时保留原来的语法检查接口：标准输出为 `accept` 或 `reject` 及错误行号，并在当前目录写出 `tree.txt`。

例如：

```bash
printf 'int main() { return 42; }\n' | ./build/compiler -asm > output.s
riscv64-linux-gnu-gcc -static -march=rv64gc -mabi=lp64d output.s -o output
qemu-riscv64 ./output
echo $?
```

上述不调用运行库的程序应得到退出码 `42`。含 `getint`、`putint` 等调用的程序在链接时需要提供对应运行库；课程要求的 `libtoyc.a` 不包含在本项目中。

## 设计

- IR 生成：局部变量使用入口块中的 `alloca`，读写使用 `load/store`；条件与逻辑表达式使用基本块实现短路。
- 指令选择：`i32` 算术使用 `addw/subw/mulw/divw/remw`；比较使用 `slt`、`xor` 等指令，`zext` 复制 0/1 值，分支使用标签和跳转。
- 栈帧与寄存器：采用保守的栈槽方案，每个局部变量和中间结果占用固定栈槽；`s0` 作为帧指针，`t0/t1/t2/t6` 为临时寄存器。栈帧保持 16 字节对齐，大偏移使用 `t6` 计算地址。
- 调用约定：前 8 个整数参数通过 `a0` 至 `a7`，后续参数通过栈传递；返回值在 `a0`。活跃中间值位于栈槽，函数保存并恢复 `ra` 和 `s0`。
- `phi` 消除：支持 `i32 phi`，对每条入边使用独立复制块，先把来源写入临时槽，再写入目标，避免并行复制时覆盖数据。当前前端不生成 `phi`，通过手工构造 IR 测试。

前端不执行 mem2reg；后端处理本项目产生的 IR 及测试中的 `i32 phi`，并非通用 LLVM IR 后端。遇到不支持的 IR 指令会报错。
