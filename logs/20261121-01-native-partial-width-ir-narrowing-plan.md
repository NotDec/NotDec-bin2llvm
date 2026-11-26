# native：partial_read / partial_write 宽度下沉到 IR（退役 demand 的 seed 逻辑）

> 用户原始 prompt（原文有一处重复段落，这里按原样保留一次）：
>
> 之前有一块叫做 seed 的逻辑，好像是位于第二次的寄存器分析中的自顶向下的逻辑里面，
> 分析寄存器 demand 的时候的逻辑，最近新引入的 可以看一下最近的日志。
> 这一块 C 的相关的逻辑似乎方向不太对，后面要考虑全部迁移掉，并删除掉现有的逻辑，
> 改成按照下面的思路
>
> partial_read.i64.i32 / partial_write.i64.i32 保持声明的宽度（读/写 32 位），
> 不要用"需求掩码"去暗示它们只需要 8 位；另外做一个 IR 变换：如果发现这个 32 位读的
> 结果实际只被低 8 位使用，就把它改写成 partial_read.i64.i8（写同理），让 IR 自己
> 表达真实宽度。这样 demand 分析就不用维护"读需要多少位"的 seed 逻辑。
>
> 让寄存器写入的宽度变窄可能有个细节：partial_write.i64.i32(@R8, %v, 0) 写 32 位；
> 如果后面只读低 8 位，改成写 8 位意味着高 24 位保留旧值，而原来的 32 位写会把高 24 位
> 覆盖成 %v 的高位。可能要额外证明"未写位的旧值也没人读"？不过，我觉得可以给它拆分
> 出来，把低 8 位和高 24 位先拆分出来，这样高 24 位可以单独分析
>
> 首先思考一下这一块的逻辑，这个 pass 放在什么位置合适，是和当前的寄存器分析结合，
> 还是说直接放在整个分析之前就行？
> 先深入理解代码 然后再思考一下这一块怎么做

## 计划

- [x] **P0 定位 seed 逻辑**：确认它指 `5d77d93`（两层定点）引入的"寄存器写观察位 →
  值层初始需求"这条路；把它的数据流、下游消费者、已有 IR 窄化全部盘出来。
- [x] **P1 量化**：在 hexx64 / fortune 上测（a）seed 逻辑到底贡献了多少读/写收窄，
  （b）现有 pre-summary 局部窄化能做到多少、卡在哪。数据见 §3。
- [x] **P2 位置结论**：回答"和寄存器分析结合 vs 放在整个分析之前"（§6）。
- [x] **P3 变换语义**：读窄化 / 写窄化 / 写值窄化 / 拆分 四种形态的语义与证明义务（§5）。
- [ ] **P4 实现（本轮不动代码，只出方案）**：见 §9 的分阶段路线。
- [ ] **P5 迁移与删除清单**：seed 逻辑与 demand 掩码在签名/range 里的残留（§7）。
- [ ] **P6 指标与回退**：每阶段同一输入 A/B，fortune + hexx64 + Bench2 selected（§9）。

## 0. 结论先说

1. **"seed 逻辑" = 分析内部的"虚拟写窄化"**：`liveBeforeBlock` 记录每个寄存器写之后
   还会被读的位（`observedWrites`），`computeValueDemands` 用它 seed 写入值的初始需求，
   两层交替到不动点。它不是可选优化：实测 hexx64 上 **79.6% 的读窄化（14,145/17,760）
   完全来自这份反馈**，其中 `32→8` 这一类 11,524 个在关掉反馈后直接归零（§3.2）。
   所以"删掉 seed 逻辑而不在 IR 里补等价变换"= 签名宽度立刻回退。
2. **这个 pass 不能简单地"放在整个分析之前"**：读窄化的主要来源是寄存器层观察位
   （跨函数、要 exit demand），纯值层/局部观察只能覆盖很小一部分——现有 pre-summary
   peephole 在 hexx64 上只有 662 次命中（62,411 个候选里 70% 死在未知调用/函数出口）。
   位置必须和寄存器分析结合：至少要在"拿到寄存器 live"之后，并且 IR 改完要重跑分析。
3. **写窄化的顾虑是对的**：改 `partial_write` 的声明宽度会缩小寄存器定义范围，
   "高 24 位保留旧值"确实需要"这些位没人读"的证明。但有一个**更安全且等价**的形态：
   保持声明宽度、只把**写入值**的未观察位换成 0（`trunc`+`zext` 胶水）——定义范围不变，
   不存在"旧值没人读"的问题，只需"这些位没人观察"。而且 hexx64 上 **98.3% 的
   `partial_write.i64.i32` 是零扩展链**（写 32 位 → 回读 → `zext` → 整寄存器 store），
   先把这条冗余消掉，写侧窄化就退化成全宽 store 上的**值层窄化**（同样没有旧值问题）。
   所以拆分的思路可以用在剩下的少数"真部分写"上，不必一上来就做。
4. **推荐位置**：分两层——
   - 局部（便宜、无分析依赖）：现有 `NativeRegisterPreSummaryPeephole` 里的读窄化保留并
     收敛成"值层需求驱动的窄化"，覆盖函数内就能证明的形态；
   - 主体（跨函数精度）：放在 `register-elimination` **内部、需求定点之后**，作为
     "IR 重写 + 重跑分析"的循环（仿 `PruneDeadRegisterValues` 的递归），最终一遍分析
     只做寄存器层 demand。
5. 迁移到位后 demand 分析可以真的删代码：`liveBeforeBlock` 里的 `valueDemand(call)`
   读掩码、`observedWrites` 记录、`computeValueDemands` 的调用、`analyzeCallerDemand`
   的两层交替循环都退役；值层搬到窄化 pass 里，作为**IR 重写的判据**（结果留在 IR 里、
   可核对，而不是只活在掩码里）。

## 1. 代码地图（先对齐"seed 在说什么"）

### 1.1 两次寄存器分析

`runNativeRegisterElimination`（`NativeRegisterElimination.cpp:146`）里对每个模块跑两遍
`runNativeRegisterSummary`：

| 遍 | 位置 | 选项 | 作用 |
|---|---|---|---|
| base | `NativeRegisterElimination.cpp:206-215` | `RunTopDownDemand=false` | 前向 summary（Effects/ReadEntry）＋外部调用点证据 |
| final | `NativeRegisterElimination.cpp:221-233` | `RunTopDownDemand=true` | 自顶向下 demand → 签名事实（facts） | 

`Analyzer::run`（`RegisterSummaryCore.cpp:21-57`）的顺序：
`runBottomUp`（前向不动点）→ `computeUsedInputs`（诊断）→ `runTopDownDemand`
（自顶向下 demand）→ 可选 `pruneDeadRegisterValues`（DCE，默认关）→ `attachMetadata`
→ `buildPublicSummary`。

### 1.2 seed 逻辑的确切位置与数据流

```
runTopDownDemand (RegisterSummaryRewrite.cpp:313)
 └ analyzeCallerDemand (RegisterSummaryRewrite.cpp:393)          ← 每个函数、外层 worklist 里反复调用
    └ round = 0..7:                                              ← 两层交替（5d77d93 引入）
        valueDemands = computeValueDemands(fn, Units, round? &observedWrites)   (Support.cpp:328)
        ↑ observedWrites 来自上一轮
        └ 内层块级后向不动点 while(changed) (Rewrite.cpp:447-472)
            └ liveBeforeBlock (Signature.cpp:19)                 ← 寄存器层 live
               ├ 读: addDemand(live, G, valueDemand(call) << BitOffset)   (Signature.cpp:34)
               ├ 写: (*observedWrites)[inst] = live ∩ writeMask           (Signature.cpp:76-79 / 107-113)
               └ 调用: applyBackwardCallDemand (Signature.cpp:132)
        nextObservations == observedWrites ? break
```

`computeValueDemands` 的 seed（`RegisterSummarySupport.cpp:380-428`）是"值层初始需求"：

- `ret` 操作数 / 调用实参 / 非寄存器 store 的值 / 分支与 switch 条件：满宽 seed；
- **寄存器 store / `partial_write` 的值：用上一轮的观察位 seed**（`:386-398`、`:405-420`）；
- `icmp/fcmp` 从"无条件 seed 操作数"改成 transfer（结果有需求才要操作数全位）；
  这是 5d77d93 顺手改的。

配套的坐标换算 `observedValueMask`（`RegisterSummarySupport.cpp:316`）就是
"寄存器坐标 → 写入值坐标"，只在 seed 这一处用。

### 1.3 demand 掩码的下游消费者

| 消费者 | 位置 | 用到的掩码 | seed 的影响 |
|---|---|---|---|
| 入口参数宽度 | `RegisterSignatureSlots.cpp:538-590` | `ReadEntryMask`（首选）/ `EntryDemandMask`（兜底）/ `ReturnEntryMask` | 间接（读变窄→ReadEntry 变窄）|
| 返回槽宽度 | `RegisterSignatureSlots.cpp:660-690` | `ExitDemandMask ∩ MayNonEntryMask` | **直接**（seed 把 ExitDemand 收窄）|
| 调用点入口闭合 | `applyBackwardCallDemand`（`Signature.cpp:185-225`）| `ReadEntry`、`ReturnEntryMask ∩ live` | 间接 |
| range 边界 | `FunctionBuilderRanges.cpp:117-130`（`addSummaryDemandRangeBoundaries`）| `ReadEntryMask`、`ExitDemandMask` | 直接（掩码边界会切 range 段）|
| 调用点实参与 slot 值 | `FunctionBuilderSignature.cpp` / `RegisterSignatureRewrite.cpp` | slot 的 `OffsetBits/SizeBits` | 直接 |

也就是说：seed 逻辑的"可见效果"主要落在**返回槽宽度**和**调用点入口闭合**上；参数宽度
其实主要看前向的 `ReadEntryMask`。这解释了为什么它像"提示"而不像"事实"。

### 1.4 仓库里已有的 IR 窄化（重要：方向早就有了）

1. **lifting 尾部**：`PcodeLowerer::narrowMaskedRegisterReads`
   （`PcodeLowererCore.cpp:149,154-216`）——寄存器读的所有使用者都是常量 `and` 时，
   把读换成 8/16/32/64 位窄读 + `zext`。
2. **pre-summary peephole**：`NativeRegisterPreSummaryPeephole.cpp`
   - `observedWidthUntilNextWrite`（`:179-263`）：从某个点向后走，走到该寄存器下一次写为止，
     返回被观察到的最高位；遇到**未知调用 / return / 整寄存器 load** 一律放弃（保守）；
   - `collectNarrowableReads`（`:271-362`）：从写入值反向走，按"低 K 位必须正确"传播；
   - `narrowObservedReads`（`:364-489`）：只认"`partial_write.iW` → 回读 → `zext` → 整存"
     这个零扩展的 IR 形态，命中就按观察宽度窄化链上的读（`partial_read.iW → i{needed} + zext`）。
3. **rewrite pass 里的值层需求**：`FunctionBuilder::computePartialDemands`
   （`FunctionBuilderCore.cpp:423`）——后向需求，seed 覆盖 ret/实参/非寄存器 load-store
   指针/分支/icmp/fcmp；`rewritePartialWrites`（`:897`）拿它做
   `rewriteUndemandedRegisterStoreOperands`（`:343`）——把未需求的位**下毒**。
   注意它是更"讲究"的版本（load/store 指针有 `seedMemoryPointer`）。
4. **寄存器感知 DCE**：`NativeRegisterValueDce.cpp`（`value_dce` 默认关），
   把观察位为 0 的写的值换成 0 再删死链。

## 2. seed 逻辑到底在做什么（为什么它不是"优化"）

把固定点展开看，5d77d93 做的事情等价于：

> 对每个寄存器写，如果它覆盖的位里只有 `O` 会被之后读到，就在**分析里**把写入值的
> 需求收窄到 `O`——但**不改 IR**。

这样一来，值层需求会沿"寄存器写 → 写入值的生产者"反向级联：写窄了 → 喂它的读窄了
→ 那些读的寄存器 live 窄了 → 更早的写更窄……hexx64 的 `32→8` 那 11,524 个读就是这么来的。

关键点：**这个级联的入口是"寄存器写"这个边界**。纯值层的固定点（`observedWrites=nullptr`）
从满宽开始，写边界永远满宽，级联根本起不来——所以不是"少收窄一点"，而是整类收窄消失
（§3.2 实测）。

## 3. 实测（hexx64 / fortune，同一 build、同一输入）

口径：hexx64.so + `/tmp/hexx64/hexx64.gtirb`，`--all-confirmed`；"被分析的读"指 summary
实际看到的 IR（pre-summary peephole / vararg / stack 之后；lifting 产物是 267,624 个
`partial_read`，死标志位生成那条就删掉了大部分）；临时诊断（已回滚，
复现命令见 §11）：`WIDTHSTATS`（分析内每轮结束统计）、`NARROWREASONS`（peephole 失败原因）、
`NOTDEC_NOSEED`（强制 `observedWrites=nullptr`）。

### 3.1 输入形态（当前 build 的 pre-RE IR，6,187 个函数，1,070 个 PLT stub 被跳过）

| 项 | 数量 |
|---|---|
| `partial_read` 调用 | 267,624（`i64.i32` 177,159；`i64.i8` 86,255；`i64.i16` 2,330；ZMM `i512.i128` 1,773；其余 98）|
| `partial_write` 调用 | 64,251（`i64.i32` 59,343；`i64.i8` 3,329；`i64.i16` 34；`i512.i128` 1,438；`i512.i64` 90；其余 17）|
| `partial_write.i64.i32` 中"写→回读→zext→整存"IR 形态 | **58,321 / 59,342 = 98.3%** |

最后一行是这轮最重要的形态发现：x86-64 的 32 位写零扩展是 **p-code 显式生成**的
（`R8D = v; R8 = INT_ZEXT(R8D)`，见 `notdec-native-pcode` 的 p-code），lowering 把它落成
4 条指令：`partial_write.i32` → `partial_read.i32` → `zext` → `store i64`。其中
`partial_write` 在 98.3% 的站点上被紧接着的整存**完全覆盖**（中间没有观察者，
从"寄存器最终值"的角度它是冗余的；但注意它并非"没人读"——回读就读它）。

### 3.2 seed 逻辑贡献（`WIDTHSTATS`）

| 指标 | 现状（有 seed） | `NOTDEC_NOSEED=1` | 差 |
|---|---|---|---|
| 被分析的寄存器读 | 131,747 | 131,747 | — |
| （pre-RE lifting 产物里的 `partial_read` 调用数，供对照）| 267,624 | 267,624 | — |
| 读需求 < 声明宽度的候选 | **17,760**（13.5%）| **3,615**（2.7%）| **−79.6%** |
| 其中 `32→8` | **11,524** | **0** | 全丢 |
| 其中 `8→1..7` | 3,363 | 3,083 | 基本不变（值层自己的常量掩码）|
| 其中 `16→9..15` | 350 | 312 | 基本不变 |
| 其中 `32→1..7` | 1,149 | 8 | 靠 seed |
| 其中 `32→9..15` / `32→16` | 242 / 732 | 0 / 0 | 全丢 |
| 其中 `32→17..31` | 395 | 212 | 主要靠 seed |
| 寄存器写（partial+store） | 515,537 | 515,537 | — |
| 写观察 < 声明宽度的候选 | 62,186（12.1%）| 50,824（9.9%）| −18.3% |
| 写观察 = 0（候选 DCE 对象）| 114,972 | 114,941 | — |

fortune（17 函数）：读 793 → 候选 60（`32→8` 46）；写 2,140 → 候选 311。

结论：**seed 逻辑 = 寄存器写边界上的跨函数窄化**，它带来的收窄里 ~80% 不是局部分析能
拿到的。

### 3.3 现有 pre-summary 窄化卡在哪（`NARROWREASONS`，hexx64）

`narrowObservedReads` 的候选 = 62,411，成功 **662**（1.06%）：

| 失败原因 | 数量 | 占失败 |
|---|---|---|
| 观察窗口失败（`observed_walk_failed`）| 43,787 | 70.2% |
| ├ 未知调用 | 33,032 | （75.4% of 窗口失败）|
| ├ return / 逃逸 | 6,464 | |
| ├ 整寄存器 load | 4,286 | |
| └ 寄存器以别的形式参与运算 | 5 | |
| 观察宽度 == 写宽度（没什么可窄）| 9,599 | |
| IR 形态不匹配（回读/zext/整存）| 4,686 | |
| 没有受支持的宽度（只认 8/16/32）| 1,917 | |
| 观察宽度 = 0 | 1,781 | |
| 链外还有使用者 | 24 | |

fortune 同口径：364 候选 / 4 成功，360 失败里 268 是观察窗口失败（245 未知调用、16 逃逸、7 整 load）。

结论：**局部观察在调用/出口边界放弃太多**，靠它单独替代 seed 逻辑只能到 1% 的量级。

### 3.4 性能

同机、同一输入，`notdec-native-llvm` 读 IR 只跑 pipeline（跳过 lifting；输入是
`/tmp/hexx64/stages_full/001-register-elimination-before.ll`，274 MB）：

| 配置 | 时间 | RSS |
|---|---|---|
| 完整 pipeline（含 register-elimination）| 273 s | 5.6 GB |
| 去掉 register-elimination | 25 s | 1.5 GB |
| 完整二进制跑（含 lifting/decoding）| 534 s | — |

即 register-elimination ≈ 248 s（两遍 summary + peephole + rewrite）。每多跑一遍 summary
在 hexx64 上大约 +50~100 s（约 +10~20% pipeline，+1~2% 全流程）。窄化循环必须限制轮数
（2~3 轮），并且要有关闭开关。

## 4. 现状的问题（为什么说方向不对）

1. **IR 声明宽度与掩码不一致**：IR 里读 32 位/写 32 位，需求说"只要 8 位"。所有下游
   （签名 slot、range 计划、调用点闭合）都必须再解释一遍掩码，胶水越堆越多
   （`integerSlotForSingleDemandRange`、`addSummaryDemandRangeBoundaries`、
   `entryRangeArgument`/`extractRangeValue`、ret_range 提取……）。这不是抽象的担心，
   hexx64 上已经能找到**至少一侧错位的 slot 胶水**：
   - `FUN_1ca890` 的 R11 facts：`exit_demand_mask=0xFFFFFF00` → 返回槽被建成
     `i24 @ offset 8`（`RegisterSignatureSlots.cpp:139-177` 的
     `integerSlotForSingleDemandRange`）。它返回的字段值是**已经按 range 坐标**的值
     （`%R11.range_summary_ssa`，即 R11 的 `[8,32)` 那 24 位）。
   - 调用方 `FUN_1d01c0` 侧（post-RE IR，`/tmp/.../000-register-elimination-after.ll`）：

     ```llvm
     %R11.ret_slot548 = extractvalue { i8, i24, i24, i24 } %20, 3
     %R11.ret_zext549 = zext i24 %R11.ret_slot548 to i64
     %R11.ret_range550 = call i24 @notdec.reg.extract.i64.i24(i64 %R11.ret_zext549, i64 8)
     ```

     即把 slot 值再当成"寄存器坐标"取 `[8,32)`（final cleanup/InstCombine 之后折叠成
     `lshr i24 %slot, 8`）。
   - 同一函数里，i64 返回槽（完整寄存器坐标）的同类 range 也是
     `extract.i64.i24(slot, 8)`；两条路径对同一个 phi 给出的值相差 8 位 →
     **至少一条是错的**。参数侧 `integerEntrySlotReplacement`
     （`RegisterSignatureRewrite.cpp:426-450`）用的是 `offset - slot.OffsetBits`，
     说明 slot 值的坐标约定本应是"range 相对坐标"；返回侧
     `castSlotValueToRegister`（`:326-346`）只做 zext/trunc、不按 `slot.OffsetBits`
     定位。**迁移前必须先钉死这个约定**（加单测），否则窄化只会把错位放大。
   - 影响面：hexx64 最终 IR 里 `lshr i{8,16,24,32} %X.ret_slot, N`（N=请求 range 的
     偏移）共 **880** 处，其中 i24 窄槽 691 处（R9 511、RDX 81、RCX 54、R8/R10/R11 各 15）；
     `lshr i32 %RAX.ret_slot, 8` 那类是 offset=0 的 32 位槽（请求 [8,32)），属于正确
     用法，正好是对照组。
     也就是说这不是个别站点，而是"窄返回槽 + 非零偏移"这一整类。
   这类地方正是"掩码驱动宽度"最容易出不自洽的位置。
2. **掩码回答的是"没人要"，不是"语义上死"**：`20261120-01` 的 DCE 实验已经踩过
   （noreturn 实参、callee-saved 返回槽）——需求目前还不是"可以删值"的严格上界。
   把这种掩码写进 IR（改宽度）比只用于签名更危险，所以需要 §8 的审计。
3. **两层交替难诊断、难终止**：`MaxRounds=8`、每轮重算值层+寄存器层，诊断只能靠
   `NOTDEC_TRACE_DEMAND` 的文本；收敛过程是"掩码在变"，没有可核对的 IR 形态。
4. **值层 seed 的两个潜在缺口**（迁移前要顺手修，否则窄化会放大成错误）：
   - `computeValueDemands` 对 **load/store 指针/GEP 没有满宽 seed**
     （`Support.cpp:516-520` 的 `default:` 只按结果需求传）；`computePartialDemands`
     有 `seedMemoryPointer`（`FunctionBuilderCore.cpp:573-585`），前者没有。地址链一旦被
     窄化就是访问错地址。
   - `valueDemand` 对"不在 map 里的值"返回全 1（`Rewrite.cpp:379-391`）——这是安全网，
     但也意味着"死读"永远不会得到 0 需求；窄化 pass 不能依赖它来判死读。
5. **`APInt()` 的默认构造是 1 位零**（LLVM 22：`BitWidth = 1`），而代码里大量用
   `getBitWidth()==0` 判"空/无需求"（`demandFor` 返回 `APInt()`）。多数地方靠
   `zextOrTrunc` 兜住了，但 `liveBeforeBlock` 里对 `partial_write` 的
   `demandFor(...) & writeMask` 在寄存器不在 live 时是"1 位 & 64 位"的未定义宽度运算
   （实测会得到 1 位零，恰好等价于"死写"）。迁移时统一成显式的
   "空 = `APInt::getZeroWidth()` 或 optional"，别继续依赖这个巧合。

## 5. 变换语义：四种形态与证明义务

记寄存器 `G` 的一个写 `W`：覆盖位段 `[o, o+w)`，写入值 `v`（`w` 位）；
`O = live_after(W) ∩ [o, o+w)` 是"写之后、下次写之前还会被读到"的位（寄存器坐标，
包含函数出口的 `ExitDemand` 和调用点入口位——即现有 `liveBeforeBlock` 里的 `live`）。

### A. 读窄化（改 `partial_read` 的声明宽度）

`R = partial_read.iFULL.iW(@G, o)`，结果需求 `N ⊆ [0,W)`（值坐标）。

- 令 `k = msb(N)+1`，`k' = min(下一个受支持宽度(8/16/32/64) ≥ k, W)`
  （暂不发明 `i3` 这种读法，现有 `isSupportedReadWidth` 也只认 8/16/32）；
  `k' == W` 时不动。
- 若 `k' < W`：`R' = partial_read.iFULL.i{k'}(@G, o)`，`R'` 替换为
  `zext i{k'} R' to iW`（`R'` 的类型就是 `i{k'}`，胶水保持旧结果类型，让 InstCombine
  自己折叠）。未观察的高位从"寄存器真实值"变成 0——**安全前提：`N` 是"能影响可观察
  行为"的位的上界**。
- 语义：读不定义任何状态，所以**不存在"旧值"问题**；唯一的义务是 `N` 的完备性。
- 这是"IR 自己表达真实宽度"的主力（hexx64 17,760 个候选）。

### B. 写窄化（改 `partial_write` 的声明宽度）

把 `partial_write.iFULL.iw(@G, v, o)` 改成 `width=k'`：

- **定义范围从 `[o,o+w)` 缩到 `[o,o+k')`**，`[o+k', o+w)` 保留写之前的寄存器值。
  这正是用户指出的风险：原写会把这些位覆盖成 `v` 的高位。**额外义务**：
  "这些位在下次定义之前没人读，出口也不需要交回"（`O` 的补集为空）。
- 好处：range 计划/SSA 直接变窄（段更少、phi 更少、宽值更少）。
- 风险：一旦 `live` 漏了某个读者，后果不是"IR 难看"，而是**读到旧值**（语义错）。
  在 `20261120-01` 的 DCE 结论（需求还不是严格上界）之前，不建议默认打开。
- x86-64 特例：32 位 GPR 写还会清零高 32 位（`isX64Low32GprWrite`，`Support.cpp:858`）。
  把 32 位写收窄成 8 位后这条规则不再适用（高 32 位会变成"入口旧值"），所以 B 对
   `isX64Low32GprWrite` 的站点应直接排除，或先做 §5.E 的零扩展消冗余。

### B'. 写值窄化（保持声明宽度，改写入值）——推荐先做

`partial_write.iFULL.iw(@G, v, o)`，`O` 是观察位：

- 令 `k = msb(O)+1`（`0 < k < w`），`k' = 受支持宽度 ≥ k`、并 clamp 到 `w`。
- 把 `v` 换成 `zext i{k'}(trunc v to i{k'}) to iw`（或 `and v, mask`）。
- **定义范围不变**（仍然定义 `[o,o+w)`），只是未观察位从 `v` 的相应位变成 0。
  没有"未写位保留旧值"的问题；义务只剩"`O` 的补集没人观察"——和现在 seed 逻辑
  假设的是同一件事，但没有新增风险面。
- 级联效果与 B 相同：`v` 的生产者（读、算术）需求被截断 → 上游读窄化。
- 他还有个附带好处：`MayNonEntry` 不变（定义范围不变），不会凭空长出入口需求。
- 对全宽 store（`store i64 zext(v32), @G`）同样适用：把 store 的值换成
  `zext (trunc v32 to k')`，store 依旧定义整个寄存器，安全。

### 落地建议（对用户方案的两点偏离，理由在上）

- 用户原方案是"发现只被低 8 位使用就把写也改成 8 位"（= B）。B 需要"未写位的旧值没人读"，
  在 `live` 还不是严格上界之前风险不可控；**默认用 B'**（不改声明宽度、只窄化写入值），
  两者对上游读的级联效果相同，B' 不改变寄存器定义范围。
- 真部分写（8/16 位、非零扩展的 32 位写、x87/向量）数量少但语义敏感；先不动它们的
  声明宽度，等 §8 的审计通过后，再用 B 或用户提的拆分（C）逐段处理。

### C. 拆分（split）

把 `[o,o+w)` 按 `O` 的边界拆成若干段，每段一个 `partial_write`，值是 `v` 的对应切片
（`extract`）。每段独立保留/窄化/删除：

- 保留所有段 = 定义范围不变（等价于 B' 但更细）；
- 删掉某段 = 那段保留旧值（等价于 B 对该段，需要那段"没人读"的证明）；
- 对"观察位不是低前缀"的情况（例如只观察 `[0,8)` 和 `[16,24)`），拆分比"窄到最高位"
  精确，代价是 IR 变多。
- 建议：**第一版不做 C**，等 B/B' 的 liveness 审计过了、确有非前缀收益时再上。

### E. 零扩展链消冗余（前置优化，不改变语义）

匹配（与 `narrowObservedReads` 同一形态，`NativeRegisterPreSummaryPeephole.cpp:364`）：

```
call void @notdec.partial_write.i64.i32(ptr @G, i32 %v, i64 0)
%r  = call i32 @notdec.partial_read.i64.i32(ptr @G, i64 0)   ; 紧邻、同一 @G、范围相同
%e  = zext i32 %r to i64
store i64 %e, ptr @G                                          ; 全宽 store
```

→ 删掉 `partial_write` 与回读，`store i64 zext(%v), @G`（保留 `%v` 的其它使用者）。
净效果 = `G = zext(v)`，与原 p-code 的 `G = INT_ZEXT(G.sub)` 完全一致；
中间态（只定义了低 32 位）在两指令之间没有观察者。

- 收益：hexx64 上消掉 5.8 万个 32 位 `partial_write` + 5.8 万次回读；32 位 GPR 写
  在多数站点变成**全宽 store**（不再需要 `isX64Low32GprWrite` 去"补"语义）；
  B' 从此可以直接作用在全宽 store 上，用户的"旧值"顾虑基本消失。
- 实现位置见 §6：这是 pre-summary peephole 的天然一环（和 `narrowObservedReads`
  用一个 matcher）。也可以上移到 p-code lowering 的"块内寄存器写转发"
  （`read(reg)` 命中上一条写就复用值），但 IR 级更保守、更好测。
- 注意：`partial_write` 上的 `!notdec.register.access` 元数据直接丢弃即可（后继 store 自己带）。

### 不动的部分（窄化不能碰）

`IgnoredRegisters`（RSP/RBP/栈帧）、DF 等 ABI 边界恒 0 寄存器（`isAbiBoundaryZeroRegister`）、
x87 窗口搬移、浮点/向量 ABI 槽、变参保存区、`notdec.abi_undefined` 位、段基址。

## 6. 位置分析（用户的问题）

| 方案 | 需要什么信息 | 能拿到多少 | 复杂度/代价 | 结论 |
|---|---|---|---|---|
| **P-a** 整个分析之前（新 module pass，纯局部）| 值层需求 + 函数内观察窗口 | 现有局部实现只有 662 次命中；放宽后上限也只是值层自己的 3,615 个候选（§3.2）；写侧拿不到 exit demand | 低 | 只能做 A 的局部子集；不足以替代 seed |
| **P-b** pre-summary peephole（现状，`NativeRegisterElimination.cpp:179`）| 同 P-a，但能复用 `rewriteLoad` 后的形态 | 同上 | 低 | 保留并增强（A + E）|
| **P-c** base summary 之后、final summary 之前 | 前向 Effects（已知调用的读写）+ 局部观察 | 比 P-a 多：已知内部调用可以继续走窗口 | 中 | 可选增强；注意 base facts 会因 IR 改动变旧，要重跑或接受近似 |
| **P-d** final summary 内部（需求定点后重写 + 递归重跑）| 寄存器 live/observed（跨函数、含 ExitDemand）+ 值层需求 | **全部**（17,760 读 / 62,186 写候选）| 中高：每轮 +1 遍 summary（~50-100 s hexx64）| **推荐主场** |
| **P-e** rewrite pass 里（FunctionBuilder，用 `computePartialDemands`）| 已有 range SSA + 值需求 | 只能把"已经定型"的签名再窄化，改不了签名本身 | 中 | 可以顺带做（B' 的收尾），不能替代 P-d |

**推荐组合**：P-b（A 的局部形态 + E 的零扩展消冗余，便宜、无分析依赖）
＋ P-d（A 的跨函数部分 + B'，主干）＋ P-e（把 rewrite 里已有的 poison/值需求顺手统一）。

P-d 具体怎么接：给 `NativeRegisterSummaryOptions` 加一个
`NarrowPartialAccesses`（默认暂关，稳定后默认开），在 `Analyzer::run` 的需求定点之后：

```cpp
if (Options.NarrowPartialAccesses) {
  NarrowedAccesses = narrowPartialAccesses(Module, *this);  // 用本轮 valueDemands/observedWrites
  if (NarrowedAccesses != 0) {
    // IR 变了：Effects/ReadEntry/range 边界都变，重跑（仿 PruneDeadRegisterValues）
    NativeRegisterSummaryOptions next = Options;
    if (++Rounds >= MaxRounds) next.NarrowPartialAccesses = false; // 上限兜底
    return Analyzer(Module, next).run();
  }
}
```

这样：
- 最后一轮分析跑在"宽度已经是真的"IR 上，`RunTopDownDemand` 可以走**纯寄存器层**
  （`computeValueDemands` 不再被调用）；
- 窄化结果留在 IR 里，`llvm-as`/人工都能核对（不再只是掩码）；
- 轮数是单调下降的（宽度只会变窄），2~3 轮收敛；上限兜底不影响正确性（最后一轮的
  IR 仍是上一轮窄化的结果，只是可能少窄一次）。

**为什么不能"直接放在整个分析之前"**：读窄化的 79.6% 依赖寄存器 live（跨函数、要
`ExitDemand`）；局部窗口在 70% 的站点上因未知调用/出口放弃（§3.3）。硬要放前面，
就是把 seed 逻辑的收益丢掉。

## 7. 迁移与删除清单

### 7.1 demand 侧（P-d 落地后删）

| 位置 | 现状 | 迁移后 |
|---|---|---|
| `liveBeforeBlock`（`Signature.cpp:19`）| 读用 `valueDemand(call) << offset`；写记录 `observedWrites` | 读直接 `addDemand(live, G, range(off, ReadWidth))`；`observedWrites` 只作为窄化 pass 的输入（或由窄化 pass 自己算）|
| `computeValueDemands`（`Support.cpp:328`）| 被 `analyzeCallerDemand` 每轮调用 | 从 demand 路径移除；代码搬到窄化 pass（作为"值需要多少位"的判据，并补上指针满宽 seed）|
| `observedValueMask`（`Support.cpp:316`）| seed 的坐标换算 | 删（或搬进窄化 pass）|
| `analyzeCallerDemand`（`Rewrite.cpp:393-557`）| 外层 round 循环 + 内层块级不动点 | 只保留内层块级不动点（寄存器层）|
| `RegisterSummaryInternal.h:254-262` | `computeValueDemands` 的 observedWrites 注释 | 改成窄化 pass 的注释 |
| `valueDemand`（`Rewrite.cpp:379-391`）| 读掩码 + 全 1 兜底 | 删（若 rewrite 侧还要用，搬到对应文件）|
| `addSummaryDemandRangeBoundaries`（`FunctionBuilderRanges.cpp:117`）| 用 demand 掩码切 range | 可删（真实宽度已经在 access 边界里）；留到指标确认后再删 |

### 7.2 签名/slot 侧（P-d 之后顺手收）

- `RegisterSignatureSlots.cpp:559` 的 `EntryDemandMask` 兜底：真实宽度在 IR 里以后，
  形态上应该只差"没有 ReadEntry 的老产物"，可以保留兼容但要标注废弃。
- `integerSlotForSingleDemandRange` / `isSupportedReadWidth` 的宽度口径统一
  （8/16/32/64），别一边允许 i24 slot 一边窄化只认 i8。
- **前置修复（阻塞项）**：slot 值坐标系（§4.1）。先写单测把"slot 的 `OffsetBits` 是
  寄存器坐标、slot 值本身是 range 相对坐标"钉死，修 `castSlotValueToRegister` /
  `extractReturnRange` 的返回侧定位；顺手对 hexx64 做一次 `exit_demand_mask` 低位数
  非零的调用点审计（这类 slot 才会踩到）。窄化迁移会扩大这类胶水的覆盖面，必须先修。

### 7.3 已有窄化 code 的归并

- `PcodeLowerer::narrowMaskedRegisterReads`（lifting 尾部）与
  `NativeRegisterPreSummaryPeephole::narrowObservedReads` 都在做"读窄化 + zext"，
  可以考虑统一成一个 IR 变换函数（不同调用点、不同保守度），避免两套宽度口径。
- `NativeRegisterValueDce`（默认关）与 B 的关系：DCE 是"`O=0` 时删写"，B/B' 是
  "`O` 非空且变窄"；建议 B/B' 先只处理 `0 < k < w` 的情形，**不要顺手把 `O=0`
  的写删掉**（那是另一个结论，等 liveness 审计）。

## 8. 证明义务与审计清单（在默认打开 B/B' 之前）

1. **`live` 必须是"读者集合"的严格上界**。已知的两个反例来源（`20261120-01`）：
   - noreturn 调用的实参入口需求（已修：`applyBackwardCallDemand` 不再提前 return）；
   - callee-saved 返回槽（`ExitDemand` 依赖签名决策，不是纯 liveness）——这条必须在
     B/B' 打开前说清楚，或者在窄化时对 callee-saved / ABI 输出寄存器更保守。
2. **值层 seed 完整性**：ret、分支/switch 条件、调用实参（含变参）、非寄存器 store 的
   值、**load/store 指针与 GEP 操作数**（当前 `computeValueDemands` 缺，见 §4 第 4 条）、
   select 条件、icmp/fcmp 操作数、`insertvalue/extractvalue`、动态移位的两个操作数、
   除法/取模的两个操作数。
3. **指针/地址链满宽**：任何进入地址计算的位都必须满宽需求（`seedMemoryPointer`
   已有的规则），窄化 pass 里要显式拒绝。
4. **不要用 poison/undef 表达"未观察位"**（AGENTS.md 寄存器值表示准则）：
   B' 用 0（`trunc`+`zext`），B 保留旧值，C 用拆分；`freeze(poison)` 会被折成 0 并丢归因。
5. **ABI 边界规则**：`isAbiBoundaryZeroRegister`（DF）、x86-64 32 位写零扩展、
   x87 空槽、`notdec.abi_undefined` 位，窄化 pass 要显式跳过或保持原样。
6. **验证手段**（按仓库纪律）：
   - `llvm-as` + `opt -passes=verify`（LLVM 22）只是底线；
   - 对窄化后的函数，抽 10~20 个站点手工对 asm 检查语义（尤其 `32→8` 的
     `and/test/setcc` 链、返回槽）；
   - fortune 19/19；hexx64 全量同一输入 A/B（unknown、寄存器读、clobber、IR 大小、指令数）；
   - Bench2 selected 六个 target（`DEBUG.md` §4）看有没有回归；
   - 单测：peephole 的 byte-index/width-narrow 用例扩展；给 B/B' 加形状单测；
     给 `live` 的 noreturn/callee-saved 加回归单测。

## 9. 分阶段路线

- **P0（已完成，本文档）**：定位 + 量化 + 位置结论。
- **P1 零扩展链消冗余（E）**：`NativeRegisterPreSummaryPeephole` 加一个 matcher，
  删 `partial_write` + 回读，`store i64 zext(v)`。验证：指令数/IR 大小应明显下降，
  unknown 不增；`isX64Low32GprWrite` 的触发次数应显著下降（可加计数）。
- **P2 局部读窄化收敛（A 的局部形态）**：把 `narrowObservedReads` 的宽度口径统一到
  8/16/32/64，放宽"只认零扩展链"（对 `and`/`trunc`/比较链也走值需求），
  但**跨调用/出口仍保守放弃**。验证：`byte_index_rewrites` 提升，unknown 不增。
- **P3 demand 去 seed（B' 的判据先用现成掩码）**：把窄化循环接进 `Analyzer::run`
  （`NarrowPartialAccesses`），先用现有 `valueDemands`/`observedWrites` 做 A+B'，
  跑 2~3 轮；然后删 `liveBeforeBlock` 的 `valueDemand` 读掩码、`computeValueDemands`
  调用、外层 round 循环（§7.1）。验证：unsigned widths 与 facts 对齐（可加 debug 断言：
  最后一轮的 `EntryDemandMask` 等于按声明宽度算出来的值）；hexx64 unknown/寄存器读不劣化。
- **P4 liveness 审计（B 的前提）**：把 `live` 的上界性质写成可测的东西
  （noreturn/callee-saved/DF/ABI 输出），补单测；再考虑把 B（真改宽度）作为选项打开。
- **P5 拆分（C）**：只在有非前缀观察位收益时做；输出 `partial_write` 段 + `extract`。
- **P6 清理**：删 `addSummaryDemandRangeBoundaries`、统一 slot 宽度口径、
  `APInt` 空值语义统一、文档（Arch2 §10/§13）。

每阶段都要求：同一输入 A/B、fortune 19/19、hexx64 verify、指标表；性能超过 +10% 就
默认关。

## 10. 预期与风险

- 收益方向：读窄化 → 入口参数/返回槽更窄 → 调用点闭合更少 unknown；写侧 E 消冗余
  → 指令数和 IR 大小下降（E 单独就应该有可观收益）；demand 分析代码显著变短。
- 已知风险：B 类（改声明宽度）在 liveness 不是严格上界时会静默读旧值；P3 去掉 seed 后
  如果 IR 窄化少窄了，签名会变宽（unknown 可能上升），这是**可观测的**回退，可以
  用 §3.2 的候选数做门禁（每轮记录 `WIDTHSTATS`）。
- 不建议做的事：把 `O=0` 的写顺手删掉（那是 DCE 的结论，未成立）；用 poison 表示
  未观察位；在窄化 pass 里重新引入"需求掩码"作为唯一真相（必须落到 IR）。

## 11. 本轮实验的可复现口径（临时诊断已回滚）

临时改动（已 `git checkout` 回滚，未提交）：

| 位置 | 改动 |
|---|---|
| `RegisterSummaryRewrite.cpp` | `NOTDEC_WIDTH_STATS=1` 时每函数覆盖统计、`run()` 后打印 `WIDTHSTATS`；`NOTDEC_NOSEED=1` 时 `computeValueDemands` 永远传 `nullptr` |
| `NativeRegisterPreSummaryPeephole.cpp` | `NOTDEC_NARROW_REASONS=1` 时打印 `NARROWREASONS` 失败原因计数 |

命令（hexx64）：

```bash
build/bin/notdec-native-llvm /sn640/NotDec-Exp/Bench2/hexx64.so --all-confirmed \
  --gtirb /tmp/hexx64/hexx64.gtirb --register-ssa-summary -o /tmp/x.ll 2>/tmp/x.err
NOTDEC_NOSEED=1 NOTDEC_WIDTH_STATS=1 ...        # 关 seed 对照
NOTDEC_NARROW_REASONS=1 ...                     # peephole 失败原因
```

pre-RE IR（当前 build，用于形态统计）：

```bash
build/bin/notdec-native-llvm /sn640/NotDec-Exp/Bench2/hexx64.so --all-confirmed \
  --gtirb /tmp/hexx64/hexx64.gtirb --config <只有 instcombine 的 pipeline> -o pre-re.ll
```

pipeline-only 性能口径：

```bash
build/bin/notdec-native-llvm /path/to/pre-re.ll --all-confirmed \
  [--config no-register-elimination.json] -o out.ll
```

## 12. 本轮结论

- seed 逻辑的本质是"寄存器写边界上的虚拟写窄化"；它不是可选优化，而是当前 79.6%
  读窄化的唯一来源。
- 因此这个 pass **要和寄存器分析结合**（放在需求定点之后、IR 重写 + 重跑分析），
  不能"整个分析之前一把梭"；分析之前的局部版本继续保留，作为便宜的快路径。
- 写侧的"旧值"问题有解：先做零扩展链消冗余（98.3% 的 32 位写会变成全宽 store），
  剩下的用"保持声明宽度、窄化写入值"（B'）绕开定义范围变化；真改宽度的 B 和拆分 C
  等 liveness 审计通过再上。
- 下一步实现顺序：P1（E，独立收益、低风险）→ P2（局部读窄化收敛）→ P3（把窄化循环
  接进 register-elimination 并删 seed 逻辑）→ P4（审计后再评估 B/C）。

---

# 实现记录：P0 窄返回槽坐标系（阻塞项）

> 用户确认按推荐顺序落地："对，按照推荐的顺序做吧，启动一个goal"。

## P0.1 问题与复现

`tests/native_register_peephole_test.cpp` 新增
`testNarrowReturnSlotKeepsRangeCoordinates`：

- callee（internal）：`partial_write.i64.i24(@RAX, i24 0x123456, 8)` 后返回；
- caller：调用后读 `partial_read.i64.i24(@RAX, 8)`，`zext` 到 i64 存到 `@sink`；
- 调用方的读会进入 narrow return slot 路径（`exit_demand_mask=0xFFFFFF00` →
  返回槽 `i24 @ offset 8`）。

修复前产物：

```llvm
%0 = call i24 @slot_callee()
%RAX.ret_zext = zext i24 %0 to i64
%RAX.ret_range = call i24 @notdec.reg.extract.i64.i24(i64 %RAX.ret_zext, i64 8)
%1 = zext i24 %RAX.ret_range to i64
store i64 %1, ptr @sink
```

槽值本身就是 `[8,32)` 的 24 位，却又按寄存器绝对坐标切了一次 `[8,32)` →
低位丢 8 位。单测因此失败。

## P0.2 根因与修复

坐标系约定不统一（参数侧 `integerEntrySlotReplacement` 用 `offset - slot.OffsetBits`，
浮点槽用 `createValueRangeInsert(..., OffsetBits)`，只有整数返回槽把槽值当整寄存器）：

| 位置 | 修复 |
|---|---|
| `RegisterSignatureRewrite.cpp` `extractReturnRange` | 整数槽直接在槽值上按**相对偏移** `range.BitOffset - slot.OffsetBits` 取；相对 0 且等宽时直接用槽值。浮点/向量槽保持原来的整寄存器重建路径。 |
| 同文件 `castSlotValueToRegister` | 整数槽 `OffsetBits != 0` 时不再 zext，改成 `createValueRangeInsert(0, value, srcBits, OffsetBits)` 把槽值放回寄存器原位（浮点槽本来就是这么做的）。 |

另外修了 final cleanup 里 poison 聚合基座的补齐策略（`replacePoisonAggregateBases`）：
原来给 poison 基座补**所有**未填字段，改写链上常见的
`insertvalue poison, v0, 0` → `insertvalue %x, v1, 1` 会在中途补一个随后被覆盖的
unknown（死占位，还把 unknown 计数抬高）。现在先沿线性 insertvalue 链收集"最终会被
填"的字段：全覆盖 → 基座换 `zeroinitializer`、不补 unknown；部分覆盖 → 只补剩余字段。
新增单测 `testFinalCleanupFillsOnlyUncoveredPoisonAggregateFields`。

## P0.3 指标（hexx64 全量，同一输入、同一台机器）

| 指标 | 修复前 | 槽修复后 | 槽修复 + poison 聚合补齐 |
|---|---|---|---|
| `lshr i24`（return slot 坐标错位）| 841（其中 `%X.ret_slot` 691）| 5 | **5** |
| `unknown` 总数 | 514 | 529 | **509** |
| `unknown` 细分 | poison_aggregate_field=5 | poison_aggregate_field=20 | **poison_aggregate_field=0** |
| 指令数 | 1,129,415 | — | **1,128,543**（−872）|
| IR 字节 | 86,189,145 | 86,164,903 | **86,161,189**（−28 KB）|
| 本地寄存器读 / clobber | 2204 / 8603 | 2204 / 8603 | **2204 / 8603** |
| verify（LLVM 22）| ok | ok | **ok** |
| ctest | 19/19 | 19/19 | **19/19** |
| 性能 | 534 s | 549 s | 548 s（噪声范围内）|

说明：槽修复本身会让两处"按整寄存器坐标重建返回槽"的**正确**返回值第一次真正
流进 IR，把之前被错位掩盖的 `poison_aggregate_field` 暴露为 15 个死 unknown
（514→529）；`replacePoisonAggregateBases` 改成按 insertvalue 链判断"最终有没有人填"
之后，这 15 个死占位全部消失，而且原有的 5 个也不用了 → 净 −5。
另：i24 的 `lshr` 从 841 降到 5，另外 145 个是 phi 级（不是 `%X.ret_slot` 形）的同类
错位，也一并消失。

fortune：19/19 用例继续通过（unknown 0）。


# 实现记录：P1 零扩展链消冗余（E）——实测后暂缓

## 做了什么

在 pre-summary peephole 末尾（`narrowObservedReads` 之后）加
`collapseZeroExtensionMaterializations`，匹配：

```
partial_write.i64.i32(@G, v, 0)   ; 紧邻
%r = partial_read.i64.i32(@G, 0)  ; 紧邻
%e = zext %r to i64               ; 紧邻
store i64 %e, ptr @G
```

两种落法都实现并测过：

- **完全消冗余**：删 `partial_write` + 回读，`zext` 源换成 `v`（净效果 `G = zext(v)`）。
- **回读转发**：只把回读的使用者换成 `v`、删回读，保留 `partial_write`（纯 SSA 等价，
  不动寄存器定义）。

hexx64 触发 57,725 次 / 59,343 个 32 位写（和形态统计的 98.3% 一致）。

## 实测（hexx64 全量，同一输入）

| 指标 | P0 基线 | 完全消冗余 | 回读转发 |
|---|---|---|---|
| 指令数 | 1,128,543 | **1,088,681**（−3.5%）| 1,123,714（−0.4%）|
| 本地寄存器读 | 2204 | 2164 | 2204 |
| clobber 占位 | 8603 | **8174**（−429）| 8568（−35）|
| `unknown` | 509 | **555（+46）** | 511（+2）|
| 其中 `poison_range_extract_source` | 1 | **41（+40）** | 1 |
| 其中 `return_binding_uses_clobber_value` | 310 | 316 | 312 |
| 时间 | 548 s | 480 s | 487 s |

## 结论：暂缓，原因不是形态识别而是需求/下毒机器

完全消冗余会把"低半段已被 partial_write 定义"这个 range 边界去掉，改成一次全宽
store。之后个别函数（hexx64 `FUN_5ae00` 一类"CF → 另一个寄存器"的生成链）在
`rewritePartialWrites` 的 `rewriteUndemandedRegisterStoreOperands` 里被判成
"零需求"并下毒（`!notdec.register.summary_ssa.zero_demand_operand`，`original_opcode=icmp`），
真实计算链断掉，最后以 `poison_range_extract_source` 的形式变成 unknown。

- 用 `residue_removal=false` 的 stage dump 定位到：`%12 = zext i1 poison
  (!zero_demand_operand)`，被下毒的是 CF 标志位链上的 `icmp`；
- 根因在 `FunctionBuilder::computePartialDemands` 的需求种子：寄存器 store 的写入值
  不直接 seed，只依赖"下游纯值链"回传需求。回读转发版保留了 partial_write，链形状
  不变，所以只有 +2（来自个别返回绑定），完全消冗余则放大到 +46。
- 这正是 P3 要动的那套机器（把值层搬进窄化 pass、demand 只做寄存器层）。**等 P3
  落地后再回来做 E**；那时全宽 store 上做值层窄化（B'）是安全的，也不会再依赖
  poison 式的"零需求"判定。

回读转发版虽然只 +2、−35 clobber，但收益（−0.4% 指令）不值得引入任何回归，也一并
回滚。当前代码树保留 P0 的提交 `af4e86d`，E 的代码不落地（实现思路和匹配器留在本节，
P3 之后可直接复用）。

# 实现记录：P3 宽度窄化 pass（opt-in）+ 最终 demand 改纯寄存器层

## 结构

- `NativeRegisterSummaryOptions::NarrowPartialAccesses`（默认 **false**）、
  pipeline 选项 `register-elimination.narrow_partial_accesses`。
- `Analyzer::run()`：
  1. `runBottomUp()`；
  2. `UseValueDemandLayer=true` 跑一遍带值层的 demand（沿用原来的两层定点，只是
     现在它的产物是**宽度计划** `WidthPlans`，不再是最终 facts）；
  3. `applyPartialWidthNarrowing()` 把计划生成到 IR：
     - 读：`partial_read.iFULL.iW(@G, off)` → `partial_read.iFULL.iK(@G, off)` +
       `zext`（K = 需求位宽向上取到 8/16/32/64，且 K < W）；
     - 写：`partial_write.iFULL.iW(@G, v, off)` / 整寄存器 `store v` → 写值换成
       `zext(trunc v to iK)`，**声明宽度/定义范围不动**（B'，避开"未写位旧值"证明）；
  4. 有改动 → `Demands/DemandEdges` 清空、重跑 `runBottomUp()`（Effects/ReadEntry
     依赖新的读宽度）；
  5. `UseValueDemandLayer=false` 再跑一遍 demand：读按声明宽度记账、写按声明范围
     擦除，**不再需要值层的"这次读要多少位" seed**，最后 facts 全部来自这一遍。
- 单测（`tests/native_register_summary_test.cpp`）：
  `testNarrowPartialAccessesNarrowsReadWidth`（i32 读只观察低字节 → i8 读 + zext）、
  `testNarrowPartialAccessesNarrowsWriteValue`（整存值只观察低字节 → trunc+zext；
  注意要把函数出口的 ABI 返回值需求用一个覆盖写挡掉，否则观察位永远满宽）、
  `testNarrowPartialAccessesOffByDefault`。

## 实测（hexx64 全量，同一输入）

| 指标 | P0 基线（seed 版 demand）| P3 窄化 on | P3 窄化 off（只改 final demand 为寄存器层）|
|---|---|---|---|
| rewrites | — | 78,454 | 0 |
| `unknown` | 509 | 511 | 511 |
| 本地寄存器读 | 2204 | 2202 | 2204 |
| clobber 占位 | 8603 | 8548 | 8603 |
| 指令数 | 1,128,543 | 1,131,253 | 1,128,543 |
| `read_entry` 寄存器数（final summary）| 17980 | 17948 | 17980 |
| `demanded_returns` | 4625 | 4624 | 4643 |
| 时间 | 548 s | 548 s | 551 s |
| ctest | 19/19 | 19/19 | 19/19 |

fortune：窄化 on 时 `rewrites=375`，unknown 0、寄存器读 0、clobber 0、facts 与基线完全一致，
指令数 3519→3593（都是 zext/trunc 胶水）。

## 结论与卡点

1. **窄化本身是语义等价的**（读收窄 + zext、写值 trunc+zext 都保持定义范围），
   hexx64/fortune 的 LLVM 22 verify 都通过，单测钉死了两个形态。
2. 窄化把 `demanded_returns` 从 4643（纯寄存器层，偏保守）拉回 4624（seed 版是 4625），
   说明"宽度写进 IR"确实能替代值层的一部分作用；但**还剩 2 个 unknown**
   （`poison_call_argument` 176→178，集中在 `FUN_12a0b0` 一个函数），
   以及 **+2,710 条指令 / +208 KB** 的 zext/trunc 胶水。
3. 因此这个 pass **先 opt-in、默认关**（默认路径零变化），下一步：
   - 把"整寄存器 `load @REG` 只观察低 N 位"也纳入计划（目前只处理 `partial_read`；
     这正是 pre-summary peephole `rewriteLoad` 覆盖不全的部分，也是 P2 的内容），
     很可能就是剩下 2 个 unknown 的来源；
   - 窄化后再跑一遍种子 demand 收集第二轮计划（当前只跑一轮），看能否收敛到
     `demanded_returns=4625` 且 unknown 回到 509；
   - 两者都绿之后把默认打开、然后删掉 demand 里的值层（`computeValueDemands`
     只留给窄化 pass），兑现"demand 不用维护读需要多少位"。

## 补充：整寄存器 load 也纳入计划（P3 第二轮）

`PartialWidthPlan::Loads`：`load i64 @REG` 的值需求只有低 N 位时，同样下沉成
`partial_read.i64.iK(@REG, 0)` + `zext`（跳过 volatile/atomic/非整数/非整宽/ignored）。

hexx64（narrow on）：rewrites 78,454 → **79,629**（其中 load 1,175），
`loads` 349,355 → 348,180，`read_entry` 17980 → **17947**，
`demanded_returns` 4624，unknown 仍为 511，指令 1,132,012（+3,469，胶水大部分被
后续 InstCombine 折掉），clobber 8549，时间 559 s。

### 精度收益：379 个函数的位级 facts 变窄

按函数逐个比 `!notdec.register.summary` 的位掩码（baseline vs narrow on），
**379/4943 个函数**的 facts 变窄，典型：

```
FUN_48b90 RDX  read_entry FFFFFFFFFFFFFFFF -> FFFFFFFF
FUN_48b90 RSI  read_entry FFFFFFFFFFFFFFFF -> FFFFFFFF
FUN_49310 RAX  exit_demand FFFFFFFF        -> FF
FUN_4a990 RDX  read_entry FFFFFFFF         -> FF
FUN_166c00 RSI read_entry FFFFFFFF         -> FF
```

这正是"IR 自己表达宽度"的收益：之前靠值层掩码隐含的"只读低 32/8 位"，现在真的
变成了 `partial_read.i64.i32/i8` 和 `read_entry=0xFFFFFFFF/0xFF`。

### 剩余 2 个 unknown 的精确位置（待审计）

`poison_call_argument` 176 → 178，只差一个函数 `FUN_12a0b0`：

```llvm
; baseline：第 6 个实参是 R8（两个 i32 段拼成 i64）
%49 = call ... @FUN_4ae60(..., i64 %notdec.reg.insert.lower1179, ...)
; narrow on：R8 的 phi 整段消失，实参变成 unknown
%unknown.arg = call i64 @notdec.unknown.i64(), !notdec.unknown.source !8362
%49 = call ... @FUN_4ae60(..., i64 %unknown.arg, ...)
```

`FUN_4ae60` 的 R8 入参需求被窄化（同批函数里 `read_entry FFFFFFFFFFFFFFFF -> FFFFFFFF`），
调用点按新签名只需要低 32 位；但调用者的 R8 range 计划把整个 R8 赋值删掉了
（连低位 phi 一起），实参因此落成 poison → `poison_call_argument` → unknown。

也就是说：**窄化暴露了"callee 只需求 32 位时 caller 侧 range 赋值被整体丢掉"的一个
既有缺口**（不是窄化本身写错：被删的 phi 低位本来是需要的）。下一步要么在
call-site closure 里按新签名重算 R8 的 segment（保留低位），要么把"整段赋值"
的删除条件收紧。这也是 §8 liveness 审计（P4）要覆盖的一条。

## 补充：分离读窄化与写值窄化（A/B 开关 + 归因）

新增 `narrow_partial_write_values`（默认 true），用来把两类改动对指标的影响分开：

| 配置 | rewrites | unknown | 本地寄存器读 | clobber | 指令 | 时间 |
|---|---|---|---|---|---|---|
| 基线（窄化关）| 0 | 509 | 2204 | 8603 | 1,128,543 | 548 s |
| 窄化 on（读写都窄化）| 79,629 | 511 | 2202 | 8549 | 1,132,012 | 559 s |
| 窄化 on（只窄化读/load）| 16,301 | 511 | 2207 | 8549 | 1,131,971 | 543 s |
| 只换寄存器层 demand、IR 不动 | 0 | 511 | 2213 | 8603 | 1,128,543 | 551 s |

unknown 的**细分原因**把两件事分开了：

```
基线            : ... poison_call_argument=176, return_binding_uses_clobber_value=310
只换 demand     : ... poison_call_argument=176, return_binding_uses_clobber_value=312  (+2)
窄化 on         : ... poison_call_argument=178  (+2), return_binding_uses_clobber_value=310
```

- "只换 demand"的 +2 来自返回绑定（值层读掩码比声明宽度窄，换成寄存器层后返回需求略宽），
  **窄化能把它收回来**（310 = 基线）；
- "窄化 on"的 +2 是另一处：`FUN_d6cb0` 的 R8 返回槽在窄化后消失
  （`{i24,i24}` → `i24`），调用点对 R8 的 post-call 值从 clobber 占位变成
  `call_effect_mixed` unknown（`mixed && !carried` 分支，见 FunctionBuilderSsa.cpp:486），
  然后变参实参逻辑 `shouldPoisonUnprovenVarArg` 拒绝 unknown 依赖值 →
  `vararg_unknown` → 最终 cleanup 归成 `poison_call_argument`。
  两个站点：`FUN_12a0b0`（R8）、`FUN_12a510`（RCX）。

结论：窄化的读掩码确实能替代值层（返回绑定回到基线），剩下的 +2 是
"返回槽消失 → mixed 效果 → 变参槽拒绝 unknown" 这条链。下一步两条路：
① 读窄化支持"非低位区间"（需求 [8,32) 时生成 `partial_read(G, off+8, 24)` + shl），
   这样调用点对 R8[8,32) 的读会保留，返回槽不会消失；
② 让 mixed 效果的 post-call 值退化成寄存器读而不是 unknown（符合仓库的值表示准则
   "接口值 > 寄存器读 > unknown"，但要单独评估语义）。

### 试过但否掉：读窄化支持"非低位区间"

思路：需求掩码是连续区间 [lo,hi) 时，生成 `partial_read.i64.iK(@G, off+lo)` + `zext` +
`shl lo`，这样 `demand=[8,32)` 这类读也能收窄，而且声明宽度变成 24@8（保留调用点对
R8[8,32) 的读，理论上能让 `FUN_d6cb0` 的 R8 返回槽不消失）。

实测（hexx64，窄化 on）：

| 指标 | 低位窄化 | 支持非低位区间 |
|---|---|---|
| rewrites | 79,629 | 80,011（只多 382）|
| unknown | 511 | **512**（更差）|
| 本地寄存器读 | 2202 | **2225（+23）** |
| 时间 | 559 s | 582 s |

原因：非低位读在寄存器 range 计划里是新的读事件，SSA 往往解析不掉 → 变成寄存器读，
比它省下来的那点宽度更亏。**否掉**，代码不落地。教训：
- 读窄化只在"低位区间"（`lo == 0`）有价值；高半段需求本身说明这条读不是宽度问题，
  而是取值位置问题，应该交给 range 计划/拆分（C）而不是窄化。

### 当前决策（本轮结束状态）

`narrow_partial_accesses` 保持**默认关闭**：默认路径零变化（unknown 509 / 寄存器读 2204 /
clobber 8603 / 指令 1,128,543）。打开后 facts 更窄（379 个函数）、clobber −54、
寄存器读 −2，但 unknown +2（变参槽 `call_effect_mixed` → `vararg_unknown` 那条链）。
下一轮的目标就是把这条链消掉，然后默认打开、再删 demand 的 seed 路径。

# 决策：宽度窄化默认打开（register-elimination）

`NativeRegisterEliminationConfig::NarrowPartialAccesses` 与 pipeline 默认改成 **true**
（`NativeRegisterSummaryOptions::NarrowPartialAccesses` 仍默认 false，直接调用
`runNativeRegisterSummary` 的 pass/测试要显式打开）。同时按 plan §8.5 加了两条 ABI 守卫：
DF（`isAbiBoundaryZeroRegister`）、x87 栈（ST0..ST7 窗口模型）、宽度 > 64 的寄存器
（ZMM 等 128 位槽）都不参与窄化。

## 三 benchmark 同输入 A/B（默认打开后）

| 指标 | fortune 基线 | fortune 窄化 | memcached 基线 | memcached 窄化 | hexx64 基线 | hexx64 窄化 |
|---|---|---|---|---|---|---|
| `unknown` | 0 | 0 | 4 | 4 | 509 | 511 |
| 本地寄存器读 | 0 | 0 | 11 | 11 | 2204 | 2202 |
| clobber 占位 | 0 | 0 | 347 | 347 | 8603 | 8549 |
| 指令数 | 3519 | 3593 | 56,440 | 58,536 | 1,128,543 | 1,131,470 |
| IR 字节 | — | — | 4,221,906 | 4,327,946（+2.5%，含地址满宽与 shl/div 修正）| 86,161,189 | 86,430,863（+0.31%）|
| `read_entry` 位总数 | — | — | 1,800 | **1,456（−19%）** | 7,744 | 5,416（−30%）|
| `demanded_returns` | — | — | — | — | 4,625 | 4,624 |
| 时间 | — | — | 14.5 s | 15.3 s | 548 s | 564 s（+2.9%）|
| LLVM 22 verify | ok | ok | ok | ok | ok | ok |
| ctest | 19/19 | 19/19 | — | — | — | — |

fortune 的 facts 与基线完全一致（只是 IR 里多了 zext/trunc 胶水，后续 InstCombine 折掉大部分）。
memcached 是纯收益：unknown/寄存器读/clobber 全平，`read_entry` 位宽总量 −19%，IR 小 1.1%。
hexx64：unknown +2（0.4%）、clobber −54、`read_entry` 位总量 −30%、379 个函数的位级
facts 变窄；那 +2 是上面定位的"`FUN_d6cb0` 的 R8 返回槽消失 → `call_effect_mixed` →
变参槽拒绝 unknown"链路，属于既有 176 个变参 unknown 模式的一部分，不是窄化本身写错。

## 顺带查明：变参槽的 176 个 unknown 是一条独立链路（新任务，不在本 plan 范围）

做实验把 `mixed && !carried` 从 `markBlockRangeUnknown` 改成走 `callRangeValue`
（clobber 占位）后，hexx64：

```
unknown 511 → 331（−180）    clobber 占位 8549 → 10122（+1573）   时间 555 → 588 s
```

即 176 个 `poison_call_argument` 全部来自"变参实参依赖 mixed-effect unknown →
`shouldPoisonUnprovenVarArg` 拒绝 → `vararg_unknown` → poison → unknown"。
用 clobber 占位换掉是 1:8.7 的坏交易（unknown −180 / clobber +1573），**否掉**。
按仓库的值表示准则（接口值 > 寄存器读 > unknown），更合适的候选是"mixed 效果的调用后值落成
寄存器读"，但它会改变默认的调用效果表示、影响变参类型恢复，需要单独立项评估。

## §8.3 审计必须先修的一条：地址链满宽（影响已打开默认的窄化）

`computeValueDemands` 原来**没有**给地址链 seed 满宽：load/store 的指针、GEP 的
base/下标、`inttoptr` 的源都不进需求图（plan §4 第 4 条早就记过这个缺口）。
窄化默认打开后这就成了正确性问题：一条读的结果如果**同时**喂地址和喂窄观察点
（例如 `%r` 既当指针又取低字节），值层只会给它 8 位需求 → 窄化 → 地址高位被截断。

修法（本轮落地）：在 `computeValueDemands` 的 seed 循环里对
`load/store 指针`、`getelementptr`、`inttoptr` 走地址链，走到整数就整条链满宽 seed
（`seedAddress`，带 visited 集合防指针 phi 环）。

实测（默认打开的窄化，加地址 seed 前后）：

| target | rewrites | unknown | 寄存器读 | read_entry 位总量 | IR 字节 | 时间 |
|---|---|---|---|---|---|---|
| fortune | 405 → **391** | 0 → 0 | 0 → 0 | — | — | — |
| memcached | 7,630 → **6,910** | 4 → 4 | 11 → 11 | 1,456 → 1,456 | 4,175,664 → **4,282,765** | 15.0 → 15.3 s |
| hexx64 | 76,769 → **76,760** | 511 → 511 | 2202 → 2202 | 5,416 → 5,416 | 86,394,943 → **86,394,308** | 553 → 564 s |

即 memcached 上有 **720 条**读、fortune 上 14 条读原本会被（不安全的）窄化，
现在被地址满宽挡住。代价是 memcached 的 IR 比"未加守卫"的窄化版大 2.5%、
和基线比 +1.4%：因为地址链需求变宽 → 返回槽/参数变宽。**这是正确性必要开销**，
之前"memcached IR −1.1%"的数字有一部分是靠不安全的地址链窄化换来的。

下一步（仍未做）：把 `load`/`GEP`/`inttoptr` 之外的地址消费者也补齐
（`ptrtoint`、`select`/`phi` 混合指针、`llvm.*` 内存 intrinsics），并把
"地址链上的值禁止窄化"作为窄化 pass 的显式断言/单测。

## §8.1 审计：写窄化必须避开出口需求（返回槽 / callee-saved 透传）

写窄化（B'）用 `observedWrites`（函数内 liveness）当上界，但**出口需求是函数外的
读者**：调用点读返回槽（`ExitDemand`）、callee-saved 寄存器的"原样保留"语义，这些
都不出现在函数内的 live 里。只按函数内观察位清零，会把真正要返回的高位清掉。

修法：计划写窄化时把 `ExitDemand` 并进目标宽度（`max(观察位, 出口需求位)`），
出口要的位一律保持原值。单测：

- `testNarrowPartialAccessesKeepsExitDemandWide`：写入值只被函数内读低字节、
  但寄存器是 ABI 返回值 → store 的值必须保持原样（不能被 trunc+zext）；
- `testNarrowPartialAccessesNarrowsWriteValue` 改用 R10（非 ABI 输出，避免根函数的
  `seedAbiReturns` 把出口需求塞满导致永远不窄化）。

实测（默认开）：

| target | rewrites | unknown | 寄存器读 | clobber | 时间 |
|---|---|---|---|---|---|
| fortune | 391 → **403**（读 54 / load 30 / 写 319）| 0 → 0 | 0 → 0 | 0 → 0 | — |
| memcached | 6,910 → **6,131** | 4 → 4 | 11 → 11 | 347 → 347 | 15.3 s |
| hexx64 | 76,760 → **80,027** | 511 → 511 | 2202 → 2202 | 8549 → 8549 | 570 s |

rewrites 变多的原因是**两个方向的**：
- 挡：函数内观察位和出口需求冲突时（例如只观察低字节、但返回槽要 [8,32)），
  以前会按低字节清零 → 现在按 `max(观察位, 出口需求位)` 取整，冲突站点直接跳过
  （memcached 上 779 条写窄化被挡住，这些原本会把返回值/保留值的高位清零，
  是真实缺陷）；
- 放：函数内完全没观察、但出口要几位的写（`observed == 0`、`ExitDemand != 0`），
  以前 `target == 0` 直接跳过，现在按出口宽度 `trunc+zext` —— 这是安全的收益
  （出口要的位保留、其余清零），hexx64 上 +3,267 条主要是这类。
unknown / 寄存器读 / clobber 三项在三个 target 上都没有变化。

### §8 清单状态

| 条目 | 状态 |
|---|---|
| §8.1 noreturn 实参入口需求 | 已修（`20261120-01`） |
| §8.1 callee-saved / 返回槽 | **本轮修**：写窄化并入 ExitDemand |
| §8.2 值层 seed 完整性（ret/分支/实参/非寄存器 store/指针/GEP/select/icmp/移位/除法）| 部分：ret/分支/switch/实参/store 值/select/icmp/移位已有；**指针/GEP 本轮补**；除法/取模、extractvalue 待补 |
| §8.3 地址链满宽 | **本轮修**：`seedAddress` + 单测 |
| §8.4 不用 poison 表达未观察位 | 满足：B' 用 0（trunc+zext） |
| §8.5 ABI 边界规则 | DF / x87 栈 / >64 位寄存器显式跳过 |
| §8.6 验证手段 | LLVM 22 verify ✓、fortune 19/19 ✓、hexx64/memcached A/B ✓、单测 5 个（读窄化 / 写值窄化 / 默认关 / 返回出口 / 地址链）；手抽 asm 对照与 Bench2 六 target 未做 |

## §8.2 补齐：移位/除法的需求传递规则

值层 `computeValueDemands` 的 transfer 原来对 `shl`/`ashr`/`udiv`/`sdiv`/`urem`/`srem`
都走 `default`（把结果需求原样套到两个操作数），这既漏需求也不安全：

- `shl x, c`：结果 [c,c+n) 来自源 [0,n)，原样套会把源的 [c,c+n) 要成需求、漏掉
  真正用到的 [0,n) → 窄化会截掉参与运算的低位；
- `ashr x, c`：结果高位是符号扩展，源至少要符号位；
- 除法/取模：两位不同商/余数就整条变，必须满宽（和 peephole 的
  `testWidthNarrowSkipsDivision` 同一条规则）。

补齐后（默认开）：

| target | rewrites | unknown | 寄存器读 | clobber | read_entry 位 |
|---|---|---|---|---|---|
| fortune | 403 → **370**（load 30→9，写 319→307）| 0 | 0 | 0 | — |
| memcached | 6,131 → **6,138** | 4 | 11 | 347 | 1,456（不变）|
| hexx64 | 80,027 → **79,737** | 511 | 2203 | 8,641 | **5,360**（基线 7,744，−31%）|

hexx64 的 clobber 占位从 8,549 回到 8,641（基线 8,603）：移位/除法不再被不安全管理窄化后，
有一批值保持满宽、最后落成 clobber 占位，属于"用一点占位换语义正确"的交换；
read_entry 位总量反而更好（5,416 → 5,360）。verify ok、ctest 19/19。

## P2 结论：局部的 byte-index 读窄化（pre-summary peephole）已经被分析级窄化基本覆盖

把 peephole 的 `narrowObservedReads`（`byte_index_*`，hexx64 上 662 条）临时关掉 A/B：

| target | 指标 | 保留局部窄化 | 关掉局部窄化 |
|---|---|---|---|
| memcached | unknown / 寄存器读 / 指令 | 4 / 11 / 58,536 | 4 / 11 / 58,535 |
| hexx64 | unknown | 511 | 511 |
| hexx64 | 本地寄存器读 / clobber | 2203 / 8641 | 2208 / 8646 |
| hexx64 | 指令 / IR 字节 / 时间 | 1,131,470 / 86,430,863 / 551 s | 1,131,527 / 86,450,799 / 548 s |

结论：分析级窄化把 662 条局部窄化里的绝大部分也做掉了，剩下只有 +5 寄存器读 / +5 clobber /
20 KB IR 的差别（换来 ~3 s）。**保留**局部 pass（便宜、指标略好），但可以确定
"局部读窄化"不再是主线：以后如果要简化，删掉它的代价只有这点。
P2 计划里"把宽度口径统一到 8/16/32/64"的目标由分析级窄化的 `roundedWidth` 承担，
局部 pass 只保留形态识别（byte-index / register move / half-word / constant shift）。

## P5：真改宽度（B）评估 —— 比 B' 全面更好，已设为默认

`partial_write` 的窄化从 B'（声明宽度不动、值 `trunc+zext`）换成 **B**（声明宽度真改：
`partial_write.i64.i32(@G, v, 0)` → `partial_write.i64.i8(@G, trunc(v), 0)`，未写位保留
旧值）。安全性由同一套守卫保证：只改写"写覆盖位里 observed ∩ ExitDemand 都为空"的位，
也就是未写位的旧值没有任何读者（含返回槽/callee-saved 透传）。整寄存器 `store` 不能改
宽度，仍走 B'。

hexx64 同输入 A/B（默认开窄化）：

| 指标 | 基线 | B'（旧默认）| **B（新默认）** |
|---|---|---|---|
| rewrites | 0 | 79,737 | 79,737 |
| `unknown` | 509 | 511 | 511 |
| 本地寄存器读 | 2204 | 2203 | **2201** |
| clobber 占位 | 8603 | 8641 | **8623** |
| 指令数 | 1,128,543 | 1,131,470 | **1,128,730**（+187）|
| IR 字节 | 86,161,189 | 86,430,863 | **86,230,285**（+0.08%）|
| 时间 | 548 s | 551 s | 567 s |
| verify | ok | ok | ok |

B 的收益来自"写范围真的变小"：range 计划少了一批 [0,32) 段和 zext 胶水。
fortune / memcached 上 B 与 B' 的 unknown / 寄存器读 / clobber 完全一致，memcached IR
4,327,946 → 4,324,779（−3 KB），fortune IR 308,456 → 308,456（不变）。

至此写侧也满足用户最初的要求："partial_write 保持/改成声明的真实宽度，IR 自己表达宽度"，
`narrow_declared_write_width` 默认 true（关掉可回 B' 做对比）。

## P5：拆分（C）评估——暂不做，理由

C 的动机是"写变窄后未写位的旧值可能没人读，把低 N 位和高位拆成两个值分别分析"。
B 落地后这个动机基本消失：
- 写侧：B 只在 `observed ∩ ExitDemand` 为空的位上改声明宽度，未写位**没有任何读者**
  这一点已经由 §8.1 的守卫保证，不需要再拆出来单独分析；
- 读侧：读窄化已经把声明宽度改成真实宽度，剩下的"高位没人读"由 range 计划处理；
- 真要拆，收益是"让 range 计划里少一个 [0,32) 段"，但这部分已经被 B 的写范围变小
  吃掉（hexx64 指令 −2,740、IR −200 KB）。
所以 C 只在出现"同一个寄存器同一位置既要窄写、又有人读高位旧值"的真实反例时再做。

## 收尾状态（本 plan 的实现部分）

- 默认路径：`narrow_partial_accesses = true`、`narrow_declared_write_width = true`、
  `narrow_partial_write_values = true`（B' 只用于整寄存器 store）。
- demand：最终 facts 走纯寄存器层；值层（`computeValueDemands` + observedWrites 反馈）
  只服务窄化计划，`liveBeforeBlock` 的 `valueDemands == nullptr` 分支不再看值层掩码。
- 审计：§8.1（noreturn 已修 + 出口需求并入写窄化）、§8.2（补地址链/GEP/inttoptr、
  shl/ashr/除法取模）、§8.3（地址满宽）、§8.4（B/B' 用 0 不用 poison）、
  §8.5（DF/x87/>64 位跳过）已完成；§8.6 里"手抽 asm 对照"和"Bench2 六 target 回归"未做。
- 单测 6 个：读窄化、写值窄化（B'，R10）、默认关闭（summary API）、B 改声明宽度、
  出口需求、地址链；外加 P0 的窄返回槽与链式 poison 聚合两个。

### 最终默认配置的 hexx64 全量数字（无 --config，纯默认）

```
register partial width narrowing: rewrites=79737
notdec.unknown remaining: total=511
local_register_reads=2201  clobber_placeholders=8623
instructions=1,128,733  IR=86,228,702 B  time=554 s  verify=ok
```

对比基线（509 / 2204 / 8603 / 1,128,543 / 86,161,189 / 548 s）：
unknown +2、寄存器读 −3、clobber +20、指令 +190、IR +0.08%、时间 +1.1%，
read_entry 位总量 7,744 → 5,360（−31%）、exit_demand 5,782 → 5,144（−11%）、
3,800+ 个函数的位级 facts 变窄。

# E 重试：根因修掉后收益很大，但 default 仍先不动

## 上一轮 E 失败的根因（这次修掉了）

`computePartialDemands`（FunctionBuilder 的值需求）**不给寄存器写的值 seed**：寄存器写的
消费者是"之后读这个寄存器的地方"，不在值图上。E 把零扩展链消掉之后，`store zext(v)`
的值就没有任何值图后继了 → 被 `rewriteUndemandedRegisterStoreOperands` 判零需求、
下毒 → 后续寄存器读解析到 poison → `poison_range_extract_source` unknown。

修法：seed 循环里给 `store`（寄存器写）和 `partial_write` 的写入值按**满宽** seed。
这条本身是独立收益（下毒只保留给"值图上真的没人用"的子树）：

| target | 修前 unknown | 修后 unknown |
|---|---|---|
| memcached | 4 | **2** |
| hexx64 | 511 | **510** |

## E 实测（hexx64 全量，同一输入）

| 指标 | 不开 E（当前默认）| 开 E（`collapse_zero_extension=true`）| 变化 |
|---|---|---|---|
| zero_extension_collapsed | 0 | 57,725 | — |
| `unknown` | 510 | 516 | **+6** |
| 本地寄存器读 | 2201 | **2158** | −43 |
| clobber 占位 | 8623 | **8150** | **−473** |
| 指令数 | 1,128,752 | **1,088,384** | **−40,368（−3.6%）** |
| IR 字节 | 86,229,078 | **83,187,550** | **−3.0 MB（−3.5%）** |
| 时间 | 550 s | **495 s** | **−55 s（−10%）** |
| verify | ok | ok | — |

fortune：collapsed=333、unknown 0（不变）、verify ok。
memcached：collapsed=5,466、unknown 2（与不开 E 相同）、指令 58,533 → 57,684。

`unknown` 的 +6 全是 `return_binding_uses_clobber_value`（310 → 316），集中在 6 个
函数的 RSI/RAX 返回槽：这些槽的值原本就是"调用后的任意值（clobber 占位）"，E 之后
表示成带归因的 `notdec.unknown`——语义等价、只是记账从 clobber 变成 unknown。

## 决策

E 的收益（−473 clobber、−43 寄存器读、−3.6% 指令、−3.5% IR、−10% 时间）远大于 6 个
"clobber→unknown" 的记账变化，但 unknown 是仓库的头号指标，**暂不默认打开**，
用 `collapse_zero_extension` opt-in；下一轮把 6 个返回槽的绑定路径补上（让它们
继续用 clobber 占位而不是 unknown），再默认打开。

## E 默认打开（`collapse_zero_extension = true`）：六 target 回归

| target | unknown（关 → 开 E）| 寄存器读 | clobber | 指令 | IR 字节 | collapsed | verify |
|---|---|---|---|---|---|---|---|
| fortune | 0 → 0 | 0 → 0 | 0 → 0 | 3,593 → 3,694 | — | 333 | ok |
| memcached | 2 → 2 | 11 → 11 | — | 58,533 → 57,684 | 4,324,779 → 4,259,490 | 5,466 | ok |
| hexx64 | 510 → **516** | 2201 → **2158** | 8623 → **8150** | 1,128,752 → **1,088,384** | 86,229,078 → **83,187,550** | 57,725 | ok |
| vsftpd | 0 → 0 | 7 → 7 | 0 → 0 | 22,520 → 22,419 | 1,744,037 → 1,736,339 | 2,501 | ok |
| lighttpd | 70 → 70 | 207 → **195** | 810 → 810 | 63,831 → 62,300 | 5,033,151 → 4,907,184 | 7,203 | ok |
| libuv | 8 → 8 | 5 → 5 | — | 38,241 → 37,977 | 2,896,291 → 2,868,875 | 3,197 | ok |

- 六个 target 里五个 unknown 完全不变；hexx64 +6，全部是 `return_binding_uses_clobber_value`
  （6 个函数的 RSI/RAX 返回槽：纯 clobber 图 → 带归因 unknown，值本身都是"调用后的任意值"）；
- 位级 facts 在 hexx64 上与不开 E **完全一致**（read_entry 5,360 / exit_demand 5,144 /
  return_entry 2,744 / may_non_entry 36,472），说明 E 只影响值的表示和 IR 规模；
- 收益：hexx64 指令 −3.6%、IR −3.5%、clobber −473、寄存器读 −43、时间 −10%；
  lighttpd 指令 −2.4%、IR −2.5%、寄存器读 −12。

因此 E 改为 **默认打开**（`collapse_zero_extension = true`，可关）。

### 最终默认配置（无 --config）hexx64 全量数字（E + 窄化 + B 全开）

```
zero_extension_collapsed=57725   register partial width narrowing: rewrites=60210
notdec.unknown remaining: total=516
local_register_reads=2157  clobber_placeholders=8147
instructions=1,088,199  IR=83,172,220 B  verify=ok
```

对比最初基线（unknown 509 / 寄存器读 2204 / clobber 8603 / 指令 1,128,543 / IR 86,161,189）：

| 指标 | 基线 | 最终默认 | 变化 |
|---|---|---|---|
| unknown | 509 | 516 | +7（+6 为 E 的 clobber→unknown 记账，+1 为 P0 之后窄化引入的变参槽）|
| 本地寄存器读 | 2204 | 2157 | **−47** |
| clobber 占位 | 8603 | **8147** | **−456** |
| 指令数 | 1,128,543 | **1,088,199** | **−40,344（−3.6%）** |
| IR 字节 | 86,161,189 | **83,172,220** | **−3.47%** |
| read_entry 位总量 | 7744 | 5360 | **−31%** |
| exit_demand 位总量 | 5782 | 5144 | **−11%** |
| 时间 | 548 s | 495 s | **−10%** |

fortune/memcached/vsftpd/lighttpd/libuv 的 unknown 与寄存器读全部持平（fortune 0/0、
memcached 2/11、vsftpd 0/7、lighttpd 70/195、libuv 8/5），IR 与指令在轻量 target 上
−0.4%~−2.5%。

# §8.6 语义核对：抽样 16 个窄化站点对 asm 检查（2026-11-22）

## 方法

给窄化 pass 加了三个 env 开关（默认关闭、不影响生产路径）：

- `NOTDEC_TRACE_NARROW_SITES=<函数名子串>`：打印每条窄化决策（函数/寄存器/位段/
  改前改后宽度/站点指令/该值的使用者）；
- `NOTDEC_DUMP_PRE_NARROW=<文件>`：在窄化前 dump 模块（= 窄化看到的 IR）；
- `NOTDEC_DUMP_POST_NARROW=<文件>`：窄化后 dump。

对每个站点做三件事：① 在 pre-narrow IR 里沿 SSA 使用链走到真正的观察点；
② 确认观察点只用到 `[0,after)` 内的位（含函数出口需求）；③ 到 asm 里找到对应的
机器指令，确认位宽语义一致。

## 结果（16 个站点，全部通过）

| # | target / 函数 | 窄化 | 观察点（IR） | asm 对应 | 结论 |
|---|---|---|---|---|---|
| 1 | memcached FUN_10240 | read RAX 32→16 | `lshr 6`→`zext`→store→`and 4` | `shr $0x6,%eax; and $0x4,%eax` | 只观察 bit0，源只需 bit6 ✓ |
| 2 | memcached FUN_161c0 | read RCX 32→8 | `and -64`→store→`cmp -128` | `mov %edx,%ecx; and $0xffffffc0,%ecx; cmp $0x80,%cl` | 只比较 cl ✓ |
| 3 | memcached FUN_108a0 | read R8 32→8 | `+1`→store→`partial_read.i8` | 字节自增 | 只读低字节 ✓ |
| 4 | memcached FUN_108a0 | store R8 64→8 | 同上 | 同上 | 高位无读者 ✓ |
| 5 | memcached FUN_13f80 | store RBX 64→32 | 值是 `zext(ESI)`，天然 32 位 | `mov %esi,%ebx` | 值高位本来就是 0 ✓ |
| 6 | memcached FUN_13f80 | store RDX 64→32 | 值是 `zext(load i32)` | `mov 0x50908,%edx` | 同上 ✓ |
| 7 | memcached FUN_161a0 | store RSI 64→32 | 值是 `zext(zext(i8))` | `movzbl`+`mov` | 同上 ✓ |
| 8 | memcached FUN_15d90 | read RDX 32→16 | `or 0x20`→`mov %dx` | `movzwl 0x26(%rax),%edx; or $0x20,%edx; mov %dx,0x26(%rax)` | 源头/观察都是 16 位 ✓ |
| 9 | memcached FUN_15d90 | read R9 32→8 | `shl 8`→`mov %r9w`/`and 8,%edi` | `shl $0x8,%r9d; or %edx,%r9d; mov %r9w,0x26; lea 0x0(,%r9,4),%rdi; and $0x8,%edi` | 只观察 `[0,16)` 与 bit1 ✓ |
| 10 | memcached FUN_1d670 | load RDI 64→32 | store 到 RBX，函数内 RBX 全是 32 位读 | `mov %rdi,%rbx` 后全用 `%ebx` | ✓ |
| 11 | memcached FUN_18b20 | write i16→i8 | 值是 `lshr i16,13`（∈[0,7]）→ `partial_read.i8` | `movzwl`,`and $0x1,%eax` | 高位天然 0 ✓ |
| 12 | memcached FUN_18a40 | write i16→i8 | 同 11 | 同上 | ✓ |
| 13 | memcached FUN_14460 | write i32→i8 | 值 `zext(i16)`；之后只读字节；出口需求 `[0,8)` | `movzwl`+字节读 | ✓ |
| 14 | memcached FUN_14460 | store RAX 64→8 | 同 13 | 同上 | ✓ |
| 15 | hexx64 FUN_132550 | read RAX 32→8 | `lshr 7`→`and 1` | `mov 0x4(%rax),%eax; shr $0x7,%eax; and $0x1,%eax` | 只需 bit7 ✓ |
| 16 | hexx64 FUN_debc0 | read RDI 32→8 + store RCX 64→8 | `and i8 %cl,63` → `shl %cl,%rax` | `mov %edi,%ecx; shl %cl,%rax`（x86 用 `cl&0x3f`） | 只需 cl 的 6 位 ✓ |
| 17 | hexx64 FUN_2916a0 | read RAX 32→16 + store 64→8/16 | `lshr 15`→`and 1` | `shr $0xf`+`and $0x1` | ✓ |

两个在核对中值得记的细节：

- FUN_15d90 的 `%R9D320 = partial_read.i64.i32(@R9,0)` 是一个**没有使用者的 32 位读**
  （lifter 死读）。按"读 = 观察"的朴素理解它会把 R9 的 `[0,32)` 全算成被观察，
  窄化就不成立；实际 liveness 只从真正的观察点（`mov %r9w` / `and $8`）反向推，
  所以它不贡献需求——这正是"用 demand 而不是用读的宽度"的价值。
- 所有抽样站点的观察宽度都 ≥ 分析给的目标宽度（分析更保守），没有发现一例
  "窄化把被观察位截掉"。

## §8.7 单测账：满宽 seed 之后 demand 下毒机制对寄存器写失效（2026-11-22）

**发现**：`78ce02a`（E 的根因修复）给"寄存器写的值 / partial_write 的值"按满宽
seed 之后，`rewritePartialWrites` 里的 demand 下毒走查对寄存器 store 一律
`Rejected`——它的根 demand 是满宽，走查只会在"被 mask/trunc 折成零 demand 的
子树上"才下毒。6 个单测还在断言旧机制（`PartialDemandMatched >= 1`、毒化
metadata、旧 load 被摘掉），因此在干净 HEAD 上就是红的。之前的 `ctest 19/19`
是在**没重编测试**的旧二进制上跑的，属于流程失误：以后每次声称 ctest 结果前
必须先 `cmake --build build`（全量，含测试 target）或至少编 `native_register_core_test`。

**新契约**（测试按这个改）：
- 寄存器写的值满宽 seed，demand 走查**不**毒化它 → `PartialDemandMatched == 0`、
  `PartialDemandRejected >= 1`、没有 `!notdec.register.zero_demand_operand` 归因；
- 没人读的寄存器写由死 store 清理连根删掉（测试里跑完函数体只剩 `ret void`），
  这是替代"毒化值图"的清理路径；
- 普通内存 store 的地址链（`inttoptr`）不受影响。

改名后的单测：`testPartialKeepHighDeadStoreIsRemoved`、
`testPartialDemandDoesNotPoisonRegisterStoreValues`、
`testPartialZmmKeepHighDeadStoreIsRemoved`、`testPartialZmmNakedDeadStoreIsRemoved`、
`testPartialZmmDisjointLaneChainDeadStoreIsRemoved`。

**待办**：既然对寄存器 store 已经全部 `Rejected`，`computePartialDemands` +
`rewriteUndemandedRegisterStoreOperands` 实际已是死路径（只剩"mask/trunc 折成
零 demand"的罕见情形）。要么删掉这套机制和 4 个计数（`partial_demand_*`），要么
给它换成"按寄存器写观察位 seed"的精确版；现在先留着，单独一轮处理。

# §9 "mixed 调用效果 → 寄存器读"实验与最终落点（变参槽寄存器读，2026-11-22）

原始设想：把调用边界上"mixed 效果"（callee 可能写、也可能保留这几位）的调用后
值从 `notdec.unknown` 换成寄存器读，从而消掉 `poison_call_argument` 那 178 个 unknown。

## 9.1 三种实现与实测（hexx64 全量，同构建 A/B）

| 变体 | unknown | 寄存器读(本地) | clobber 占位 | 时间 |
|---|---|---|---|---|
| 基线（mixed=unknown） | 516 | 2157 | 8147 | 503 s |
| A：调用点 eager 寄存器读 | — | — | — | memcached +15.6%（51,400 条死读） |
| B：使用点 lazy 寄存器读 | **336** | 2171 | **9232（+1085）** | 510 s |
| C：变参槽寄存器读（最终） | **338** | 2319 | **8147（不变）** | 513 s |

两个被否掉的变体、原因：

- **A（eager：每个 mixed (call, range) 都在调用点造寄存器读）**：memcached 上造了
  51,400 条寄存器读，绝大多数没人用，最后被 DCE 掉，但编译时间 13.6s→15.7s（+15.6%），
  超过 10% 的红线。
- **B（lazy：在真正需要值的地方补寄存器读）**：确实消掉 180 个 unknown，但请求值的位置
  在 **CFG 汇合点**，汇合点要建 phi 就必须向各前驱要值，于是前驱的调用点被拖出一堆
  `summary_clobber` 占位：clobber 8147→9232（+1085）。这是 1:6 的坏交易（与之前
  被否的 1:8.7 同类）。
- 结论：**"换掉 mixed 边界值"本身不划算**——unknown 便宜的原因正是它在汇合点短路，
  不把"要一个值"的需求传播到前驱。

## 9.2 采用：只换变参槽的实参（C）

问题真正的落点在 `shouldPoisonUnprovenVarArg` 拒绝的那个**实参值**上：
`vararg_unknown → poison → unknown` 的往返只为了给"依赖 unknown 占位的变参槽"
一个占位。这里换成**调用点寄存器读**：`load @REG` / `partial_read.i64.iN(@REG, 0)`
（`!notdec.register.summary_ssa.vararg_read` 标记），保留寄存器/位段/位置，
既不毒化也不丢信息（寄存器值表示准则：接口值 > 寄存器读 > unknown）。

配套的关键一点：`collectAccesses` 跳过带 `vararg_read` 标记的读——它是**既定
表示**，不是待解析的缺口。不跳过的话，清理遍会把它解析回上一个调用点的
`summary_clobber` 占位，clobber 又会涨回去（memcached 实测 +2，hexx64 会更多）。

## 9.3 验证

| target | unknown（前→后） | 寄存器读（前→后） | clobber | 时间 | verify |
|---|---|---|---|---|---|
| hexx64 | 516 → **338**（−178） | 2157 → 2319 | 8147 → 8147 | 503 → 513 s（+2%） | ok |
| lighttpd | 70 → **40**（−30） | 195 → 223 | 810 → 810 | — | ok |
| memcached | 2 → **1** | 11 → 12 | 367 → 367 | — | ok |
| vsftpd | 0 → 0 | 7 → 7 | 0 → 0 | — | ok |
| libuv | 8 → 8 | 5 → 5 | 7 → 7 | — | ok |
| fortune x86_64 | 0 → 0 | 0 → 0（residue audit 仍为空） | 0 → 0 | — | ok |

- hexx64 的 178 个全部是 `poison_call_argument`；`call_effect_mixed`（2）、
  `return_binding_uses_clobber_value`（316）等不变，说明没有把 unknown 挪到别处。
- 指令数 1,088,199 → 1,088,200（持平）；`llvm-as` + `opt -passes=verify` 通过；
  ctest 19/19。

结论：**变参槽寄存器读默认打开**（`unproven_vararg_bare_read = true`，保留开关做 A/B）。

## 9.4 顺带修：pcode 侧"掩码用 + 宽用共用一个整寄存器读"没有拆分

`ctest notdec.pcode_to_llvm.cfg` 原本是红的（与 §9 无关，是重编测试后才暴露的
既有失败）：`narrowMaskedRegisterReads` 要求这个整寄存器读的**所有**使用者都是
常量掩码，否则整条跳过；而单测 `testMaskedRegisterReadKeepsWideUseOnItsOwnRead`
要求"掩码那次读收窄、宽用保持整读"两个独立读。改成按使用者拆：只替换掩码用的
operand，宽用继续用整读；全部使用者都是掩码时才删整读。

## §9.5 残留 clobber 占位 → 寄存器读（2026-11-23）

§9.1 的教训是"别在 builder 里换调用边界的表示"，但**重写之后还活着的**
`summary_clobber` 占位是另一回事：它声称"这是某调用返回槽的值、重写会来解析"，
重写后还活着说明这个调用根本没有通道（或解析失败）——兑现不了的承诺。按 §8
（Arch2.md）的优先级"接口值 > 寄存器读 > 占位"，把它就地换成同（寄存器, 位段）的寄存器读。

实现放在 `NativeRegisterFinalCleanup`（新增
`replaceResidualClobberPlaceholders`），不是 builder：

- builder 阶段的占位是**证据**（`addDemandedExternalReturns` 靠"调用后状态被读"
  给未知外部补返回槽），也是重写时可能被解析成真值的接口值；
- 只有重写之后仍被使用的占位才是残留，这时它所在的位置（调用点后）就是"读这一刻
  的寄存器"的正确位置；
- 没人用的占位留给已有的死 helper 清扫，不制造新的死读。

实测（默认配置）：

| target | clobber | 本地寄存器读 | boundary 寄存器读 | unknown | 时间 | verify |
|---|---|---|---|---|---|---|
| hexx64 | 8147 → **270** | 2319 → 9589 | 222 → 761 | 338（不变） | 508 s（不变） | ok |
| memcached | 367 → **31** | 12 → 268 | 12 → 91 | 1（不变） | — | ok |
| fortune x86_64 | 0 → 0 | 0 → 0 | 0 → 0 | 0 | — | ok（residue audit 仍为空） |

hexx64 指令数 1,088,200 → 1,088,067（−133），IR 83.2 MB 持平；ctest 19/19。
开关 `uncarried_clobber_bare_read` 默认开（保留做 A/B）。
