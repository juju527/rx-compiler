# Optimization 阶段总体架构与实施路线图

本文规划 Rx 编译器（目标架构 RV32IM / ILP32，模拟器 REIMU，C++20）第 16 周 Optimization 阶段的整体架构、IR 扩展契约、关键正确性边界与分阶段里程碑路线图（O1–O6）。

> [!NOTE]
> **命名空间与目录约定**：沿用仓库既有代码命名（[ir.hpp](../include/ir/ir.hpp) 为 `rx::IR`，[codegen.hpp](../include/codegen/codegen.hpp) 为 `rx::Codegen`），中端优化层建议置于独立的 `rx::opt` 命名空间（`include/opt/`、`src/opt/`）。`rx::opt` 仅消费并原地改写 `rx::IR::Module`，不回读 AST / Semantic / ANTLR 对象；且始终维持 `rx::IR::writeLLVM` 产出可被 Clang 22 编译通过的合法 LLVM IR，以便作为差分测试预言机。

> [!IMPORTANT]
> **工程迭代纪律**：每完成一个小步，必须满足“全量回归 100% 全绿 + 对比真实 REIMU 周期收益”方可推进下一项优化；严禁在未校验正确性的情况下堆砌无实测收益的复杂 Pass。

---

## 1. 阶段目标、硬性约束与 REIMU 真实代价模型

### 1.1 评分权重与六个必选优化项

根据 [request.md](../request.md) 第 1、3 条，第 16 周占总评 **50%**（通过测试 **35%** + REIMU 性能排名 **15%**），以下 **6 个必选优化**不仅影响排名，也会作为专门的通过测试点出现：

| 必选优化项 | 验收/测试聚焦点 | 规划主要落点 |
| --- | --- | --- |
| **1. 寄存器分配** | 循环高频变量不溢出、跨调用保存代价、多参数/长活期压力 | `src/codegen/regalloc.cpp`（升级循环深度加权与 IRC 图着色） |
| **2. 函数内联** | 消去小函数/标量包装函数调用开销、解锁过程内 SSA/常量折叠，同时避免代码爆炸 | `src/opt/inline.cpp` |
| **3. 死代码消除 (DCE)** | 清理不可达块、无副作用死指令、死分支与仅写不读的死 `Alloca`/调用 | `src/opt/dce.cpp` + `src/opt/simplify_cfg.cpp` |
| **4. 常量传播 (SCCP)** | 跨基本块/穿过 `Phi` 的稀疏条件常量传播、常量分支裁剪与代数折叠 | `src/opt/sccp.cpp` + `src/opt/instcombine.cpp` |
| **5. 尾递归优化 (TRE)** | 深度尾递归（如十万级递归深度）在 1 MiB 栈下不溢出；互尾调用跳转 | `src/opt/tre.cpp`（IR 自尾递归转循环）+ 可选后端 `Tail` |
| **6. 除法模数优化** | 2 的幂次移位/掩码 + 非 2 的幂常量 Granlund-Montgomery 魔数乘法，覆盖正负/无符号边界 | `src/codegen/isel.cpp`（或专用降级 Pass）+ `mir/emit` |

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
- **尾调用伪指令（`tail`）**：[command.cpp](../vendor/REIMU/src/assembly/command.cpp)（L299）与 [relaxation.cpp](../vendor/REIMU/src/linker/relaxation.cpp)（L198）均完整支持 `tail symbol`（作为非自尾递归的互尾调用增强备选）。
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

### 3.1 总体编译与优化流水线

```text
Rx 源码 → AST → Semantic → rx::IR::lower
                                 │
                                 ▼
                       rx::IR::Module (含 Alloca)
                                 │
      ┌──────────────────────────┴──────────────────────────┐
      ▼ (若启用 --stage ir --opt 或 --stage optimization)    │ (若 --stage codegen / --no-opt)
rx::opt::optimize(IR::Module, OptOptions)                   │
  ├─ IR::verify (每个 Pass 后调试校验)                       │
  ├─ 阶段 A: SimplifyCFG → mem2reg → SCCP/InstCombine/DCE   │
  ├─ 阶段 B: Inline(含 rx.rt.equal) → 小memmove/SROA (TRE 后置至 O6) │
  ├─ 阶段 C: 二次 mem2reg → SimplifyCFG/SCCP/GVN/LICM/DCE   │
  └─ 输出合法 SSA IR（可交 Clang 22 跑黄金对照）             │
      └──────────────────────────┬──────────────────────────┘
                                 ▼
                  rx::Codegen::compile(IR::Module)
                    ├─ Out-of-SSA (关键边分裂 + Phi 并行拷贝消解)
                    ├─ isel.cpp (25 指令 + 常数除模展开 + 寻址折叠)
                    ├─ regalloc.cpp (SpillAll / LinearScan / IRC)
                    └─ frame.cpp & emit.cpp (机器窥孔 + 分支松弛)
                                 │
                                 ▼
                         RV32IM 汇编 → REIMU
```

### 3.2 模块与目录划分

建议按如下正交边界划分文件，保持 `rx::IR` 极简、优化逻辑全部收敛在 `rx::opt`、后端继续只消费 `rx::IR::Module`：

| 层级 | 建议路径 | 计划职责 |
| --- | --- | --- |
| **IR 扩展** | `include/ir/ir.hpp`, `src/ir/printer.cpp` | 在 `IR::Opcode` 增加 `Phi`；补全 `writeLLVM` 打印 `phi <ty> [ %v, %b ], ...` |
| **优化公开入口** | `include/opt/opt.hpp` | `OptLevel` / `OptOptions`（各 Pass 开关、内联阈值、是否开启自检）与 `optimize(IR::Module&, OptOptions)` |
| **分析基础设施** | `include/opt/analysis.hpp`, `src/opt/cfg.cpp` | `CFG`（前驱/后继/RPO）、`DomTree`（Cooper-Harvey-Kennedy 支配树与 DF）、`LoopInfo`（自然循环与深度）、基础 `AliasInfo` |
| **IR 校验器** | `include/opt/verify.hpp`, `src/opt/verify.cpp` | `verify(const IR::Module&)`：独立检查 SSA 单定义、支配性、`Phi` 合法性、CFG 闭合与类型匹配 |
| **中端优化 Pass** | `include/opt/passes.hpp`, `src/opt/*.cpp` | `mem2reg`、`simplify_cfg`、`sccp`、`dce`、`instcombine`、`inline`、`tre`、`sroa`、`gvn`、`licm` |
| **后端协同** | `include/codegen/mir.hpp`, `src/codegen/{mir,isel,regalloc,emit}.cpp` | 新增 `Mulh`/`Mulhu`（可选 `Tail`）；Out-of-SSA 降级；除模常量展开；访存折叠；加权寄存器分配与窥孔 |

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
- **硬性合法性不变式**（由 `rx::opt::verify` 强制断言）：
  1. `Phi` 只能连续出现在基本块指令列表最前端，绝不允许混杂在普通指令之后，且 **严禁出现在入口块 `b0`**（`b0` 入度恒为 0）。
  2. 对同一块内每条 `Phi`，其 `targets` 列表必须与当前块的真实 CFG 前驱集合一一对应（无遗漏、无多余、无重复来边；`CondBr c, B, B` 同目标分支须先规约为 `Br B`）。
  3. **未初始化局部槽默认值**：Rx 语义层保证读取前已初始化，但某些静态未走到路径在 `mem2reg` 重命名阶段可能遇到栈空情形，统一填入对应类型的零常量 `IR::constant(type, 0)`（不使用 `undef`/`poison`，以保持确定性并与 Clang 22 行为一致）。
  4. **支配性不变式**：所有指令的普通 `Register` 操作数必须由其定义点严格支配使用点；`Phi` 的第 `k` 个来边值若为 `Register`，其定义点必须支配前驱块 `targets[k]` 的末尾（允许定义于 `targets[k]` 自身内）。

### 3.4 CLI 接入与评测脚本对齐

通过核对 [scripts/test.py](../scripts/test.py)（L51–52, L314–328）与 [config.mk](../config.mk)（L17）：
- `test.py` 在执行 `STAGE=optimization` 时调用的是 `config.mk` 中的 **`CODEGEN`** 命令（目前为 `./.antlr/rx-compiler --stage codegen {source} -o {output}`）。
- 当前 [src/main.cpp](../src/main.cpp)（L37–38, L77–80）中 `--stage codegen` 和 `--stage optimization` 均直接走 `compileAndWriteAsm`。

建议采用平滑可控的接入方式：
1. **阶段默认行为分离（开发期）**：保持 `--stage codegen` 可通过 `--no-opt`（或暂不启用优化）作为未优化基线对照；`--stage optimization` 走 `rx::opt::optimize` 后接优化后端；同时为 `--stage ir` 支持 `--opt` 参数以直接向 Clang 22 输出优化后 `.ll` 做黄金验证。
2. **评测对齐（O1–O4 稳定后）**：当 `rx::opt::optimize` 通过全套 `official:codegen`（60 题）+ `official:optimization`（13 题）+ Clang 双预言机验证后，把 `--stage codegen`（或 `config.mk` 的 `CODEGEN` 命令）切换为默认开启优化流水线，并保留 `--no-opt` 与 `--regalloc=spill-all` 标志以便二分定位 Bug。

---

## 4. 关键正确性不变式与高频踩坑雷达

以下 8 条边界均已对照当前代码库实测核实，实施每个里程碑时须严格遵守：

1. **`b0` 永不可被跳转进入（最致命后端约束）**：
   [frame.cpp](../src/codegen/frame.cpp)（L129）仅在 `blocks[0]` 顶部插入函数序言，[emit.cpp](../src/codegen/emit.cpp)（L182）对 `i == 0` 不输出块标签，[isel.cpp](../src/codegen/isel.cpp)（L463）在 `b0` 顶部接收入口参数。因此：
   - 任何优化（`SimplifyCFG`、`TRE`、`Inline`）**严禁构造指向 `b0` 的跳转/分支/回边**；
   - `TRE` 必须创建或使用独立的循环头块 `b1`（`b0` 只负责一次性的参数接收与跳转到 `b1`）；
   - `Inline` 必须把被调方 `b0` 映射为调用方普通块，并将其 `allocas` 全部提升并入调用方 `Function::allocas`。
2. **Out-of-SSA 关键边（Critical Edge）、Lost-Copy 与 Swap-Cycle**：
   - 若边 $P \to S$ 中 $P$ 有多个后继且 $S$ 有多个前驱，直接把 `Phi` 拷贝插入 $P$ 末尾会在另一条分支上误写；同时 `isel.cpp` 的 `ICmp + CondBr` 融合也会被 `P` 末尾插入的拷贝打断。**标准解法：在 Out-of-SSA 前统一分裂所有含 `Phi` 后继的关键边**（在边中间插入只含 `Br S` 的跳板块），之后所有拷贝都安全落入唯一前驱的末尾。
   - **Lost-Copy / Swap-Cycle**：同一块中多条 `Phi` 在同一条前驱边上的赋值语义是**并行同时读取**，不能按顺序覆盖！如 `loop-state-merges` 的 `a..h` 八路轮换与 `b <-> f` 互换，必须基于**拷贝图拓扑排序 + 引入新虚拟寄存器打破环**来消解并行拷贝。
3. **`rx.rt.equal.*` 内联时机与多轮 `mem2reg`**：
   如第 2 节实测所示，未内联 `rx.rt.equal.*` 前，大量局部标量因取地址传参无法被 `mem2reg` 提升。必须在“早期轻量清理 → 内联 `rx.rt.equal.*` → 死代码清理 → 再次 `mem2reg`”的顺序下协同工作。
4. **函数内联的预算控制与递归防护**：
   - 严禁直接内联自递归或递归环内的自身调用（自尾递归交给 `TRE`）；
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

---

## 5. 分阶段实施里程碑路线图（O1–O6）

按**依赖前置关系**与**真实 REIMU 周期收益梯度**，划分为 6 个渐进里程碑。每个里程碑都可以独立编译、运行全套正确性回归并测量 REIMU 周期变化：

| 里程碑 | 核心内容 | 覆盖必选优化 | 预期主导收益 |
| --- | --- | --- | --- |
| **O1** | SSA 基础设施（`Opcode::Phi`、`IR::verify`、Out-of-SSA 并行拷贝消解、DomTree & `mem2reg`） | 基础设施（前置） | 消除未逃逸标量栈槽读写，`loop-state-merges` / `integer-mixing` / `live-state-calls` 首轮暴降 |
| **O2** | 基础标量优化闭环（`SimplifyCFG`、`SCCP`、`DCE`/`ADCE`、`InstCombine`） | **#3 死代码消除**、**#4 常量传播** | 清理不可达块/死变量/常量分支与冗余位掩码，缩短代码并减少条件跳转 |
| **O3** | 过程间与结构优化（`Inline`、小 `memmove` 展开 & `SROA`、多轮 `mem2reg` 收敛） | **#2 函数内联** | 解锁 `rx.rt.equal.*` 逃逸变量、消灭 `State`/`Vec` 小 `memmove` 拷贝并将 `Vec.data` 升进寄存器 |
| **O4** | 中端冗余消除与循环不变外提（`GVN` 支配树 `CSE`、`LoopInfo` 自然循环检测、纯指令 `LICM`） | 性能与 O5 前置（提供循环深度） | 消除 `scalar-optimization` 重复计算与矩阵/图/模板循环内 `i*n`、`k*n`、`from*8`、`bias*9+17`，直打前 5 道落后用例 |
| **O5** | 面向排名的后端核心提速（循环深度加权 RA + `IncomingArg` 槽复用 / 活跃空洞或 IRC、访存基址偏移折叠、廉价常数乘转移位加减） | **#1 寄存器分配（升级）** | 扭转 `matrix-multiply` / `floyd-warshall` 栈溢出、砍半 `live-state-calls` 栈参读写，单点最大化拉升 Rust 几何平均分 |
| **O6** | 独立必选验收收官（`±2^k` & 魔数除模优化、`TRE` 尾递归优化）、专项压力测试、消融实验、OJ 双链检查与封版 | **#6 除法模数优化**、**#5 尾递归优化** + 全 6 项汇总验收 | `div`/`rem` 20 → 1~16 周期、深度尾递归零栈增长、稳拿 6/6 必选通过测试分并双工具链 0 警告封版 |

> [!NOTE]
> **O4–O6 重排依据（面向 13 题等权 Rust 几何平均分）**：O3 收官后已达 **`0.7091`**，落后 Rust 最多的前 6 题（`matrix-multiply` **2.85×**、`floyd-warshall` **2.07×**、`scalar-optimization` **1.93×**、`jacobi-stencil` **1.87×**、`graph-bfs` **1.70×**、`live-state-calls` **1.69×**）瓶颈高度集中在“循环不变/重复纯计算 + 寄存器溢出 + 访存偏移/廉价常数乘”；而除法模数优化纯属后端独立降级、不影响中后端其他 Pass（反而在 `GVN` / `LICM` 之后更顺）。因此将 **O4** 聚焦中端 `GVN` + `LoopInfo` + 纯指令 `LICM`，**O5** 提前收割寄存器分配与短平快后端红利，**O6** 集中补齐 **#6 除模** 与 **#5 `TRE`** 两个正交必选验收项并封版。

### 各里程碑实施要点

- **O1：SSA 基础设施（最小正确性骨架）**
  1. 在 [ir.hpp](../include/ir/ir.hpp) 添加 `Opcode::Phi`，在 [printer.cpp](../src/ir/printer.cpp) 支持打印标准 LLVM `phi`，并用手工构造带 `Phi` 的微型 IR 通过 Clang 22 编译与 REIMU 运行验证。
  2. 实现 `rx::opt::verify`（`src/opt/verify.cpp`）：校验 SSA 单定义、支配性、`Phi` 与 CFG 一致性及 `b0` 无入边。
  3. 在 [isel.cpp](../src/codegen/isel.cpp) 前实现 **Out-of-SSA 降级**：关键边分裂 + 基于拓扑排序/临时寄存器破环的并行拷贝消解（暂放 `src/opt/out_of_ssa.cpp` 或独立模块给 `Codegen` 调用，同时保持 `IR::Module` 只读接口或先通过辅助结构转换）。先用含旋转/交换环的自建小测验过，再接入跑通全部 `codegen` + `optimization`。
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
  3. **多轮收敛管线与规划调整**：已形成 **`mem2reg → O2 (SCCP/InstCombine/SimplifyCFG/DCE) → DFE → Inline / SROA`** 外层迭代收敛闭环；因 13 个官方优化用例未测深层尾递归，**尾递归优化（`TRE`，必选 #5）已后置至 O6 统一补齐**，O3 在当前节点收官。

- **O4：中端冗余消除与循环不变外提（`GVN` + `LoopInfo` + 纯指令 `LICM`）**
  1. **`GVN`（支配树前序 `CSE`）**：在支配树前序遍历上对纯算术、比较、`GEP`、转换表达式做规范化哈希消除（如 `scalar-optimization` 中的 `s.x * 3 + s.y * 5`、`floyd-warshall` 中的重复下标地址计算）。
  2. **自然循环检测（`LoopInfo`）与纯指令 `LICM`**：基于支配关系识别回边、自然循环体与循环嵌套深度，为循环插入安全预备头（`Preheader`，严守 `b0` 不可作为跳转/回边目标的约束），外提无副作用且操作数在循环外定义的纯算术/比较/`GEP` 指令（如 `i * n`、`k * n`、`bias * 9 + 17`、`from * 8` 等）。
  3. **关于 Memory LICM 的务实取舍**：O3 `Inline + SROA` 已将 7 道核心题的 `%rx.vec` 与扁平结构体彻底拆净（`struct_allocas = 0`, `fixed_memmove = 0`），`Vec.data` 已直接进入 SSA 寄存器，因此 O4 无需先引入复杂的别名分析 Memory LICM；如后续抽检仍有未拆结构体的只读元数据头加载，再按保守别名边界补充。

- **O5：面向排名的后端核心提速（必选 #1 寄存器分配升级 + 短平快机器优化）**
  1. **寄存器分配升级（`src/codegen/regalloc.cpp`，必选 #1）**：
     - **循环深度 + 使用频次加权溢出代价**：在 MIR CFG 上复用自然循环识别思路计算循环嵌套深度，优先保住内层热循环的 `n`、`a.data`/`b.data`/`d.data`，宁可溢出外层冷路径 `len`/`cap`，直接收割 `matrix-multiply`（2.85×）、`floyd-warshall`（2.07×）、`graph-bfs`（1.70×）与 `jacobi-stencil`（1.87×）红利；
     - **`IncomingArg` 栈槽直接复用**：针对 `live-state-calls`（33 参数递归跨双调用，1.69×），第 9–33 个栈参数若溢出直接复用调用方传入栈槽，避免入口 `LoadFrame` 后再多写一次 `SpillSlot`（每次多烧一轮 64 周期读+写）；
     - **精确活跃空洞（Live Holes）或 IRC 图着色分配器**：进一步减少长活期伪冲突，并结合 `Phi` 拷贝消解与 `a0..a7` 提示减少 `Mv`。
  2. **短平快后端收益项（`isel` / MIR 窥孔）**：
     - **访存基址+常量偏移折叠**：将 `Addi ptr, off` + `Lw`/`Sw`/`Lbu`/`Sb` 折叠为 `Lw rd, off(ptr)`（重点打 `jacobi-stencil` 五点访存 `a[p - 1]`、`a[p + 1]`）；
     - **廉价常数乘法强度削弱**：将 `* 3` / `* 5` / `* 9` / `* 17` / `* 31` / `* 33` 替换为 `slli + add/sub`（1–2 周期替代 `li + mul` 5–6 周期，重点打 `scalar-optimization`、`live-state-calls`、`recursive-heap-tree`）；
     - （按实测收益取舍）内层循环归纳变量强度削弱与机器级窥孔 / 热回边 Fallthrough 布局。

- **O6：独立必选验收收官（必选 #6 除模 + 必选 #5 `TRE`）与封版**
  1. **除法与模数优化（必选 #6）**：
     - 在 `mir.hpp`/`mir.cpp`/`emit.cpp` 补齐 `Mulh`/`Mulhu`，在 `isel.cpp` 实现三层常量除模降级：
       - **特例与边界**：`d == 0` 保留原指令、`1`、`-1`、无符号 `d >= 2^31 + 1` 快捷路径；
       - **`±2^k`**：无符号 `k >= 12` 用 `slli + srli` 避开 `Andi` 12 位限制；有符号向零偏置且无符号取 `|d|` 防 `INT32_MIN` 溢出 UB；
       - **一般非 2 的幂 Granlund-Montgomery 魔数乘法**：含无符号 33 位溢出无进位变体与有符号 `M >= 2^31` 修正。
     - 使用覆盖 `INT32_MIN..INT32_MAX` 与关键除数边界（`-1`/`1`/`±2^k`/`±3`/`±5`/`±7`/`±100`/`±127`/`±997`/`±1000`/`±1009`/`2^31±1`/`UINT32_MAX`）的专项单测验证 100% 比特等价。
  2. **尾递归优化（`TRE`，必选 #5）**：
     - 在 IR 层扫描直接自尾递归调用点（`Call` 本函数后紧接 `Ret`，或仅经过纯参数透传/无副作用合并即 `Ret`；注意 Rx 含间接返回值 `%p0` 的聚合返回函数若共享/透传目标地址也可识别）：创建独立于 `b0` 的循环头块 `b1`（`b0` 仅初始化并 `Br b1`），将尾递归调用改写为通过 `b1` 入口 `Phi` 更新参数并 `Br b1`，彻底消除栈帧与函数调用开销。
     - （可选增强）针对**互尾递归**（`f` 尾调用 `g`、`g` 尾调用 `f`），在后端新增 `MOpcode::Tail`（恢复栈帧后 `tail g`）。
  3. **专项测试与封版验收**：
     - 编写覆盖全部 6 项必选优化的自定义测试集（放于 `tests/custom/opt/`），特别是极端深度尾递归（20w 层）、互尾递归、全边界常量除模、8 路旋转 `Phi`、含 `rx.rt.equal` 与大结构体嵌套数组切片。
     - 在 GCC（Linux OJ 环境 / `-Wall -Wextra -Wpedantic`）与本地 Clang 上 0 警告构建，对齐 [config.mk](../config.mk) 与 CI 工作流，完成全量回归并固化最终周期演进记录。

---

## 6. 双预言机验证体系与周期演进追踪

### 6.1 推荐日常验收命令流

每次完成一个小步，按从轻到重顺序验证：

```sh
# 1. 静态零警告检查（覆盖 src/opt 与 src/codegen）
c++ -std=c++20 -Wall -Wextra -Wpedantic -Wimplicit-fallthrough -Iinclude -Iinclude/ir -Iinclude/opt -Iinclude/codegen -fsyntax-only src/opt/*.cpp src/codegen/*.cpp

# 2. 黄金预言机验证：先确保优化后输出的 LLVM IR 能被 Clang 22 编过并在 REIMU 跑通
./.antlr/rx-compiler --stage ir --opt <case.rx> -o /tmp/opt.ll

# 3. Codegen 全量功能回归（60 个程序 / 115 组 I/O）与前端非退化回归
make test STAGE=codegen FILTER=official:codegen
make -f tests/custom/oj/Makefile test STAGE=codegen FILTER=official:codegen

# 4. 测量优化周期并输出 JSON 报告（target/tests/run-*/optimization-cycles.json）
make test STAGE=optimization
```

### 6.2 里程碑 REIMU 周期演进追踪表

下表实时记录每个里程碑在 `official:optimization`（13 题 / 39 组 I/O）上的实测周期数据（**统一单位：`B` = $10^9$ 周期，固定保留 3 位小数，精确到 `1M` 周期**，便于纵向小数点对齐对比）；`Rust min` 为本地使用 `rustc 1.98.1 (48a229cea 2026-09-01)` 配合仓库官方 [crates/rx](../crates/rx/Cargo.toml) 基准桩在 `opt-level = 1, 2, 3, s, z` 下逐题取通过且最低总周期的实测基线（与 OJ 计分规则一致）：

| 用例 / 指标 | `Rust min` | M3 `SpillAll` | M4 `LinearScan` | O1 (`mem2reg`) | O2 (基础标量) | O3 (`Inline`/`SROA`) | O4 (`GVN`/`LICM`) | O5 (RA/访存/乘优化) | O6 (除模/`TRE`) |
| --- | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: | ---: |
| `loop-state-merges` | 0.290 (`Oz`) | 59.426 | 15.246 | 8.668 | 6.823 | 0.365 | 0.365 | — | — |
| `jacobi-stencil` | 2.059 (`O3`) | 74.404 | 14.130 | 10.508 | 10.459 | 3.846 | 3.266 | — | — |
| `merge-sort` | 3.936 (`O3`) | 43.066 | 10.502 | 5.649 | 5.436 | 3.241 | 3.232 | — | — |
| `scalar-optimization` | 0.073 (`O3`) | 38.571 | 8.210 | 6.105 | 5.806 | 0.141 | 0.103 | — | — |
| `integer-mixing` | 0.116 (`O2`) | 32.381 | 7.251 | 1.090 | 1.057 | 0.170 | 0.170 | — | — |
| `graph-bfs` | 1.355 (`O3`) | 31.413 | 6.978 | 2.928 | 2.769 | 2.303 | 2.245 | — | — |
| `matrix-multiply` | 1.088 (`O2`) | 29.918 | 6.937 | 2.099 | 2.082 | 3.101 | 2.677 | — | — |
| `floyd-warshall` | 1.070 (`Os`) | 28.388 | 6.360 | 2.622 | 2.613 | 2.210 | 1.290 | — | — |
| `recursive-heap-tree` | 3.286 (`O2`) | 24.382 | 6.236 | 3.846 | 3.836 | 3.809 | 3.796 | — | — |
| `knapsack` | 1.081 (`O3`) | 24.715 | 5.815 | 2.007 | 1.999 | 1.061 | 1.054 | — | — |
| `prime-sieve` | 0.735 (`Os`) | 16.546 | 5.285 | 3.357 | 3.159 | 0.540 | 0.540 | — | — |
| `large-control-flow` | 0.044 (`Os`) | 8.394 | 1.646 | 0.869 | 0.863 | 0.049 | 0.049 | — | — |
| `live-state-calls` | 0.828 (`Os`) | 5.413 | 1.508 | 1.399 | 1.398 | 1.398 | 1.301 | — | — |
| **39 组 I/O 合计 (B)** | **15.958** | **417.016** | **96.104** | **51.146** | **48.300** | **22.232** | **20.089** | **待实测** | **待实测** |
| **相对 M4 提速** | 6.02× | 0.23× | **1.00×** | **1.88×** | **1.99×** | **4.32×** | **4.78×** | — | — |
| **对标 Rust 几何平均得分** | **1.0000** | **0.0243** | **0.1031** | **0.2115** | **0.2199** | **0.7091** | **0.7825** | — | — |

> 精确总周期留档（39 组 I/O 合计）：`Rust min` `15,957,650,487` ｜ M3 `417,015,830,630` ｜ M4 `96,104,224,531` ｜ O1 `51,145,921,125` ｜ O2 `48,299,840,169` ｜ O3 `22,232,408,751` ｜ O4 `20,089,238,545`。

---

## 7. Code Review 重点问答准备与阶段检查清单

### 7.1 第 16 周 Code Review 高频设计问题

1. **为什么单做一遍 `mem2reg` 无法消除 `loop-state-merges` 或 `jacobi-stencil` 中的循环计数器 `i`/`j` 栈槽？**（解释 `rx.rt.equal.*` 取地址逃逸与“内联比较函数 → 二次 `mem2reg`”的协同依赖）
2. **为什么 Out-of-SSA 前必须分裂关键边（Critical Edge），且拷贝序列不能按指令顺序直接生成？**（解释 Lost-Copy、Swap-Cycle 与 `ICmp + CondBr` 融合冲突）
3. **为什么 `b0` 在整个优化管线中都不允许成为跳转目标或拥有 `Phi`？**（联系 `frame.cpp` 序言插入、`emit.cpp` 无 `b0` 标签与 `isel.cpp` 入口参数接收）
4. **SCCP 相比“简单常量折叠 + 不可达块删除”强在哪里？**（解释格值 `Top -> Const -> Overdefined` 如何穿过循环 `Phi` 证明不变量与死边）
5. **在 REIMU 上做有符号除法/取余强度削弱时，为什么 `n / 2^k` 不能直接 `srai`？Granlund-Montgomery 魔数乘法中为什么无符号有时需要 65 位进位处理？**
6. **为什么在 `floyd-warshall` 内层循环中可以外提 `d.data` 指针，却不能盲目复用跨越 `d[i*n+j] = ...` 写操作的 `d[i*n+k]`？**
7. **IRC 图着色分配器与带有 `a0..a7` 固定干涉窗的线性扫描相比，在循环与 `Phi` 密集场景下优势何在？**

### 7.2 阶段总验收清单

- [x] `include/ir/ir.hpp` 与 `src/ir/printer.cpp` 完整支持 `Opcode::Phi`，且优化后输出 100% 通过 Clang 编译。
- [x] 使用 Clang LLVM IR Verifier 替代手写 `verify.cpp`，对 O1 全量中间态零报错。
- [x] Out-of-SSA（关键边分裂 + 并行拷贝消解）与 `mem2reg` 正确落地（O1）。
- [x] 必选 #3 死代码消除与 #4 常量传播（SCCP）通过单测与全量回归（O2）。
- [x] 必选 #2 函数内联（含 `rx.rt.equal.*` 与膨胀控制）与 `SROA`（小 `memmove` 展开 + 扁平结构体拆槽）落地并触发多轮 `mem2reg`/O2 收敛（O3）。
- [x] `GVN`（支配树前序 `CSE`）与自然循环检测（`LoopInfo`）+ 纯指令 `LICM` 落地（O4）。
- [ ] 必选 #1 寄存器分配升级（循环深度加权、`IncomingArg` 栈槽复用 / 活跃空洞或 IRC）与后端访存偏移折叠、廉价常数乘落地（O5）。
- [ ] 必选 #6 除法模数优化（`±2^k` + `mulh`/`mulhu` 魔数乘法，覆盖全符号与边界）与必选 #5 尾递归优化（`TRE`，十万级深度不爆栈）落地（O6）。
- [ ] 全部回归全绿：`scripts/test_ast.py`（700/700）、`STAGE=semantic`（239/239）、`STAGE=ir`（60/60）、`STAGE=codegen`（60/60，含 `oj/Makefile`）、`STAGE=optimization`（13/13）及自建优化专项测试，且 Clang/GCC 双工具链零警告（O6）。
