# Codegen 阶段实施规划

本文规划如何在已完成的前端（AST、Semantic）与中端（IR）的基础上构建 Codegen 阶段。实现应使用 C++17（或随工程配置统一采用 C++20），在 `rx::codegen` 命名空间中组织代码，以 `rx::IR::Module` 为唯一输入，直接复用 `IR::Type` 中已计算并保存的 RV32 布局信息（无需独立重建布局表），经过指令选择、两阶段寄存器分配、栈帧布局与合法化、分支松弛，最终输出面向 RV32IM / ILP32 的 RISC-V 汇编，交由 REIMU 模拟器运行验证。

下文的文件划分、MIR 数据结构、指令选择规则、ABI 协议、寄存器分配方案与验收标准均作为待实施的设计约定。阅读时可结合 [AST 阶段实现说明](ast.md)、[Semantic 阶段实现说明](semantic.md) 与 [IR 阶段实施规划](ir.md)（注：仓库实际代码中的 IR 命名空间为大写的 `rx::IR`）。Codegen 阶段（第 12 周验收）以全部功能正确性与可维护的后端架构为首要目标，同时为第 16 周 Optimize 阶段的六个必选优化预留清晰接口。

## 1. 目标、范围与目标平台约定

### 1.1 阶段边界与总体链路

计划将编译管线延续为以下链路：

```text
Rx 源程序 → Lexer / Parser → AST → SemanticResult
                                     ↓
                          rx::IR::lower(AST, SemanticResult)
                                     ↓
                              rx::IR::Module
                                     ↓
                       [未来 Optimize: rx::opt::optimize]
                                     ↓
                        rx::codegen::compile(IR::Module)
                                     ↓
                            结构化机器 IR (MModule)
                                     ↓
                          rx::codegen::writeAsm(MModule)
                                     ↓
                                   .s 汇编
                                     ↓
                             REIMU (RV32IM 模拟器)
```

Codegen 阶段的核心职责是把与目标寄存器和栈帧无关的 `rx::IR::Module` 翻译为符合 RV32IM / ILP32 与 REIMU 约束的 RISC-V 汇编文本：

- **必须只消费 `rx::IR::Module`**：不重新访问 `AST::Crate`、`semantic::SemanticResult` 或 ANTLR 对象，也不通过 `rx::IR::writeLLVM` 再反解析 `.ll` 文本。这保证后续 Optimize 阶段只需改写 `rx::IR::Module` 即可无缝驱动 Codegen。
- **不引入外部 `runtime.s`**：当前 `rx::IR::lower` 已经将 `rx.rt.print`、`rx.rt.println`、`rx.rt.get`、`rx.rt.clone.*`、`rx.rt.equal.*`、`rx.rt.push.*`、`rx.rt.remove.*` 全部生成在 `IR::Module` 内，外部仅依赖 REIMU 内置 libc（`printf`、`scanf`、`malloc`、`memmove`、`memcpy`）。Codegen 输出的自包含 `.s` 文件即可直接执行，`BUILD` 产出的 `{runtime}` 继续保持为空文件。
- **第 12 周与第 16 周的分界**（对应 [request.md](../request.md) 安排）：第 12 周 Codegen 阶段要求全量通过官方 `codegen`（并建议将官方 `optimization` 用例作为功能基线通过）并具备结构良好的机器 IR 与线性扫描寄存器分配；第 16 周 Optimize 阶段再基于同一接口补充 IR 级优化（`mem2reg` / `Phi`、内联、死代码消除、常量传播、尾递归优化）以及除法模数优化、图着色寄存器分配与机器窥孔优化。

### 1.2 目标平台与 REIMU 真实约束

结合 [REIMU 支持文档](../vendor/REIMU/docs/support.md)、[REIMU 性能手册](../vendor/REIMU/docs/manual.md) 以及 REIMU 源码核对，目标平台必须严格满足以下硬性约束（尤其是 REIMU 汇编器与链接器特有的边界限制）：

| 维度 | 约定 / 硬件或模拟器硬限制 | 源码依据与设计影响 |
| --- | --- | --- |
| 目标架构与 ABI | RV32I + RV32M，ILP32（指针/字长 32 位，栈 16 字节对齐） | `IR::Module` 的 `triple` / `datalayout` |
| 禁止指令 | 禁用 `fence`、`fence.i`、`ecall`、`ebreak`、`csr*` 以及任何压缩指令（RVC） | [support.md](../vendor/REIMU/docs/support.md) |
| 内存对齐检查 | `lw`/`sw` 必须 4 字节对齐，`lh`/`sh` 必须 2 字节对齐；否则直接触发 `LoadMisAligned` / `StoreMisAligned` 异常终止 | REIMU 内存检查逻辑 |
| 12 位有符号立即数 | `addi`/`andi`/`ori`/`xori`/`slti`/`sltiu`/`lw`/`sw`/`lb`/`lbu`/`sb`/`jalr` 严格检查 `[-2048, +2047]` | [encoder.cpp](../vendor/REIMU/src/linker/encoder.cpp)；**注意 `+2048` 溢出！** |
| 移位指令立即数 | `slli`/`srli`/`srai` 严格检查 `[0, 31]` | [encoder.cpp](../vendor/REIMU/src/linker/encoder.cpp) |
| REIMU 移位指令怪癖 | `sll`/`srl`/`sra` 执行时未对 `rs2` 做 `& 31`，`rs2 >= 32` 在宿主 C++ 上为 UB | [executable.h](../vendor/REIMU/include/simulation/executable.h)；必须保留 IR 的 `& 31` 掩码并对常量移位防御性截断 |
| 条件分支跳转范围 | `beq`/`bne`/`blt`/`bge`/`bltu`/`bgeu` 要求目标偏移在 `[-4096, +4094]` 字节内 | [encoder.cpp](../vendor/REIMU/src/linker/encoder.cpp)；超长函数必须做分支松弛 |
| 无条件跳转范围 | `j`/`jal` 要求目标偏移在 `[-1048576, +1048574]` 字节内 | [encoder.cpp](../vendor/REIMU/src/linker/encoder.cpp) |
| 伪指令与重定位 | 支持 `mv`、`li`、`la`、`neg`、`not`、`seqz`、`snez`、`sgtz`、`sltz`、`beqz`、`bnez`、`j`、`jr`、`call`、`tail`、`ret`、`nop` | REIMU 链接器会自动将 `li` 折叠为 `addi`/`lui`，`call` 自动松弛为 `jal` 或 `auipc+jalr` |
| 汇编指令与段规则 | 仅支持 `.text`、`.data`/`.sdata`、`.rodata`、`.bss`/`.sbss`、`.section`、`.globl`、`.align`/`.p2align`、`.byte`、`.half`/`.short`、`.word`/`.long`、`.asciz`/`.string`、`.zero` | [storage.cpp](../vendor/REIMU/src/assembly/storage.cpp)；**禁止 `.balign`（会被静默忽略并报警告）、禁止 DWARF `.cfi_*`/`.file`/`.loc`/`.type`/`.size`** |
| 空段限制 | 链接器跳过空段，但附加在空段上的标签可能越界/错位 | [linker.cpp](../vendor/REIMU/src/linker/linker.cpp)；`globals` 为空时不输出 `.rodata` |
| 标签与注释语法 | 标签仅允许 `[a-zA-Z0-9_.@$]`，**不支持数字局部标签（如 `1:`、`1f`）**；注释仅支持 `#`（**不支持 `;`**） | [support.md](../vendor/REIMU/docs/support.md) |
| 外部 libc 与毒化 | 提供 `printf`、`scanf`、`malloc`、`memmove`、`memcpy`（16B 对齐分配，`free` 空操作）；调用返回时显式把 `t0..t6, a1..a7` 写入 `0xDEADBEEF` | [utility.h](../vendor/REIMU/include/libc/utility.h)；强制检验 caller-saved 寄存器保存纪律 |
| 资源与周期权重 | 默认测试参数：256 MiB 内存、1 MiB 栈；算术/移位/位运算/比较/跳转 = 1，jalr = 2，mul = 4，分支 = 10（预测命中 2），div/rem = 20，load/store = 64（cache 命中 4） | [config.mk](../config.mk)、[manual.md](../vendor/REIMU/docs/manual.md) |

> [!WARNING]
> **REIMU 实战踩坑预警**：
> 1. 官方 `support.md` 中列出了 `.balign`，但 [storage.cpp](../vendor/REIMU/src/assembly/storage.cpp) 实际**只识别 `.align` 和 `.p2align`**（两者均为 2 的幂次对齐，即 `.align 2` 表示 4 字节对齐）。代码生成器统一使用 `.align 2`，不要输出 `.balign` 或 `.align 4`。
> 2. 栈帧大小达到 `2048` 字节时，`addi sp, sp, -2048` 合法，但函数尾声 `addi sp, sp, 2048` 会被 [encoder.cpp](../vendor/REIMU/src/linker/encoder.cpp) 以超出 `[-2048, 2047]` 拒绝！因此立即数栈帧调整的上限阈值必须是 `2032`（16 字节对齐下最大不超过 `2047` 的正数）。

## 2. 分层架构、文件划分与公开接口

### 2.1 模块分层与依赖方向

Codegen 内部按清晰的单向流水线组织，`rx::IR::Module` 本身已携带每个 `IR::Type` 的 RV32 `size`、`align` 与 `field_offsets`，指令选择直接消费它生成带虚拟寄存器的机器 IR（MIR），寄存器分配、栈帧布局与汇编输出则只操作 `rx::codegen` 自己的 MIR：

```text
rx::IR::Module (只读，含 IR::Type 布局)
        │
        ▼
    isel.cpp          : 读取 IR::Type 布局，将 25 种 IR 指令降级为带虚拟寄存器的 MIR
        │
        ▼
  mir.hpp/.cpp        : MModule / MFunction / MBlock / MInstr / MOperand / FrameObject
        │
        ├──→ regalloc.cpp     : Spill-All 基线 / Liveness + Linear Scan（后续可替换为图着色）
        ├──→ frame.cpp        : 栈帧排序分配、16B 对齐、大偏移/大栈帧合法化、序言尾声展开
        └──→ emit.cpp         : B-type 分支松弛、Fallthrough 消除、REIMU 汇编文本生成
```

### 2.2 建议文件划分

计划新增三个头文件（`include/codegen/`）与六个实现文件（`src/codegen/`），直接读取 `IR::Module::type(TypeId)` 的 `size`、`align` 与 `field_offsets` 以保持中后端布局单一真相源，不再设独立的 `layout.hpp/.cpp`：

| 文件 | 计划职责 |
| --- | --- |
| `include/codegen/codegen.hpp` | 对外公开接口：`CodegenOptions`、`compile`、`writeAsm`、`compileAndWriteAsm` |
| `include/codegen/mir.hpp` | 物理寄存器枚举与分组、`MOperand`、`MOpcode`、`FrameObject`、`MInstr`、`MBlock`、`MFunction`、`MModule`、`dumpMIR` |
| `include/codegen/passes.hpp` | 内部 Pass 接口：`selectInstructions`、`runSpillAllRegAlloc`、`runLinearScanRegAlloc`、`finalizeFrames`、`relaxBranches` |
| `src/codegen/mir.cpp` | MIR 构造辅助、`MInstr` 的 `uses`/`defs`/`clobbers` 语义查询、`dumpMIR` 文本转储 |
| `src/codegen/isel.cpp` | `IR::Module` 到 `MModule` 的指令选择（含参数、常量、基于 `IR::Type` 布局的 `Alloca`/`GEP`、运算、比较融合、调用与终结符） |
| `src/codegen/regalloc.cpp` | 两阶段寄存器分配器：全溢出基线（M0–M3）与活跃分析 + 线性扫描（M4–M5） |
| `src/codegen/frame.cpp` | 栈帧分区排序、偏移分配、序言/尾声插入、大偏移 `FrameIndex` 与大栈帧 `sp` 合法化 |
| `src/codegen/emit.cpp` | 迭代分支范围松弛、`MModule` 到 REIMU RV32IM 汇编的序列化 |
| `src/codegen/codegen.cpp` | `compile` 与 `compileAndWriteAsm` 编排入口与 Pass 流水线调度 |

### 2.3 公开 API 与独立所有权

建议在 `include/codegen/codegen.hpp` 中提供以下最小清晰接口：

```cpp
#pragma once
#include "ir.hpp"
#include "mir.hpp"
#include <ostream>

namespace rx::codegen {

enum class RegAllocStrategy {
    SpillAll,
    LinearScan,
};

struct CodegenOptions {
    RegAllocStrategy regalloc = RegAllocStrategy::LinearScan;
    bool fuse_icmp_branch = true;
    bool omit_leaf_ra = true;
    bool relax_branches = true;
};

MModule compile(const IR::Module& module, const CodegenOptions& options = {});
void writeAsm(const MModule& module, std::ostream& out);
void compileAndWriteAsm(const IR::Module& module, std::ostream& out,
                        const CodegenOptions& options = {});

} // namespace rx::codegen
```

- **独立性契约**：`include/codegen/` 仅依赖 `include/ir/ir.hpp` 与 C++17 标准库，严禁包含 `ast.hpp`、`semantic.hpp` 或任何 ANTLR 头文件。`MModule` 完全自主拥有指令、栈帧对象与全局字节数据；销毁 `IR::Module` 后仍可独立调用 `writeAsm` 或 `dumpMIR`。
- **可切换分配器**：`CodegenOptions::regalloc` 默认在早期里程碑设为 `SpillAll`，M4 完成后切换为 `LinearScan`。后续测试或调试时可通过 CLI 参数或单元测试单独指定策略，方便用 `SpillAll` 对照排查寄存器分配 Bug。

## 3. IR 输入契约与目标类型布局

### 3.1 `rx::IR::Module` 消费契约

通过核查 [include/ir/ir.hpp](../include/ir/ir.hpp) 与 `src/ir/` 实现，当前 IR 具有以下 Codegen 必须精确处理的实际结构特征：

1. **类型集合**：`Void(0)`、`I1(1)`、`I8(2)`、`I32(3)`、`Ptr(4)` 以及由 `Module::array` / `Module::structure` 登记的复合类型（包括 `rx.vec = { ptr, i32, i32 }`、`rx.struct.<NodeId>` 以及用于零大小类型的 `[0 x i8]`）。
2. **操作数种类（4 种 `OperandKind`）**：
   - `Constant`：`number` 保存 32 位位模式；当 `type == Ptr` 时表示空指针 `null`（数值 0）。
   - `Register`：`number` 为函数内唯一的 `%vN` SSA 虚拟寄存器编号，范围 `[0, function.next_value)`。
   - `Parameter`：`number` 为函数签名第 `%pN` 个参数的 0-based 下标。
   - `Global`：`symbol` 为 `Module::globals` 中的全局常量符号（如 `rx.rt.fmt`、`rx.rt.line`）。
3. **25 条指令与 10 种比较谓词**：
   - 内存：`Alloca`、`Load`、`Store`、`GEP`
   - 算术：`Add`、`Sub`、`Mul`、`SDiv`、`UDiv`、`SRem`、`URem`
   - 位与移位：`And`、`Or`、`Xor`、`Shl`、`AShr`、`LShr`
   - 比较与转换：`ICmp`（`EQ, NE, SLT, SLE, SGT, SGE, ULT, ULE, UGT, UGE`）、`ZExt`、`Trunc`
   - 调用：`Call`
   - 终结符：`Br`、`CondBr`、`Ret`、`Unreachable`
4. **必须注意的两个实际 IR 不变量**：
   - **`Alloca` 编号与普通 SSA 编号交错**：`Builder::slot` 直接使用 `function->next_value++` 分配 `%vN` 并将指令放入 `Function::allocas`，而普通指令放在 `Function::blocks[i]`。`Alloca` 结果是栈槽地址而非运行态求值拷贝，不能在 `b0` 开头才当成普通寄存器赋值；必须在函数入口统一登记为 `FrameObject`。
   - **长生命周期的 `%pN` 与 `%vN`**：在 `src/ir/functions.cpp`、`src/ir/runtime.cpp` 与 `src/ir/control.cpp` 中，`Parameter`（如间接返回指针 `%p0`、`rx.rt.*` 的参数）和普通 SSA 寄存器（如顺序求值后的前序实参 `%v9..%v20`、`emitIndexLoop` 中的 `%vN` 边界或循环索引）会直接跨越基本块和跨越 `Call` 保持活跃。因此**即使在 Spill-All 基线下，也必须允许 `%pN` 作为合法虚拟值在全函数内存活，并在函数入口将所有参数导入虚拟寄存器**，不能假设 `%pN` 只在首块使用。
5. **函数与全局数据**：
   - `external == true` 的函数（`printf`、`scanf`、`malloc`、`memmove`、`memcpy`）只参与 `Call` 目标引用，不生成汇编函数体。
   - `exported == true` 的函数（目前仅 `main`）需要输出 `.globl <symbol>`；内部函数不加 `.globl`，但为了兼容 REIMU 单文件全局标签表，其自身符号保持唯一（如 `rx.fn.23`、`rx.rt.println`）。

### 3.2 直接复用 `IR::Module` 的 RV32 类型布局

为保证 IR（如 `malloc` / `memmove` 字节长度）与 Codegen（如 `Alloca` / `GEP` 偏移）始终严格同源、不在中后端维护两套重复计算，[include/ir/ir.hpp](../include/ir/ir.hpp) 中的 `rx::IR::Type` 直接保存 RV32 目标布局字段，并由 [src/ir/ir.cpp](../src/ir/ir.cpp) 的 `Module` 在建类型时完成计算：

```cpp
// include/ir/ir.hpp（节选）
struct Type {
    TypeKind kind;
    unsigned bits = 0;
    TypeId element = Void;
    uint32_t length = 0;
    string name;
    vector<TypeId> fields;

    // Layout（单一真相源）
    uint32_t size = 0;
    uint32_t align = 1;
    vector<uint32_t> field_offsets; // 仅 Struct 有效
};
// Module::type(TypeId id) 提供只读访问
```

[src/ir/layout.cpp](../src/ir/layout.cpp) 只负责将前端 `semantic::TypeId` 映射为对应 `IR::TypeId` 并转读上述字段；Codegen 在 `isel.cpp` 中直接调用 `ir_module.type(id)` 读取如下确定性布局：

| `IR::TypeKind` | `size` | `align` | 说明 |
| --- | --- | --- | --- |
| `Void` | `0` | `1` | 不允许作为 `Alloca` / 数组元素 / 字段实体；仅作占位 |
| `Integer` (`bits == 1` 或 `8`) | `1` | `1` | `I1` 与 `I8` 在内存中均占 1 字节 |
| `Integer` (`bits == 32`) / `Pointer` | `4` | `4` | RV32 原生字长与指针 |
| `Array` (`length * elem.size`) | `length * elem.size` | `elem.align` | 当 `length == 0`（如 `[0 x i8]`）时 `size = 0, align = elem.align` |
| `Struct` | 逐字段对齐累加后向上取整至 `max_align` | `max(1, max_field_align)` | `field_offsets[i]` 记录各字段起址；空结构体 `{}` 得到 `size = 0, align = 1` |

**零大小类型边界**：如果源程序对 `()` 或空结构体取地址，`IR::lower` 会生成 `alloca [0 x i8]` 或相关 `Load`/`Store`/`GEP`。Codegen 对 `size == 0` 的 `Alloca` 仍登记 `FrameObject`（大小记为 0、对齐为 1），`frame.cpp` 确保它分配到有效帧内偏移而不越出 `sp + frame_size`；对 `size == 0` 的数组元素步长跳过乘法，直接复用基址。

## 4. 机器 IR (MIR) 与物理寄存器模型

### 4.1 物理寄存器角色划分

RV32 共 32 个通用寄存器，Codegen 采用**固定 `sp` 帧指针模型**（不牺牲 `s0`/`fp` 作动态帧指针，因为 Rx 编译后所有局部帧大小在编译期静态可知，且禁用变长 `alloca`），从而腾出完整 12 个 callee-saved 寄存器：

| 寄存器 | 编号 | ABI 角色 | 在 `rx::codegen` 中的角色 |
| --- | --- | --- | --- |
| `zero` | `x0` | 硬连线 0 | 固定常量 0（不参与分配） |
| `ra` | `x1` | 返回地址 | 固定角色；非叶函数在序言/尾声保存/恢复；`Call` 隐式写 |
| `sp` | `x2` | 栈指针 | 固定帧基址（16 字节对齐，函数体内固定不变） |
| `gp`, `tp` | `x3`, `x4` | 全局/线程指针 | **不使用**（保留，避免干扰模拟器环境） |
| `t0`, `t1`, `t2` | `x5..x7` | 临时寄存器 | **永久保留作专用 Scratch**（绝不参与寄存器分配）：`t0`/`t1` 用于重载/溢出、`sp` 大栈帧计算；`t2` 专用于 `FrameIndex` 大偏移（`> 2047`）地址物化 |
| `t3..t6` | `x28..x31` | 临时寄存器 | **可分配 Caller-Saved（4 个）**，优先分配给不跨调用的短生命周期值 |
| `a0..a7` | `x10..x17` | 参数/返回值 | **可分配 Caller-Saved（8 个）** + 固定 ABI 参数/返回值传递；`a0` 兼作返回值 |
| `s0..s11` | `x8, x9, x18..x27` | 被调用者保存 | **可分配 Callee-Saved（12 个）**，优先分配给跨 `Call` 活跃的值；仅实际用到的 `s*` 才在序言/尾声保存 |

**为什么保留 `t0, t1, t2` 三个 Scratch 寄存器？**
- 任何一条 RV32 三地址/二地址指令最多读取 2 个源寄存器（分别用 `t0`、`t1` 重载）并写入 1 个目的寄存器（复用 `t0` 回写）。
- 如果某条 `LoadFrame` / `StoreFrame` / `AddrOfFrame` 指令本身恰好位于大栈帧（偏移 `> 2047`）且其值寄存器被分配到溢出或正由 `t0`/`t1` 暂存，展开大偏移需要计算 `li t2, off; add t2, sp, t2`。将 `t2` 与 `t0`/`t1` 彻底正交隔离，可以保证任何指令在任意溢出组合下都**绝对不会发生 Scratch 寄存器踩踏（register scavenging conflict）**。
- 实测仓库全部 73 个运行用例中，`comprehensive-large-frame` 有 `2522` 个虚拟寄存器与 `16 KiB` 数组，正交的 `t0/t1/t2` 分工能一次性消除这类极端栈帧中的寄存器冲突。

### 4.2 MIR 核心数据结构（`mir.hpp/.cpp`）

建议在 `include/codegen/mir.hpp` 中采用扁平、值语义友好的结构设计：

```cpp
enum class PhysReg : uint8_t {
    zero = 0, ra, sp, gp, tp,
    t0, t1, t2, s0, s1,
    a0, a1, a2, a3, a4, a5, a6, a7,
    s2, s3, s4, s5, s6, s7, s8, s9, s10, s11,
    t3, t4, t5, t6
};

struct MOperand {
    enum class Kind { PhysReg, VReg, Imm, FrameIndex, Symbol, BlockLabel };
    Kind kind = Kind::Imm;
    PhysReg preg = PhysReg::zero;
    uint32_t vreg = 0;       // VReg 编号
    int32_t imm = 0;         // Imm 或 FrameIndex 内部偏移附加量
    uint32_t frame_index = 0;
    std::string symbol;      // Symbol 或 BlockLabel
};
```

`MOpcode` 明确区分为两类：

1. **真实 RV32IM 指令**：
   - 算术/位/移位寄存器型：`Add, Sub, Sll, Slt, Sltu, Xor, Srl, Sra, Or, And, Mul, Div, Divu, Rem, Remu`
   - 算术/位/移位立即数型：`Addi, Slti, Sltiu, Xori, Ori, Andi, Slli, Srli, Srai`
   - 高位/访存：`Lui, Lb, Lbu, Lh, Lhu, Lw, Sb, Sh, Sw`
   - 分支：`Beq, Bne, Blt, Bge, Bltu, Bgeu`
2. **伪指令与帧抽象指令（在 RA / Frame / Emit 各阶段逐层消解）**：
   - `Mv (rd, rs)`、`Li (rd, imm)`、`La (rd, sym)`、`Seqz (rd, rs)`、`Snez (rd, rs)`、`Nop`
   - `AddrOfFrame (rd, FrameIndex, extra_off)`：生成到某栈对象（加固定内偏移）的地址
   - `LoadFrame (rd, FrameIndex, extra_off, size_bytes)` / `StoreFrame (rs, FrameIndex, extra_off, size_bytes)`：直接读写栈对象或溢出槽（`size_bytes` 为 1 或 4）
   - `Call (symbol)`：附带 `explicit_uses`（实际使用的 `a0..a7`）与固定 `implicit_defs`（`ra, t0..t6, a0..a7`）
   - `J (BlockLabel)`、`Ret`（含隐式 `uses = {a0}`（非 void 函数））

**栈帧对象与函数容器**：

```cpp
struct FrameObject {
    enum class Kind { LocalAlloca, SpillSlot, IncomingArg, OutgoingArg };
    Kind kind;
    uint32_t size = 4;
    uint32_t alignment = 4;
    int32_t offset = 0;      // frame.cpp 完成后填入相对当前 sp 的字节偏移
    uint32_t arg_index = 0;  // 仅 IncomingArg (>= 8) 有效
};

struct MFunction {
    std::string symbol;
    bool exported = false;
    bool has_return_value = false;
    bool has_call = false;
    uint32_t next_vreg = 0;
    uint32_t max_outgoing_stack_bytes = 0;
    uint32_t frame_size = 0;
    uint32_t used_callee_saved_mask = 0; // 位掩码：哪些 s0..s11 实际被分配
    std::vector<FrameObject> frames;
    std::vector<MBlock> blocks;
};
```

**关键辅助接口**：`MInstr::visitOperands` 与 `collectRegInfo(uses, defs, clobbers)` 必须在 `mir.cpp` 集中实现，供 `regalloc.cpp`、活跃分析以及调试转储 `dumpMIR` 共用，禁止在各 Pass 中手写脆弱的硬编码下标判断。

## 5. 指令选择

指令选择（`src/codegen/isel.cpp`）以单个 `IR::Function` 为单位构造 `MFunction`。

### 5.1 函数前序设置、虚拟寄存器映射与常量

1. **Block 映射**：为 `IR::Function::blocks[0..N-1]` 创建对应 `MBlock`（标签 `.L.<fn>.b<id>`），并在 `b0` 之前保留指令插入位置或直接插入 `b0` 顶部作为参数导入区。
2. **`Alloca` 预登记**：先扫描 `IR::Function::allocas`。对每条 `Alloca`，直接调用 `ir_module.type(inst.memory_type)` 取得 `{size, align}`（最少按 1 字节对齐、且对 `I32`/`Ptr` 按 4 字节对齐），新建 `FrameObject::Kind::LocalAlloca`，并在 `alloca_frame_map[alloca.result->number] = fi` 记录映射。
   - **关键优化与正确性边界**：不把 `Alloca` 急切地转换成 `AddrOfFrame vN, fi`；只有在某个指针确实作为**值**被传递、参与 `GEP` 或被 `Store` 作为数据写入内存时才按需生成 `AddrOfFrame`。而直接针对 `Alloca` 虚拟寄存器的 `Load` / `Store` 则直接生成 `LoadFrame` / `StoreFrame`，既消除大量冗余地址寄存器，又大幅降低寄存器压力。
3. **入口参数导入**：遍历 `IR::Function::signature.parameters[0..P-1]`：
   - 为每个参数 `%pK` 分配独立虚拟寄存器 `v_param[K]`。
   - 若 `K < 8`：在 `b0` 开头生成 `Mv v_param[K], aK`（`a0..a7`）。
   - 若 `K >= 8`：登记 `FrameObject::Kind::IncomingArg`（`size = 4, alignment = 4, arg_index = K`），在 `b0` 开头生成 `LoadFrame v_param[K], fi, 0, 4`。
4. **通用操作数求值 `materializeOperand(IR::Operand)`**：
   - `Register`：若在 `alloca_frame_map` 中，即时发射 `AddrOfFrame v_tmp, fi, 0` 并返回 `v_tmp`；否则返回其对应 `VReg`。
   - `Parameter`：返回 `v_param[op.number]`。
   - `Constant`：若位模式为 `0`（包括 `null`），直接返回物理寄存器 `PhysReg::zero`（避免无谓 `li`）；否则发射 `Li v_tmp, int32_t(op.number)` 并返回 `v_tmp`。
   - `Global`：发射 `La v_tmp, op.symbol` 并返回 `v_tmp`。

### 5.2 25 条 IR 指令降级规则全表

| `IR::Opcode` | 降级策略与关键细节 |
| --- | --- |
| `Alloca` | 在 `allocas` 遍历阶段注册 `LocalAlloca` `FrameObject`，不在指令流发射运行时分配代码 |
| `Load` | 若 `memory_type` 为 `I1` 或 `I8` 用字节加载（`lbu`）；`I32` 或 `Ptr` 用字加载（`lw`）。注意**必须用无符号 `lbu`**，保证 `I1`/`I8` 加载进 32 位寄存器后高位为 0。若地址来自 `Alloca` 则直接发射 `LoadFrame` |
| `Store` | 若 `memory_type` 为 `I1` 或 `I8` 用字节写回（`sb`）；`I32` 或 `Ptr` 用字写回（`sw`）。若地址来自 `Alloca` 则直接发射 `StoreFrame` |
| `GEP` | 详见第 5.3 节完整多索引偏移展开算法 |
| `Add`, `And`, `Or`, `Xor` | 若 RHS 为常量且在 `[-2048, +2047]` 内，生成 `Addi`/`Andi`/`Ori`/`Xori`；若常量为 `0`（如 `Add x, 0`）可直接优化为 `Mv`；否则加载常数至 `VReg` 生成 R-type |
| `Sub` | **特别注意 `+2048` 陷阱**：若 RHS 为常量 `c`，仅当 `-c`（即 `uint32_t(0) - uint32_t(c)` 解释为有符号 32 位）在 `[-2048, +2047]` 内（即 `c ∈ [-2047, +2048]`！）才生成 `Addi rd, rs, -c`；注意 `c == -2048` 时 `-c = +2048` 越界，必须回退到 `Li + Sub` |
| `Mul`, `SDiv`, `UDiv`, `SRem`, `URem` | 直接发射 RV32M 指令 `Mul`, `Div`, `Divu`, `Rem`, `Remu`（右侧加载至 `VReg`） |
| `Shl`, `AShr`, `LShr` | 若 RHS 为常量 `c`，强制屏蔽 `c &= 31u` 后生成 `Slli` / `Srai` / `Srli`；若为非常量 `rs2`，为防御 REIMU 未屏蔽 `rs2` 的实现，确保发射 `Andi v_amt, rs2, 31` 再执行 `Sll` / `Sra` / `Srl`（或识别上游已有 `And(..., 31)` 避免重复） |
| `ICmp` | 见第 5.4 节（`I1` 规范化不变量 + 10 种谓词映射 + 条件分支融合） |
| `ZExt` | 源为 `I1`（已保持 `{0, 1}` 规范值）扩展到 `I8`/`I32` 仅需 `Mv rd, rs` |
| `Trunc` | 源为 `I8` 截断到 `I1` 发射 `Andi rd, rs, 1`（重新建立 `{0, 1}` 规范不变式）；其他截断（预留）按 `(1 << bits) - 1` 掩码 |
| `Call` | 见第 6 节 ILP32 调用序列发射 |
| `Br` | 发射 `J target_label` |
| `CondBr` | 若条件由本块同基本块、单次使用的 `ICmp` 产生且启用融合，直接发射对应 `B-type` 指令；否则发射 `Bne cond, zero, yes` + `J no` |
| `Ret` | 若带返回值，先发射 `Mv a0, val`；随后发射 `Ret` 伪指令（由 `frame.cpp` 统一展开为尾声 + `ret`） |
| `Unreachable` | 发射 `Nop`（或在汇编注释 `# unreachable` 基础上确保其前一个块的标签位置有效，避免空块悬空标签指向函数末尾或越界） |

### 5.3 `GEP` 多级寻址降级

`rx::IR::Builder::gep(storage, address, indices)` 的实际使用覆盖以下形态（见 [src/ir/places.cpp](../src/ir/places.cpp)）：
1. 结构体字段：`gep %rx.struct.N, ptr %base, i32 0, i32 field_idx`
2. Vec 元数据：`gep %rx.vec, ptr %vec, i32 0, i32 0/1/2`
3. 静态数组元素：`gep [N x T], ptr %arr, i32 0, i32 idx`
4. 动态指针步进（Vec 数据缓冲区）：`gep T, ptr %data, i32 idx`

算法按 `indices[0..M-1]` 顺序推进：

1. **基址识别**：若 `base` 直接来自 `Alloca` 的 `FrameIndex fi`，记录 `base_fi = fi` 与 `const_offset = 0`；否则将 `base` 物化为 `VReg cur_ptr` 并置 `const_offset = 0`。
2. **首索引 `indices[0]`**：按 `stride = ir_module.type(instruction.memory_type).size` 缩放。如果 `indices[0]` 是常量 `c`，直接 `const_offset += int32_t(c * stride)`；否则生成动态偏移 `idx * stride` 累加到 `dyn_offset`。
3. **后续索引 `indices[k]`（`k >= 1`）**：沿当前 `cur_type`（即 `ir_module.type(cur_type_id)`）向下剥离：
   - 若 `cur_type` 为 `Struct`：取常量 `field_idx = indices[k].number`，`const_offset += cur_type.field_offsets.at(field_idx)`，更新 `cur_type_id = cur_type.fields.at(field_idx)`。
   - 若 `cur_type` 为 `Array`：令 `elem_size = ir_module.type(cur_type.element).size`。若 `indices[k]` 为常量 `c`，`const_offset += int32_t(c * elem_size)`；否则生成 `idx * elem_size` 累加。更新 `cur_type_id = cur_type.element`。
4. **缩放乘法强度削弱**：在 `isel` 阶段即可把常数 `stride == 0` 跳过、`stride == 1` 省略乘法、`stride` 为 2 的幂次 `1 << sh` 替换为 `Slli idx, sh`，其余 `stride` 使用 `Li + Mul`（这对循环内高频数组/Vec 索引性能极为关键，因为 REIMU 上 `slli` 仅 1 周期而 `mul` 占 4 周期 + `li` 1 周期）。
5. **收尾合成**：
   - 若仅有静态偏移（无动态偏移）且基址为 `Alloca`，发射 `AddrOfFrame dst, base_fi, const_offset`；
   - 若基址为 `Alloca` 且存在动态偏移，先 `AddrOfFrame tmp, base_fi, const_offset` 再加 `dyn_offset`；
   - 普通指针则先加 `dyn_offset`，再加 `const_offset`（若在 `[-2048, +2047]` 内用 `Addi`，否则 `Li + Add`）。
   - （可选进一步优化：若该 `GEP` 结果只被同一块内的单个 `Load`/`Store` 使用且偏移为常数，可在 `isel` 直接折叠为 `LoadFrame`/`StoreFrame` 的 `extra_off` 或 `lw/sw const_offset(base)`。）

### 5.4 `I1` 规范化不变式与 10 种 `ICmp` 降级

`rx::codegen` 建立一条全后端不变式：**所有 `IR::TypeId == I1` 的寄存器值（包括 `Constant(I1, 0/1)`、`Load(I1)`、`ICmp`、`Trunc`、`And`/`Or`/`Xor` 以及函数参数/返回值中的 `bool`）在 32 位物理/虚拟寄存器中始终规范化为 `0` 或 `1`（高 31 位恒为 0）**。

在此不变式下：
- `ZExt I1 -> I8 / I32` 退化为零成本 `Mv`；
- `Xor I1 x, 1`（逻辑非 / `!=` 取反）直接变为 `Xori rd, x, 1`，结果仍保持 `{0, 1}`；
- `Store I1` 与 `Store I8` 完全统一使用 `sb`（写入 0 或 1），`Load I1` 与 `Load I8` 使用 `lbu`（读回 0 或 1），与 [src/ir/storage.cpp](../src/ir/storage.cpp) 中的 bool 内存布局（`i8` 存储、`i1` 计算）严丝合缝。

当 `ICmp` 未被 `CondBr` 融合而需要产生 `{0, 1}` 值时，按以下规则生成：

| `IR::Predicate` | 生成指令序列（设左操作数 `a`、右操作数 `b`） |
| --- | --- |
| `EQ` | `Xor t, a, b`；`Seqz rd, t`（若 `b == 0` 直接 `Seqz rd, a`） |
| `NE` | `Xor t, a, b`；`Snez rd, t`（若 `b == 0` 直接 `Snez rd, a`） |
| `SLT` / `ULT` | `Slt rd, a, b` / `Sltu rd, a, b`（若 `b` 为 12 位有符号立即数可用 `Slti` / `Sltiu`） |
| `SGT` / `UGT` | 交换操作数：`Slt rd, b, a` / `Sltu rd, b, a` |
| `SLE` / `ULE` | 交换后取反：`Slt t, b, a; Xori rd, t, 1` / `Sltu t, b, a; Xori rd, t, 1` |
| `SGE` / `UGE` | 取反：`Slt t, a, b; Xori rd, t, 1` / `Sltu t, a, b; Xori rd, t, 1` |

**单使用同块 `ICmp + CondBr` 融合**：在 `isel` 扫描块内指令前统计每个 `%vN` 的全局使用次数。若 `CondBr %c, b_true, b_false` 的 `%c` 由同一基本块中紧邻或无副作用干扰的 `ICmp pred, lhs, rhs` 定义、且 `%c` 仅有这一次使用（注意 `%vN` 为单定义静态单赋值），则跳过生成 `ICmp` 的 `{0, 1}` 实体，直接发出一条分支指令（`Beq`/`Bne`/`Blt`/`Bge`/`Bltu`/`Bgeu`，其中 `SGT`/`SLE`/`UGT`/`ULE` 通过交换 `lhs` 与 `rhs` 匹配 RV32 硬件分支），随后跟 `J b_false`。这在循环和条件密集的程序（如 `large-control-flow`）中能同时节省一条指令和一次比较寄存器的生命期。

## 6. 调用约定与参数传递

### 6.1 ILP32 调用约定在 Pre-RA 阶段的清晰表示

仓库官方用例 `live-state-calls/acc-recursive-calls-preserve-32-runtime-values.rx` 实测函数签名达到 **33 个参数**（8 个寄存器参数 `a0..a7` + 25 个栈参数），并伴随递归调用与海量实参活跃状态。处理好调用边界的关键在于**严格分离虚拟寄存器世界与物理 ABI 寄存器世界**：

1. **调用方（Caller）在 `isel` 的发码顺序**：
   - 先将已算好的所有 `VReg` 实参收集到位（各实参在 IR 中已经过快照并存入独立 `%vN`）。
   - **第一步（栈参数 `k >= 8`）**：按从大到小或顺序，对每个 `k >= 8` 生成 `StoreFrame v_arg[k], outgoing_fi, (k - 8) * 4, 4`（或直接 `Sw v_arg[k], ((k - 8) * 4)(sp)`），并更新 `MFunction::max_outgoing_stack_bytes = max(..., (argc - 8) * 4)`。先写栈参数可避免写 `a0..a7` 后导致临时寄存器紧缺。
   - **第二步（寄存器参数 `0 <= k < min(argc, 8)`）**：生成 `Mv aK, v_arg[K]`。注意因为 `v_arg[K]` 此时仍是虚拟寄存器（若为常量则先 `Li` 至 `v_tmp` 或直接 `Li aK, imm`），而 `a0..a7` 作为可分配物理寄存器若被前面移动覆盖，RA 阶段会因为 `Call` 隐式 `clobber` 所有 caller-saved 寄存器而保证在 `Call` 前不把长期活跃值留存在被破坏的寄存器中。更稳妥的细节：先将所有参数移入临时 `VReg` 再连续发射 `Mv aK, v_arg[K]` 紧接 `Call`，中间**不允许**插入任何可能触发溢出/重载或自由指令，于是所有 `a0..a7` 的活跃区间长度严格为从 `Mv aK` 到 `Call` 的极短微区间，线性扫描极易将 `v_arg[K]` 直接预合并（hint）到 `aK` 且不会发生 `aK` 互相踩踏！
   - **第三步（调用指令）**：发射 `Call sym`，记录它显式读取 `a0..a{min(argc,8)-1}`，隐式定义/破坏 `{ra, t0..t6, a0..a7}`。
   - **第四步（取返回值）**：若函数返回类型非 `Void`，立即紧跟 `Mv v_res, a0`。
2. **被调用方（Callee）**：
   - 进入函数 `b0` 时，物理寄存器 `a0..a7` 仅在最顶部几条 `Mv v_param[k], aK` 存活；此后全函数体只操作 `v_param[k]`。
   - 任何跨 `Call` 活跃的 `%pK`（例如间接返回指针 `%p0` 或 `VecPush` 的指针参数），都会因为 `Call` 的 `clobber` 集合自动被线性扫描分配到 `s0..s11` 或溢出到栈槽，彻底避免被后续子调用或 libc 覆盖。

### 6.2 REIMU Libc 适配与 `0xDEADBEEF` 毒化验证

`rx::IR::Module` 中的外部函数全部落在 REIMU libc 支持列表中：

| 外部符号 | 参数与返回值 | Codegen 特别注意事项 |
| --- | --- | --- |
| `printf(ptr, ...)` | `a0 = fmt_ptr`, `a1 = val`（可变参数） | REIMU `printf` 从 `a1..a7` 读参数；`rx.rt.print`/`println` 只有 1 个 `i32` 实参，恰好走 `a0, a1` |
| `scanf(ptr, ...)` | `a0 = fmt_ptr`, `a1 = slot_ptr` | 返回读入项数 in `a0`（wrapper 忽略之）；`slot` 必须 4 字节对齐 |
| `malloc(i32)` | `a0 = bytes` → `a0 = ptr` | 返回 16 字节对齐堆指针 |
| `memmove(ptr, ptr, i32)` / `memcpy(ptr, ptr, i32)` | `a0 = dst, a1 = src, a2 = bytes` → `a0 = dst` | 即使当前 `copyRepresentation` 忽略返回值，`Call` 仍需标定 `a0` 被破坏 |

由于 REIMU 的 `return_to_user`（见 [utility.h](../vendor/REIMU/include/libc/utility.h)）会在每次 `printf`/`scanf`/`malloc`/`memmove`/`memcpy` 返回时强制把 `t0..t6` 与 `a1..a7` 写为 `0xDEADBEEF`，只要我们的 `Call` 指令统一将 `{ra, t0..t6, a0..a7}` 标记为 clobber，任何一次疏忽保留 caller-saved 寄存器的 Bug 都会在运行时立即暴露为 `0xDEADBEEF` 地址崩溃或错误数值，相当于免费的硬件级 ABI 断言。

## 7. 寄存器分配的两阶段演进方案

实测官方全部 73 个运行用例中，单个函数最大虚拟寄存器数达到 **2,522 个**（`comprehensive-large-frame/acc-large-frame-live-values.rx`），最大基本块数达到 **37 个**（`large-control-flow/acc-large-control-flow.rx`）。为同时兼顾开发速度与最终性能，建议 `src/codegen/regalloc.cpp` 明确采用“两阶段演进”策略：

### 7.1 阶段一：全溢出基线（Spill-All Baseline，M0–M3）

在 M0–M3 阶段，优先用最简、几乎不可能出错的算法跑通全部 60 个 `codegen` 与 13 个 `optimization` 用例，先验证 `isel`、`ABI`、`frame` 和 `emit` 的 100% 正确性：

1. 为函数内每个出现的虚拟寄存器 `v` 分配一个 4 字节对齐的 `FrameObject::Kind::SpillSlot`（`spill_map[v] = fi`）。
2. 按序重写每条 `MInstr`：
   - 对所有**源操作数**中的虚拟寄存器：第 1 个不同 VReg 重载到 `t0`（`LoadFrame t0, spill_map[v], 0, 4`），第 2 个不同 VReg（如与第 1 个不同）重载到 `t1`（注意处理同一条指令两个源操作数是同一个 VReg 的情况，例如 `add v5, v5, v5` 只需重载一次到 `t0` 并将两处均替换为 `t0`！）。
   - 保留原指令位置，操作数替换为 `t0`/`t1`；若目的操作数是虚拟寄存器 `vd`，暂将其替换为 `t0`，随后紧跟一条 `StoreFrame t0, spill_map[vd], 0, 4`。
   - 跳过已由 `isel` 处理的 `Alloca` `LoadFrame`/`StoreFrame` 中仅作为基址的 `FrameIndex`（它们本身已经是栈槽，只需重写其中的值寄存器）。
3. **栈消耗安全校验**：即使在最极端的 `acc-large-frame-live-values.rx`（16 KiB 局部数组 + 2,522 个临时 VReg）下，Spill-All 帧大小约 `16 KiB + 2522 * 4B ≈ 26.5 KiB`，远小于 REIMU 的 `1 MiB` 栈上限；在 7 层深度递归的 `acc-recursive-calls-preserve-32-runtime-values.rx` 中每帧不过几百字节，完全安全通过。

### 7.2 阶段二：活跃分析 + 线性扫描寄存器分配（Liveness + Linear Scan，M4–M5）

在 Spill-All 全绿之后，在同一 MIR 契约上启用线性扫描寄存器分配，立刻获得数量级的访存周期下降（REIMU 上一次 Load/Store 高达 64 周期，而寄存器算术仅 1 周期！）：

1. **CFG 反向数据流活跃分析**：
   - 构建 `MBlock` 的前驱/后继邻接表（依据块末尾 `J` / `B-type` 目标；`Ret` 无后继）。
   - 对每个块计算块内局部 `ue_var[B]`（向上暴露的 VReg 使用）与 `var_kill[B]`（块内定义的 VReg）。注意 `Call` 与显式物理寄存器移动只对 **VReg** 做变量集合传播，物理寄存器约束通过步点号上的固定位置和 `crosses_call` 标定。
   - 迭代求解经典方程直到不动点：
     $$\text{live\_out}[B] = \bigcup_{S \in \text{succ}(B)} \text{live\_in}[S], \quad \text{live\_in}[B] = \text{ue\_var}[B] \cup (\text{live\_out}[B] \setminus \text{var\_kill}[B])$$
2. **线性序与活跃区间构建**：
   - 采用逆后序（RPO，保持源块相对局部性）排列所有 `MBlock`，为每条指令分配偶数步点号 `pos = 0, 2, 4, ...`（奇数为指令间空隙），记录每条 `Call` 指令的步点集合 `call_positions`。
   - 按传统反向扫描每块构建精确的 `[start, end]` 区间（允许空洞或先用单区间包络 `[min_start, max_end]`；单区间包络实现极简单且绝不会漏判任何循环回边活跃性：只要 `v ∈ live_out[B]`，区间就覆盖整块 `[block_start, block_end]`）。
   - 计算 `interval.crosses_call`：若存在某条 `Call` 步点 `c` 满足 `interval.start < c && c < interval.end`（注意：`Call` 返回后才读取结果的 `Mv v_res, a0` 定义在 `c` 之后，参数 `Mv aK, v_arg` 结束在 `c` 之前，这两个都不算跨越该 `Call`），则置 `crosses_call = true`。
   - **合并提示（Coalescing Hint）**：扫描 `Mv rd, rs`（包括入口参数 `Mv v_p, aK`、调用前 `Mv aK, v_arg`、调用后 `Mv v_res, a0`、`Ret` 前 `Mv a0, v_ret`），若 `v` 关联物理寄存器 `p` 且活跃区间不与 `p` 的固定活跃窗冲突，记录 `hint_preg[v] = p`，分配时优先尝试 `p`，可将大量接口搬运 `Mv` 直接消除。
3. **带调用偏好与溢出槽复用的线性扫描**：
   - 按 `start` 升序遍历活跃区间，维护 `active` 列表：
     - **跨调用区间（`crosses_call == true`）**：优先从 callee-saved 池 `{s0..s11}` 分配；无空闲时不强占 caller-saved（否则调用仍破坏），直接执行溢出决策（在 `active` 中选择 `end` 最大的同池或可溢出区间与当前区间比较）。
     - **不跨调用区间（`crosses_call == false`）**：优先尝试 `hint_preg`（若为 caller-saved 且当前未被占用）；否则优先从 caller-saved 池 `{t3..t6, a0..a7}` 分配；若 caller-saved 池满，再退而借用 callee-saved 池 `{s0..s11}`。
     - **物理寄存器占用约束**：注意 `a0..a7` 仅在入口参数读入前和 `Call` 实参写入后到 `Call` 结束之间的极短窗口内有固定物理干涉，构建固定的 `fixed_intervals[aK]` 一并参与冲突判定，即可避免 `Mv a0, v0; Mv a1, v1` 中间发生踩踏。
   - **溢出槽复用（Spill Slot Reuse）**：为被溢出的 VReg 分配 `SpillSlot` 时，维护一个空闲 `SpillSlot` 列表；当某个已溢出区间在当前 `start` 之前已经 `end < cur.start`，回收它的 `FrameObject` 编号供后续溢出区间复用。这能把具有上千个虚拟寄存器的函数（如 `acc-large-frame-live-values`）从上千个栈槽压缩到几十个。
4. **重写与 Callee-Saved 掩码统计**：
   - 被成功着色的 VReg 直接替换为对应 `PhysReg`，并删去源与目的完全相同的冗余 `Mv rd, rs`。
   - 若使用了任何 `s0..s11`，记录入 `MFunction::used_callee_saved_mask`；被溢出的 VReg 用 `t0`/`t1` 按与 Spill-All 相同的两寄存器重载/回写模式展开。

## 8. 栈帧布局、大偏移合法化与序言/尾声

栈帧展开（`src/codegen/frame.cpp`）在寄存器分配完成、`used_callee_saved_mask` 和所有 `SpillSlot` 确定之后执行，此时整函数的静态栈布局彻底固定。

### 8.1 固定 `sp` 分区栈帧布局（由低地址到高地址）

```text
高地址  +------------------------------------------+ <- 调用方 sp（进入函数时）
        | IncomingArg[k >= 8]: (k - 8) * 4         | 偏移 = frame_size + (k - 8) * 4
        +------------------------------------------+ <- 当前 frame_size 顶部
        | LargeAllocas (> 64 字节，如 [0i32; 4096])|
        +------------------------------------------+
        | SmallAllocas (<= 64 字节，按对齐/大小排) |
        +------------------------------------------+
        | SpillSlots (4 字节对齐，复用后总数较少)  |
        +------------------------------------------+
        | SavedRegs (按序保存实际使用的 s* 与 ra)  |
        +------------------------------------------+
        | OutgoingArgs (0 .. max_outgoing_bytes)   | 偏移 = 0, 4, 8, ...
低地址  +------------------------------------------+ <- 当前 sp（16 字节对齐）
```

**为什么这样分区排列？**
1. **将高频小槽放近 `sp`（低偏移 `0..2047`）**：`OutgoingArgs` 必须紧贴 `sp + 0` 以符合 ILP32 调用约定；紧接着把 `SavedRegs`、`SpillSlots` 与 `SmallAllocas` 放在低地址，把大数组/大结构体（如 `[0i32; 4096]`）推向栈帧顶部。这样即便函数拥有 16 KiB 或更大的局部数组，函数序言/尾声保存寄存器、所有溢出重载以及普通标量局部变量仍然几乎全部落在 `0..2047` 范围内，直接使用单条 `lw`/`sw` 而无需大偏移扩展！
2. **严格对齐**：
   - 每个 `FrameObject` 按 `max(1u, obj.alignment)` 向上对齐，其中所有 `SavedRegs`、`SpillSlots`、`OutgoingArgs`、`IncomingArg` 均 4 字节对齐。
   - 对 `size == 0` 的 `LocalAlloca`（如 `[0 x i8]`）：分配当前已对齐偏移但**不推进光标**；若恰位于栈帧最顶端导致 `offset == frame_size`，仍落在合法空间边界内，也可强制让总大小先占位或统一将零大小 `Alloca` 置于 `SmallAllocas` 之前，确保 `0 <= offset < frame_size`（当 `frame_size > 0` 时）。
   - 总帧大小 `frame_size = alignUp(cursor, 16)`。若一个纯叶函数无任何 `FrameObject` 且无 `SavedRegs`，`frame_size == 0`，**完全省略序言/尾声的 `sp` 调整**。

### 8.2 大偏移与大栈帧合法化

扫描全函数所有指令，一旦遇到引用 `FrameIndex`（`LoadFrame`、`StoreFrame`、`AddrOfFrame`）或调整 `sp` 的偏移量，按以下边界精确降级（谨记 `+2048` 越界陷阱！）：

1. **`LoadFrame rd, fi, extra_off, size`**：
   - 记 `off = frames[fi].offset + extra_off`（对 `IncomingArg`，`frames[fi].offset` 已加上 `frame_size`）。
   - 若 `-2048 <= off && off <= 2047`：直接发射 `Lw rd, off(sp)`（`size == 4`）或 `Lbu rd, off(sp)`（`size == 1`）。
   - 若越界：利用保留 Scratch 寄存器 `t2` 发射：
     ```asm
     li t2, off
     add t2, sp, t2
     lw rd, 0(t2)   # 或 lbu rd, 0(t2)
     ```
     注意因为 `rd` 只可能是分配后的物理寄存器或 `t0`/`t1`（绝对不会是 `t2`），此 3 指令序列永远安全。
2. **`StoreFrame rs, fi, extra_off, size`**：
   - 同理，`[-2048, 2047]` 内发射 `Sw rs, off(sp)` / `Sb rs, off(sp)`；否则用 `t2` 计算地址后发射 `Sw rs, 0(t2)` / `Sb rs, 0(t2)`（`rs` 同样绝对不会是 `t2`）。
3. **`AddrOfFrame rd, fi, extra_off`**：
   - `off == 0`：发射 `Mv rd, sp`；
   - `-2048 <= off && off <= 2047`：发射 `Addi rd, sp, off`；
   - 否则：发射 `Li rd, off; Add rd, sp, rd`（直接复用目的寄存器 `rd`，无需借用 `t2`）。
4. **序言与尾声（`frame_size` 与叶函数优化）**：
   - 仅当 `has_call == true` 时保存/恢复 `ra`；仅保存 `used_callee_saved_mask` 置位的 `s*` 寄存器。
   - **栈指针调整边界**：因为序言减 `frame_size`、尾声加 `frame_size`，若 `frame_size <= 2032`（16 的倍数且满足 `[-2048, +2047]` 双向合法），序言用 `Addi sp, sp, -frame_size`，尾声用 `Addi sp, sp, frame_size`。一旦 `frame_size > 2032`（注意 `2048` 也在其列！），改为借用 Scratch 寄存器 `t0`：
     - 序言：`Li t0, frame_size; Sub sp, sp, t0`
     - 尾声（在恢复 `ra`/`s*` 之后，`ret` 之前）：`Li t0, frame_size; Add sp, sp, t0`
   - 保存/恢复寄存器自身偏移 `save_off` 若意外超出 `2047`（理论上因放在栈底不会发生，除非 `OutgoingArgs` 超过 500 个栈参数），同样统一经 `StoreFrame` / `LoadFrame` 逻辑自动使用 `t2` 合法化，不留死角。

## 9. 分支范围合法化与汇编输出

### 9.1 保守指令尺寸估算与分支松弛（`emit.cpp`）

官方用例 `comprehensive-large-frame/acc-large-frame-live-values.rx` 在一个 `if seed > 0 { ... }` 分支内连续展开 192 次数组计算与累加，条件分支目标跨度极易超过 RV32 `B-type` 指令的 `[-4096, +4094]` 字节限制。因此 `emit.cpp` 必须在文本输出前运行一遍迭代松弛 Pass：

1. **指令字节估算器（偏保守上界，绝不低估）**：
   - 所有基本 R/I/S/B/U/J 指令（`Add`, `Addi`, `Lw`, `Sw`, `Mv`, `Seqz`, `Snez`, `J`, `Ret`, `Nop` 等）：`4` 字节。
   - `Li rd, imm`：若 `imm ∈ [-2048, +2047]` 或 `(imm & 0xfff) == 0` 为 `4` 字节，否则按 REIMU 展开成 `lui + addi` = `8` 字节（统一保守按 `8` 字节估算或精确复刻 REIMU `RelaxtionPass` 规则）。
   - `La rd, sym`：`8` 字节（`lui + addi`）。
   - `Call sym`：REIMU 默认保守占位 `8` 字节（`auipc + jalr`，若距离近可能缩成 `4` 字节 `jal`）。
2. **迭代不动点检查**：
   - 计算每个块与每条指令的近似字节偏移。
   - 若某条条件分支 `Bcc rs1, rs2, target_label`（如 `Beq`/`Bne`/`Blt`/`Bge`/`Bltu`/`Bgeu`）到目标块的距离绝对值超过安全阈值（如 `3800` 字节，为 `Call`/`Li` 缩放留足余量，远小于 `4096` 硬限），将其重写为“反向短分支跳过一条无条件 `J` 跳板”：
     ```asm
         bne rs1, rs2, .L.tramp.42   # 原指令是 beq rs1, rs2, target
         j target
     .L.tramp.42:
     ```
   - 重写使代码略微变长，因此循环重复估算直到一轮内没有任何分支需要重写（通常 1–2 轮即收敛）。
3. **Fallthrough 消除**：若块 `B[i]` 末尾是 `J B[i+1].label`（紧邻下一物理块），直接省略该 `J` 指令以减少冗余跳转与周期数。

### 9.2 REIMU 汇编输出规范

`writeAsm(const MModule&, ostream&)` 必须严格遵循 REIMU 解析器规则：

1. **只读数据段（仅当 `!module.globals.empty()` 时输出）**：
   ```asm
   .rodata
   .align 2
   rx.rt.fmt:
     .byte 37, 100, 0
   rx.rt.line:
     .byte 37, 100, 10, 0
   ```
   采用十进制 `.byte` 序列输出所有 `Global::bytes`，彻底规避字符串转义与内部 `\0` 截断问题；若某个全局常量恰好 `bytes.empty()`，补充 `.zero 1` 防止产生零长度符号越界。
2. **代码段**：
   ```asm
   .text
   .align 2
   ```
   - `exported == true` 的函数输出 `.globl <symbol>`。
   - 函数入口标签使用 `<symbol>:`（如 `main:`、`rx.fn.23:`、`rx.rt.println:`）。
   - 基本块标签使用 `.L.<symbol>.b<id>:`（不含任何局部数字标签 `1:`）。注意 REIMU 仅允许 `[a-zA-Z0-9_.@$]`，与 `rx.fn.23`、`.L.rx.fn.23.b0`、`.L.tramp.1` 完全兼容。
   - 若有注释仅使用 `#` 开头；不输出 `.file`、`.type`、`.size`、`.ident`、`.section .note.*` 等 ELF/DWARF 伪指令，保证 REIMU 零警告静默装配。

## 10. 驱动接入、构建配置与 CI 集成

实施 Codegen 时，工程文件需按以下具体约定同步更新：

1. **`src/main.cpp`**：
   - 将已解析的 `STAGE == 3`（`--stage codegen`）接入 `rx::codegen::compileAndWriteAsm(module, text)`；对未知 stage（`STAGE == 4`）明确写 `stderr` 并返回退出码 `2`（当前 `main.cpp` 仍把未知 stage 当 `0` 返回，需要顺手收紧）。
   - 校验 CLI 参数规范（缺少 `-o` 值、缺少 `--stage` 值、输入输出路径相同等返回 `2`）。
   - 输出采用**先写入内存中 `std::ostringstream`，再写入目标路径同目录下的临时文件并 `std::rename` 原子发布**的机制；若语义拒绝（退出码 `1`）或编译器异常/写入失败（退出码 `2`），清理临时文件且绝不覆盖已有输出文件。
2. **`Makefile`**：
   - 增加 `CODEGEN_SOURCES := $(wildcard src/codegen/*.cpp)`、`CODEGEN_OBJECTS` 与 `-Iinclude/codegen` 到 `CPP_INCLUDE_FLAGS`，并将 `$(CODEGEN_OBJECTS)` 纳入 `$(COMPILER)`（以及 `$(IR_COMPILER)` 或更新构建目标）的链接依赖，使 `make compdb` 同步覆盖 Codegen 源码。
3. **`config.mk`**：
   - 将第 17 行的 `CODEGEN =` 填充为：
     ```make
     CODEGEN = ./.antlr/rx-compiler --stage codegen {source} -o {output}
     ```
   - 保持不引用根 `Makefile` 独有变量（如 `$(COMPILER)`），确保独立评判入口 [tests/custom/oj/Makefile](../tests/custom/oj/Makefile) 正常运行。`BUILD` 维持 `$(MAKE) -j2 build`，`{runtime}` 保持空文件。
4. **`.github/workflows/test.yml`**：
   - 新增 `codegen` job（复用 `ir` job 中的 REIMU 构建步骤，无需安装 Clang 22），执行：
     ```sh
     make -f tests/custom/oj/Makefile test STAGE=codegen FILTER=official:codegen CXX=g++ ANTLR=false
     ```

## 11. 第一个可运行闭环

### 11.1 脱离前端的最小 MIR / Codegen 自检

在完成基础数据结构与 `emit.cpp` 后，应先编写一段完全不依赖 AST / Semantic / ANTLR 的构造测试 `writeSevenAsm(ostream&)`，直接手动构造只含 `ret i32 7` 的 `rx::IR::Module`，调用 `compileAndWriteAsm` 后在 REIMU 中验证退出码或通过打印验证：

```cpp
void writeSevenAsm(std::ostream& out) {
    rx::IR::Module mod;
    auto& main_fn = mod.declare("main", {rx::IR::I32, {}});
    main_fn.exported = true;
    rx::IR::Builder b(mod);
    b.begin(main_fn);
    auto s = b.slot(rx::IR::I32);
    b.store(rx::IR::constant(rx::IR::I32, 7), s);
    b.ret(b.load(rx::IR::I32, s));
    rx::codegen::compileAndWriteAsm(mod, out);
}
```

### 11.2 `print42.rx` 目标汇编形状

对于最小闭环源码：

```rust
fn main() {
    println_i32(42);
}
```

经过 `IR::lower` 后进入 `codegen::compile`（这里展示开启基础线性扫描且省略叶函数空帧后的理想输出形状）：

```asm
.rodata
.align 2
rx.rt.fmt:
  .byte 37, 100, 0
rx.rt.line:
  .byte 37, 100, 10, 0

.text
.align 2

.globl main
main:
  addi sp, sp, -16
  sw ra, 0(sp)
  call rx.fn.17
  li a0, 0
  lw ra, 0(sp)
  addi sp, sp, 16
  ret

rx.fn.17:
  addi sp, sp, -16
  sw ra, 0(sp)
  li a0, 42
  call rx.rt.println
  lw ra, 0(sp)
  addi sp, sp, 16
  ret

rx.rt.println:
  addi sp, sp, -16
  sw ra, 0(sp)
  mv a1, a0
  la a0, rx.rt.line
  call printf
  lw ra, 0(sp)
  addi sp, sp, 16
  ret
```

在 `tests/custom/codegen-smoke/` 下建立 `print42.rx`、`print42.out`（`42\n`）和 `manifest.json` 后，先直接调用 REIMU 检验：

```sh
./.antlr/rx-compiler --stage codegen tests/custom/codegen-smoke/print42.rx -o /tmp/print42.s
xmake run -P vendor/REIMU reimu --memory=256M --stack=1M -f /tmp/print42.s -o /tmp/print42.out -p /tmp/print42.profile
make test STAGE=codegen FILTER=custom:codegen-smoke
```

## 12. 测试分层、官方用例规模与调试策略

### 12.1 仓库现有官方测试规模（按当前清单实测）

| 测试集 | 目录组数 | 程序数 | I/O 组数 | 用途与 IR 实测峰值 |
| --- | ---: | ---: | ---: | --- |
| `official:semantic` | 45 | 239 | 0 | 前端非退化回归 |
| `official:codegen` | 38 | 60 | 115 | Codegen 阶段强制验收集（最大单函数 2,522 个 VReg、16 KiB 数组） |
| `official:optimization` | 13 | 13 | 39 | 第 12 周作为 Codegen 功能基线测试，并采样周期数作为第 16 周对比基准（最大单函数 37 个基本块、6,251 行源码） |

当前全部 73 个运行时用例（60 codegen + 13 optimization）在现有 `IR::lower` 下均已能 0 错误生成 `.ll`；实测最大参数传递数为 **33 个**（`live-state-calls/acc-recursive-calls-preserve-32-runtime-values.rx`）。

### 12.2 分层测试矩阵

建议在 `tests/custom/codegen/` 建立独立单元测试、CLI 测试与边界压力用例：

| 测试层 | 覆盖目标与关键场景 |
| --- | --- |
| MIR / IR 布局单元测试 | 不链接前端，验证 `IR::Module::type(...)` 的 `size`/`align`/`field_offsets`（含 `[0 x i8]`、空/嵌套结构体对齐与尾部 padding）、`MInstr` 活跃集合、大帧溢出序列、分支松弛固定点收敛 |
| 指令选择边界测试 | `Sub` 右操作数为 `-2048`（`-(-2048)=+2048` 溢出处）、`Int32::MIN`（`-2147483648`）取反/除法、移位计数量大于 32 或为负数、全部 10 种有/无符号 `ICmp` 边界比较 |
| ABI 与毒化专项测试 | 12/33 参数递归函数、跨 `printf`/`scanf`/`malloc`/`memmove` 调用保持 24+ 活跃标量不受 `0xDEADBEEF` 污染、源 `main` 递归调用返回调用者而非退出进程 |
| 栈帧与分支极限测试 | `frame_size` 恰好为 `2032` / `2048` / `4096` / `20000` 字节的函数、偏移恰落在 `2047`/`2048` 边界的 `LoadFrame`/`StoreFrame`、跨度超过 `5000` 字节的 `B-type` 条件跳转 |
| CLI 与发布健壮性测试 | `--stage codegen` 缺 `-o`、读写同文件、无效输入返回 `1`/`2` 不覆盖旧 `.s` 文件 |
| 全量运行回归 | `make test STAGE=codegen FILTER=official:codegen`、`make test STAGE=optimization`、`make -f tests/custom/oj/Makefile test STAGE=codegen FILTER=official:codegen` 以及 `scripts/test_ast.py` + `STAGE=semantic` + `STAGE=ir` 回归 |

### 12.3 REIMU 调试工作流

当某个用例在 REIMU 运行报错（`InsOutOfBound`、`LoadMisAligned`、`DivideByZero`、`Not a malloc pointer`）或输出不匹配时，建议按以下顺序 5 分钟内定位：

1. **Clang 对照法**：用 `make test STAGE=ir FILTER=...` 确认 IR + Clang `-O0` 在 REIMU 下输出正确，保留其 `.s` 产物作为黄金参考；同时用 `./.antlr/rx-compiler --stage ir ...` 对照本函数 IR 结构。
2. **Spill-All 二分法**：通过 `CodegenOptions::regalloc = RegAllocStrategy::SpillAll` 运行同一用例。若 `SpillAll` 通过而 `LinearScan` 失败，问题 100% 落在活跃分析、`crosses_call`、`a0..a7` 冲突或 `used_callee_saved_mask`；若 `SpillAll` 也失败，则问题在 `isel`、`frame` 或 `emit`（以及对应的 `IR::Type` 布局）。
3. **REIMU 内置交互调试器**：直接运行 `xmake run -P vendor/REIMU reimu --debug --memory=256M --stack=1M -f program.s -i test.in`，结合 `--detail` 打印异常时刻的 `pc`、`sp`、`ra`、所有通用寄存器（观察是否出现了 `0xDEADBEEF`）及栈范围。

## 13. 实施里程碑与完成标准

建议按以下六个渐进里程碑推进实施，每个里程碑都对应可执行的 REIMU 运行验证：

| 里程碑 | 计划实现模块 | 验收标准（在 REIMU 下实际运行） |
| --- | --- | --- |
| **M0：最小闭环** | `mir`、极简 `isel`（`Alloca`, `Load`, `Store`, `Call`, `Ret`, `Br`）、`SpillAll`、基础 `frame`、`emit`、`main.cpp`/`Makefile`/`config.mk` 接入 | 独立 `writeSevenAsm` 通过；`print42.rx`、`builtin-io` 分组（`get_i32`/`print_i32`/`println_i32`）通过 REIMU 运行 |
| **M1：完整标量与控制流** | `isel` 补齐所有算术/位/移位/符号性/`I1` 规范化/10 种 `ICmp`/`ZExt`/`Trunc`/`CondBr`/`Br`/`Ret`/`Unreachable` | 通过 `integer-arithmetic`、`shifts`、`casts-and-literals`、`boolean-and-short-circuit`、`blocks-if-and-never`、`loops-and-jumps`、`compound-assignment` |
| **M2：完整 ABI 与大帧/长分支合法化** | `isel` 栈上多参数传递与接收、`frame.cpp` 分区布局、`t2` 大偏移物化、`>2032` 大帧序言尾声、`emit.cpp` `B-type` 分支松弛 | 通过 `calls-recursion-and-abi`、`live-state-calls`（33 参数递归）、`comprehensive-large-frame`（16 KiB 栈帧 + 超长分支）、`source-main-calls` |
| **M3：聚合、GEP 与容器全量通测** | `isel` 完整多级 `GEP`（复用 `IR::Type` 的 `size`/`align`/`field_offsets`）、零大小 `Alloca` 边界、2 的幂 `slli` 缩放、全部 `rx.rt.*` 运行库支持 | **Spill-All 基线下 100% 通过 `official:codegen`（38 组 60 程序 115 组 I/O）与 `official:optimization`（13 组 13 程序 39 组 I/O）功能正确性** |
| **M4：活跃分析与线性扫描寄存器分配** | `regalloc.cpp` CFG 活跃分析、单区间活跃包络、`crosses_call` 识别、`s*`/`t3..t6,a*` 偏好分配、溢出槽复用、`used_callee_saved_mask`、`ICmp+CondBr` 融合 | `LinearScan` 模式下全量通过上述 73 个程序（154 组 I/O），记录并对比优化前后的 REIMU `Total cycles` 显著下降（作为第 16 周起点） |
| **M5：工程加固与 CI 验收** | `main.cpp` CLI 校验与原子发布、`.github/workflows/test.yml` 加入 `codegen` job、自定义边界测试集 | `make -f tests/custom/oj/Makefile test STAGE=codegen FILTER=official:codegen`、`STAGE=ir`、`STAGE=semantic` 及 `scripts/test_ast.py` 全部一次性全绿 |

## 14. 面向后续 Optimize 阶段（第 16 周）的接口预留

根据 [request.md](../request.md) 要求，第 16 周 Optimize 阶段必须实现六个优化并直接影响性能排名：**寄存器分配、内联、死代码消除、常量传播、尾递归优化、除法模数优化**。当前 Codegen 架构为这六个优化预留了正交且无需推翻重写的挂载点：

| 必选优化项 | 推荐落点 | 与当前 IR / Codegen 的接口预留 |
| --- | --- | --- |
| **1. 寄存器分配** | `src/codegen/regalloc.cpp` | 保持 `MModule`/`MFunction`/`MInstr::collectRegInfo` 不变，在 `RegAllocStrategy` 中新增 `GraphColoring`（Iterated Register Coalescing + 循环深度溢出权重），复用相同的帧溢出槽接口与 `used_callee_saved_mask` |
| **2. 函数内联** | IR 级 `rx::opt`（在 `IR::lower` 之后、`codegen::compile` 之前） | 展开小函数与热点函数体、重映射 `%vN`/`BlockId` 并把被调方 `Alloca` 合并至调用方 `Function::allocas`；Codegen 无需任何修改即可直接受益 |
| **3. 死代码消除 (DCE)** | IR 级 `rx::opt` + 后端 `emit` / `mir` 窥孔 | IR 级清理不可达基本块、无副作用死指令与死 `Alloca`；MIR 层已支持消除冗余 `Mv rd, rd` 与 Fallthrough `J` |
| **4. 常量传播 (SCCP / ConstProp)** | IR 级 `rx::opt`（需先行 `mem2reg`） | **唯一需要微调 IR 模型之处**：在 `include/ir/ir.hpp` 新增 `Opcode::Phi` 并在 `rx::IR::writeLLVM` 补全打印后，`rx::codegen::isel` 只需在每条块前驱末尾插入并行拷贝消解（注意处理关键边 Critical Edge 分裂），即可在完整 SSA 上运行稀疏条件常量传播 |
| **5. 尾递归优化 (TRE)** | IR 级 `rx::opt`（或 MIR 级尾调用） | 推荐在 IR 级将自尾递归 `Call` + `Ret` 直接重写为对参数重赋值后跳回 `b1` 的循环（彻底消除栈帧增长）；若做通用尾调用，Codegen 只需新增 `MOpcode::Tail`（对应 REIMU 已支持的 `tail symbol` 伪指令）并在尾声恢复 `sp`/`s*` 后跳转 |
| **6. 除法模数优化** | IR 级或 `isel.cpp` 常量除数展开 | 针对右操作数为编译期常数的 `UDiv`、`URem`、`SDiv`、`SRem`（REIMU 上 `div`/`rem` 高达 20 周期！）：2 的幂次直接转为 `Srli`/`Srai`+修正/`Andi`；一般非 2 的幂常量通过“魔数乘法（Granlund-Montgomery）”转化为 `Mulh`/`Mulhu`（4 周期）+ 移位加减（1 周期），在 RV32IM 下可获得 3–4 倍算术加速 |

## 15. Code Review 重点问题与完成清单

### 15.1 审阅时应能清晰解释的关键设计点

1. **为什么 Codegen 只读取 `rx::IR::Module`，而不直接从 AST 或 `.ll` 文本生成汇编？**
2. **为什么选择“固定 `sp` + 保留 `s0..s11`”而非传统 `fp(s0)` 栈帧方案？何时才会迫使使用动态 `fp`？**
3. **为什么永久保留 `t0, t1, t2` 三个物理寄存器不参与寄存器分配？两个够不够？**（解释大帧偏移 `> 2047` 时需要第 3 个独立 Scratch `t2` 计算地址，避免踩踏正在重载的操作数 `t0`/`t1`）
4. **为什么 `rx::IR::Instruction` 的 `Alloca` 编号与普通 SSA `%vN` 交错，在 `isel` 中不能按常规顺序生成指令，而要预先注册为 `FrameObject`？**
5. **如何证明 `addi sp, sp, +2048` 会在 REIMU 中失败，而 `-2048` 却能通过？序言/尾声的立即数阈值为什么设为 `2032`？**
6. **为什么 REIMU libc 的 `0xDEADBEEF` 毒化机制能帮我们立刻抓住 caller-saved 寄存器分配缺陷？`Call` 指令的活跃集合如何建模？**
7. **在没有 `fp` 且允许超过 8 个参数（如 33 参数递归）时，被调方如何找到第 9 个及以后的实参，调用方又如何排列 `OutgoingArgs`？**
8. **为什么要维持 `I1` 寄存器高 31 位恒为 0 的不变式？哪些地方必须重建该不变式（`Load I1/I8`、`Trunc`、`ICmp`）？**
9. **在函数体含超大局部数组（如 16 KiB `[0i32; 4096]`）时，为什么栈帧分区顺序要把大数组放在顶部、小槽放在 `sp` 附近？**
10. **当条件分支跨度超过 `4096` 字节时如何处理？为什么保守估算时 `Call` 和 `Li` 不能按 4 字节计算？**
11. **Spill-All 基线与 Linear Scan 两阶段如何通过同一个 `FrameObject` 和 `LoadFrame`/`StoreFrame` 抽象解耦？为什么 Spill-All 必须先于 Linear Scan 跑通全量测试？**
12. **为什么现在 `rx::IR` 没有 `Phi` 指令，而第 16 周引入 `mem2reg` + `Phi` 时需要在 `isel` 中如何处理关键边（Critical Edge）与并行拷贝（Parallel Copy）？**
13. **为什么 RV32 布局计算（`size`、`align`、`field_offsets`）统一沉入 `rx::IR::Type`（`IR::Module`），而不是在 `src/ir/layout.cpp` 和 Codegen 里各算一遍？这如何避免中后端规则漂移同时保持前端无关性？**

### 15.2 阶段完成检查清单

- [ ] `include/codegen/` 3 个头文件与 `src/codegen/` 6 个实现文件结构清晰，零 AST/Semantic/ANTLR 依赖。
- [ ] `isel` 直接复用 `IR::Module::type(...)` 的 `size`/`align`/`field_offsets`，完整覆盖 RV32 标量、数组、结构体对齐填充与零大小边界。
- [ ] `isel` 完整降级 `rx::IR::Module` 全部 25 条指令与 10 种比较谓词，维持 `I1` 规范不变式并实现 `ICmp + CondBr` 融合、2 的幂 `GEP` 移位缩放与 REIMU 移位掩码保护。
- [ ] 完整支持 ILP32 调用约定（寄存器 `a0..a7` + 栈传递第 9 个起任意数量参数），并通过 REIMU `0xDEADBEEF` 毒化检验。
- [ ] 先在 `SpillAll` 基线下全量通过 60 个 `official:codegen`（115 组 I/O）与 13 个 `official:optimization`（39 组 I/O）。
- [ ] 完成 `LinearScan` 寄存器分配（`crosses_call` 池分离、溢出槽复用、`used_callee_saved_mask` 裁剪）并全量回归通过上述 73 个程序，记录基线周期数。
- [ ] `frame.cpp` 与 `emit.cpp` 完整合法化 `>2047` 偏移、`>2032` 栈帧与 `±4096` 分支跳板；汇编输出对 REIMU 零警告（无 `.balign`、无数字局部标签、无 `;` 注释、无空 `.rodata` 段）。
- [ ] `src/main.cpp`、`Makefile`、`config.mk`、`.github/workflows/test.yml` 更新完成；CLI 错误退出码与原子写入测试通过；`make -f tests/custom/oj/Makefile test STAGE=codegen FILTER=official:codegen`、`STAGE=ir`、`STAGE=semantic` 与 `scripts/test_ast.py` 全部通过。

## 附录 A：MOpcode 与 RV32IM 指令速查表

本附录对照实际代码 [mir.hpp](../include/codegen/mir.hpp) 中的全部 **51 个 `MOpcode`** 枚举值与 [mir.cpp](../src/codegen/mir.cpp) 中的 `operandRoles`，按操作数语义分组列出 MIR 操作数顺序、最终 RV32IM / REIMU 汇编助记符、助记符英文全称及关键边界提醒。

### A.1 R-type 寄存器算术 / 位运算 / 乘除

- **角色信息**：`def = 0`，`uses = {1, 2}`
- **MIR `operands`**：`[rd, rs1, rs2]`；**汇编格式**：`<op> rd, rs1, rs2`

| `MOpcode` | 汇编 | 英文全称 | 语义说明 | 关键边界 / REIMU 提醒 |
| --- | --- | --- | --- | --- |
| `Add` | `add` | Add | `rd = rs1 + rs2`（32 位截断） | 无溢出异常 |
| `Sub` | `sub` | Subtract | `rd = rs1 - rs2`（32 位截断） | — |
| `Sll` | `sll` | Shift Left Logical | 逻辑左移：`rd = rs1 << rs2` | **REIMU 怪癖**：未对 `rs2` 做 `& 31`，生成前需保底 `andi 31` |
| `Slt` | `slt` | Set Less Than | 有符号小于：`rd = ((int32)rs1 < (int32)rs2) ? 1 : 0` | 结果天然满足 `I1` 规范 `{0, 1}` |
| `Sltu` | `sltu` | Set Less Than Unsigned | 无符号小于：`rd = ((uint32)rs1 < (uint32)rs2) ? 1 : 0` | 结果天然满足 `I1` 规范 `{0, 1}` |
| `Xor` | `xor` | Exclusive OR | 按位异或：`rd = rs1 ^ rs2` | — |
| `Srl` | `srl` | Shift Right Logical | 逻辑右移（高位补 0）：`rd = (uint32)rs1 >> rs2` | 同 `Sll`，需保底 `rs2 & 31` |
| `Sra` | `sra` | Shift Right Arithmetic | 算术右移（高位补符号位）：`rd = (int32)rs1 >> rs2` | 同 `Sll`，需保底 `rs2 & 31` |
| `Or` | `or` | Bitwise OR | 按位或：`rd = rs1 \| rs2` | — |
| `And` | `and` | Bitwise AND | 按位与：`rd = rs1 & rs2` | — |
| `Mul` | `mul` | Multiply | 乘法取低 32 位：`rd = rs1 * rs2` | RV32M，4 周期 |
| `Div` | `div` | Divide (signed) | 有符号向零取整除法：`rd = (int32)rs1 / (int32)rs2` | RV32M，20 周期 |
| `Divu` | `divu` | Divide Unsigned | 无符号除法：`rd = (uint32)rs1 / (uint32)rs2` | RV32M，20 周期 |
| `Rem` | `rem` | Remainder (signed) | 有符号取余：`rd = (int32)rs1 % (int32)rs2` | RV32M，20 周期，余数符号同被除数 |
| `Remu` | `remu` | Remainder Unsigned | 无符号取余：`rd = (uint32)rs1 % (uint32)rs2` | RV32M，20 周期 |

### A.2 I-type 立即数算术 / 位运算 / 移位

- **角色信息**：`def = 0`，`uses = {1}`
- **MIR `operands`**：`[rd, rs1, imm]`；**汇编格式**：`<op> rd, rs1, imm`

| `MOpcode` | 汇编 | 英文全称 | 语义说明 | 立即数硬限制 |
| --- | --- | --- | --- | --- |
| `Addi` | `addi` | Add Immediate | `rd = rs1 + imm` | `imm ∈ [-2048, +2047]`（**`+2048` 越界**） |
| `Slti` | `slti` | Set Less Than Immediate | 有符号比较：`rd = ((int32)rs1 < imm) ? 1 : 0` | `imm ∈ [-2048, +2047]` |
| `Sltiu` | `sltiu` | Set Less Than Immediate Unsigned | 无符号比较：`rd = ((uint32)rs1 < (uint32)sext(imm)) ? 1 : 0` | `imm ∈ [-2048, +2047]`（12 位先符号扩展再无符号比） |
| `Xori` | `xori` | Exclusive OR Immediate | `rd = rs1 ^ imm`（`imm = 1` 常用于 `I1` 取反） | `imm ∈ [-2048, +2047]` |
| `Ori` | `ori` | Bitwise OR Immediate | `rd = rs1 \| imm` | `imm ∈ [-2048, +2047]` |
| `Andi` | `andi` | Bitwise AND Immediate | `rd = rs1 & imm`（`imm = 1` 截断 `I1`；`imm = 31` 掩码移位量） | `imm ∈ [-2048, +2047]` |
| `Slli` | `slli` | Shift Left Logical Immediate | 立即数逻辑左移：`rd = rs1 << shamt` | `shamt ∈ [0, 31]` |
| `Srli` | `srli` | Shift Right Logical Immediate | 立即数逻辑右移：`rd = (uint32)rs1 >> shamt` | `shamt ∈ [0, 31]` |
| `Srai` | `srai` | Shift Right Arithmetic Immediate | 立即数算术右移：`rd = (int32)rs1 >> shamt` | `shamt ∈ [0, 31]` |

### A.3 二操作数伪指令

- **角色信息**：`def = 0`，`uses = {1}`
- **MIR `operands`**：`[rd, rs]`；**汇编格式**：`<op> rd, rs`

| `MOpcode` | 汇编 | 英文全称 | 语义说明 | 底层等价指令 |
| --- | --- | --- | --- | --- |
| `Mv` | `mv` | Move | 寄存器拷贝：`rd = rs` | `addi rd, rs, 0` |
| `Seqz` | `seqz` | Set if Equal to Zero | 判零：`rd = (rs == 0) ? 1 : 0` | `sltiu rd, rs, 1` |
| `Snez` | `snez` | Set if Not Equal to Zero | 判非零：`rd = (rs != 0) ? 1 : 0` | `sltu rd, zero, rs` |

### A.4 常量 / 符号地址 / 帧读取类

- **角色信息**：`def = 0`，`uses = {}`

| `MOpcode` | 汇编 / 展开 | 英文全称 | MIR `operands` | 语义说明与生命周期 |
| --- | --- | --- | --- | --- |
| `Lui` | `lui rd, imm` | Load Upper Immediate | `[rd, imm]` | 把 20 位立即数放到高 20 位（低 12 位清零） |
| `Li` | `li rd, imm` | Load Immediate | `[rd, imm]` | 加载任意 32 位立即数（REIMU 自动折叠为 1~2 条指令） |
| `La` | `la rd, sym` | Load Address | `[rd, Symbol]` | 加载全局符号地址（如 `rx.rt.line`，REIMU 展开为 `lui + addi`） |
| `AddrOfFrame` | 由 `frame.cpp` 消解 | Address of Frame slot | `[rd, FrameIndex(fi, extra_off)]` | 计算栈对象地址 `sp + frames[fi].offset + extra_off`（展开为 `mv` / `addi` / `li + add`） |
| `LoadFrame` | 由 `frame.cpp` 消解 | Load from Frame slot | `[rd, FrameIndex(fi, extra_off)]` + `mem_bytes` | 从栈对象/溢出槽读取：`mem_bytes = 1` 展开为 `lbu`，`4` 展开为 `lw`；若 `off > 2047` 借 `t2` 算址 |

### A.5 内存加载 Load

- **角色信息**：`def = 0`，`uses = {1}`
- **MIR `operands`**：**`[rd, base, imm]`**；**汇编格式**：`<op> rd, imm(base)`（注意汇编书写顺序与 MIR 相反）

| `MOpcode` | 汇编 | 英文全称 | 语义说明 | 对齐与立即数限制 |
| --- | --- | --- | --- | --- |
| `Lb` | `lb` | Load Byte | 读 1 字节并**符号扩展**到 32 位 | 1B 对齐，`imm ∈ [-2048, +2047]` |
| `Lbu` | `lbu` | Load Byte Unsigned | 读 1 字节并**零扩展**到 32 位（Rx `I1`/`I8` 统一用此项） | 1B 对齐，`imm ∈ [-2048, +2047]` |
| `Lh` | `lh` | Load Halfword | 读 2 字节并符号扩展到 32 位 | **必须 2B 对齐**，`imm ∈ [-2048, +2047]` |
| `Lhu` | `lhu` | Load Halfword Unsigned | 读 2 字节并零扩展到 32 位 | **必须 2B 对齐**，`imm ∈ [-2048, +2047]` |
| `Lw` | `lw` | Load Word | 读 4 字节（Rx `I32`/`Ptr` 统一用此项） | **必须 4B 对齐**，`imm ∈ [-2048, +2047]` |

### A.6 内存写入 Store 与帧写入

- **角色信息**：`def = nullopt`；普通 Store `uses = {0, 1}`、`StoreFrame` `uses = {0}`

| `MOpcode` | 汇编 / 展开 | 英文全称 | MIR `operands` | 语义说明与限制 |
| --- | --- | --- | --- | --- |
| `Sb` | `sb val, imm(base)` | Store Byte | `[val, base, imm]` | 写 `val` 低 8 位（Rx `I1`/`I8` 统一用此项），1B 对齐，`imm ∈ [-2048, +2047]` |
| `Sh` | `sh val, imm(base)` | Store Halfword | `[val, base, imm]` | 写 `val` 低 16 位，**必须 2B 对齐**，`imm ∈ [-2048, +2047]` |
| `Sw` | `sw val, imm(base)` | Store Word | `[val, base, imm]` | 写 32 位字（Rx `I32`/`Ptr` 统一用此项），**必须 4B 对齐**，`imm ∈ [-2048, +2047]` |
| `StoreFrame` | 由 `frame.cpp` 消解 | Store to Frame slot | `[val, FrameIndex(fi, extra_off)]` + `mem_bytes` | 写入栈对象/溢出槽：`mem_bytes = 1` 展开为 `sb`，`4` 展开为 `sw`；若 `off > 2047` 借 `t2` 算址 |

### A.7 条件分支 B-type

- **角色信息**：`def = nullopt`，`uses = {0, 1}`
- **MIR `operands`**：`[rs1, rs2, BlockLabel]`；**汇编格式**：`<op> rs1, rs2, label`
- **硬限制**：目标偏移必须在 `[-4096, +4094]` 字节内（超长由 `emit.cpp` 松弛为反向短分支 + `j` 跳板）。

| `MOpcode` | 汇编 | 英文全称 | 跳转条件 |
| --- | --- | --- | --- |
| `Beq` | `beq` | Branch if Equal | `rs1 == rs2` |
| `Bne` | `bne` | Branch if Not Equal | `rs1 != rs2` |
| `Blt` | `blt` | Branch if Less Than | `(int32)rs1 < (int32)rs2`（有符号） |
| `Bge` | `bge` | Branch if Greater than or Equal | `(int32)rs1 >= (int32)rs2`（有符号） |
| `Bltu` | `bltu` | Branch if Less Than Unsigned | `(uint32)rs1 < (uint32)rs2`（无符号） |
| `Bgeu` | `bgeu` | Branch if Greater than or Equal Unsigned | `(uint32)rs1 >= (uint32)rs2`（无符号） |

### A.8 调用 / 跳转 / 返回 / 空指令

- **角色信息**：`def = nullopt`，`uses = {}`

| `MOpcode` | 汇编 / 展开 | 英文全称 | MIR `operands` | 语义与隐式寄存器约束 |
| --- | --- | --- | --- | --- |
| `Call` | `call sym` | Call subroutine | `[Symbol]`（配合 `call_arg_regs`） | 调用函数（REIMU 自动松弛为 `jal` 或 `auipc + jalr`）；隐式读 `a0..a{k-1}`，隐式破坏 `ra, t0..t6, a0..a7` |
| `J` | `j label` | Jump | `[BlockLabel]` | 无条件跳转，底层等价伪指令 `jal zero, label`（范围 `[-1048576, +1048574]`；紧邻下一块时可在 `emit.cpp` 消除） |
| `Ret` | 尾声 + `ret` | Return from subroutine | `[]` | 函数返回，由 `frame.cpp` 展开为尾声 + `ret`（底层等价伪指令 `jalr zero, 0(ra)`）；若 `has_return_value` 则隐式读 `a0` |
| `Nop` | `nop` | No Operation | `[]` | 空操作，底层等价伪指令 `addi zero, zero, 0`（可用于 `Unreachable` 占位防悬空标签） |

