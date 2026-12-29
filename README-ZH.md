# Rx 编译器

用 C++20 编写的 [Rx](https://acmclasscourse-2025.github.io/rx-compiler-specification/) 编译器。默认生成优化后的 RISC-V 汇编（RV32IM，ILP32 ABI），也可单独检查语义或导出 [LLVM IR](docs/LLVM/README.md)。

## 快速开始

构建需要支持 C++20 的编译器、GNU Make 和 `ar`。仓库已包含 ANTLR 生成的解析器和 C++ 运行库。

```sh
make -j4 build
echo 'fn main() { println_i32(42); }' > main.rx

./.antlr/rx-compiler --stage semantic main.rx       # 语义检查
./.antlr/rx-compiler --stage ir main.rx -o main.ll  # LLVM IR
./.antlr/rx-compiler main.rx -o main.s              # RV32IM 汇编
```

默认阶段为 `codegen`。省略 `-o` 时，IR 或汇编写入标准输出。

## 编译流程

| 阶段 | 主要工作 |
| --- | --- |
| [构建 AST](docs/ast.md) | 将 ANTLR 解析树转换为抽象语法树 |
| [语义分析](docs/semantic.md) | 解析名称，检查类型、可变性和控制流 |
| [生成 IR](docs/ir.md) | 确定数据布局，将表达式和控制流转换为指令与基本块 |
| [优化](docs/optimization.md) | 函数内联、常量传播、死代码消除、循环不变量外提 |
| [代码生成](docs/codegen.md) | 指令选择、线性扫描寄存器分配、栈帧布局和分支松弛 |

## 测试

测试脚本需要 Python 3。初始化子模块后即可运行语义测试。

```sh
git submodule update --init --recursive
make test STAGE=semantic
```

运行其余测试前，用 xmake 和 C++23 编译器构建 REIMU 模拟器。IR 测试还会调用 Clang（CI 使用 Clang 22）。

```sh
sh scripts/prepare_reimu.sh
xmake f -y -P vendor/REIMU -m release -o target/reimu
xmake -y -P vendor/REIMU

xmake run -P vendor/REIMU reimu -f main.s  # 运行上面的示例，输出 42
make test                                  # 运行全部测试
make test STAGE=optimization               # 统计优化用例的执行周期
```
