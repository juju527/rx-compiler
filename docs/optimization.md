# Optimization 阶段总体架构与实施路线图

本文规划 Rx 编译器（目标架构 RV32IM / ILP32，模拟器 REIMU，C++20）第 16 周 Optimization 阶段的整体架构、IR 扩展契约、关键正确性边界与分阶段里程碑路线图（O1–O10）。

> [!NOTE]
> 中端 [rx::Opt](../src/opt/opt.cpp) 原地改写 [rx::IR::Module](../include/ir/ir.hpp)，不回读 AST 或语义分析对象。优化后的 IR 既可以由 `writeLLVM` 输出给 Clang 做差分验证，也可以直接交给 [rx::Codegen](../src/codegen/codegen.cpp) 生成 RV32IM 汇编。

> [!IMPORTANT]
> **工程迭代纪律**：每完成一个小步，必须满足“全量回归 100% 全绿 + 对比真实 REIMU 周期收益”方可推进下一项优化；严禁在未校验正确性的情况下堆砌无实测收益的复杂 Pass。

---

## 1. 阶段目标、硬性约束与 REIMU 真实代价模型

### 1.1 评分权重与核心优化项

根据 [request.md](../request.md) 第 1、3 条，第 16 周占总评 **50%**（通过测试 **35%** + REIMU 性能排名 **15%**），以下 **5 个核心优化项**覆盖本仓库落地的全部必选与基础优化：

| 优化项 | 验收/测试聚焦点 | 主要落点 |
| --- | --- | --- |
| **1. 寄存器分配** | 循环高频变量不溢出、跨调用保存代价、多参数/长活期压力 | `src/codegen/regalloc.cpp`（循环深度加权 LinearScan + `IncomingArg` 槽复用 + 块内缓存 + 拷贝合并） |
| **2. 函数内联** | 消去小函数/标量包装函数调用开销、解锁过程内 SSA/常量折叠，同时避免代码爆炸 | `src/opt/inline.cpp` |
| **3. 死代码消除 (DCE)** | 清理不可达块、无副作用死指令、死分支与仅写不读的死 `Alloca`/调用 | `src/opt/dce.cpp` + `src/opt/simplify_cfg.cpp` |
| **4. 常量传播 (SCCP)** | 跨基本块/穿过 `Phi` 的稀疏条件常量传播、常量分支裁剪与代数折叠 | `src/opt/sccp.cpp` + `src/opt/instcombine.cpp` |
| **5. 除法模数优化** | 2 的幂次移位/掩码 + 非 2 的幂常量 Granlund-Montgomery 魔数乘法，覆盖正负/无符号边界 | `src/codegen/isel.cpp` + `mir/emit` |

> [!NOTE]
> [request.md](../request.md) 仍列有尾递归优化（TRE）。本路线沿用原文档记录的课程要求调整，不再单列 TRE。13 道公开优化题经现有优化后也未发现可消除的尾递归。O9 处理递归叶子提前返回时的栈帧开销。

### 1.2 REIMU 硬件与周期权重模型（实码核对）

结合 [counter.h](../vendor/REIMU/include/config/counter.h)、[device.cpp](../vendor/REIMU/src/interpreter/device.cpp)、[dcache.h](../vendor/REIMU/include/simulation/dcache.h)、[memory.cpp](../vendor/REIMU/src/libc/memory.cpp) 与 [utility.h](../vendor/REIMU/include/libc/utility.h) 核对，REIMU 实际周期计费如下：

| 类别 | 指令 / 事件 | 基础周期 | 启用 `--cache` / `--predictor` 后 |
| --- | --- | ---: | --- |
| 简单算术/逻辑/跳转 | `add`/`sub`/`lui`/`auipc`/`slt`/`sltu`/`sll`/`srl`/`sra`/`and`/`or`/`xor`/`jal` | **1** | 1 |
| 间接跳转 | `jalr`（含 `ret`） | **2** | 2 |
| 乘法（含高位乘） | `mul` / `mulh` / `mulhsu` / `mulhu` | **4** | 4 |
| 条件分支 | `beq`/`bne`/`blt`/`bge`/`bltu`/`bgeu` | **10** | 预测命中 **2**，失误 **10** |
| 除法 / 取余 | `div` / `divu` / `rem` / `remu` | **20** | 20 |
| 内存访问 | `lb`/`lh`/`lw`/`lbu`/`lhu`/`sb`/`sh`/`sw` | **64** | Cache 命中 **4**，缺失回填/写回仍计 **64** |
| `memmove` / `memcpy` | `libcOp` | **32 + 2 × size** | 再加上 `call`、`0xDEADBEEF` 寄存器保存恢复等额外周期 |

> [!WARNING]
> **对优化优先级的决定性启示**：
> 1. 当前 [config.mk](../config.mk) 运行 REIMU 时未启用 `--cache` / `--predictor`，每次栈或堆访存按满额 **64 周期**计费；即便 OJ 评分开启 `--all`，REIMU 的 D-Cache 仅有 **`2 组 × 4 路 × 64B = 512 字节`**（见 [dcache.h](../vendor/REIMU/include/simulation/dcache.h)），稍大一点的数组就会产生容量缺失。因此，**消除标量栈读写（`mem2reg`）、消除冗余 `Load`/`memmove`（SROA / GVN / LICM）与降低溢出访存**永远是第一杠杆（10×–64× 级收益）。
> 2. 条件分支（未命中 10 周期，甚至命中也需 2 周期）与除模（20 周期）是第二梯队核心热点；单条整数算术/移位/位运算仅占 1 周期，因此任何“用 3–6 条 1 周期指令 + 1 条 4 周期 `mulh`/`mulhu` 替换 20 周期 `div`/`rem`”的转换都是高确定性正收益。

### 1.3 新增 RV32IM 指令与 REIMU 怪癖核对

在引入任何新汇编指令前，已直接核对 REIMU 源码：

- **高位乘法（`mulh` / `mulhu` / `mulhsu`）**：[command.cpp](../vendor/REIMU/src/assembly/command.cpp)（L235–237）、[command.h](../vendor/REIMU/include/riscv/command.h)（L45–47, L71–73）与 [executable.h](../vendor/REIMU/include/simulation/executable.h)（L94–105）均完整实现了 64 位符号/无符号高 32 位乘法，且周期权重与 `mul` 同为 **4**。可用于 Granlund-Montgomery 常数除模优化。
- **REIMU 移位 `& 31` 怪癖**：[executable.h](../vendor/REIMU/include/simulation/executable.h)（L71, 75, 79）执行 `sll`/`srl`/`sra` 时未对 `rs2` 做 `& 31`。当前 [expressions.cpp](../src/ir/expressions.cpp)（L124）会在非常量移位前发射 `And(..., 31)`，而 [isel.cpp](../src/codegen/isel.cpp)（L149–153）仅对常量移位显式掩码。**优化 Pass 严禁在未证明移位量 `< 32` 时删除该 `And(..., 31)`**，且后续可在 `isel.cpp` 增加兜底保护或模式匹配识别。

---

## 2. 961 亿周期基线与 13 个官方用例瓶颈剖析

当前回归全部通过，REIMU `official:optimization`（13 个程序、39 组 I/O）的周期演进基线如下：
- **M3 `SpillAll`**：`417,015,830,630` 周期
- **M4 `LinearScan`（含 `a0..a7` 固定窗 + `hint` + `ICmp+CondBr` 融合）**：`96,104,224,531` 周期（提速 4.34×）

通过直接转储热点用例的当前 IR（`--stage ir`）与逐一审阅 [tests/official/optimization/](../tests/official/optimization/) 源码，发现 **4 个决定性共性瓶颈**：

1. **全量标量 `Alloca` 栈槽读写风暴**：`rx::IR::lower` 对所有局部变量、参数、分支合流与循环计数器都使用 `Alloca + Load/Store`。在未做 SSA 提升前，每次循环迭代都要对栈槽反复 `lw`/`sw`。
2. **关键隐蔽障碍：`rx.rt.equal.*` 阻断标量 `mem2reg`！**
   在 [expressions.cpp](../src/ir/expressions.cpp)（L164–172）中，**所有 `==` / `!=` 比较（包括 `i32`/`u32`/`usize`/`bool`！）都会把两侧值写入 `Alloca` 再调用 `rx.rt.equal.<id>(ptr, ptr)`**。实测转储显示：
   - `loop-state-merges` 的 `if i == stop` 生成了 `call i1 @rx.rt.equal.4(ptr %v30, ptr %v3)`；
   - `jacobi-stencil` 的 `i == 0usize`、`j == 0usize` 等全部调用 `rx.rt.equal.7`；
   - `scalar-optimization` 的 `if 4 * 7 == 28` 甚至把常数写入栈槽后再调用 `rx.rt.equal.4`，直接阻断常量折叠！
   因为栈槽地址传给了函数调用，单纯的第一遍 `mem2reg` 会认为这些 `Alloca` **地址已逃逸（address-taken）**而拒绝提升！因此**必须尽早内联小型的 `rx.rt.equal.*` 函数并消除死栈槽，再迭代跑第二遍 `mem2reg` 与常量传播**。
3. **聚合值拷贝 `memmove` 与 `Vec.data` 内层重复加载**：
   - [storage.cpp](../src/ir/storage.cpp)（L18–23）对所有结构体与 `Vec` 赋值/传参/交换统一生成 `call @memmove`（例如 `scalar-optimization` 每次调用 `update(s, ...)` 发生 5 次 16B `memmove`，`jacobi-stencil` 每轮交换 `a`/`b` 产生 6 次 12B `memmove`）；
   - [places.cpp](../src/ir/places.cpp)（L26–29）每次下标 `v[idx]` 都重新 `gep %rx.vec, ptr, 0, 0` 并 `load ptr` 取 `data` 指针。例如 `jacobi-stencil` 核心公式 `b[p] = (a[p]*4 + a[p-1] + a[p+1] + a[p-n] + a[p+n]) / 8` 在内层循环里重复读取 `a.data` 达 5 次！
4. **高频常数除模、循环不变计算与多参数溢出**：
   - `jacobi-stencil`（`/ 8`, `% 1000`, `i * n`）、`merge-sort`（`/ 2`）、`floyd-warshall`（`% 5`, `% 100`, `i * n`, `k * n`）、`matrix-multiply`（`% 17`, `i * n`, `k * n`）、`knapsack`（`% 127`, `% 1000`）、`recursive-heap-tree`（`% 997`, `% 1009`, `* 17`, `* 31`）、`graph-bfs`（`% n`, `from * 8 + j`）存在大量常数除模、乘以小常数与循环不变地址偏移；
   - `live-state-calls` 含 **33 个参数**的递归且跨两次子调用，远超 12 个 callee-saved 寄存器 `s0..s11` 上限，需要循环深度/使用频次加权溢出与精细的溢出槽分配；
   - `large-control-flow` 含 96 个 `step_0..step_95` 函数（源码 6,251 行），若不设内联尺寸/膨胀预算，无脑内联会导致严重的代码膨胀与分支松弛退化。

### 13 个官方用例与目标优化映射表

| 用例 | 基线 (~B 周期) | 主导热点特征 | 核心受益 Pass |
| --- | ---: | --- | --- |
| `loop-state-merges` | ~15.25 | 9 标量循环、`a..h` 轮换与交换、`rx.rt.equal` 阻断 `i`/`stop` | `Inline(equal)` + `mem2reg` + Out-of-SSA 并行拷贝破环 + 寄存器分配 |
| `jacobi-stencil` | ~14.13 | 5 点访存重复加载 `a.data`、`i*n`、`/ 8`、`% 1000`、`rx.rt.equal`、12B `memmove` 交换、`next` | `Inline` + `mem2reg` + `SROA` + `LICM`/`GVN` + `Div/Rem` + 寻址折叠 |
| `merge-sort` | ~10.50 | 递归合并内层循环重复读 `a.data`/`scratch.data`、`rx.rt.equal`、`/ 2`、`next` | `Inline(equal/next)` + `mem2reg` + `LICM` + `Div/Rem` |
| `scalar-optimization` | ~8.21 | 16B `State` 值传递 `memmove`、`4*7==28`、`common`/`duplicate` CSE、死代码、代数恒等式 | `Inline(update/equal)` + `SROA` + `SCCP` + `DCE` + `GVN` + `InstCombine` |
| `integer-mixing` | ~7.25 | 高频循环调用 `mix`、`rx.rt.equal`、`* 2146121005`、移位组合 | `Inline(mix/equal)` + `mem2reg` + `DCE` |
| `graph-bfs` | ~6.98 | `edges.data`/`distance.data`/`queue.data` 重复加载、`from * 8`、BFS 内层循环 | `Inline(equal/next)` + `mem2reg` + `LICM` + 乘法移位/地址折叠 |
| `matrix-multiply` | ~6.94 | 三重循环内层重读 `a.data`/`b.data`、`i*n`/`k*n` 不变/归纳、`% 17` | `Inline` + `mem2reg` + `LICM` + `IV Strength Reduction` + `Div/Rem` |
| `floyd-warshall` | ~6.36 | `d.data` 每轮加载 4 次、`d[i*n+k]`/`d[k*n+j]`/`d[i*n+j]` 地址与加载、`% 5`/`% 100` | `Inline(equal)` + `mem2reg` + `LICM(d.data)` + 别名安全 `GVN` + `Div/Rem` |
| `recursive-heap-tree` | ~6.24 | 递归树遍历、`% 997`/`% 1009`、`* 17`/`* 31`、`Box`/`Vec` 字段读 | `mem2reg` + `Div/Rem` + 廉价常数乘法 + `Inline` |
| `knapsack` | ~5.81 | 一维 DP 内层循环重读 `dp.data`、相邻偏移、`% 127`/`% 1000` | `mem2reg` + `LICM(dp.data)` + `Div/Rem` |
| `prime-sieve` | ~5.29 | 内层 `prime[j] = false; j += i` 重读 `prime.data`、`%` 无但分支密 | `mem2reg` + `LICM(prime.data)` + `SimplifyCFG` |
| `large-control-flow` | ~1.65 | 96 个 `step_*`、每函数 12 次 `rx.rt.equal`、防过度膨胀 | `Inline(equal, 限额 step_*)` + `mem2reg` + `InstCombine` |
| `live-state-calls` | ~1.51 | 33 参数递归跨双调用、大量 `* odd` 常数乘法、寄存器压力 | `mem2reg` + 加权 `IRC`/溢出分配 + 常数乘法拆解 + `IncomingArg` 优化 |

---

## 3. 总体架构、IR 扩展契约与工程接入

### 3.1 当前流水线与 O7–O9 接入顺序

[中端入口](../src/opt/opt.cpp) 和 [后端入口](../src/codegen/codegen.cpp) 的执行顺序如下。方括号标出 §5 计划接入的位置，编号对应实验步骤。O7 起点已包含块布局和步骤 00 的 GEP 修复。

```text
Rx → AST → Semantic → IR::lower → Opt::optimize
  模块迭代
    mem2reg
    逐函数迭代至不再变化
      SCCP → InstCombine [00 已有] → SimplifyCFG [04] → GVN [02] → LICM → DCE
    删除死函数 → Inline → 未内联时尝试 SROA → 两者均未改写时 [08]
    Inline、SROA 或 [08] 有改写则回到 mem2reg
  ├─ ir                    → writeLLVM → Clang → REIMU
  └─ codegen / optimization
       selectInstructions（含关键边分裂与 Phi 并行拷贝消解）
       → [01 提前写入栈参数]
       → LinearScan（[06 合并局部拷贝] → [05 试做 Li 外提] → 分配与重写）
       → finalizeFrames [09]
       → optimizeBlockLayout → [07 复制回边测试] → [03 反转分支]
       → relaxBranches → writeAsm → REIMU
```

**实验编号表示开发顺序。** 合并后，06 必须在 05 的试分配前更新活跃性，07 生成的条件分支也要经过 03 统一处理。所有改变块顺序和跳转距离的改写都应在分支松弛前完成。

### 3.2 模块边界

| 位置 | 现有职责 | O7–O9 改动 |
| --- | --- | --- |
| [IR](../include/ir/ir.hpp) 与 [打印器](../src/ir/printer.cpp) | 表达 SSA 和 `Phi`，打印 LLVM IR | 04 用已有算术与位运算表达条件选择，保持 IR 接口不变 |
| [优化入口](../include/opt/opt.hpp)、[Pass 声明](../include/opt/opt_passes.hpp) 与 [CFG 分析](../include/opt/analysis.hpp) | 管理 Pass 开关、支配关系与循环信息 | 02 在 GVN 内维护块内访存表，04 在 SimplifyCFG 中处理小菱形，08 在模块迭代末尾检查跨函数用法 |
| [指令选择](../src/codegen/isel.cpp) 与 [寄存器分配](../src/codegen/regalloc.cpp) | 生成 MIR、计算活跃区间并分配寄存器 | 01 调整栈参数写入位置，05、06 控制循环中的寄存器压力 |
| [栈帧](../src/codegen/frame.cpp) 与 [布局和发射](../src/codegen/emit.cpp) | 确定栈帧、安排基本块、修正远分支 | 09 延迟递归路径建帧，07、03 利用布局后的顺序执行路径 |

### 3.3 `Opcode::Phi` 最小 IR 契约

现有 [ir.hpp](../include/ir/ir.hpp) 中的 `IR::Instruction` 已具备 `result`、`operands`、`targets`，无需大改数据结构即可自然表达 `Phi`：

```cpp
// include/ir/ir.hpp 新增枚举项
enum class Opcode {
    ...,
    Phi,
    ...
};
```

- **字段语义**：
  - `inst.result`：`optional<Operand>`，存放新 SSA 寄存器 `%vN` 及其 `TypeId`。
  - `inst.operands[k]` 与 `inst.targets[k]`（一一对应）：表示当控制流从前驱基本块 `targets[k]` 跳转进入当前块时，该 `Phi` 取值 `operands[k]`。
- **硬性合法性不变式**（通过 `writeLLVM` 输出后交给 LLVM 校验，并用运行结果检查语义）
  1. `Phi` 只能连续出现在基本块指令列表最前端，绝不允许混杂在普通指令之后，且 **严禁出现在入口块 `b0`**（`b0` 入度恒为 0）。
  2. 对同一块内每条 `Phi`，其 `targets` 列表必须与当前块的真实 CFG 前驱集合一一对应（无遗漏、无多余、无重复来边；`CondBr c, B, B` 同目标分支须先规约为 `Br B`）。
  3. **未初始化局部槽默认值**：Rx 语义层保证读取前已初始化，但某些静态未走到路径在 `mem2reg` 重命名阶段可能遇到栈空情形，统一填入对应类型的零常量 `IR::constant(type, 0)`（不使用 `undef`/`poison`，以保持确定性并与 Clang 22 行为一致）。
  4. **支配性不变式**：所有指令的普通 `Register` 操作数必须由其定义点严格支配使用点；`Phi` 的第 `k` 个来边值若为 `Register`，其定义点必须支配前驱块 `targets[k]` 的末尾（允许定义于 `targets[k]` 自身内）。

### 3.4 CLI 与评测入口

- [main.cpp](../src/main.cpp) 默认启用优化。`--stage ir` 输出优化后的 LLVM IR，`--stage codegen` 与 `--stage optimization` 都调用 `compileAndWriteAsm`。比较不同版本时分别保存构建产物和周期报告。
- [scripts/test.py](../scripts/test.py) 通过 [config.mk](../config.mk) 的 `CODEGEN` 命令运行 `STAGE=optimization`，实际使用 `--stage codegen`。`official:codegen` 的用例会同时注册 IR 和汇编两条测试路径，`official:optimization` 默认只走汇编路径。

---

## 4. 关键正确性不变式与高频踩坑雷达

以下约束适用于现有 Pass 和后续版本。

1. **入口块 `b0` 不允许有前驱或 `Phi`**。
   - [isel.cpp](../src/codegen/isel.cpp) 在入口接收参数，[emit.cpp](../src/codegen/emit.cpp) 省略首块标签。任何基本块改写都必须保留唯一的函数入口，内联时要把被调方入口映射为普通块，并把局部栈槽并入调用方。
   - O9 延迟建帧时，只有进入递归路径的控制流可以经过新序言。回边不得重复建帧，提前返回路径不得执行已建帧路径的恢复序列。
2. **Out-of-SSA 关键边（Critical Edge）、Lost-Copy 与 Swap-Cycle**：
   - 若边 $P \to S$ 中 $P$ 有多个后继且 $S$ 有多个前驱，直接把 `Phi` 拷贝插入 $P$ 末尾会在另一条分支上误写；同时 `isel.cpp` 的 `ICmp + CondBr` 融合也会被 `P` 末尾插入的拷贝打断。**标准解法：在 Out-of-SSA 前统一分裂所有含 `Phi` 后继的关键边**（在边中间插入只含 `Br S` 的跳板块），之后所有拷贝都安全落入唯一前驱的末尾。
   - **Lost-Copy / Swap-Cycle**：同一块中多条 `Phi` 在同一条前驱边上的赋值语义是**并行同时读取**，不能按顺序覆盖！如 `loop-state-merges` 的 `a..h` 八路轮换与 `b <-> f` 互换，必须基于**拷贝图拓扑排序 + 引入新虚拟寄存器打破环**来消解并行拷贝。
3. **`rx.rt.equal.*` 内联时机与多轮 `mem2reg`**：
   如第 2 节实测所示，未内联 `rx.rt.equal.*` 前，大量局部标量因取地址传参无法被 `mem2reg` 提升。必须在“早期轻量清理 → 内联 `rx.rt.equal.*` → 死代码清理 → 再次 `mem2reg`”的顺序下协同工作。
4. **函数内联的预算控制与递归防护**：
   - 严禁直接内联自递归或递归环内的自身调用；
   - 针对 `large-control-flow`（96 个 `step_*` 函数、每函数 12 次菱形分支）与多调用站点，设置基于“指令数 + 基本块数 + 调用方总规模上限”的内联预算（且对仅单次调用的小函数放宽限制），防止汇编体积膨胀触发大量分支跳板或超时。
5. **别名分析必须宁保守勿激进**：
   以 `floyd-warshall` 的内层 `d[i*n+k] + d[k*n+j] < d[i*n+j]` 为例：当 `j == k` 或 `i == k` 时，不同索引表达式指向同一块堆内存！因此**不得在存在潜在写入的循环内盲目外提或跨写入复用堆数组元素的 Load**。只对**可严格证明互不别名**的对象（例如栈上 `Alloca` 的 `%rx.vec` 元数据头字段 `len`/`cap`/`data` 在无可变调用或仅对堆缓冲区 `data[idx]` 写入的循环内）做 Memory LICM。
6. **有符号除模与边界值陷阱**：
   - RV32 `div`/`rem` 向零取整，而算术右移 `srai` 向 $-\infty$ 取整！对有符号 `n / 2^k` 在 `n < 0` 时必须加偏置 `(1 << k) - 1`（经典无分支技巧：`srai t, n, 31; srli t, t, 32-k; add n, n, t; srai q, n, k`）；`srem` 余数可利用 `n - q * d` 或对应掩码+修正得到，且余数符号必须与被除数一致。
   - 必须覆盖特例：`d == 1`、`d == -1`（注意 `INT32_MIN`）、`d == 2^k`、`d == -2^k`、`d == 0`（不优化保留 `div`/`rem` 触发 REIMU `DivideByZero` 行为），以及 Granlund-Montgomery 无符号 `nc` 溢出（需使用 `add` + 修正或 `mulhu` 65 位变体 `q = (t + ((n - t) >> 1)) >> (sh - 1)`）。
7. **REIMU 移位指令 `& 31` 保护**：
   任何 `InstCombine` / `SCCP` 化简都不得删去移位右操作数的 `& 31`，除非能静态证明该右操作数恒位于 `[0, 31]`。
8. **跨平台（macOS Clang vs OJ Linux GCC）与确定性**：
   严禁依赖指针地址排序、未初始化内存或 `std::unordered_map` 遍历顺序决定优化顺序或生成 `%vN` 编号；所有工作表与图遍历均使用确定的 `BlockId` / `uint32_t` 索引容器，并在 `-std=c++20 -Wall -Wextra -Wpedantic -Wimplicit-fallthrough` 下保持 0 警告。
9. **投机计算需要逐条证明安全**。O8 将菱形两臂的指令移到条件分支前，原本跳过的表达式也会被执行。只接受 §5.3 的纯运算白名单。短路表达式中的访存、调用或除零风险都必须留在原控制流内。
10. **指令位置必须与定义表同步**。`splitIndexedGepOffset` 拆分 `GEP` 会改变同块后续指令的下标。遍历后继前须扩容并重建改写块的 `def_site`，否则可能把仍然类型合法的地址换成另一个数组元素。§5.2 给出能区分两者的运行用例。

---

## 5. 分阶段实施路线图（O1–O10）

O1–O6 沿用历史记录。**O7 先把几何平均推过 1.00，O8 减少热循环中的分支和拷贝，O9 解决跨函数重复访存，O10 再评估 1.20 的可行性。** O7–O9 的数字来自独立副本上的累计实验，合入版本需要按 §6.1 复测。

| 里程碑 | 核心内容 | 覆盖目标 / 定位 | 预期 / 实测主导收益 |
| --- | --- | --- | --- |
| **O1** | SSA 基础设施（`Opcode::Phi`、LLVM 校验、Out-of-SSA 并行拷贝消解、DomTree & `mem2reg`） | 基础设施（前置） | 消除未逃逸标量栈槽读写，`loop-state-merges` / `integer-mixing` / `live-state-calls` 首轮暴降 |
| **O2** | 基础标量优化闭环（`SimplifyCFG`、`SCCP`、`DCE`/`ADCE`、`InstCombine`） | **#3 死代码消除**、**#4 常量传播** | 清理不可达块/死变量/常量分支与冗余位掩码，缩短代码并减少条件跳转 |
| **O3** | 过程间与结构优化（`Inline`、小 `memmove` 展开 & `SROA`、多轮 `mem2reg` 收敛） | **#2 函数内联** | 解锁 `rx.rt.equal.*` 逃逸变量、消灭 `State`/`Vec` 小 `memmove` 拷贝并将 `Vec.data` 升进寄存器 |
| **O4** | 中端冗余消除与循环不变外提（`GVN` 支配树 `CSE`、`LoopInfo` 自然循环检测、纯指令 `LICM`） | 性能与 O5 前置（提供循环深度） | 消除 `scalar-optimization` 重复计算与矩阵/图/模板循环内 `i*n`、`k*n`、`from*8`、`bias*9+17` |
| **O5** | 面向排名的后端核心提速（循环深度加权 LinearScan、`IncomingArg` 槽复用、块内 `t0`/`t1` 缓存、访存基址偏移折叠、廉价常数乘、`ICmp` 窥孔） | **#1 寄存器分配（升级）** | 扭转 `matrix-multiply` / `floyd-warshall` 栈溢出、砍半 `live-state-calls` 栈参读写，几何平均跃升至 **`0.9542`**（`15.797B`） |
| **O6（已完成）** | 除法与模数优化（`±2^k` 移位/掩码 + 非 2 的幂 Granlund-Montgomery `mulh`/`mulhu` 魔数乘法，覆盖全符号与 `d == 0` 边界） | **#5 除法模数优化**（核心验收项） | 常量 `div`/`rem` 清零，`jacobi-stencil` 反超 Rust（总周期 `15.704B`，几何平均 **`0.9572`**，6/13 反超 Rust） |
| **O7（00–03）** | 修复 GEP 定义位置，提前写入栈参数，块内访存转发，反转分支 | 起点已含块布局和 00，待补回归并接入 01–03 | 原型 **1.0019**，7/13 达到 Rust 基线 |
| **O8（04–07）** | 小菱形无分支化，循环常量外提，局部拷贝合并，复制回边测试 | 逐项验证寄存器压力和控制流 | 累计原型 **1.0842**，9/13 达标 |
| **O9（08–09）** | 直接传递只读指针字段，递归叶子延迟建帧 | 分别审查别名证明和调用约定 | 累计原型 **1.1587**，10/13 达标 |
| **O10（待实验）** | 有限循环展开、合流边简化与全量验收 | 从 O9 合入版重新测量，逐项决定是否保留 | **1.20** 为探索目标，尚无实测结果 |

### 5.1 O1–O6 实施记录

- **O1：SSA 基础设施（最小正确性骨架）**
  1. 在 [ir.hpp](../include/ir/ir.hpp) 添加 `Opcode::Phi`，在 [printer.cpp](../src/ir/printer.cpp) 支持打印标准 LLVM `phi`，并用手工构造带 `Phi` 的微型 IR 通过 Clang 22 编译与 REIMU 运行验证。
  2. 校验 SSA 单定义、支配性、`Phi` 与 CFG 的一致性及 `b0` 无入边，使用 Clang 的 LLVM IR 校验路径。
  3. 在 [isel.cpp](../src/codegen/isel.cpp) 中实现 Out-of-SSA，分裂关键边并通过拓扑排序和临时寄存器消解并行拷贝，重点验证轮换和交换环。
  4. 实现 `CFG` + `DomTree` + `Dominance Frontier`（`src/opt/cfg.cpp`）与标准 **`mem2reg`**（`src/opt/mem2reg.cpp`：识别非逃逸且只存标量 `I1`/`I8`/`I32`/`Ptr` 的 `Alloca` 并通过迭代支配边界插入 `Phi`、重命名消解 `Load`/`Store`）。用 `STAGE=ir`（Clang 22）和 `STAGE=codegen`/`optimization` 双预言机验收！

- **O2：基础标量优化闭环（必选 #3 DCE + #4 常量传播）**
  1. **`SimplifyCFG`**：删除不可达基本块、合并空直通链（仅单一前驱且非 `b0`）、化简同目标 `CondBr` 与常条件 `CondBr`、删除退化单输入 `Phi`。
  2. **`SCCP`（稀疏条件常量传播）**：基于 SSA 工作表 + CFG 边可达格（`Top / Constant / Overdefined`），支持算术/位/移位/10 种 `ICmp`/`ZExt`/`Trunc`/`Phi`/`CondBr` 联合推理。
  3. **`DCE / ADCE`**：先实现基于 SSA Use-Def 链的 `DCE`，再升级为基于反向支配边界（Post-DomTree）的激进死代码消除（`ADCE`），清理无用的循环条件分支（如 `scalar-optimization` 中的死分支与无副作用死循环）及无用 `Alloca` / 纯函数死调用。
  4. **`InstCombine`（代数化简与窥孔）**：`x + 0`、`x * 1`、`x * 0`、`x & 0`、`x ^ x`、`Trunc(ZExt(x))`、同位宽冗余转换与常见比较布尔化简（严格保留移位 `& 31` 不变式）。

- **O3：过程间与结构优化（必选 #2 内联 + SROA，已收官）**
  1. **小 `memmove` 展开与标量替换（`SROA`）**：识别未被真实逃逸（仅被固定字节偏移 `GEP` + `Load`/`Store` 及小规模定长 `memmove` 使用）的局部聚合 `Alloca`（如 `State {x,y,z,flag}`、`%rx.vec` 头或局部 `rx.rt.equal` 临时槽），将其拆分为独立标量 `Alloca` 并展开 1/4 字节 `memmove`，随后立刻交由 `mem2reg` 全部升为寄存器！
  2. **函数内联（`Inline`）**：
     - 优先无条件内联极小叶子/包装函数（如 `rx.rt.equal.*`、`next`、`mix`、`update` 等符合预算的函数），克隆基本块与 SSA 值映射（处理 `Phi` 目标块重定向），将被调方 `allocas` 合并到调用方 `Function::allocas`，将 `Ret` 改写为到续接块的 `Br`（或 `Phi` 汇合）。
     - 对多出口或大规模函数实施“指令/块数增量阈值 + 调用总规模上限”，保护 `large-control-flow` 不膨胀。
  3. **多轮收敛管线**：已形成 **`mem2reg → O2 (SCCP/InstCombine/SimplifyCFG/DCE) → DFE → Inline / SROA`** 外层迭代收敛闭环，O3 在当前节点收官。

- **O4：中端冗余消除与循环不变外提（`GVN` + `LoopInfo` + 纯指令 `LICM`）**
  1. **`GVN`（支配树前序 `CSE`）**：在支配树前序遍历上对纯算术、比较、`GEP`、转换表达式做规范化哈希消除（如 `scalar-optimization` 中的 `s.x * 3 + s.y * 5`、`floyd-warshall` 中的重复下标地址计算）。
  2. **自然循环检测（`LoopInfo`）与纯指令 `LICM`**：基于支配关系识别回边、自然循环体与循环嵌套深度，为循环插入安全预备头（`Preheader`，严守 `b0` 不可作为跳转/回边目标的约束），外提无副作用且操作数在循环外定义的纯算术/比较/`GEP` 指令（如 `i * n`、`k * n`、`bias * 9 + 17`、`from * 8` 等）。
  3. **关于 Memory LICM 的务实取舍**：O3 `Inline + SROA` 已将 7 道核心题的 `%rx.vec` 与扁平结构体彻底拆净（`struct_allocas = 0`, `fixed_memmove = 0`），`Vec.data` 已直接进入 SSA 寄存器，因此 O4 无需先引入复杂的别名分析 Memory LICM；如后续抽检仍有未拆结构体的只读元数据头加载，再按保守别名边界补充。

- **O5：面向排名的后端核心提速（已收官）**
  1. **寄存器分配升级（`src/codegen/regalloc.cpp`）**：
     - **循环深度加权 LinearScan**：在 MIR CFG 上构建 `preds` + `rpo` + `computeBlockDepth`，优先保住内层热循环高频变量，宁可溢出外层冷路径 `len`/`cap`；
     - **`IncomingArg` 栈槽直接复用**：第 9–33 个栈参数若溢出且 `def_count == 1`，直接复用调用方传入栈槽，避免入口 `LoadFrame` 后再多写一次 `SpillSlot`；
     - **块内 2-way LRU `t0`/`t1` 溢出加载缓存**：在 `rewriteFunction` 内复用同一基本块内重复引用的溢出槽加载结果，消除展开常数乘等场景的重复 64 周期 `lw (sp)`。
  2. **短平快后端收益项（`isel` / `InstCombine`）**：
     - **访存基址+常量偏移折叠**：`InstCombine` 处理单索引零偏移 `GEP` 与索引偏移拆分（`splitIndexedGepOffset`），`isel.cpp`（`collectFoldedGeps` + `resolveMemAddr`）将纯常量偏移 `GEP` 链直接折叠进 `Lw`/`Lbu`/`Sw`/`Sb` 与 `LoadFrame`/`StoreFrame`；
     - **廉价常数乘法强度削弱**：`tryLowerConstMul` 覆盖 `0`/`1`/`-1`/`±2^k`/`-(2^k-1)`/`(2^k±1)<<m`/`-(2^k+1)`/`popcount==3`；
     - **`ICmp` 零值/`imm12` 窥孔**：`lowerIcmp` 使用 `Seqz`/`Snez`/`Xori`/`Slti`/`Sltiu` 缩短比较序列。
  3. **实测收官结果**：`15.797B`（`15,797,253,144` 周期），相对 O4 降 `4.292B`（`-21.36%`），**总周期首次反超 `Rust min`（`15.958B`）**，几何平均 **`0.9542`**（5/13 题反超 Rust）。

- **O6：除法与模数优化（已收官）**
  1. **三层常量除模降级**：
     - 在 `mir.hpp`/`mir.cpp`/`emit.cpp` 补齐 `Mulh`/`Mulhu`，在 `isel.cpp` 实现 `lowerConstDivRem` 并通过 `emitConstMulOrFallback` 复用 `tryLowerConstMul`：
       - **特例与边界**：`d == 0` 保留原指令、`1`、`-1`、无符号 `d >= 2^31 + 1` 无分支快捷路径；
       - **`±2^k`**：无符号 `k >= 12` 用 `slli + srli` 避开 `Andi` 12 位限制；有符号向零偏置且无符号取 `|d|` 防 `INT32_MIN` 溢出 UB；
       - **一般非 2 的幂 Granlund-Montgomery 魔数乘法**：含无符号 33 位溢出无进位变体与有符号 `M >= 2^31` 修正。
  2. **实测验证与收官结果**：
     - 通过 10,604 个非 2 次幂除数代数校验与 11,040 次 REIMU 全边界 32 位实测（`d == 0` 保留、100% 比特精确，13 道优化题常量 `div`/`divu`/`rem`/`remu` 清零）；
     - 总周期降至 **`15.704B`**（`15,703,684,672`，较 O5 `-93.57M`），`jacobi-stencil` 降 `-72.28M`（`-3.40%`）新反超 Rust（6/13 反超），几何平均提升至 **`0.9572`**。

### 5.2 O7 · 修复下标错编译，先让几何平均超过 1.00

O6 提交 `b2b48a3` 的几何平均为 0.9572。加入工作区的 `optimizeBlockLayout` 后，得分升至 **0.9632**。这是 O7 的比较起点。工作区已包含步骤 00 的修复，复跑 39 组官方输入的周期与修复前逐项相同。

#### 00 · 把跨块 GEP 错编译纳入回归

[InstCombine](../src/opt/instcombine.cpp) 的 `splitIndexedGepOffset` 会把一条带偏移的地址计算拆成两条。前驱块替换指令数组后，要按 `fn.next_value` 扩容并重建该块所有结果的 `def_site`。旧下标可能让后继把 `i + 3` 当成 `i + 2`，LLVM 类型检查无法识别这种错误。

该用例已在工作区通过 IR 和直接汇编共 6 次运行检查，下一步将其放入 `tests/custom/opt/` 并按 `codegen` 类型登记。令 `v = [10, 20, 30, 40, 50]`，依次计算 `a = v[i+1]`、`b = i+2`、`c = i+3`，在 `i < 2` 时先输出 `v[c]`，最后输出 `a`、`b`。输入 0、1、2 的预期输出依次为 `40 20 2`、`50 30 3`、`40 4`，各数单独占一行。旧实现对输入 0 首行输出 30。

#### 01–03 · 分开测量，再合并验证

| 步骤 | 改动与适用条件 | 相对 O7 起点单独启用的效果 | 单项几何平均 |
| --- | --- | --- | ---: |
| **01 提前写入栈参数** | 在 [codegen.cpp](../src/codegen/codegen.cpp) 中，指令选择后、寄存器分配前，将第 9 个及后续实参的 `StoreFrame` 移到源虚拟寄存器在同块的最后一次定义后。只移动本次调用独占的 `OutgoingArg` 槽写入，不跨调用、控制流边或同槽访问。保持实参求值顺序和 ABI | `live-state-calls` 的 33 个实参中有 25 个走栈，少 3,516,558 次访存，周期下降 25.28% | 0.9851 |
| **02 块内访存转发** | 在 [GVN](../src/opt/gvn.cpp) 的 `visitBlock` 内以规范化后的 SSA 地址和访存类型为键，复用 `Load → Load` 与 `Store → Load`。遇到 `Call` 清空表，遇到 `Store` 先清空再登记新值，离开基本块即丢弃 | `merge-sort` 与 `recursive-heap-tree` 合计减少 395.11M 周期 | 0.9720 |
| **03 反转分支** | 在 [块布局](../src/codegen/emit.cpp) 后把目标为下一块的条件分支取反，交换它与末尾 `J` 的目标。由 `emitFunction` 省略跳到下一块的 `J`，保留远分支松弛 | 13 题均改善，共减少 36.80M 周期 | 0.9709 |

**O7 验收时**，补测嵌套调用与连续两次多参数调用、可能别名的交错读写、调用改写内存、两种分支方向及远跳。确认 01 保持 `IncomingArg` 槽复用，02 不跨写操作复用旧值，03 保持有符号与无符号比较语义。三项合并后以 **1.0019** 为复测参考，单项得分增量不能直接相加。

### 5.3 O8 · 减少循环中的分支、常量装载与拷贝

从 O7 合并结果逐项叠加。`integer-mixing` 在 O7 起点只有 39 次访存，优化重点是每轮执行的条件加法、大常量和控制转移。

| 步骤 | 实现位置与限制 | 累计总周期 | 累计几何平均 |
| --- | --- | ---: | ---: |
| **04 小菱形无分支化** | [SimplifyCFG](../src/opt/simplify_cfg.cpp) 在普通 CFG 化简收敛后，匹配两臂各只有一个前驱、均无条件跳到同一汇合块的菱形。汇合块恰有两个前驱和 1–2 个 `Phi`，两臂合计最多 4 条简单运算 | 14,746,762,742 | 1.0395 |
| **05 循环常量外提** | 在 [LinearScan](../src/codegen/regalloc.cpp) 中，仅对无调用且具有唯一无条件预头的自然循环尝试外提。候选 `Li` 须有 1–3 条，每个目标虚拟寄存器在全函数中只能有一次定义。对副本重算活跃区间并试分配，加权溢出代价上升就回退 | 14,726,264,072 | 1.0510 |
| **06 合并局部拷贝** | 循环块内逆向扫描 `Mv dst, src`，两端都须为虚拟寄存器。仅在 `src` 于此死亡、同块能找到其定义、期间无 `dst` 读写时改写定义和中间使用。不跨调用或跳转，保留交换环所需的临时值，随后重算活跃性 | 14,643,219,465 | 1.0760 |
| **07 复制回边测试** | 在 [块布局](../src/codegen/emit.cpp) 后检查末尾无条件回跳。目标块必须恰好只有条件分支与 `J`，且其一个后继紧邻当前块。用这两条指令替换回跳，保留首次进入判断和边上已有的拷贝，再交给 03 | 14,601,873,502 | 1.0842 |

**步骤 04** 仅允许 `Add/Sub/And/Or/Xor/ICmp/ZExt/Trunc`，跳过访存、调用、移位、乘法和除模。对条件成立和不成立时分别取到的 `i32` 值 `x`、`y`，用 `mask = 0 - zext(cond)` 和 `y ^ ((x ^ y) & mask)` 表达选择。若为条件加法，化简成 `base + (delta & mask)`。`i1/i8` 只处理两值均可证为 0 或 1 且其中一侧为常量的布尔情形。

**O8 验收时**，覆盖短路布尔、零次循环、多出口、`Phi` 常量赋值、轮换及交换环。用未执行分支含除零或越界访问的用例检查投机计算。对比动态访存和跳转，排查因外提导致的溢出。原型将 `integer-mixing` 从 O7 起点的 169.54M 降到 115.51M 周期，`scalar-optimization` 从 88.01M 降到 59.41M。

### 5.4 O9 · 消除跨函数的重复访存

#### 08 · 直接传递只读指针字段

在 [opt.cpp](../src/opt/opt.cpp) 的内联和 SROA 都不再改写时尝试。以 `merge-sort` 为例，递归函数每轮都从容器头取 `data`。调用点可以先取一次指针，递归期间直接转发。改写须同时满足以下条件。

1. 函数为内部、非变参函数，只有一个非自递归调用点。每次自递归都在原参数位置原样转发。
2. 调用点实参来自局部结构体 `Alloca`。目标字段在调用前已确定初始化，结构体地址和字段地址均无其他逃逸。
3. 被调方对该参数只读取同一固定偏移的指针字段，或按上述规则递归传递。改写所有使用后重新进入模块迭代，让 SROA 和 `mem2reg` 清除多余栈槽。指针所指的元素仍可读写，仍须遵守别名规则。

原型使 `merge-sort` 从 2,996.52M 降至 1,915.25M 周期，少 16,922,448 次访存。累计 **13,520,606,724 周期，几何平均 1.1221**。补测字段被改写、地址逃逸、递归实参变化、多调用点，以及两个容器指向同一缓冲区的情况。

#### 09 · 递归叶子延迟建帧

在寄存器分配后的 [finalizeFrames](../src/codegen/frame.cpp) 中识别直接自递归函数。原型只处理无局部栈对象、无溢出槽、无栈参数且帧大小不超过 128 字节的函数。入口判断前不能有调用或依赖 `sp`、`ra` 的操作，且恰有一条分支能直接返回或移动返回值后返回。

- 用空闲的 `t0..t6` 暂存入口计算结果。早退路径直接返回，递归路径先保存 `ra` 和用到的 `s` 寄存器，再把暂存值放回目标寄存器。保证入口计算只执行一次，每条已建帧路径恰好恢复一次。
- 临时寄存器不足、序言可能覆盖暂存值或无法证明路径安全时，保留常规建帧。补测立即返回、深递归、多次递归调用及临时寄存器不足。含 33 个参数的 `live-state-calls` 应跳过这一步，其主要收益来自 01。

原型使 `recursive-heap-tree` 少 15,729,440 次访存，也改善了 `merge-sort`。累计 **12,363,297,322 周期，几何平均 1.1587**。合入前分别审查 08 的别名与逃逸条件、09 的调用约定和所有返回路径。

### 5.5 O10 · 验证剩余热点与封版

**1.20 是探索目标。** 按 O9 原型的逐题数据，若其他题不变，把落后 Rust 的三题都恰好提升到 1.00，几何平均仅为 **1.1737**。若只靠这三题且降幅相同，每题还需在 O9 基础上减少约 **14.1%** 的周期才够 1.20。已领先的题仍有同等权重，按实测几何平均增益决定取舍。

| 优先验证的程序 | O9 原型得分 | 待验证的通用变换 | 需要保留的行为与回退条件 |
| --- | ---: | --- | --- |
| `loop-state-merges` | 0.9436 | 有条件地展开可证明最多执行 3 次的内层循环，交给 SCCP 折叠 `turns` 比较 | 保留每轮提前退出、外层两条 `continue` 的不同 `Phi` 输入和轮换语义。检查新增溢出访存 |
| `graph-bfs` | 0.9739 | 先试固定 8 次的邻接遍历展开。另测把重复写 `-1` 的循环改成按字节填充 | 保持访问、入队顺序和读写依赖。跳过含扩容调用的建图循环。缺少别名证明时保留 `distance[from]` 的读操作。填充需证明字节模式、长度和零次路径安全 |
| `large-control-flow` | 0.9207 | 先消除合流边冗余 `mv` 和 `j`，再按指令代价评估含乘法和合法常量移位的两臂是否值得同时计算 | 96 个函数共有 1,152 个菱形。记录编译耗时、汇编大小、远分支和运行周期，避免代码膨胀抵消收益 |

以上实验独立评估。只按 IR/MIR 结构和代价触发，禁止按题名、输入或函数名特判。先用合入后的 O9 建立新基线，再分别比较单项和组合效果。未通过正确性验证或无稳定收益的变换保留原实现，封版时记录最终实测结果。

---

## 6. 双预言机验证体系与周期演进追踪

### 6.1 每步验收与计分

在仓库根目录运行 [scripts/bench_opt.py](../scripts/bench_opt.py)。它会调用 `make test STAGE=optimization` 并打印本次 JSON 报告路径。先保存起点，再在同一终端、同一 REIMU 配置下测量改动。

```sh
# 改动前，保存本次 Report 行指向的文件路径
before=$(python3 scripts/bench_opt.py -q) && printf '%s\n' "$before"
baseline=$(printf '%s\n' "$before" | awk '$1 == "Report" {print $NF}')

# 改动后，检查中后端编译警告及官方 IR、汇编两条路径
c++ -std=c++20 -Wall -Wextra -Wpedantic -Wimplicit-fallthrough -Iinclude -Iinclude/ir -Iinclude/opt -Iinclude/codegen -fsyntax-only src/opt/*.cpp src/codegen/*.cpp
make test FILTER=official:codegen
make -f tests/custom/oj/Makefile test STAGE=codegen FILTER=official:codegen

# 重新运行优化集并按题比较
python3 scripts/bench_opt.py -q --compare "$baseline"
```

- **先跑本步新增的正反例。** `tests/custom/opt/` 建好后用 `make test FILTER=custom:opt` 覆盖其 IR 与汇编路径。中端改动还应将优化集另走 `--stage ir`，经 Clang 编译后在 REIMU 运行并逐字节比对预期输出。仅用 `STAGE=ir FILTER=official:optimization` 无法选出这批测试。
- **固定 REIMU 配置**为 `--memory=256M --stack=1M`，关闭缓存和分支预测。复查已有报告时用 `python3 scripts/bench_opt.py --report "$candidate" --compare "$baseline"`，其中 `candidate` 为候选版 JSON 路径。脚本只检查 13 个题名是否齐全，另需按 [官方清单](../tests/official/optimization) 核对两份报告的 39 组输入无缺失、无重复，且总周期等于逐项之和。
- **脚本按题计分。** 每题先对 3 组输入的周期求和得到 `C_i`，再计算 `s_i = Rust_min_i × 10^9 / C_i`，其中 `Rust_min_i` 取 §6.2 中保留三位小数的 B 值。总分为 13 个 `s_i` 的等权几何平均，单题分数不封顶。汇总行的精确 Rust 总周期仅用于总量对照。
- **每步记录版本、编译配置、逐题周期和几何平均。** 对退化题检查 `.profile` 中的访存、分支和跳转次数，再对照生成的 IR 与汇编定位原因。保留原型数据，合入后另记正式成绩。

### 6.2 历史版本与 Rust 基线

下表保留 M3–O6 的历史数据，单位为十亿周期（B），保留三位小数。`Rust min` 为本地使用 `rustc 1.98.1 (48a229cea 2026-09-01)` 和 [crates/rx](../crates/rx/Cargo.toml) 基准桩，在 `opt-level = 1, 2, 3, s, z` 下逐题取通过且总周期最低的结果。

| 用例 / 指标 | `Rust min` | M3 `SpillAll` | M4 `LinearScan` | O1 (`mem2reg`) | O2 (基础标量) | O3 (`Inline`/`SROA`) | O4 (`GVN`/`LICM`) | O5 (RA/访存/乘优化) | O6 (除模) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `loop-state-merges` | 0.290 (`Oz`) | 59.426 | 15.246 | 8.668 | 6.823 | 0.365 | 0.365 | 0.361 | 0.361 |
| `jacobi-stencil` | 2.059 (`O3`) | 74.404 | 14.130 | 10.508 | 10.459 | 3.846 | 3.266 | 2.127 | 2.054 |
| `merge-sort` | 3.936 (`O3`) | 43.066 | 10.502 | 5.649 | 5.436 | 3.241 | 3.232 | 3.219 | 3.215 |
| `scalar-optimization` | 0.073 (`O3`) | 38.571 | 8.210 | 6.105 | 5.806 | 0.141 | 0.103 | 0.088 | 0.088 |
| `integer-mixing` | 0.116 (`O2`) | 32.381 | 7.251 | 1.090 | 1.057 | 0.170 | 0.170 | 0.170 | 0.170 |
| `graph-bfs` | 1.355 (`O3`) | 31.413 | 6.978 | 2.928 | 2.769 | 2.303 | 2.245 | 1.436 | 1.436 |
| `matrix-multiply` | 1.088 (`O2`) | 29.918 | 6.937 | 2.099 | 2.082 | 3.101 | 2.677 | 1.076 | 1.075 |
| `floyd-warshall` | 1.070 (`Os`) | 28.388 | 6.360 | 2.622 | 2.613 | 2.210 | 1.290 | 1.003 | 1.002 |
| `recursive-heap-tree` | 3.286 (`O2`) | 24.382 | 6.236 | 3.846 | 3.836 | 3.809 | 3.796 | 3.761 | 3.745 |
| `knapsack` | 1.081 (`O3`) | 24.715 | 5.815 | 2.007 | 1.999 | 1.061 | 1.054 | 1.054 | 1.054 |
| `prime-sieve` | 0.735 (`Os`) | 16.546 | 5.285 | 3.357 | 3.159 | 0.540 | 0.540 | 0.540 | 0.540 |
| `large-control-flow` | 0.044 (`Os`) | 8.394 | 1.646 | 0.869 | 0.863 | 0.049 | 0.049 | 0.049 | 0.049 |
| `live-state-calls` | 0.828 (`Os`) | 5.413 | 1.508 | 1.399 | 1.398 | 1.398 | 1.301 | 0.913 | 0.913 |
| **39 组 I/O 合计 (B)** | **15.958** | **417.016** | **96.104** | **51.146** | **48.300** | **22.232** | **20.089** | **15.797** | **15.704** |
| **相对 M4 提速** | 6.02× | 0.23× | **1.00×** | **1.88×** | **1.99×** | **4.32×** | **4.78×** | **6.08×** | **6.12×** |
| **对标 Rust 几何平均得分** | **1.0000** | **0.0243** | **0.1031** | **0.2115** | **0.2199** | **0.7091** | **0.7825** | **0.9542** | **0.9572** |

> 精确总周期留档（39 组 I/O 合计）：`Rust min` `15,957,650,487` ｜ M3 `417,015,830,630` ｜ M4 `96,104,224,531` ｜ O1 `51,145,921,125` ｜ O2 `48,299,840,169` ｜ O3 `22,232,408,751` ｜ O4 `20,089,238,545` ｜ O5 `15,797,253,144` ｜ O6 `15,703,684,672`。

### 6.3 O7 起点与 O7–O9 累计原型

起点为 §5.2 的工作区版本。三列原型依次累计到 03、07、09。逐题周期以百万（M）为单位，变化列用 O9 相对起点的精确周期计算，负值表示减少。最后一列用 Rust 基线周期除以 O9 原型周期。

| 用例 | O7 起点 | O7 原型 | O8 原型 | O9 原型 | 周期变化 | O9 得分 |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| `loop-state-merges` | 356.69 | 352.14 | 307.34 | 307.34 | -13.84% | 0.9436 |
| `jacobi-stencil` | 2,043.75 | 2,039.42 | 1,893.99 | 1,893.99 | -7.33% | 1.0871 |
| `merge-sort` | 3,211.94 | 3,015.60 | 2,996.52 | 1,764.63 | -45.06% | 2.2305 |
| `scalar-optimization` | 88.01 | 85.81 | 59.41 | 59.41 | -32.50% | 1.2288 |
| `integer-mixing` | 169.54 | 166.66 | 115.51 | 115.51 | -31.87% | 1.0043 |
| `graph-bfs` | 1,409.78 | 1,403.35 | 1,391.32 | 1,391.32 | -1.31% | 0.9739 |
| `matrix-multiply` | 1,058.31 | 1,058.14 | 1,039.27 | 1,039.27 | -1.80% | 1.0469 |
| `floyd-warshall` | 1,000.11 | 995.77 | 986.65 | 986.65 | -1.35% | 1.0845 |
| `recursive-heap-tree` | 3,745.23 | 3,540.68 | 3,534.32 | 2,527.63 | -32.51% | 1.3000 |
| `knapsack` | 1,054.09 | 1,052.22 | 1,041.58 | 1,041.58 | -1.19% | 1.0378 |
| `prime-sieve` | 538.64 | 535.76 | 521.35 | 521.35 | -3.21% | 1.4098 |
| `large-control-flow` | 49.13 | 47.79 | 47.79 | 47.79 | -2.73% | 0.9207 |
| `live-state-calls` | 892.51 | 666.83 | 666.83 | 666.83 | -25.29% | 1.2417 |
| **39 组总周期（精确值）** | 15,617,721,625 | 14,960,175,737 | 14,601,873,502 | 12,363,297,322 | -20.84% | — |
| **几何平均** | **0.9632** | **1.0019** | **1.0842** | **1.1587** | — | — |
| **达到 Rust 基线** | 6/13 | 7/13 | 9/13 | 10/13 | — | — |

**O9 完整原型**在独立副本中使用 macOS、Clang/LLVM 23 和本地 REIMU 验证。重建后 39 组周期逐项一致，全部低于起点。优化集两条路径各通过 39 组输入。官方 Codegen 的 60 个程序在两条路径上共通过 230 次运行检查，另有 197 组输入与起点输出一致。差分只能发现版本间的行为变化，GEP 等语义错误仍需独立期望值。本地实验未覆盖隐藏用例和 Linux GCC。

**正式版成绩待复测。** O7–O9 各步合入后按 §6.1 重新生成报告，记录提交号、39 组总周期、几何平均和达标题数。O10 以正式版 O9 为比较起点。

---

## 7. Code Review 重点问答准备与阶段检查清单

### 7.1 第 16 周 Code Review 高频设计问题

1. **为什么单做一遍 `mem2reg` 无法消除 `loop-state-merges` 或 `jacobi-stencil` 中的循环计数器 `i`/`j` 栈槽？**（解释 `rx.rt.equal.*` 取地址逃逸与“内联比较函数 → 二次 `mem2reg`”的协同依赖）
2. **为什么 Out-of-SSA 前必须分裂关键边（Critical Edge），且拷贝序列不能按指令顺序直接生成？**（解释 Lost-Copy、Swap-Cycle 与 `ICmp + CondBr` 融合冲突）
3. **为什么 `b0` 在整个优化管线中都不允许成为跳转目标或拥有 `Phi`？**（联系 `frame.cpp` 序言插入、`emit.cpp` 无 `b0` 标签与 `isel.cpp` 入口参数接收）
4. **SCCP 相比“简单常量折叠 + 不可达块删除”强在哪里？**（解释格值 `Top -> Const -> Overdefined` 如何穿过循环 `Phi` 证明不变量与死边）
5. **在 REIMU 上做有符号除法/取余强度削弱时，为什么 `n / 2^k` 不能直接 `srai`？Granlund-Montgomery 魔数乘法中为什么无符号有时需要 65 位进位处理？**
6. **为什么在 `floyd-warshall` 内层循环中可以外提 `d.data` 指针，却不能盲目复用跨越 `d[i*n+j] = ...` 写操作的 `d[i*n+k]`？**
7. **为什么 01 必须限制在两次调用之间，05 要试分配，06 需要证明源值在拷贝处死亡？** 如何用动态访存次数排查寄存器压力回归？
8. **08 如何证明容器头的指针字段不变？** 为什么这项证明仍允许对底层数组元素写入，却不能直接推断两个数组互不别名？
9. **09 如何保证叶子返回不更改调用者的被保存寄存器？** 解释递归路径的建帧、寄存器恢复与回退条件。

### 7.2 阶段总验收清单

- [x] `include/ir/ir.hpp` 与 `src/ir/printer.cpp` 完整支持 `Opcode::Phi`，且优化后输出 100% 通过 Clang 编译。
- [x] 使用 Clang LLVM IR Verifier 替代手写 `verify.cpp`，对 O1 全量中间态零报错。
- [x] Out-of-SSA（关键边分裂 + 并行拷贝消解）与 `mem2reg` 正确落地（O1）。
- [x] 必选 #3 死代码消除与 #4 常量传播（SCCP）通过单测与全量回归（O2）。
- [x] 必选 #2 函数内联（含 `rx.rt.equal.*` 与膨胀控制）与 `SROA`（小 `memmove` 展开 + 扁平结构体拆槽）落地并触发多轮 `mem2reg`/O2 收敛（O3）。
- [x] `GVN`（支配树前序 `CSE`）与自然循环检测（`LoopInfo`）+ 纯指令 `LICM` 落地（O4）。
- [x] 必选 #1 寄存器分配升级（循环深度加权、`IncomingArg` 栈槽复用、块内 `t0`/`t1` 缓存）与后端访存偏移折叠、廉价常数乘、`ICmp` 窥孔落地（O5）。
- [x] 除法模数优化（`±2^k` + `mulh`/`mulhu` 魔数乘法，覆盖全符号、`d == 0` 与 11,040 次全边界实测）落地（O6）。
- [ ] **O7** 固化 00 的 3 组 GEP 回归，分别验证 01 栈参数调度、02 块内转发、03 分支反转，合并后复测几何平均是否超过 1.00。
- [ ] **O8** 逐项验证 04–07，覆盖短路求值、溢出回退、并行拷贝环和零次循环，记录 4 份累计结果。
- [ ] **O9** 分别通过 08 的别名和逃逸反例、09 的 ABI 与递归返回测试。干净重建后复测并与 §6.3 的原型对照。
- [ ] **O10** 逐项报告有限展开和合流边简化的收益与代价，记录采用或放弃的理由、最终得分与仍有退化的用例。
- [ ] **封版** 通过 `scripts/test_ast.py`（700/700）、语义（239/239）、IR 和 Codegen（各 60/60，含 OJ Makefile 验证）、Optimization（13 题 / 39 组输入）及自建专项回归。分别检查 Clang 与 GCC 构建零警告。
