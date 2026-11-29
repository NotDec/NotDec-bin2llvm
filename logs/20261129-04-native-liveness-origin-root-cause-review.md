# LivenessOriginReports 复核：它报的"根源"是不是根源（hexx64，2026-11-29）

## 用户原始 prompt

> 阅读Arch2.md，认真理解当前代码架构。当前在hexx64.so上依然还有不少寄存器读没有消除掉，找一个具体的例子分析一下吧。当前经常会出现那种透传的情况，好像之前在某个Pass加入了逻辑 LivenessOriginReports 检测这种情况，并尝试找到根源并报出warning，看看那部分代码怎么样，是否正确检测出了问题的根源。找一些例子具体分析一下吧。注意不要在意归因算法本身的问题，不要找什么透传部分的问题，而是找那种根源问题，比如某个汇编特性没考虑到等导致的IR中有原始汇编中不重要或者不存在的寄存器读的语义。
>
> 先讨论，不要直接改。
> 当前有个setcc8位+and32位的问题，已经在修复了，看看其他的问题。

## 跑法与数据来源

1. 全量 hexx64（HEAD `88d219d`，15:39→15:49，含 stage 快照）：

   ```
   build/bin/notdec-native-llvm /sn640/NotDec-Exp/Bench2/hexx64.so --all-confirmed \
     --gtirb /tmp/hexx64/hexx64.gtirb --register-ssa-summary \
     --metrics-json /tmp/hexx-zext/full.metrics.json \
     --dump-stages /tmp/hexx-zext/snap --dump-stage-bitcode -o /tmp/hexx-zext/full.ll
   ```

2. 报告真正看到的 IR：`/tmp/hexx-zext/snap/002-register-elimination-before.bc` 单跑
   `--start-stage register-elimination`，用 `NOTDEC_DUMP_POST_NARROW` 取
   `applyPartialWidthNarrowing()` 之后、`computeLivenessOrigins()` 之前的模块
   （`/tmp/zext/post-narrow.ll`），并开 `NOTDEC_TRACE_LIVENESS=R9`。

3. 单指令复现（隔离 lifter）：`build/bin/notdec-sleigh-llvm <x86-64.sla> <hex> -p <dir>`。

4. 指标口径：`--metrics-json` 的 `register_reads`；最终 IR 按 `partial_read`/`load @REG`
   逐条分类（`summary_ssa.entry` / `range_entry` / `call_effect_read` / 其它）。

## 结论摘要

1. **报告的"传播图"是对的，"源头"不可信。** 它把 liveness 的 caller→callee 边、
   callee(MayUseEntry)→caller 反向边、SCC 完备性检查都算对了；但 `sources` 标的是
   "读在哪个函数"，不是"为什么会有这条读"，而且**时点在 IR 重写之前**。
   实测：报告 38 个 `sources` 里 **30 个在最终 IR 里已经一条该寄存器的读都没有**
   （例：`FUN_1a7130` 是 R9 头号源头、reach=1130，最终 IR 里 0 条 R9 读）。
2. **反过来，最终 IR 里真正残留入口读的函数被算成 pass_through。**
   `FUN_e4610` 最终 IR 入口读 `R8`/`R9`/`R10[8:32)`，它同时返回这三个槽；报告把它当
   pass_through（"有出边无 source"），而 warning 明确说"别追透传，先修源头"。
3. **`local_read` 把至少五类语义完全不同的读塌成一类**：入口无载体（缺形参）、
   中段位段、调用后 clobber（缺返回槽）、栈参 push、以及"写后读回/无人观察"的 lifter 产物。
   每类的修法不同（形参 / 策略 / 返回槽 / 栈绑定 / DCE）。Arch2 §10.3 记的"两类"仍偏少。
4. **"返回侧闭合形参"（Arch2 §8.3）在默认模式下从来没生效过**：
   `RegisterSignatureSlots.cpp:515` 的 `!MayUseEntry` 提前返回把
   `MayUseEntryMask=0 && ReturnEntryMask≠0` 全部挡掉，后面的
   `paramMask = MayUseEntryMask | ReturnEntryMask` 只可能给已有形参加位、不可能建形参。
   hexx64 上 **1,323 个"函数×寄存器"case** 卡在这里（R9 563 / R11 325 / R8 289 /
   RAX 48 / R10 48 / RDX 29 / RCX 18 / RSI 3），其中 **824 个 bit0 对齐**（只差这一个 gate），
   499 个中段。最终 IR 的 `entry`(349) + `range_entry`(345) 共 **694 条**读主要是这个来源。
5. **真正"汇编特性没建模"的读是存在的**（§3.1/3.2/3.5），但它们多数被宽度窄化和 range SSA
   吃掉了，所以**不体现为最终 IR 的残留读、只污染报告与中间分析**；最终 IR 的残留读主要是
   **边界载体缺失**（694 入口 + 410 调用后状态），不是汇编 idiom。

## 1 报告在算什么（代码走读）

时点：`RegisterSummaryCore.cpp:64-75`，第二遍 summary 里
`applyPartialWidthNarrowing()` **之后**、IR 重写之前；宽度窄化若改了 IR 会重跑双向活性定点，
然后 `computeLivenessOrigins()`。所以它看的是"窄化后、未 SSA 化"的原始 global 读写 IR。

图（`RegisterSummarySignature.cpp:805-848`）：

- `LivenessEdges[reg][caller] = {callee}`，只在 `caller 的 live ∩ callee.MayBeDefined ≠ 0`
  时记边（同文件 163-174，`applyCallLiveness`）；
- `CalleeMayUseEntry` 反向边 `callee → caller`（1052-1060），把"callee 入口要读"的需求
  传递回 caller。

逐函数后向走查（`runBlock`，890-999）：

| IR 构造 | 处理 |
|---|---|
| `notdec.partial_read @REG` | 记 `LocalRead`（890-901），跳过 DF、跳过只喂死帧槽的读 |
| `load @REG` | 记 `LocalRead`（990-998） |
| `partial_write` | 低 32 位写 → 全清；否则擦写入位（904-916） |
| 整寄存器 `store` | 全清（983-989） |
| 内部调用 | 先 `contributors.insert(origin of state ∩ callee.MayBeDefined)`，再擦 `~MayBeEntry`，再加 `CalleeMayUseEntry`（922-948） |
| 外部/间接调用 | 输入槽 → `ExternalArg`；clobber → 清（951-981） |
| return + 无 caller + ABI 输出寄存器 | `AbiRoot`（1011-1015） |

`contributors` **只在调用边和（needEntry 时的）函数入口采集**（1041-1062），所以
`source` 的语义是"这条读/入口需求能到达某条边界"；`pass_through` = 有出边但无 source
（1171-1174）；SCC 入度 0 且无 source → `unexplained_sources`（1180-1199）。
`warning` 在 1242-1250，文案是"先修 source，别追链"。

这个设计本身是自洽的——问题出在它默认了两件事：**(a) 读一定代表真实需求；
(b) 读发生的位置离根因足够近**。下面是用 hexx64 数据否证这两条。

## 2 报告的五个失真（都有数据）

### 2.1 时点在重写之前 → sources 大多是本 pass 自己会消掉的读

把报告 38 个 source 与最终 IR 对照：**30 个在最终 IR 里 0 条该寄存器的读**。

| 寄存器 | source | reach | 最终 IR 该寄存器读 |
|---|---|---:|---:|
| R9 | `FUN_1a7130` | 1130 | **0** |
| R9 | `FUN_84610` | 1129 | **0** |
| R9 | `FUN_e9a20` | 1129 | **0** |
| R9 | `FUN_eee80` | 1129 | **0** |
| R8/R11 | `FUN_334770` | 398/390 | **0** |
| R10 | `FUN_1d52d0` | 70 | **0** |
| R8 | `FUN_1d01c0` | 70 | 9 |

`FUN_1a7130` 的"R9 本地读"实例（`post-narrow.ll`，报告看到的就是这一份）：

```llvm
bb_1a760f:
  store i64 %unique_df00_8926, ptr @R9        ; 写 R9
  ... 只有 @CF/@ZF/@RSI 等别的全局 ...
  br i1 %.not2497, label %bb_1a7798, label %bb_1a7622
bb_1a7622:
  %R9 = load i64, ptr @R9                     ; 同块/跨块"写后读回"
  %unique_5000_8942 = add i64 %unique_4e80_8940, %R9
```

这是 memory 模型下的写回读，range SSA 必消（最终 IR 确实 0 条）。报告却把它当 R9 的
**头号源头**（reach 1130）。于是"先修 source"实际指向一段会被自己修掉的代码。

### 2.2 真正残留入口读的函数被算成 pass_through

`FUN_e4610`（最终 IR）：

```llvm
define internal { i64, i64, i64, i24 } @FUN_e4610(i64 %0, i64 %1, i32 %2, i32 %3)
; params = RDI, RSI, RDX[0:32), RCX[0:32)
; returns = RAX(i64), R8(i64), R9(i64), R10[8:32)(i24)
entry:
  %4 = partial_read.i64.i24(@R10, 8)   ; range_entry
  %5 = load i64, ptr @R9               ; entry
  %6 = load i64, ptr @R8               ; entry
```

它的三个返回槽（R8/R9/R10[8:32)）在某些路径上就是入口值，按 Arch2 §8.3 应当由形参承载，
实际没有形参 → 只能入口寄存器读。`NOTDEC_TRACE_LIVENESS` / metadata 也证实：
`R8/R9: may_use_entry_mask=0x, return_entry_mask=0xFFFF...`，`R10: 0xFFFFFF00`。
报告里 `FUN_e4610` **既不在 sources 也不在（可见的）pass_through 例子里**，它是被计数的
pass_through 之一——而 warning 的语义正是"这些透传不用管"。

### 2.3 `local_read` 塌掉了五类读

| 类 | 判据（最终 IR 标记） | 正确修法 |
|---|---|---|
| 入口无载体 | `summary_ssa.entry` / `range_entry` | 建形参（§3.4） |
| 中段位段 | `range_entry` 且 off≠0 | 中段策略（Arch2 §10.3） |
| 调用后状态 | `call_effect_read` | 建返回槽 / 处理 clobber |
| 栈参 push | `store` 到 alloca 后无人读 | 栈参绑定（Arch2 §9 押后项） |
| lifter 产物 | 写后读回、写覆盖读、无人观察 | SSA / DCE / 窄化 |

报告只有 `local_read / external_arg / abi_root` 三种标签，无法区分，于是"修哪里"要靠人重查。

### 2.4 不看"写后读回"与"无人观察"

报告分析的 IR（`post-narrow.ll`）里，**30,388 / 72,226 条 `partial_read` 是"同块内已被
partial_write 覆盖的写后读回"**（R9 224/720，RAX 16,725/33,294）；这些在 SSA 后一条不剩
（最终 IR 实测 0 条），但报告的原点走查仍要逐条经过它们。

"无人观察"同理：`xor %r9d,%r9d` 型（§3.1）的三条读只喂给注定被下一条指令覆盖的
`@SF/@ZF/@PF` store，宽度窄化按 `zero_demanded` 把它们删掉；在删掉之前它们是 IR 里
实打实的寄存器读。

### 2.5 粒度是函数，不是指令

`Sources` 是 per-function 布尔（1041-1051），一条 artifact 读就能让一个大函数以
reach=1130 排到榜首；报告没有"哪条读/哪个块/哪条边"的信息，也没有"读为什么存在"。

## 3 具体的根源例子（汇编特性 / 边界）

### 3.1 `xor %r9d,%r9d`：原始汇编不存在、IR 里却有三条 R9 读

单指令复现（`4531c9` = `xor r9d,r9d`，`notdec-sleigh-llvm`）：

```llvm
store i8 0, ptr @CF
store i8 0, ptr @OF
call void @notdec.partial_write.i64.i32(ptr @R9, i32 0, i64 0)    ; R9[0:32) = 0
call void @notdec.partial_write.i64.i32(ptr @R9, i32 0, i64 32)   ; R9[32:64) = 0
%R9D1 = call i32 @notdec.partial_read.i64.i32(ptr @R9, i64 0)     ; SF
%R9D2 = call i32 @notdec.partial_read.i64.i32(ptr @R9, i64 0)     ; ZF
%R9D4 = call i8  @notdec.partial_read.i64.i8 (ptr @R9, i64 0)     ; PF
```

原因：Sleigh 的 flag 语义按**目的 varnode** 计算（`SF = R9D s< 0` 等），lift 把目的 varnode
的写落成 global store，后面这些读就落成 global load。原始指令只**写** R9，旧值完全不参与。
hexx64 `FUN_1a7130` 的 `post-narrow` 之前的同一形态（`partial_write @R9 0,0` +
`%R9D431/%R9D432/%R9D2421` 三条读）。这一族被窄化当成 `zero_demanded` 删掉，
**不影响最终 IR，但会污染报告、写观察与缩窄统计**；同类还有 `and/add/inc` 这类
"写目的寄存器后再读目的寄存器算 flag"的指令。

### 3.2 `setcc` 8 位写 + 宽读（正在修，作对照 + 给出放大系数）

x86 8 位写保留高位 → `liveBeforeBlock` 只擦写入位（`RegisterSummaryRewrite.cpp:95`），
于是 64 位读一来，高位就变成"入口值"；`shapeForInternalFunction` 的
`countr_zero()!=0` 规则（`RegisterSignatureSlots.cpp:578-581`）又拒绝给中段建形参 →
函数体保留入口读，且沿调用图双向传播。

最终 IR 里这类读的形状（`partial_read`，宽度@偏移）：

| 寄存器 | 形态 | range_entry | call_effect | 小计 |
|---|---|---:|---:|---:|
| R9 | `i24@8`（中段，setcc 族） | 60 | 34 | 94 |
| R9 | `i32@32` | 33 | 51 | 84 |
| R9 | `i8@0` | 22 | 46 | 68 |

即 R9 的接口被切成 `i8@0 + i24@8 + i32@32` 三段，**246/408 条 R9 读在这个三段形态里**；
中段那段就是 setcc+and 族的放大结果。同类形态还有 R10 `i24@8`（14+26）、
RCX `i24@8`（13+12）、RSI `i32@32`（13）等——只要是"8/16 位写 + 更宽读"都会走同一条路，
所以这是**一族**而不是一个 idiom。

### 3.3 32 位写零扩展回读：已修的同族对照

`store i64 (zext i32 %v), @GPR64` → 两条 partial_write + 读回。HEAD `88d219d` 已改写掉，
hexx64 这次 RE 输入里 `store i64 (zext i32)` 形状为 0（`narrowMaskedRegisterReads` +
`expandZeroExtensionRegisterWrites`）。保留在这里是因为它和 3.1/3.2 同源：
**"写寄存器后为了后续数据流再把值读回来"**。

### 3.4 `ReturnEntryMask` 形参从来没建过（最大的一处）

`RegisterSignatureSlots.cpp:513-517`：

```cpp
auto regIt = facts.Registers.find(unit.Name);
if (regIt == facts.Registers.end() || !regIt->second.MayUseEntry) {
  return;                        // ← MayUseEntry=0 直接返回
}
...
returnEntryMask = regIt->second.ReturnEntryMask;          // 530-552
if (!regIt->second.MayUseEntry &&
    (returnEntryMask.getBitWidth() == 0 || returnEntryMask.isZero())) {
  return;                        // ← 553-556：永远走不到
}
paramMask = MayUseEntryMask | returnEntryMask;            // 557-568
```

后果：返回槽里"某些路径仍是入口值"的位**无法**变成形参，只能让 callee 在入口读寄存器。
hexx64（`re-after.ll` 的 summary metadata，函数×寄存器计数）：

| 项 | 数 |
|---|---:|
| `may_use_entry_mask=0 && return_entry_mask≠0` 且该寄存器不是形参 | **1,323** |
| 其中 bit0 对齐（只差这个 gate） | **824**（R11 314、R8 280、R9 181、RAX 46、RSI 3） |
| 其中中段（还要过 §3.2 的中段策略） | **499**（R9 382、R10 48、RDX 29、RCX 18、R8 9、R11 11、RAX 2） |

两个例子：

- `FUN_dfd90`（RE 后）：形参只剩 `RDI`，返回 7 槽
  `{i64,i24,i24,i64,i64,i64,i64}`；`R8/R9/R11/RSI` 的
  `may_use_entry_mask=0x, return_entry_mask=0xFFFF...`，`RCX/RDX=0xFFFFFF00`；
  函数体开头就是 `%R11.entry = load @R11` + `%R9.entry = load @R9`。
- `FUN_e4610`（§2.2）：返回 `R8/R9/R10[8:32)`，入口读同样三条。

这条是纯代码级 gate 问题（不是分析算法问题）：修掉它 + 把"中段策略"与"返回侧闭合"拆开，
824 个 case 的入口读就该变成形参；499 个中段的需先决定中段是否建形参（Arch2 §10.3 的方向）。

### 3.5 边界类（任何接口都关不掉，报告也不列）

| 项 | 最终 IR | 说明 |
|---|---:|---|
| `@FS_OFFSET` | 9 条 load | 段基址在 lifter 里是"寄存器"（`mov %fs:0x28` → load @FS_OFFSET + add + load）；它不是接口值，`isSegmentBaseUnit` 只在 clobber 侧特判 |
| `@RSP` | 33 条 load | 栈参数（第 7+ 个实参）用入口 RSP 寻址；Arch2 §9 押后项 |

这两类在报告里根本不会出现（没有 `LivenessEdges`），但它们是最终 IR 的实打实寄存器读，
也是"接口不可改"的边界——按 Arch2 §8 准则 1 属于允许残留的边界读。

## 4 最终 IR 的账（hexx64，HEAD 88d219d）

`--metrics-json`：`register_reads.local = 926`、`boundary = 183`（合计 1,109）。
按 SSA 标记分类：

| 类别 | 条数 | 含义 / 根因 |
|---|---:|---|
| `load @REG` + `entry` | 349 | 入口无载体 |
| `partial_read` + `range_entry` | 345 | 入口无载体（含中段） |
| `load @REG` + `call_effect_read` | 154 | 调用后状态无载体 |
| `partial_read` + `call_effect_read` | 256 | 调用后状态无载体（含中段） |
| 其它 | 5 | — |
| **入口侧合计** | **694** | 主要是 §3.4（gate）+ §3.2（中段）+ 边界 |
| **调用后侧合计** | **410** | 返回槽不足 / caller-saved 被当返回通道 |

按寄存器：R9 408、R8 109、RBX 81、RBP 74、RCX 62、R12 28+12、R13 13+21、R14 12+6、
R15 8+6、R10 3+40、RDX 8+35、RSI 17+24、RDI 4+15、RAX 34+42；标志位寄存器在最终 IR 里为 0。

## 5 讨论（先不改）

1. 报告作为**传播图诊断**保留（nodes/edges/reach/SCC/unexplained 都对）；作为**根因定位**
   需要换口径：
   - 跳过 `use_empty()` 与被同块写覆盖的读；
   - 给 source 打"读的类"标签（`entry_no_param` / `mid_segment` / `post_call_clobber` /
     `stack_arg` / `lifter_artifact`），并把 `entry` 读按 `ReturnEntryMask` 归到"缺形参"、
     `call_effect_read` 归到"缺返回槽"；
   - 在 IR 重写之后（或 final-cleanup 之后）再统计一次，作为验收口径（现在 30/38 的 source
     在最终 IR 里没有对应读，warning 会误导）。
2. 首修 §3.4（gate + 中段策略分离）：824 个 bit0 case 直接变形成形参，预计是 694 条入口读的
   大头；499 个中段要等 §3.2 的修复决定后再看。
3. §3.1 这类 lifter 产物不进最终 IR，但会把报告/写观察口径撑大；如果要消，方向是让
   "写目的 varnode 后读回它"走 SSA 值而不是 global 往返（与 §3.3 同族）。
4. §3.5 属边界：FS_OFFSET 可以按"段基址是常量/不透明值"处理（不影响接口），RSP 栈参绑定
   仍在 Arch2 §9 押后。
