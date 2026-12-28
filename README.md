# ToyC IR 优化器

这是 ToyC 编译器第五阶段的可提交版本。编译器从标准输入读取 ToyC 源码，先完成词法分析、递归下降语法分析和 IR 生成，再按 `-opt` 选项执行 IR 优化，最后可以输出 LLVM 风格 IR 或 RISC-V RV64GC 汇编。

## 构建

需要 CMake 3.16 以上版本、支持 C++11 的编译器和 Python 3（仅测试需要 Python）。

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

## 评测接口

评测时编译器从标准输入读取 ToyC 源码，诊断写入标准错误。

```sh
./build/compiler -asm < input.c > input.s
./build/compiler -asm -opt < input.c > input.opt.s
```

支持的调试接口：

```sh
./build/compiler -ir < input.c > input.ll
./build/compiler -ir -opt < input.c > input.opt.ll
```

`-opt` 在 IR 生成后启用优化；不带 `-opt` 时输出未优化结果。成功时汇编或 IR 写入标准输出，错误诊断写入标准错误并返回非零状态。编译器不依赖工作目录中的缓存或外部文件。

## 优化内容

- CFG 构造、不可达块删除、跳转链消除和基本块合并
- `mem2reg`：局部标量提升、支配树、支配边界和 Phi 插入
- 常量折叠、常量传播、复制传播和代数恒等式化简
- 支配路径上的公共子表达式消除
- 基于 Use-Def 的死代码清除，并保留调用、存储和 I/O 副作用
- 循环不变代码外提
- 乘法强度削减和常量有符号除法/取余替换
- 受预算限制的函数内联，支持分支返回和 Phi 合并
- 按静态边权进行基本块布局

这些优化针对本项目生成的 ToyC IR 子集实现，不是通用 LLVM 优化器。`-opt` 必须保持程序输出和退出码与未优化版本一致。

## 运行时和 RISC-V 验证

生成的汇编调用课程运行时提供的 `getint`、`putint` 和 `putch`。链接和运行需要课程提供的 `libtoyc.a`、RISC-V GCC 和 QEMU；这些运行时文件不包含在仓库中。

```sh
riscv64-unknown-elf-gcc -march=rv64gc -mabi=lp64d \
  -nostdlib -static input.s third_party/toyc/libtoyc.a -o input
qemu-riscv64 ./input < input.in > input.out
```

## 目录

```text
src/       编译器源码
tests/     优化器、Phi 后端和 Python 回归测试
```

仓库不应提交 `build/`、`.o`、`.exe`、测试生成物或本地运行时库。
