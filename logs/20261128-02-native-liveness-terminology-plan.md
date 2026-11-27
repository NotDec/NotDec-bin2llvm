# native：寄存器 Demand 术语改为活跃性（liveness）

## 用户原始 prompt

> 当前有个Demand分析。当前demand这个词使用的感觉还是有点奇怪。
> （附 到达定值/可用表达式/活跃变量/非常繁忙表达式 四格表）
> 比如基于常见的编译器中的静态分析算法的用词和逻辑上的相似性的话，有没有什么更好的名字？另外那些MayEntry等性质呢，有没有更好的名字？

> 按A改吧。
>
> 另外，包括日志里以前的错误用词也要改。当前时间非常紧迫，不要跑太多耗时的测试

## 结论

`Demand` 那一层就是经典四格表里的**活跃变量分析（反向 May）**的位级＋跨过程版本；
`MayEntry` 那组不是活跃性，是**到达定值（正向 May）**的效应摘要。按 A 方案统一：

| 旧 | 新 | 经典位置 |
| :-- | :-- | :-- |
| `Demand` / `RegisterDemand` / `runTopDownDemand` | `Liveness` / `RegisterLiveSet` / `runTopDownLiveness` | 活跃变量分析（反向 May） |
| `ExitDemand` / `EntryDemand` | `LiveOut` / `LiveIn` | live-out / live-in |
| `MayEntry` | `MayBeEntry` | 入口定值可能到达出口（¬must-def） |
| `MayNonEntry` | `MayBeDefined` | may-def |
| `ReadEntry` | `MayUseEntry` | 向上暴露使用（upward exposed use） |
| `demandFor` / `addDemand` / `eraseDemand` / `mergeDemand` | `liveBits` / `addLive` / `killLive` / `mergeLive` | 活跃集操作 |
| `valueDemand(s)` / `computeValueDemands` | `demandedBitsFor` / `computeDemandedBits` | demanded bits（LLVM `DemandedBits`） |
| `computePartialDemands` / `PartialDemandState` | `computeDemandedBitMap` / `DemandedBitsState` | 值层被观察位 |
| `PartialDemandCandidates` 等计数器 | `ZeroDemandedCandidates` 等 | store operand 零被观察位 |
| `demand 闭包` / `demandField` | 使用闭包（useful closure）/ `materializeField` | 接口裁剪 |

`Demand` 只保留在 `demanded bits`（值层）里，这是它唯一有标准含义的地方。

## 实现

- 代码：机械重命名（类型、字段、函数、局部变量、metadata 字段与 trace tag），
  `notdec.register.summary.read_entry` → `...may_use_entry`，`...demanded_returns` → `...live_returns`，
  `...zero_demand_operand` → `...zero_demanded_bits`，`NOTDEC_TRACE_DEMAND` → `NOTDEC_TRACE_LIVENESS`。
- 文件：`RegisterSummaryDemand.cpp` → `RegisterSummaryLiveness.cpp`（CMake 同步）。
- 文档：`Terms.md` 新增“寄存器活跃性”“效应事实”两节；`AGENTS.md` 术语规则同步；
  `Arch2.md`、`ARCHITECTURE.md`、`DEBUG.md`、`docs/analysis/*` 全部改写。
- 日志：历史 log 的正文与文件名里的旧用词一并改（`*-demand-*` → `*-liveness-*` / `*-bits-*`）。

## 验证

- 纯改名，无行为改动。
- `ninja` 全量编译通过；`native_register_summary_test`、`native_register_peephole_test`、
  `native_interface_closure_test`、`native_interface_materialize_test`、`native_register_audit_test`、
  `native_register_read_provenance_test` 通过。
- `native_register_core_test` / `native_register_stack_test` 仍有失败
  （`external clobber effect was not observed`、`stack adjustment push created an entry parameter`）。
  这两条落在 unknown clobber / stack-pad-slot 行为上；`NativeStackPadSlot.cpp` 本次一行未改
  （只改了头文件注释），失败与改名无关，未在本次处理。按用户要求未跑 Bench2 全量。
