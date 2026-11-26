# native 寄存器接口：先建接口值，后裁剪（carrier-first）计划

## 用户原始 prompt

> 认真阅读下面的内容
>
> - `Arch2.md`
> - 现有“打印 warning”的逻辑（这是本任务的起点）：
>   - `lib/passes/register/RegisterSummarySignature.cpp`：`Analyzer::reportDemandOrigins()`
>     （Demand 图摘要：nodes/edges/sources/sinks/pass_through + warning）、
>     `Analyzer::reportWriteObservations()`（寄存器写的观察位统计）。
>   - Demand 图的数据来源与不动点：`RegisterSummaryInternal.h` 里的 `RegisterDemand`、
>     `DemandEdges`；`RegisterSummaryRewrite.cpp` 的 `runTopDownDemand` /
>     `applyBackwardCallDemand`；`RegisterSummaryCore.cpp` 的 `Analyzer::run()` 顺序。
>
> ## 背景问题
>
> hexx64（`/sn640/NotDec-Exp/Bench2/hexx64.so`）的当前产物里有约 1 万条寄存器裸读
> （`load @REG` / `notdec.partial_read.*(@REG, off)`），unknown 只剩 22 条。初步看，
> 其中很大一部分不参与任何真实计算：值只在寄存器文件里搬运
> （`load @REG` → `insertvalue`/`phi`/位段拼接 → `store @REG`/`partial_write`），
> 或者来自“自维持的接口环”（某个内部返回槽在所有调用点都没人用，但函数体仍为它
> 生成了调用后的寄存器读）。
>
> hexx64 = /sn640/NotDec-Exp/Bench2/hexx64.so，已生成好的 GTIRB 在 /tmp/hexx64/hexx64.gtirb
> （没有的话按 DEBUG.md §1 用 ddisasm 生成，或去掉 --gtirb 让工具内部生成）。
>
> 全量跑一轮（约 520 s，stderr 里会打出Demand 图 warning 和 Native register value sources 行）：
>
>   build/bin/notdec-native-llvm /sn640/NotDec-Exp/Bench2/hexx64.so --all-confirmed \
>     --gtirb /tmp/hexx64/hexx64.gtirb --register-ssa-summary \
>     --metrics-json /tmp/hexx.metrics.json -o /tmp/hexx.ll
>
> 反复迭代时不必每次重新 lift：先存档 stage 快照，之后从 register-elimination 起跑（约 220 s）：
>
>   build/bin/notdec-native-llvm /sn640/NotDec-Exp/Bench2/hexx64.so --all-confirmed \
>     --gtirb /tmp/hexx64/hexx64.gtirb --dump-stages /tmp/hexx-snap --dump-stage-bitcode -o /tmp/hexx.ll
>   build/bin/notdec-native-llvm /tmp/hexx-snap/000-instcombine-after.bc \
>     --start-stage register-elimination --register-ssa-summary \
>     --metrics-json /tmp/hexx.metrics.json -o /tmp/hexx.ll
>
> 或者用驱动脚本（自动判断快照是否过期）：
>
>   scripts/native-iterate-prototypes.py --elf /sn640/NotDec-Exp/Bench2/hexx64.so \
>     --gtirb /tmp/hexx64/hexx64.gtirb --workdir /tmp/hexx-iter
>
> 当前不要去看任何现有的logs/。先完整地独立分析一遍这个问题，有一个自己的理解和思路，之后才能够参考和阅读之前的 log。
>
> 首先，这些没有被使用的链是否是因为某些过于保守的假设而传递下来的？比如一个函数修改了某个寄存器，即使在 ABI 里面它不是返回值的寄存器，我们也很有可能倾向于把它看作是返回值，从而创建很多返回值？还是说当前又改成了内部函数也默认假设有一个ABI？
> 那些确实没人观察的链应该怎么消除？是不是可以基于这里打印 warning 的那部分代码的逻辑进一步拓展？


**术语说明**：以上为用户原文引用，保留原词；其中旧术语按当前 `Terms.md` 解释（“寄存器读”）。

## 结论（2026-11-24）

走 **carrier-first** 架构：前端不判断 useful，只负责给"被读到的寄存器位段"建接口值；
签名重写后，在 register-elimination 之后单独跑一个 **value-level** 的
`interface-pruning` stage，类型级删除没人用的通道；不填 0，不做寄存器读成本模型。

已确认的取舍：

1. 接口值范围：**所有被读到的 GPR 位段**（包括读结果之后是死的读）；unknown
   external/indirect 调用后的非 ABI 状态保持寄存器读。
2. 逐位规则：
   - `MayNonEntry=0`：callee 没改过，用 caller 的 pre-call 值，不建返回槽；
   - `MayNonEntry=1`：callee return slot；
   - `MayNonEntry=1 && MayEntry=1`：return slot + 入口形参；
   - unknown external/indirect：寄存器读。
3. 剪枝：register-elimination 结束后，新 stage **只跑一次类型级删除**；不重跑
   register-elimination。
4. 剪枝判据：只删 `!useful`；`useful && !fed` 保留并报告为前端漏建接口值/边界。
5. 返回字段从 struct 删除（全删光 → `void`），形参从签名删除；调用点、
   `extractvalue`/`insertvalue` 下标一起重建；**不产生任何常量 0**。

## 当前保留的独立修复（前置条件）

- M1：`registerOriginKindForStoredValue` 只有 `Offset==0` 才算 Entry；
  `entry+常量` 记 Local。hexx64 寄存器读 10,013 → 9,654，unknown 22 不变。
- `rewriteSignatureShapes` 替换函数后从 `state.Shapes` 删除旧 `Function*` key，
  避免后续遍历悬空。
- `NativeRegisterFinalCleanup` 的本地 DCE 先跑 DSE，清掉签名/接口变化后变死的
  栈槽 store。

## 基线（hexx64，保留 M1）

- 寄存器读 9,654（local 8,925 + boundary 729），unknown 22。
- 主要来源仍是 post-call residual clobber；F1.0 先按 callee 的
  `MayNonEntry`/`MayEntry`、ExitDemand 是否存在、读结果是否 dead 分类。

## F1：前端全建接口值

### F1.0 诊断

- 在 `FunctionBuilder::callRangeValue` 的 `!carried` 分支和
  `replaceResidualClobberPlaceholders` 上加 env-gated trace
  （`NOTDEC_TRACE_CLOBBER`），记录 callee、unit、bit range、callee 的
  `MayNonEntry`/`MayEntry`、是否在 callee 的 `ExitDemand` 里、读结果是否 dead。
- 输出分类计数；确定 residual clobber 里 internal / external / indirect 的占比。

### F1.1 syntactic read demand

- 现在是 value-demand：读结果 dead 时 `valueDemand=0`，callee 的 `ExitDemand`
  不含该位，shape 不给返回槽，最后落寄存器读。
- 改成：对已知 internal callee，调用后**任意**寄存器读（`load` /
  `partial_read`）都把读到的位段加进 callee 的 `ExitDemand`，与读结果是否 dead
  无关。
- 保留 DF 等 ABI 边界寄存器的特判。

### F1.2 逐位接口值规则

- `MayNonEntry=0`：用 caller 的 pre-call 值；如果 caller 自己没有接口值，补 caller
  的接口值，不在调用点后落寄存器读。
- `MayNonEntry=1`：callee return slot。
- `MayNonEntry=1 && MayEntry=1`：return slot + callee entry param（caller 传入
  pre-call 值）。
- unknown external/indirect：寄存器读。

### F1.3 重写解析

- `callRangeValue` 的 `summary_clobber` 占位应由 shape 解析成真实返回值；
  `replaceResidualClobberPlaceholders` 只作为 external/indirect 的最后兜底。
- 验收：internal callee 的 residual clobber 归零或只剩 shape 失败；unknown 不升；
  verify ok；寄存器读下降。

## F2：register-elimination 之后的新 stage

### 放置

- 新 pipeline stage `interface-pruning`，在 `register-elimination` 之后、后续
  cleanup/function-pointer-promotion 之前。
- 输入是重写后的显式 SSA；不重跑 register-elimination。

### 分析

- `useful`：从 sink 反向可达（外部可见函数返回、逃逸 store、分支、未知/间接/
  外部调用实参、`resume`）。
- `fed`：调用点实参是否有真实来源（常量、内存 load、外部调用结果、外部可见函数
  ABI 入口、由这些值算出的值、fed 的形参/返回槽）；寄存器读/未 fed 形参/unknown
  不算。
- 判据：

  | useful | fed | action |
  |---|---|---|
  | 是 | 是 | keep |
  | 是 | 否 | keep + report（前端漏建接口值/边界） |
  | 否 | 是 | remove |
  | 否 | 否 | remove |

- 不数寄存器读、不做 `added/removed` 成本模型。

### 类型级删除

- 返回字段：从返回 struct 删除；全删光 → `void`。
- 形参：从函数类型删除。
- 调用点：重建实参列表；`extractvalue`/`insertvalue` 下标重映射；直接调用
  replacement function。
- 不产生 0；死链交给 InstCombine/DCE/DSE/`eraseDeadRegisterReads`。
- 默认跑两遍同一个 stage：第一遍在 register-elimination 之后，第二遍在
  final-cleanup 之后（清掉死链后能再裁掉一批字段/形参）；两遍都是类型级删除，
  不重跑 register-elimination。

### 验收

- 无 0；unknown 不升；`llvm-as` + `opt -passes=verify` 通过；hexx64 寄存器读下降；
  fortune 通过。

## F3：验证与收口

- hexx64 全量 + stage 快照对比；metrics。
- `llvm-as` + `opt -passes=verify`。
- ctest；fortune i386/x86_64。
- 更新 `Arch2.md`；提交。

## 风险与回退

- F1 会让 return struct/形参临时膨胀，接受 2–3× IR/时间；F2 删除后回落。
- 函数类型变更只处理 internal、非 address-taken、非 pinned；地址被取的函数保持
  接口不动（间接调用者按 ABI）。
- 回退：新 stage 由 pipeline 配置控制；关闭即回到当前接口。

## 实现记录

（后续在此追加）

### 2026-11-24 基线复核

- 从 `/tmp/hexx-ana-snap/000-instcombine-after.bc` 起跑（保留 M1）：
  `local=8925 boundary=729`（9,654），unknown 22，`llvm-as`/verify 通过，
  IR 指令 1,076,287。
- `call_clobbers=1,957,887`；post-call residual clobber 仍是主要目标，F1.0
  先做分类诊断。

### 2026-11-24 F1.0 诊断：residual clobber 分类

- 加 `NOTDEC_TRACE_RESIDUAL_CLOBBER`（`NativeRegisterFinalCleanup.cpp`）：对每个
  被替换成寄存器读的 `summary_clobber`，打印前一个真实 call 的 callee、unit、
  bit range、caller；按 callee 是否定义把 internal/external/indirect 分开。
- 修复前 hexx64（9,654 寄存器读）：
  - residual 7,279：internal 3,579、external 3,245、indirect 455；
  - unit：R9 3,436、R8 1,451、RCX 892、R10 415、R11 408、RSI 327、RDX 215；
  - 头部 internal callee：`FUN_e2580`(R9 92)、`FUN_cc790`(R9 69)、
    `FUN_dfd90`(R9 65)、`FUN_e9dc0`(R9 58)。
- 外部调用（`qvector_reserve`/`qfree`/`clear_tinfo_t`/`getinf`/`memcpy` 等）
  按决策保持寄存器读；indirect 保持寄存器读。

### 2026-11-24 F1.2 修复：preserved range 的空 `MayNonEntryMask`

- 根因：`calleeNeverWritesRange` 只检查 `MayNonEntryMask` 的位宽。callee 从不写
  某个 unit 时，metadata 里是 `may_non_entry=false`、`may_non_entry_mask=0x`
  （APInt 宽度 0）；旧代码在 `mask.getBitWidth()==0` 时返回 false（"无法证明"），
  于是给一个**没被改写的寄存器**建了 clobber 占位，最后落成寄存器读。
  `FUN_e2580` 的 R8/R9/R10/R11 正是 `may_non_entry=false`、`may_entry=true`，
  调用后读到的就是调用者的 pre-call 值。
- 修复：`!fact.MayNonEntry || mask.getBitWidth()==0` 直接判定"整个 unit 没写"；
  其余情况把 mask `zextOrTrunc` 到 unit 宽度再按 range `extractBits`。
- 效果：
  - 寄存器读 9,654 → **8,700**（local 7,971 + boundary 729），unknown 22 不变，
    verify ok；IR 指令 1,075,712。
  - residual 6,216：internal 3,579 → **2,467**；external 3,245 → 3,277
    （含统计归因波动）、indirect 455 → 472。
  - 单测 19/19；fortune 回归见下。
- 剩余 internal 头部：`FUN_cc790`（vararg，R8/R9 同时 MayNonEntry=true）、
  `FUN_dfd90`/`FUN_e9dc0`（exit_demand 是全宽，但残余是 partial range）、
  `FUN_e5a50`（R9 只 demand 0xFFFFFF00，off=0 w=8 的读是死的）。
  下一步按"dead read / partial range 映射 / vararg shape"三分，决定 F1.1
  syntactic read demand 的落点。

### 2026-11-24 F1.0 分类细分（按 callee facts）

- `summary_clobber` 的元数据增加 `callee=` / `call_kind=`（创建时记录），
  `NOTDEC_TRACE_RESIDUAL_CLOBBER` 直接用它，不再靠"前一个 call"猜测。
- 修复后 6,216 条 residual：external 3,277、indirect 472、internal 2,467。
  internal 按 callee 的 `MayNonEntry`/`ExitDemand` 与读的 bit range 分类：
  - **writes-demanded 1,345**：callee 确实写、ExitDemand 也覆盖，但调用点仍落
    寄存器读。典型是 vararg `FUN_4e530`（返回 6 字段，部分调用点仍读 R8/R9 寄存器读）；
    说明 shape 的返回槽存在，但第一遍 builder 生成的 `summary_clobber` 占位
    在重写后没有被最终 shape 解析。
  - **writes-no-demand 981**：callee 写，但 ExitDemand 不含该 range —— 读的结果
    是死的；属于 F1.1 syntactic read demand。
  - **missing-fact 141**：callee 在最终模块里已不是定义（被替换/删除），
    或 facts 缺失；按 external/indirect 兜底。
- 下一步：
  1. F1.3：把第一遍 builder 产生的 clobber 占位登记到 `SignatureRewriteState`，
     在 shape 最终确定后统一按 `extractReturnRange` 解析（目标：writes-demanded
     归零）。
  2. F1.1：给 dead post-call read 加 syntactic demand（目标：writes-no-demand
     变成可裁剪的返回槽，再由 F2 删除）。

### 2026-11-24 F1.3：重写后按最终 shape 解析 clobber 占位

- 第一遍 builder 在 shape 定稿前生成的 `summary_clobber` 占位登记到
  `SignatureRewriteState::ClobberPlaceholders`（WeakVH + unit/位段）。
- `rewriteSignatureShapes` 之后统一解析：占位往前找最近的 real call，
  `shapeForCall` 拿最终 shape，`extractReturnRange` 能覆盖该 range 就替换成
  调用结果；覆盖不了就留给最终 cleanup 落寄存器读。
- 效果：
  - `clobber_placeholders_resolved=8767`；
  - 寄存器读 8,700 → **7,098**（local 6,519 + boundary 579），unknown 22 不变，
    verify ok；IR 指令 1,075,125。
  - residual 6,216 → 4,561：external 2,976、indirect 472、internal 1,113。
  - internal 细分：writes-demanded 1,345 → **74**；writes-no-demand 981；
    missing-fact 141 → 58。
- 单测 19/19；fortune i386 回归通过；`llvm-as` + `opt -passes=verify` 通过。
- F1.1 的发现：writes-no-demand 981 里有相当一部分是 builder 合成的读
  （原 IR 的 call 还是 `void`，没有显式 load），Demand层看不到，无法靠
  `valueDemand` 补。为一条已证明是死的合成读先建返回槽、再在 F2 剪掉，终态
  和直接删一样；因此不再单独做"合成读的临时接口值"，改由 F2 的 `!useful`
  死值链删除直接处理。
- `native_frame.keep` 标记的帧槽按"可能被回调观察"保守处理（keep 视为逃逸
  sink），这些帧槽的保存值不删；只删没有 sink、且不写逃逸内存/keep 帧的值。

### 2026-11-24 F2：interface-pruning 新 stage（返回类型级删除）

- 新 stage 接在 `register-elimination` 之后（config 名 `interface-pruning`，
  默认 `enable=false`，避免未验证前影响默认产物）。
- 分析复用价值层 useful/fed 核心，寄存器无关；`native_frame.keep` 按逃逸
  sink 保守处理。hexx64（register-elimination 后）：
  `functions=6187 useful_params=13363 fed_params=11380 unused_params=306
  return_fields=7479 useful_returns=3590 dropped_returns=3889
  bare_reads=11038 useful_bare_reads=911 dead_bare_reads=10127`。
- apply 本轮只做**返回类型级删除**（形参留到下一轮）：返回 struct 去掉没人
  用的字段，全删光 → void；调用点 extractvalue 下标重映射。
  - 不造 0、不造 unknown：如果被裁字段的 extractvalue 还有用户，就保守保留
    该字段（死链留给后续 DCE），所以实际移除 2,449 个字段，1,440 个被保留。
  - `rebuilt=2078 return_fields_removed=2449 skipped=205 params_removed=0`。
- 效果（启用 stage）：寄存器读 7,098 → **6,225**（local 5,753 + boundary 472），
  unknown 22 不升，verify ok，IR 指令 1,063,632；`llvm-as` + opt verify 通过。
  19/19 单测、默认配置下 fortune 回归通过（stage 默认关）。
- 待办：F2 形参类型级删除；被保留字段的死链删除/迭代；默认开启前的 fortune
  配置回归。

### 2026-11-24 F2 收口：返回 + 形参类型级删除，默认开启

- apply 合并返回字段/形参：
  - 返回 struct 去掉 `!useful` 字段（全删光 → void）；字段的 `extractvalue`
    还有用户时保守保留，不造 0/unknown。
  - 形参只删 `!useful` 且 `use_empty` 的（有死 use 的先保留，避免造值）；
    调用点实参、函数/调用属性、函数类型一起重建。
- 默认 pipeline 跑两遍 `interface-pruning`：register-elimination 之后、
  final-cleanup 之后；两遍都只做类型级删除，不重跑 register-elimination。
- hexx64 全量（默认配置）：
  - 第一遍：`rebuilt=2128 return_fields_removed=2449 params_removed=79 skipped=205`
  - 第二遍：`rebuilt=311 return_fields_removed=442 params_removed=47 skipped=104`
  - 寄存器读 **10,013 → 5,796**（local 5,345 + boundary 451，−42.1%）；
    unknown **21**（基线 22，不升反降 1）；IR 指令 1,058,118；
    `llvm-as` + `opt -passes=verify` 通过。
- fortune（手动启用两遍 F2）：寄存器读 23 → 20，unknown 0 → 0，verify 通过；
  默认 fixture 回归（不含 F2 stage）通过。
- 新增 `notdec.native_interface_pruning` 单测；ctest 20/20。
- 剩余与目标差距：
  - 5,796 里 external/indirect 的 post-call 寄存器读约 3,448（决策 B 的边界），
    其余是 entry/boundary 和 keep 保护的帧槽保存值；
  - <2000 需要重新讨论 unknown external 的 post-state 接口值或帧槽 liveness，
    不是继续裁接口能到的；
  - F2 仍保守保留“有用户 extract 的字段”和“有死 use 的形参”，下一步要么
    做死链删除，要么接受这部分。

### 2026-11-24 F2 收口：useful && !fed 的报告

- 新增 `useful_unfed_params` 统计并在 stage summary 打印；这些通道**保留**
  （不删、不搬寄存器读），作为前端漏建接口值/边界未知的诊断。
- hexx64 两遍 stage：
  - 第一遍：`useful_unfed_params=2427`，`unused_params=306`，
    `dropped_returns=3889`；
  - 第二遍（final-cleanup 之后）：`useful_unfed_params=84`，
    `unused_params=146`，`dropped_returns=1426`。
- 最终全量：寄存器读 5,796（local 5,345 + boundary 451），unknown 21，verify ok；
  ctest 20/20（含 `notdec.native_interface_pruning`）；fortune 手动启用 F2
  寄存器读 23 → 20、unknown 0、verify ok。

### 2026-11-24 F2：!useful 死值链删除

- 分析结果新增 `UsefulValues`；stage 在 apply 前/后各跑一次
  `eraseDeadInterfaceValueChains`：
  - 删除 use_empty、!useful 的寄存器读/partial_read、notdec 值 helper、
    纯运算/cast/GEP/select/phi/insert/extract/cmp；
  - 不删 store、volatile load、未知地址 memory load、`native_frame.keep`；
  - 循环删到不再有可删的 use_empty 值。
- hexx64（snapshot，默认两遍 F2）：
  - 第一遍：`dead_values_removed=60292`，rebuilt 2168，
    fields 2479，params 120；
  - 第二遍：`dead_values_removed=755`，rebuilt 281，fields 449，params 10；
  - 寄存器读 5,796 → **5,737**（local 5,286 + boundary 451）；unknown 21；
    verify ok；IR 指令 1,057,785。
- 60k 条死值是纯运算/helper，真正寄存器读只少了 59 条：剩下的寄存器读大多喂给
  keep 帧 store 或 external/indirect 调用后的状态，属于当前策略的边界。
- 20/20 单测；fortune 手动 F2：20 条寄存器读、unknown 0、verify ok。

### 2026-11-24 全量与 frame keep 诊断

- 全量 hexx64（默认两遍 F2 + 死链删除）：寄存器读 **5,737**
  （local 5,286 + boundary 451），unknown **21**，verify ok，IR 指令 1,057,775；
  F2 两遍 dead values 60,292 / 755。
- 临时把 `native_frame.keep` 从逃逸 sink 里去掉（仅诊断，随后已回退）：
  **结果完全相同**（5,737 / 同样的 apply 计数）。说明剩余死读不是被 keep
  标记单独挡住的；这些帧槽同时被真实调用/其它指针使用，或者读的来源是
  external/indirect 调用后的状态。
- 结论：在当前 decision B（unknown external/indirect 保持寄存器读）+ 帧逃逸保守
  处理下，5,737 接近安全下限；要再降需要显式改策略：
  1. 给 unknown external/indirect 建 opaque post-state 接口值（违反 decision B，
     会改变 unknown/边界语义）；
  2. 做帧槽级 liveness（区分逃逸帧里真正会被读的 slot）；
  3. 接受 5,737。
- 已删除无实际效果的 `frame_keep_as_escape` 诊断开关，保持配置简单。

### 2026-11-24 F1.1 简化尝试：MayNonEntry 全量 seed（失败，已回退）

- 按“不额外加 discovery pass”的想法试了一版：final summary 的 demand 定点前，
  把每个 internal callee 的 `Effects.MayNonEntry` 全部 OR 进 `ExitDemand`，
  让现有 shape 规则一次性建出全部返回槽/入口形参，F2 再裁。
- hexx64（snapshot，默认 F2）结果：
  - F2 分析：`return_fields=58210 dropped_returns=49801
    bare_reads=33325 useful=3401 dead=29924`；
  - F2 apply 两遍：`rebuilt=4357/1025`，删 `34432/6862` 个字段、
    `123/35` 个形参，dead values `252547/23540`；
  - 最终寄存器读 **23,689**（local 22,444 + boundary 1,245），unknown 20，
    verify ok，IR 指令 1,236,018。
- 结论：全量 seed 会把接口图扩得太大；F2 的 useful 传播会把大量新接口值当成
  接口环的一部分，删不掉，最终寄存器读反而从 5,737 涨到 23,689。
  “保守多建 + 后置裁”在没有**选择性**的情况下不成立。
- 已回退 seed；保留一个真实 bug 修复：F2 apply 在遍历 `oldCall->users()`
  时擦 dropped extract 会造成 use-list UAF（大 shape 下必现），现在先快照
  users，循环外再擦。
- 回退后基线：5,737 寄存器读、unknown 21、verify ok；ctest 20/20。
- 下一步：F1.1 只能**选择性**地把 builder 实际合成的那部分范围喂回 demand
  （clone 上 discovery，只收集 `summary_clobber` 的 `(callee, unit, range)`），
  不能全量 seed。

#### 为什么全量 seed 下“大量接口值从 sink 反向可达”

不是所有新增字段都直接连着 sink，而是 F2 的 useful 分析对**整块返回 struct**的
使用是粗粒度的，全量 seed 把 struct 变大后，这个粗粒度被放大：

1. `processCallResult`（InterfacePruning.cpp）对 internal callee 的
   **整个返回值被使用**时，直接：
   ```cpp
   for (unsigned index = 0; index < returnFieldCount(*callee); ++index)
     markReturn(callee, index);
   ```
   一个 `store {..} %call`、`phi {..}`、整块当实参/返回，就会把该 callee 的
   **全部**返回字段标成 useful。
2. `markReturnField` 沿 `insertvalue`/`phi`/`select` 找到 ret 里的值；遇到
   internal call 时按同一 field 递归 `markReturn`。所以一个字段的 sink 可以沿
   “整块转发”跳到下一个 callee 的全部字段。
3. `markParam` 在形参 useful 时，把**所有调用点**对应实参标 useful；mixed 位的
   入口形参又由返回槽的入口值触发。调用点实参可能是另一个 call 的整块结果，
   再回到第 1 条，形成 caller↔callee 的环。
4. sink 本身不少：external 函数的所有返回字段、逃逸/keep store、条件分支、
   external/indirect 调用实参、resume。全量 seed 让每个 internal callee 的
   struct 都有约 10–16 个字段，且 builder 经常把返回 struct 整块 store/phi/
   转发；于是一个 sink 能点亮一个很大的连通分量，递归/互递归再把分量闭合成环。

数据上：

| | 基线 | 全量 seed |
|---|---:|---:|
| return fields | 7,479 | 58,210 |
| useful returns | 3,590 | 8,409 |
| useful bare reads | 911 | 3,401 |
| pre-F2 bare reads | 11,037 | 33,325 |
| final bare reads | 5,737 | 23,689 |
| F2 apply skipped functions | 205 | 335 |

F2 的 apply 还有两条保守规则放大了这个效应：被裁字段的 `extractvalue` 还有
用户时保留该字段；调用点整块使用返回值时整个函数跳过重建。全量 seed 让整块
使用/转发变多，skipped 从 205 涨到 335。

所以不是 `!useful` 判据错了，而是“整块使用 ⇒ 所有字段 useful”在超大 struct
上把接口图连成了大分量。要全量 seed 可行，需要把整块使用做成 field-sensitive
（沿 store/phi/insertvalue 传播字段 mask），否则只能做**选择性** seed，让
struct 保持小。

### 2026-11-24 全量注入后的寄存器读来源审计

产物：`/tmp/hexx-scalar.ll`（全量注入 + 字段敏感 + 标量化），metrics 23,144 条
寄存器读；按 `!notdec.register.summary_ssa` 元数据和函数内最近的前驱调用分类，
解析到 23,067 条（差 77 条，约 0.3%）：

| 来源 | 条数 | 占比 |
|---|---:|---:|
| external 调用后 | 13,134 | 56.9% |
| indirect 调用后 | 2,610 | 11.3% |
| 函数入口（整寄存器 + partial_read） | 7,197 | 31.2% |
| internal 调用后 | 126 | 0.5% |

（之前按“同基本块最近调用”统计时，有 531 条落在块边界外被记为未归因；把
归因范围放宽到函数内最近调用后，这 531 条分别归入 external/indirect，未归因
不是独立来源。）

结论：**不是全部来自 external/indirect 边界**。external+indirect 占 68.3%，
函数入口读占 31.2%，internal 调用后占 0.5%。

按调用点数：

- external 调用共 25,527 个调用点，其中 1,800 个（7.1%）有调用后寄存器读；
- indirect 调用共 2,054 个调用点，其中 268 个（13.0%）有调用后寄存器读；
- 合计 27,581 个 external/indirect 调用点，2,068 个（7.5%）产生寄存器读；
- 涉及的 distinct callee：196 个 external + 107 个 indirect；
- 平均每个“产生读”的 external/indirect 调用点有约 7.6 条寄存器读。

读得最多的 external callee（条数）：`get_tinfo_property` 1,757、
`clear_tinfo_t` 1,684、`qvector_reserve` 1,105、`get_tinfo_size` 710、
`_ZdlPv` 515、`memmove` 510、`memcpy` 509。

关键点：

1. 25,527 个 external 调用点里只有 1,800 个真的产生调用后寄存器读；大多数调用只
   用 ABI 返回值，没有生成出来的 post-call 状态。
2. 全量注入把每个 internal callee 的 `MayNonEntry` 全建成返回槽，于是每个
   external 调用后的所有 clobber 位段都被生成寄存器读；这比基线的
   external/indirect 读（约 3.4k）大得多。23k 不是“边界本来就有这么多”，
   而是全量注入把边界读放大了。
3. **函数入口读全部在 `define internal` 的函数里**（7,197 条；external
   linkage 函数的入口读为 0）。全量注入只注入了 `MayNonEntry`，没有把
   `ReadEntry` 注入入口形参；所以这些内部函数仍有入口读。它们不是外部 ABI
   边界，不能算“合理”；这是入口形参的缺口。
4. internal 调用后的 126 条是小的边角：
   - `FUN_4f650` 52 条：`define internal ... (i64, ...)` 变参 callee，固定返回
     struct 没有覆盖全部 post-call 单元；
   - `FUN_2e4e70`/`FUN_28e760` 等 noreturn/无 summary 的 callee：调用后代码
     不可达或没有可用的 shape，读是死值；
   - `FUN_174c00` 等 wrapper：调用点同时有 `call_read` 和 `return_read`，
     后者是 wrapper 自己的入口值，用于它自己的返回 struct，不是 callee 的
     post-state；这也是入口形参缺口，不是“internal 调用后 clobber 没建接口值”。
5. 即使把 external/indirect 全部去掉，仍有 7,197 条入口读 + 126 条 internal
   边角，约 7.3k，高于基线 5.7k。所以全量注入要成立，除了 external/indirect
   边界策略，还必须处理入口读（`ReadEntry` 注入入口形参）和死链/DSE。

### 2026-11-24 入口形参与寄存器接口元数据

#### 全量入口形参实验（失败，已回退）

按“内部函数每个寄存器单元都先补入口形参”试了一版：全部 unit 的
`ReadEntryMask` 设为全 1，再走 shape/rewrite/F2。结果：

- 最终寄存器读 **148,322**（local 128,269 + boundary 20,053），
  unknown **81,746**（其中 `call_effect_mixed` 81,691），IR 2.39M 指令；
- F2 两遍删了 60,327 个形参，但每个 internal 调用点都要为所有 unit 提供实参，
  调用点只能生成 clobber/unknown，膨胀不可接受；
- 回退后 1,098 条入口读仍在：R12–R15/RBX/RBP/RSP/ZMM 等。F2 把这些 unit 的
  形参当 unused 删掉，说明 builder 的入口 range value 对这些 unit 没有走
  `shapeParamCoversRange`，不是“补形参”本身能解决的。

结论：不能对“所有 unit”补入口形参；需要选择性入口读发现（只补真正读到的
unit/range）并修 builder 的入口 range value（callee-saved/ZMM/RSP 路径）。

#### 寄存器接口元数据（已实现）

函数级 metadata：

```llvm
!notdec.register.params  = !{!{i32 paramIndex, i32 slotKind, !"UNIT",
                               i32 bitOffset, i32 bitWidth}, ...}
!notdec.register.returns = !{!{i32 fieldIndex, i32 slotKind, !"UNIT",
                               i32 bitOffset, i32 bitWidth}, ...}
```

- 只登记寄存器槽（IntegerRegister/FloatRegister）；栈槽不登记，索引仍是真实
  参数/字段下标；
- signature rewrite 创建新函数时挂上；函数类型没变时也挂；
- interface-pruning 类型级裁剪后，按 keptParams/keptReturns 重建索引；
- hexx64 产物：5,966 个函数有 params 元数据、3,207 个函数有 returns 元数据；
  `llvm-as` + opt verify 通过；
- 例子：`!{i32 0, i32 0, !"RAX", i32 0, i32 64}` 表示第 0 个返回字段是 RAX
  的 0..64 位；`ST0` 对应 FloatRegister 槽。

全量注入 `InitializeAllWrittenDemand` 当前关闭（设为 false）：开启时 23k
寄存器读且 fortune 的 ST0/ST1 residue 回归失败；关闭后基线 5,719 条寄存器读、
unknown 21、verify ok、ctest 20/20。

### 2026-11-24 选择性入口形参实验（失败，已回退）

按“只给当前入口寄存器读到的 unit/range 补入口形参”实现：

- clone 上先跑一遍 register-elimination，收集最终仍存在的入口寄存器读
  `(function, unit, bitOffset, bitWidth)`；
- 原 module 上只把这些 range 的 `ReadEntryMask` 置位，再走 shape/rewrite/F2。

结果：

- 入口寄存器读 7,197 → **3,803**（减半，但没有到 0）；
- 最终寄存器读 **22,057**（local 18,938 + boundary 3,119）；
- unknown **6,165**（`call_effect_mixed` 6,144）；
- IR 1.20M 指令；F2 删了 3,552 个形参、135 个函数 skipped；
- 元数据仍正常（5,968 个函数有 params）。

为什么没有变好：

1. **入口读是源，形参只是把源搬到调用点**。callee 入口需要的 unit，每个调用点
   都要提供实参；如果 caller 自己没有真实来源（入口形参/ABI 输入/调用前值），
   调用点只能生成寄存器读或 unknown。一个 callee 的入口读撤掉，可能在 N 个
   调用点变成 N 条寄存器读。
2. clone 第一遍和原 module 第二遍的 shape 不同，第一遍收集到的入口 range 不是
   第二遍的完整集合；第二遍会新产生入口读，所以 3,803 条仍留下。
3. 只按“当前有入口读”选形参不够，还要看**调用点是否 fed**。没有 fed 的入口读
   是 `useful && !fed` 的源，应该保留并报告，而不是强行造形参。

按用户要求保留并提交这版选择性入口形参，不再回退。当前状态：

- hexx64：22,057 寄存器读、unknown 6,165、verify ok；
- ctest 19/20，`notdec.native_llvm.realworld_fortune_x86_64` 的寄存器残留
  回归仍失败（选择性入口形参改变了 fortune 的产出）；
- 这不是最终质量，下一步仍要做 fed-aware 选择：入口形参必须同时满足
  “入口读有用”和“调用点有真实来源”，否则保留入口寄存器读并归入
  `useful && !fed`。
