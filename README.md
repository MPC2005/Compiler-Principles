# ToyC IR 优化器

ToyC 编译器第五阶段的可提交版本。编译器从标准输入读取 ToyC 源码，生成 LLVM 风格 IR 或 RISC-V RV64GC 汇编；使用 `-opt` 启用 IR 优化。

## 构建

```sh
cmake -S . -B build
cmake --build build
ctest --test-dir build --output-on-failure
```

## 使用

```sh
./build/compiler -ir -opt < input.c
./build/compiler -asm -opt < input.c > input.s
```

## 优化内容

- CFG 构造、不可达块删除、跳转链消除和基本块合并
- mem2reg、支配树、支配边界和 Phi 插入
- 常量折叠、常量/复制传播、代数化简和公共子表达式消除
- 基于 Use-Def 的死代码消除
- **无副作用死循环删除**：删除循环体没有可观察操作且结果不逃逸的自然循环，避免死计算循环在大输入下重复执行
- 循环不变代码外提、强度削减、函数内联和基本块布局

`-opt` 必须保持程序输出和退出码与未优化版本一致。优化器面向本项目生成的 ToyC IR 子集，并非通用 LLVM 优化器。

## 目录

```text
src/       编译器和优化器源码
tests/     C++ fixture 与 Python 回归测试
```

不要提交 `build/`、目标文件、可执行文件或本地运行时文件。
