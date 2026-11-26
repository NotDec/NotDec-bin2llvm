# native 寄存器接口：现状复核与 carrier-first 重设计

## 用户原始 prompt

> 阅读Arch2.md，认真理解当前代码架构。当前在处理10.这一块新增的内容。根据代码看看当前开发得怎么样了。思考当前的实现思路对不对，前面的保守地多创建参数和返回值应该以及实现了，检查一下实现的思考是否正确。后面的清理部分可能当前实现的思考不够好，思考，如果从零开始设计，不受当前的思路影响的话，有没有更好的方案？

## 计划

1. 复核当前默认 pipeline 与 2026-11-24 的改动（selective entry param、interface-pruning、metadata）。
2. 用 hexx64 全量 + stage 快照定位 22,057 条寄存器读的来源，核对"保守建接口值"是否按 Arch2 §10 实现。
3. 检查 F2 清理的判据（useful/fed、类型级删除、两次固定运行）是否成立。
4. 从零给出接口推断 + 清理的分层方案，并与当前方案对比。
5. 给出短期修复顺序与验收口径；代码改动另行追加。

## 结论摘要

1. **"保守多建返回槽"只应建在 Demand 上，不能建在 MayNonEntry 上。** 当前默认实现是 demand-driven（`InitializeAllWrittenDemand=false`），这部分是对的；全量 MayNonEntry seed 的失败（23k 寄存器读）不是调参问题，而是把返回 struct 变成大 aggregate 后 useful 分析无法按字段裁剪。
2. **"保守多建入口形参"在语义上不成立。** 形参不是免费的接口值通道：它把 callee 的一条入口寄存器读变成**每个调用点**各一条读，调用点没有真实来源时还会落成 unknown。正确判据是 **must-feed：所有调用点都有真实来源**，而不是当前 F2 的 may-fed。2026-11-24 的 selective entry-param 实验（842f92b）因此是净回归：hexx64 5,719 → 22,057 条寄存器读，unknown 21 → 6,165，fortune x86_64 回归失败（ctest 19/20）。
3. **F2 的清理判据不是"可观察性"判据，而是"值可达性"判据**，存在四个结构性问题：外部可见函数的全部返回字段都被当 sink（包括我们发明的字段）、aggregate 整块使用不按字段传播、把 DCE 混进 interface pruning、apply 的保守回退与两次固定运行互相矛盾。它只能删掉"局部没人用"的通道，删不掉"自维持接口环"。
4. **更好的方案是"先建值图、后定接口"**：builder 先产出带符号 Entry/CallResult 节点的 range SSA，再在图上同时解 Demand（返回槽）和 must-feed（入口形参），最后一次签名重建；清理只做 channel 级 dead interface elimination（DAE 式定点）+ 标准 DCE/DSE，不再做 value-level useful/fed。
5. **短期先回退/关掉 selective entry-param 的 clone 双跑**，恢复到 5.7k/21 的基线，再按 must-feed 重做；F2 改为迭代到定点，且对参数区分 keep/demote。

## 1. 当前实现状态

### 1.1 pipeline

默认序列（`lib/core/NativePipelineSpec.cpp:556`）：

```text
instcombine
register-elimination
interface-pruning
instcombine
function-pointer-promotion   (仅 Binary 输入)
post-rewrite-peephole
final-cleanup
interface-pruning
instcombine
erase-dead-helpers
```

`interface-pruning` 默认 `enable=true`，删返回字段和形参；分析前先跑
`scalarizeAggregateExtracts`（`lib/core/NativePipeline.cpp:397`）。

### 1.2 2026-11-24 新增的东西

- `NativeInterfacePruning`：value-level useful/fed + 类型级删除 + 死值链删除
  （`lib/passes/register/InterfacePruning.cpp`）。
- 寄存器接口 metadata：`!notdec.register.params` / `!notdec.register.returns`
  （`RegisterSignatureRewrite.cpp`，`4ddae0c`）。
- selective entry-param discovery：在 clone 上完整跑一遍 register-elimination，
  收集最终仍存在的入口寄存器读，再在原 module 上把这些 range 的 `ReadEntry`
  置位（`NativeRegisterElimination.cpp:591`）。
- `runNativeRegisterElimination` 现在只要 `EnableRewrite` 就 **clone + 实跑两遍**
  完整消除流程（`NativeRegisterElimination.cpp:596-602`）。

### 1.3 hexx64 当前数据（从 `/tmp/hexx-ana-snap/000-instcombine-after.bc` 重跑）

| 指标 | 当前默认 | selective 之前基线 |
|---|---:|---:|
| 寄存器读 | **22,057**（local 18,938 + boundary 3,119） | 5,719 |
| unknown calls | **6,165**（`call_effect_mixed` 6,144） | 21 |
| IR 指令 | 1,195,566 | ~1,058,000 |
| verify | ok | ok |

ctest：19/20；`notdec.native_llvm.realworld_fortune_x86_64` 失败
（5 条 entry 寄存器读：`FUN_3eb0` 的 RBP/R13/R14/R15，`FUN_4d20` 的 RBP）。

### 1.4 22k 是在哪一步产生的

同一轮 stage 快照的寄存器读计数（`llvm-dis | grep`）：

| stage 快照 | 寄存器读 |
|---|---:|
| `000-register-elimination-after` | 6,168 |
| `001-interface-pruning-after` | 4,500 |
| `004-final-cleanup-after` | **22,742** |
| `007-erase-dead-helpers-after`（最终） | 22,057 |

即：register-elimination 结束时只有 6,168 条 **IR 寄存器读**；F2 第一遍还把它
降到 4,500；真正把 18k 条 latent 读兑现的是 `final-cleanup` 的
`replaceResidualClobberPlaceholders`（`NativeRegisterFinalCleanup.cpp:214`）。
这些 placeholder 是 selective entry-param 给 callee 加形参后，调用点为形参准备的
实参；调用点没有真实来源，只能先留 `summary_clobber`，final-cleanup 再落成读。

结论：**F2 分析时看到的 6,168 不是最终成本**。评估入口形参必须把
"used `summary_clobber` placeholder"计入，或者在 final-cleanup 之后再看指标。

## 2. 前端"保守建接口值"逐条检查

### 2.1 返回槽：按 Demand 建，不是按 MayNonEntry 建（正确）

`shapeForInternalFunction`（`RegisterSignatureSlots.cpp:646`）：

```cpp
if (regIt->second.MayNonEntry && regIt->second.ExitDemand) {
  returnMask = ExitDemandMask & MayNonEntryMask;
  ...
}
```

`MayNonEntry=0` 的位由 `calleeNeverWritesRange` 判定，调用点直接用 pre-call 值，
不建返回槽（`FunctionBuilderSignature.cpp:1284`，空 mask 的 bug 已修）。
`MayNonEntry=1 && MayEntry=1` 的透传位走 `ReturnEntryMask`，并入入口形参
（`RegisterSignatureSlots.cpp:530`），并由 `applyBackwardCallDemand` 把
callee 入口需要的位加回调用点 live Demand（`RegisterSummarySignature.cpp:140`）。

这条链路与 Arch2 §8 的"边界两侧闭合"一致，是当前实现里最正确的部分。

### 2.2 全量 MayNonEntry seed：已关掉（正确）

`InitializeAllWrittenDemand` 默认 false，`NativeRegisterElimination.cpp:334`
也显式置 false。全量 seed 的失败数据（return fields 7,479 → 58,210，
寄存器读 5,737 → 23,689）说明：返回槽本身不贵，贵的是把返回 struct 撑大后，
F2 的 aggregate 整块使用会把整个接口图连成大分量。

### 2.3 入口形参：判据错了（这是 22k 回归的根因）

当前 selective discovery 的判据是"clone 里最终还存在入口寄存器读"：

```cpp
// NativeRegisterElimination.cpp:596
clone = CloneModule(module);
runNativeRegisterEliminationImpl(*clone, options, nullptr, &discovered);
runNativeRegisterEliminationImpl(module, options, &discovered, nullptr);
```

它只回答了"callee 读了入口"，没有回答"**每个调用点能不能提供这个值**"。
形参的收益/成本是：

```text
保留入口读：callee 1 条读，所有调用点 0 条
建形参：    callee 0 条，每个无真实来源的调用点 +1 条读（或 +1 unknown）
```

所以只有在 **所有调用点的对应位都有真实来源** 时，建形参才严格变好；只有
一个调用点且来源是读时最多打平；有 unknown 来源时是语义退化。

实测代价（同一轮）：

- F2 第一遍：`useful_params=14,550`，`fed_params=15,739`，
  `useful_unfed_params=2,508`；apply 删了 3,552 个 `use_empty` 形参，但这
  2,508 个"有用但没人喂"的形参被保留。
- 保留的每个 unfed 形参在调用点产生 `summary_clobber`，final-cleanup 落成读：
  6,168 → 22,742（主因，不是全部）。
- 注意 `fed` 本身是 **may** 分析：`computeFedState` 只要有一个调用点有真实来源就
  把该形参记成 fed。所以 2,508 只是"所有调用点都没来源"的那部分；还有一部分
  形参是"有的调用点有来源、有的没有"，同样会在没有来源的调用点产生读，但不在
  `useful_unfed_params` 里。

### 2.5 注入发生在 Demand 定点之后，shape 和 metadata 会分叉

`ExtraEntryDemands` 的注入点在 `runNativeRegisterSummary` 之后、`buildInitialSignatureShapes`
之前（`NativeRegisterElimination.cpp:347`）。它只改 `ReadEntry`/`ReadEntryMask`：

- 没有把注入位重新算进 `EntryDemandMask` 和调用点 live Demand
  （`applyBackwardCallDemand` 已经跑完）；这次注入没有回溯影响到调用点 Demand，
  因此调用点不会为注入位提前生成接口值（入口形参/返回槽/调用点实参）；
- 没有更新 `!notdec.register.summary.read_entry`，但 `!notdec.register.params`
  会按注入后的 shape 生成。fortune 的 `FUN_3470` 就是 11 个 params / 7 个
  read_entry 的直接证据。

这也是 clone 双跑方案不可靠的原因：第一遍的 shape 和第二遍的 shape 不同，
第一遍收集到的入口 range 不是第二遍的完整集合（计划里已经记录 3,803 条残读）。

fortune 是同一个机制：`FUN_3470` 的 `!notdec.register.params` 有 11 个形参，
但 summary 的 `read_entry` 只有 7 个（RDI/RSI/RDX/RCX/R8/R9/FS_OFFSET），
RBP/R12/R13/R14/R15 是 discovery 注入的。调用者 `FUN_3eb0` 没有这些值，只能在
entry 读 global，正好被 residue audit 抓到。这也说明注入路径**绕过了 summary
metadata**，产物里 `read_entry` 与真实签名不一致。

### 2.4 F2 的 `useful && !fed` 对参数是反的

计划里的表：

| useful | fed | action |
|---|---|---|
| 是 | 是 | keep |
| 是 | 否 | keep + report |
| 否 | 是 | remove |
| 否 | 否 | remove |

对返回槽，"是/否"= 保留并让 callee 内部落读，合理。
对**形参**，"是/否"= 保留一个所有调用点都喂不出来的形参，等价于把 callee 的
一条读摊到每个调用点。正确动作应该是 **demote**：删掉形参，让 callee 自己读
寄存器；同时报告"这里本来可以有接口值但调用点没有来源"。

## 3. 清理部分的问题

`InterfacePruning.cpp` 的 `Justifier` 做的是 value-level 的 useful/fed。它作为
"删除局部死值"的工具是有效的（60k 死值），但作为"接口裁剪"的判据有四个结构性问题。

### 3.1 边界 sink 把"发明出来的字段"当成可观察

`initializeSinkSet`（`InterfacePruning.cpp:636`）：

```cpp
if (function.isDeclaration() || !isExternal(function)) continue;
for (unsigned index = 0; index < returnFieldCount(function); ++index)
  markReturn(&function, index);
```

外部可见函数（含 address-taken）的**全部**返回字段都被当作 sink。可是对外部
调用者而言，只有 ABI 定义的输出槽（RAX/RDX/XMM0/ST0…）可观察；我们自己加出来
的 R8/R9/R11 字段没有外部观察者。把它们当 sink，就把所有"透传到外部函数返回"
的发明通道都锚住了，F2 永远删不掉。

这与"pruning 只删没人用的通道"是矛盾的：判据必须先定义**谁有资格观察**。

### 3.2 aggregate 整块使用不按字段传播

`processCallResult`（`InterfacePruning.cpp:541`）：

```cpp
// 内部 callee 的整个返回值被使用：所有返回字段都有用。
for (unsigned index = 0; index < returnFieldCount(*callee); ++index)
  markReturn(callee, index);
```

`markAllInsertedValues`（:473）同样把整个 insertvalue 链的所有字段标 useful；
`markAggregateStores`（:482）把整块 store 的值标 useful。只要有一个
`store {..} %call`、`phi {..}`、整块转发，整个 callee 的返回 struct 就全亮。
`scalarizeAggregateExtracts` 只折 `extract(phi/select/insertvalue)`，折不了
整块 store、整块 call 实参和 load。

### 3.3 把 DCE 混进 interface pruning

`eraseDeadInterfaceValueChains`（:1074）删的是 use_empty 的纯值链，不认识
store；`isRemovableDeadInstruction` 只删寄存器读/本地 alloca load/纯运算。
F2 一轮删 60k 死值，但真正寄存器读只少 59 条，说明剩下的大量"dead"值有
store/keep/未知内存用户，靠这个 pass 删不动。它既不是完整的 DCE，也不该承担
接口语义。

### 3.4 apply 的保守回退与"两次固定运行"互相抵消

`applyNativeInterfacePruning`（:1197）有三条保守规则：

- 任一调用点整块使用返回值 → 整个函数跳过（`skipped=205`）；
- 被裁字段的 `extractvalue` 还有用户 → 保留该字段（1,440 个）；
- 形参只删 `use_empty` 的（3,552/4,327）。

这些规则本身是安全的，但它们让 apply **不相信 analysis 的结论**：analysis 说
`!useful`，apply 还要再看局部用户。结果是删不干净，而且效果依赖运行顺序。

同时，pipeline 只硬编码两次 `interface-pruning`（register-elimination 后、
final-cleanup 后），第二次之后只有 InstCombine，没有第三次。实测在
`/tmp/hexx-rev.ll`（5,737）上继续迭代 `interface-pruning + instcombine`：

| 轮数 | 寄存器读 | return fields |
|---:|---:|---:|
| 0 | 5,737 | 4,551 |
| 4 | 5,221 | 4,089 |
| 10 | 5,114 | 3,971 |

到第 10 轮才基本收敛，说明两次固定运行少删了约 600 条读。

### 3.5 小结

F2 的问题不是"判据太保守"，而是**判据的对象错了**：它在重写后的 IR 上做
value-level 可达性，而重写后的 IR 的接口正是待裁决的东西。用"能不能到达
sink"来证明"这个通道没用"，在外部返回字段被当 sink 时是循环论证。

## 4. 从零设计：先建值图，后定接口

### 4.1 分层

**Layer 0：表示不变量（field-wise SSA）**

调用边界只允许"整块 struct"出现在 call/ret 两条指令上；调用点立即按 range
extract 成标量；函数返回只在 `ret` 前 insertvalue。禁止 phi/select/store 搬运
整个返回 struct。这样每个值的使用天然是字段级的，后续判据不需要"整块使用"
的保守回退。

**Layer 1：延后接口重建（deferred interface rebuild）**

builder 先建 range SSA，入口/调用后状态用符号节点表示：

```text
Entry(f, unit, range)       // 入口值，尚未决定是形参还是寄存器读
CallResult(callee, unit, range) // 调用后状态，尚未决定是返回槽还是寄存器读
```

然后在这张图上同时解两个方向：

- **返回槽（Demand，反向）**：`CallResult` 节点若可达真实 sink，就给 callee
  建 `Out(unit, range)`。sink 只包括：ABI 输出槽、escaped memory store、
  branch/switch、外部调用 ABI 实参、resume。**不包括我们自己发明的 internal/
  external 返回字段。**
- **入口形参（must-feed，正向）**：`Entry(f, unit, range)` 若被语义使用，
  且 **每一个调用点** 的对应位都有真实来源（形参、前一个 `Out`、常量、非寄存器
  内存 load、由这些算出的值），才建 `In(f, unit, range)`；否则生成 callee
  内部的寄存器读。只有一个调用点时打平，优先 callee 内部读（少一层接口）。
- 递归/互递归 SCC 上做单调定点：返回槽只增，形参只减（从"全部候选"开始，
  逐轮删掉不可 feed 的），有限格必然收敛。

这一步取代了当前的 `clone 双跑 + ExtraEntryDemands 注入`，也不需要 F2 的
"事后审计"。它把"要不要接口值"从**启发式 + 事后修补**变成**图上可判定的性质**。

**Layer 2：边界策略**

- unknown external / indirect 调用后的非 ABI 状态：保持寄存器读。这是信息
  缺失的边界，不是接口裁剪能解决的；除非引入"opaque post-state 接口值"并改变
  语义策略。
- 外部可见函数：只允许 ABI 通道。address-taken 函数先做地址逃逸分析：地址
  只在模块内使用才允许 internal 约定，否则按 ABI。
- 栈帧：`native_frame.keep` 只是粗粒度 escape sink。帧槽 liveness 是独立
  pass（区分"整个帧逃逸"和"某个 slot 被读"），不要塞进 interface pruning。

**Layer 3：清理（channel-level dead interface elimination）**

不再做 value-level useful/fed，改成：

1. 标准 `instcombine` / `dse` / `adce` / `simplifycfg` 到定点，删死值。
2. Channel 级 DAE 式删除，迭代到定点：
   - `Out(f, u, m)`：所有调用点都没有 live extract → 删该字段；
   - `In(f, u, m)`：参数 `use_empty`，或所有调用点实参都 dead → 删该形参；
   - 重建函数类型、调用点、extract/insert 下标、metadata；
   - **不造 0、不造 unknown、不造 poison**；被删字段若还有 live 用户，说明
     它其实可观察，保留（或该用户本身是待删通道，交给 channel 图）。
3. 可选的 cycle collector：在 channel 依赖图上找没有真实 sink 的 SCC，整块
   删除。这是"自维持接口环"的正确解法，比 value-level useful 精确。

DAE 式删除是局部的、非循环的，适合做常规清理；channel 图是它的精确版，
只在需要处理整块转发/环时启用。

### 4.2 与当前方案对比

| 维度 | 当前 | 建议 |
|---|---|---|
| 返回槽 | Demand 驱动（对） | 不变，但 sink 只认 ABI/内存/控制 |
| 入口形参 | 先建后剪，clone 发现，may-fed 只报告 | must-feed 后建；没有来源就让 callee 读 |
| 接口决定时机 | summary 后、range SSA 前 | range SSA 后，图上解 |
| 清理 | value-level useful/fed + 类型删除 | channel 级 DAE 定点 + 标准 DCE/DSE |
| 迭代 | 硬编码两次 | pass 内迭代到定点 |
| 外部 post-call | 寄存器读 | 不变（边界策略） |
| 测量 | 只看IR 寄存器读 | 计入 used `summary_clobber`，看 final IR |

### 4.3 为什么不选"显式寄存器状态 struct"

另一种从零方案是给每个 internal 函数一个 `RegState` 参数/返回 struct，调用点
显式传递，靠 SROA/InstCombine 拆字段。但 LLVM 的 SROA 不拆函数参数/返回的
aggregate；要拆还是得自己写同样的字段分析。它只是把 channel 图换了个表示，
没有减少分析难度，反而让最终 IR 更难读。因此不推荐。

## 5. 短期修复顺序

1. **回退/关闭 selective entry-param 的 clone 双跑**（842f92b 的核心）。
   先恢复到 5,719 / 21 / ctest 20/20，把回归止住。保留 `collectEntryCarrierDemands`
   的代码可以，但默认不启用，或只在 `--config` 里显式打开做实验。
2. **把 F2 的 `useful && !fed` 对参数改成 demote**：删形参、callee 落入口读，
   而不是保留。先在 hexx64 上验证 22k 能回到 ~6k。
3. **F2 改成迭代到定点**：`interface-pruning` 内部循环（分析→删→InstCombine）
   或 pipeline 里循环到 no-change；不要在 `NativePipelineSpec` 里硬编码两次。
   预期 5,737 → ~5,114。
4. **sink 收紧到 ABI**：`initializeSinkSet` 只把外部可见函数的 ABI 返回槽当
   sink；external call 只把 ABI 实参当 sink；`native_frame.keep` 保持逃逸。
5. **字段敏感**：`processCallResult`/`markAllInsertedValues`/`markAggregateStores`
   改成按字段 mask 传播；或者直接采用 Layer 0 的 field-wise 表示，让这些分支
   不再出现。
6. **指标口径**：`--metrics-json` 的 `register_reads` 之外，增加
   `latent_clobber_reads`（used `summary_clobber`），否则中间态会低估成本。

## 6. 验收

- hexx64：寄存器读 ≤ 5,114（迭代定点后的基线），unknown ≤ 21，`llvm-as` +
  `opt -passes=verify` 通过；不能靠增加 unknown 换读。
- fortune x86_64/i386：residue audit 回到 header-only，ctest 20/20。
- 任何入口形参实验：同时报告 `useful_unfed_params`、调用点 unfed 计数、
  final-cleanup 后的寄存器读，不能只看 register-elimination 的中间值。
- 性能：register-elimination 不得再跑两遍完整流程；stage 时间回到单跑水平。

## 7. 附：本次实验数据

### 7.1 selective 回归定位

- `000-register-elimination-after`: 6,168 reads。
- `001-interface-pruning-after`: 4,500 reads（F2 第一遍确实在降）。
- `004-final-cleanup-after`: 22,742 reads（latent placeholder 兑现）。
- `007-erase-dead-helpers-after`: 22,057 reads。
- F2 第一遍分析：`useful_params=14,550 fed_params=15,739
  useful_unfed_params=2,508 unused_params=4,327 return_fields=7,479
  useful_returns=5,270 dropped_returns=2,209`。
- F2 apply：`rebuilt=3,543 return_fields_removed=1,889 params_removed=3,552
  skipped=135`。

### 7.2 F2 迭代定点（`/tmp/hexx-rev.ll`）

```text
 0 轮: 5,737 reads, 4,551 return fields
 4 轮: 5,221 reads, 4,089 return fields
10 轮: 5,114 reads, 3,971 return fields
```

### 7.3 DAE 对照（不是替代方案）

在 selective 之前的 register-elimination 输出上跑
`dse,adce,instcombine` + 三次 `deadargelim`，再跑 `final-cleanup`：

- 寄存器读 7,738、unknown 859（其中 838 是 `poison_call_argument`）。
- 比 F2 的 5,719 差，且 DAE 用 poison 占位，和本项目"不用 poison 表示未知"
  的准则冲突。说明"标准 DAE 直接替换 F2"不成立，但 DAE 式**局部删除**可以
  作为 channel 级清理的机械部分。

## 8. 实现记录

### 2026-11-25 回退 selective entry-param（已提交 15f1760）

- 删除 clone 双跑和 `ExtraEntryCarrierDemand` 注入，register-elimination 恢复单跑。
- hexx64 从 `/tmp/hexx-ana-snap/000-instcombine-after.bc` 重跑：
  寄存器读 **5,719**（local 5,268 + boundary 451），unknown **21**，verify ok，
  IR 1,057,282 指令；ctest **20/20**。
- 证实 22,057 / 6,165 的回归完全来自 selective 注入，不是别的 stage。

### 2026-11-25 post-rewrite must-feed demotion（实验失败，已回退）

- 在第二次 interface-pruning（final-cleanup 之后）跑 `demoteUnfedRegisterParams`：
  - 从改写后的 IR 做正向 must-feed：常量/内存 load/外部调用结果/外部入口为根；
    内部形参只有所有直接调用点实参都为真实来源时才可用。
  - 不满足的形参：在 callee entry 生成一条寄存器读，重建函数类型和调用点。
- hexx64 结果：`considered=10,815 kept=8,315 rejected=2,496 demoted=2,496
  call_sites=33,896`，最终寄存器读 **7,449**（local 7,060 + boundary 389），
  unknown 21。比基线 5,719 反而 **+1,730**。
- 原因：调用点的"坏"实参不一定是新增读。一个 caller 的入口读通常被多个
  调用点共享；删掉其中一个实参不会删掉那条读，而 demote 会给 callee 新增
  一条读。33,896 个调用点实参只换掉了约 766 条读，新增 2,496 条 callee 读。
- 结论：**不要对 demand-driven 已有形参做事后 demote**。形参由 ReadEntry 建出
  时，调用点读是共享的，demote 是负优化。must-feed 只应约束"额外造的形参"
  （即 selective discovery），而 selective 已经回退。保留 2.3 的判据分析作为
  设计依据，代码不保留。

### 2026-11-25 ABI-only sink + 迭代到定点（已验证）

- `initializeSinkSet` 不再把所有外部可见函数的返回字段当 sink：
  - 外部声明：所有字段（原型就是接口）；
  - 外部可见定义：只把 `!notdec.register.returns` 里 unit 属于 ABI 输出的字段
    当 sink；
  - address-taken 仍保守整块当 sink（间接 call 的 callee 解析不出来）。
- `interface-pruning` stage 内部迭代（最多 8 轮）：scalarize → analyze →
  删死值 → apply，直到没有类型级变化，不再依赖 pipeline 里硬编码两次。
- hexx64 全量（从 stage0 快照）：
  - 第一遍：8 轮，`rebuilt=2,760 return_fields_removed=3,400
    params_removed=143 skipped=793 dead_values_removed=73,932
    scalarized=1,664`；
  - 第二遍：7 轮，`rebuilt=59 return_fields_removed=80 params_removed=1
    skipped=537 dead_values_removed=441`；
  - 最终寄存器读 **5,166**（local 4,715 + boundary 451），unknown **21**，
    verify ok，IR 1,052,408 指令；ctest **20/20**。
  - 比 selective 回退后的 5,719 少 553 条（−9.7%）。
- 残余来源（residue audit）：5,135 行里 `partial_access` 3,519、
  `before_call`/`before_call_path` 2,190；`after_call` 868。也就是说剩余大头
  是**调用前的窄寄存器读**（caller 为 callee 形参准备的值），不是 post-call
  clobber。事后 demote 这些形参是负优化，见上一节。

### 2026-11-25 字段级 channel 重写的收益评估（结论：不做）

原计划把 `Justifier` 改成字段级 mask/chanel 图。先量了 aggregate 整块使用的规模：

- register-elimination 输出（F2 输入）：27,571 个返回 struct 的 call，只有
  **130 个（0.5%）** 有非 `extractvalue` 的整块用户；
- 最终 IR：24,016 个返回 struct 的 call，只有 **69 个（0.3%）** 有整块用户。

`scalarizeAggregateExtracts` 已经把绝大多数整块 phi/select/insert 折成逐字段
extract；剩下的 0.3–0.5% 不足以支撑一次字段级 channel 图重写。F2 的
`apply skipped=793` 主要是 address-taken / 非 direct call 用户，不是整块使用。
因此保留 value-level useful，只做两件有收益的事：ABI-only sink + 迭代定点；
`fed` 已删除，不再参与决策。

### 2026-11-25 全量确认

- hexx64 全量（二进制输入，tool 内部生成 GTIRB）：
  - 寄存器读 **5,166**（local 4,715 + boundary 451），unknown **21**，
    `llvm-as` + `opt -passes=verify` 通过，IR 1,052,397 指令；
  - 与 stage0 快照起跑的结果一致（5,166 / 21）。
- ctest 20/20（含 fortune x86_64/i386）。
