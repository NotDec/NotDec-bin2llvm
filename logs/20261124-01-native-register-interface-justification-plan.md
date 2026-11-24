# native 寄存器接口可证明性裁剪（usefulness + fedness）计划

## 用户原始 prompt

> 认真阅读下面的内容
>
> - `Arch2.md`
> - 现有“打印 warning”的逻辑（这是本任务的起点）：
>   - `lib/passes/register/RegisterSummarySignature.cpp`：`Analyzer::reportDemandOrigins()`
>     （需求图摘要：nodes/edges/sources/sinks/pass_through + warning）、
>     `Analyzer::reportWriteObservations()`（寄存器写的观察位统计）。
>   - 需求图的数据来源与不动点：`RegisterSummaryInternal.h` 里的 `RegisterDemand`、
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
> 物化了调用后的寄存器读）。
>
> hexx64 = /sn640/NotDec-Exp/Bench2/hexx64.so，已生成好的 GTIRB 在 /tmp/hexx64/hexx64.gtirb
> （没有的话按 DEBUG.md §1 用 ddisasm 生成，或去掉 --gtirb 让工具内部生成）。
>
> 全量跑一轮（约 520 s，stderr 里会打出需求图 warning 和 Native register value sources 行）：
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

## 讨论结论（2026-11-23/24）

用户已确认走**长期正确解**，并选定以下取舍：

1. 载体范围：**所有“被使用”的 GPR 位段都要有载体**（不是无脑给所有 clobber 加返回槽；
   载体可以是 callee 返回槽、caller 调用前值、caller 自己的形参/返回槽、裸读）。
2. 未知外部/间接调用：**保持裸读**，不造 opaque post-state 返回。
3. 剪枝时机：**重写后的显式 SSA 上剪，再重建签名/IR**；接受 2–3× IR/时间。
4. 剪枝判据：
   - `useful`：从真正的 sink 反向可达（外部可见函数返回、逃逸内存写、分支、未知/间接/外部调用实参）；
     内部 ret 只有在某个调用点以 useful 方式使用该字段时才是 sink。
   - `fed`：形参必须在某个调用点被“真实来源”喂过；只由裸读/未 fed 形参喂养的形参删掉，
     callee 内部退化成一条裸读。
5. 上游调用点证据必须同时收口，否则 unknown external 的误推断会污染 sink 集合
   （例：`clear_tinfo_t` 的 RSI 被误当成第 2 个实参，导致 RSI 形参链）。

## 实测现状（hexx64，2026-11-23 当前二进制）

- 裸读 10013（local 9230 + boundary 783），unknown 22。
- 构因：residual_clobber 7439、entry load 1263、range_entry 852、return binding 224、其它 235。
- 按寄存器：R9 4236、R8 1785、RCX 1031、RSI 738、R10 661、R11 666、RDX 316、RAX 207……
- 返回槽：3815 个函数有槽，1107 个多槽，6605 个槽（非 ABI 2883：R9 1116/R8 484/R10 439/R11 432/RSI 255/RCX 100）。
- 22448 个多返回调用点、89158 个字段实例，仅约 21% 被 extract；965 个 (callee, slot) 从未被任何调用点使用。
- 需求图：R9 1263 nodes/3417 edges/840 pass-through；R8 510/1130/284；R10 453/1155/403；R11 447/1145/421。
- 对照：`abi_for_all_functions=true` → 裸读 4119（−59%）、unknown 115、struct 返回 1129→218、未用槽 965→37，
  但形参几乎不变（13750→13666）→ 非 ABI 返回是 60% 来源，剩余主要是不被喂养的 ABI 输入形参。
- 关窄化（narrow_partial_accesses=false）→ 10029，窄化不是原因。
- 关键案例：
  - `FUN_2300a0`：`i64 (i64 %RDI.arg, i64 %RSI.arg)`，RSI 只被 `movl $16,%esi` 等写、从不读；
    递归调用传 `%RSI.arg`，返回 `%RSI.range_summary_ssa`。ReadEntry(RSI) 来自 `call clear_tinfo_t`
    的逐调用点 3 实参推断（RDI 是 `entry+8` 却记 Entry → 前导 Entry 规则把 RSI 也算成实参）。
  - `FUN_286e2`：无调用者的 internal 函数被 RAX seed；`push %rdx`/`pop %rax` 对齐槽变成 i64 返回值。
  - `FUN_2e4e70`/`FUN_2ad560`：变参 save-area / 间接调用后 clobber 造成 8 字段返回 + 逐字段 call_read。

## 目标

在 hexx64 上：

1. 消除“没人观察”的接口环：不 useful 的内部返回字段、不 useful/not fed 的形参不再物化。
2. 裸读显著下降（目标先看 10013 → <5000；最终 local+boundary <2000），unknown 不上升。
3. 保持语义：外部可见/ABI/pinned 接口不动；真正被使用的值不能丢。
4. 形成可复用分析：`useful` + `fed` 不动点，后续可前移到 summary/demand 阶段。

## 设计

### 分析放置

M0–M3 放在 `runNativeRegisterElimination` 的签名重写 + 首轮 cleanup 之后（重写后的显式 SSA）：
- 此时形参、返回 struct、调用实参、extractvalue/insertvalue 都是显式的；
- 寄存器 global 只剩残余裸读，正好作为“无载体”的标记；
- 分析结果直接用于 IR 手术（M2/M3），不需要重跑 summary；
- 后续 M4 若需要，再把结论前移。

### useful（从 sink 反向可达）

sink 种子：
- 外部可见函数（非 internal linkage 或 address-taken 或 `!notdec.abi` conventions=external）的所有返回字段；
- store 到逃逸内存（非本函数 alloca，或 alloca 已逃逸）的 value operand；
- br/switch 条件；
- 未知外部/间接调用的所有实参（含 callee 指针）；
- `resume` operand。

传播（worklist，least fixpoint）：
- useful value → 定义它的指令的操作数 useful（load 还标记指针；phi 标记所有 incoming；select 标记 cond/true/false）；
- useful value 是内部调用结果 → 按 extractvalue 下标把 callee 对应返回字段标记 useful；整值使用则全部字段 useful；
- useful callee 返回字段 → 每个 ret 的对应字段值 useful（walk insertvalue 链）；
- useful value 是内部调用实参 → callee 对应形参 useful；
- useful callee 形参 → 所有调用点的对应实参 useful；
- useful load（本地 alloca）→ 所有可能写该 alloca 的 store 的 value/pointer useful（保守 may）；
- useful alloca → 无（不反向要求什么）；
- 常量/全局/函数 → 无。

### fed（形参是否被真实来源喂过）

- `mayReal(value)` 前向 may 分析：
  - 常量/全局/函数/外部调用结果 → true；
  - 非寄存器内存 load → true（保守；本地 alloca load 暂也 true）；
  - 裸读（`load @REG` / `partial_read` / `summary_clobber` / `notdec.unknown`）→ false；
  - 形参 → fed[F][i]；
  - 算术/cast/phi/select/gep/insertvalue/extractvalue → 任一操作数 mayReal；
  - 内部调用结果 → true（保守，M1 可细化）。
- `fed[F][i] = ∃ call site: mayReal(arg_i)`；外部可见函数/ address-taken 视为 fed；
- 不动点迭代到收敛（≤8 轮）。

### 裁剪规则

- 返回字段 j：`!useful` 且函数非外部可见/非 ABI-pinned → 裁剪。
- 形参 i：`(!useful || !fed)` 且非外部可见/非 ABI-pinned/非 vararg 固定参数/PreserveParam=false → 裁剪。
- 保守例外：导出/地址被取/`!notdec.abi` external/pinned 签名、`llvm.va_start` 相关、变参固定参数、stack PreserveParam。
- `notdec.*` helper 自身不参与接口裁剪。

### 应用方式（IR 手术，不重跑 summary）

- 返回字段裁剪：在每个 ret 的 insertvalue 链上，把该字段的写入值替换为 `ConstantInt 0`（类型匹配）；
  字段保留在 struct 里（死字段），避免改函数类型；真正消费它的地方本来就 useful=false，
  因此无人观察。这样 callee 的 `return_read`/裸读/计算链变成死代码。
- 形参裁剪：对每个被裁形参，在 callee entry 插入同寄存器/同宽度的裸读（`load @REG` 或
  `partial_read`），replaceAllUsesWith；然后用 replacement-function 机制从函数类型/所有
  调用点删掉该实参（复用 `createReplacementFunction` + `redirectAddressTakenUses`）。
- 裁剪后跑一次 InstCombine + 死 helper/死读清理，删掉变死的链。
- 迭代：对手术后的 IR 再跑一次 usefulness/fed；若还有新的可裁项，最多迭代 3 轮。

### 配置/指标

- 新增配置键 `justify_interface`（默认先 false，验证后默认 true）和
  `justify_interface_iterations`（默认 2）。
- stderr 报告（`--register-ssa-summary`）：params/returns useful/fed/dropped、裸读 useful/dead、
  迭代轮数与每轮删减量。
- `NativeRegisterEliminationSummary` 增加对应计数器，metrics-json 可选输出。

## 里程碑

### M0 分析与诊断（只读）
- 新文件 `RegisterInterfaceJustification.cpp` + 公共头；
- 实现 useful/fed，输出 drop sets 与统计，不改 IR；
- 在 hexx64 上验证 FUN_2300a0/FUN_286e2/FUN_2e4e70 的诊断符合预期；
- 单测：synthetic IR（root/A/B/C 环、写死/没写/mixed 位、逃逸 store、外部调用）。
- 验收：hexx64 `--register-ssa-summary` 打印 would-drop 数量；不改变 IR 字节数/裸读数。

### M1 上游调用点证据收口
- `registerOriginKindForStoredValue`：entry origin 且 Offset≠0 记 Local；
- `callsiteOrigin`：Mixed 不优先当 Local；
- `localDefinitionPrefix`：前导 Entry 只对“原样透传”（offset=0 且无计算）生效；
- unknown external 的 arity 外推：单点异常不强行套 all sites。
- 验收：`clear_tinfo_t` 型 3 实参推断消失；RSI 形参链显著缩短；单测覆盖。

### M2 返回绑定裁剪
- 应用返回字段裁剪（M0 结论）；统计 return binding 裸读减少；
- 验收：hexx64 裸读下降，unknown 不升，verify ok。

### M3 形参裁剪
- 实现 replacement-function 形参删除 + entry 裸读替换；
- 验收：RSI/R9 形参链消失；裸读目标 <5000；fortune 回归无退化。

### M4 载体/range 对齐（按 M0/M2 数据决定）
- 若 useful 裸读仍高，按 callee Cell 在调用点切 range（写死/没写/mixed），
  实现“返回槽 + caller 调用前值”的组合；
- 对 mixed 位补 ReturnEntry 形参（仅 useful 时）。

### M5 收口
- 默认配置、文档（Arch2.md 新增一节）、日志补充、基准对比、提交。

## 验证

- 构建：`cd build && ninja notdec-native-llvm`；单测 `ctest`（native_register_*）。
- hexx64：从 `/tmp/hexx-ana-snap/000-instcombine-after.bc` 起跑：
  `build/bin/notdec-native-llvm ... --start-stage register-elimination --register-ssa-summary --metrics-json ...`
  对比 local/boundary/unknown/IR 字节数/verify。
- 语义抽查：每轮抽 10–20 个被裁函数，对照 `/tmp/hexx64/hexx64.ddisasm.s` 确认
  裁掉的值确实无人观察；尤其检查 FUN_2300a0/FUN_286e2/FUN_2e4e70。
- 回归：fortune（i386/x86_64）、wrk、vsftpd、memcached、libuv 按 AGENTS.md 同条件对比；
  涉及类型恢复/结构体合并/pointer analysis/pipeline 时同样跑 fortune。
- LLVM 工具：`/sn640/NotDec/llvm-22.1.0.obj/bin/llvm-as` + `opt -passes=verify`。

## 风险与回退

- useful 分析漏 sink → 误删真实值：所有拿不准的规则一律 useful/fed=true；
  第一版对内存、变参、间接调用、地址被取函数全部保守。
- 形参删除改函数类型 → 调用点/函数指针引用失效：复用现有 replacement-function 机制，
  删除后全模块重定向；每步 verify + 单测。
- 中间 IR 膨胀/时间：M0 只读；M2 返回字段保留类型不膨胀；M3 删除形参是收缩。
- 回退：配置键 `justify_interface=false` 即回到当前行为；日志记录每轮指标。

## 实现记录

（后续实现按里程碑在此追加，不新开 plan。）

### 2026-11-24 M0：usefulness/fed 只读诊断

- 新增 `include/notdec-bin2llvm/passes/register/NativeRegisterInterfaceJustification.h`、
  `lib/passes/register/RegisterInterfaceJustification.cpp`。
- 配置键 `justify_interface`（默认 false）：在签名重写+首轮 cleanup 之后对显式 SSA
  跑 useful/fed，只打印、不改 IR；`NOTDEC_JUSTIFY_TRACE=<fn,...>` 可看单函数结论。
- hexx64 实测（M1 修复后）：
  - `params=13748 useful_params=13342 fed_params=11367`
  - 候选 `dropped_params=2737`（unused 326 / unfed 2411 / no_uses 74）
  - `returns=7479 useful_returns=3020 dropped_returns=4459`
  - `bare_reads=10940 useful=474 dead=10466`（仅 4.3% 的裸读能到真实 sink）
- 关键案例确认：
  - `FUN_2300a0` 的 RSI 链由 `clear_tinfo_t` 的逐调用点参数推断引入（见 M1）；
  - `FUN_286e2`（无调用者/非 address-taken）返回槽可裁；
  - `FUN_2e4e70`/`FUN_2ad560` 的入口/后调用裸读大多 dead。

### 2026-11-24 M1：上游调用点证据收口（已默认生效）

- `registerOriginKindForStoredValue`：只有 `Offset==0` 的入口值才算透传 Entry；
  `entry+常量偏移`（`add rdi, 8` 后写回）记 Local。
- 效果：hexx64 裸读 10013 → 9654（local 8925 + boundary 729），unknown 22 不变，
  verify ok；`FUN_2300a0` 从 `i64 (i64,i64)` 的 RSI 参数/返回变成 `void (i64)`。
- 说明：这是根因修复，不依赖 justification；保留为默认行为。
- **与计划 M1 的偏差**：计划里还列了 `callsiteOrigin` 的 Mixed 不优先当 Local、
  `localDefinitionPrefix` 只对原样透传生效、unknown external arity 单点异常不外推
  三条；实际只改了第一条（`registerOriginKindForStoredValue` 的 Offset==0），
  因为 RSI 链在第一条之后已经完全消失，另外三条没有触发可观测差异，未改；
  也没有单独的 M1 origin 单测（现有 justification 单测覆盖使用侧，不覆盖这里）。

### 2026-11-24 M2：返回字段绑定裁剪

- 配置 `apply_justified_interface`（pipeline 默认 true）：对被裁返回字段，在每个 ret 的
  insertvalue 链上把绑定值换成类型零值；字段保留在 struct 里（不改函数类型），
  死链交给 InstCombine/DSE/DCE。
- 同时在 `NativeRegisterFinalCleanup` 的本地 DCE 里加入 `DSEPass`（先 DSE 再 DCE/ADCE），
  清掉签裁剪后变死的栈槽 store。
- 效果：裸读 9654 → 5622（−41.8%），unknown 22 不变，verify ok，IR 指令 −2.4%。
  （`interface_cleared_returns` 旧计数 4447 把"本来就已经是 0"的字段也算进去了；
  实际改动 4136。计数已改为幂等，不影响 IR。）
- 修复的两个崩溃点：
  - `Function::getPersonalityFn()` 在无 personality 时不可调用 → 改为
    `hasPersonalityFn()` 保护；
  - `rewriteSignatureShapes` 替换函数后 `state.Shapes` 留下悬空 Function* key →
    替换时 `state.Shapes.erase(oldFunction)`，justification 另按名字快照 shape。

### 2026-11-24 M3：形参裁剪（成本模型）

- 配置 `apply_justified_params`（默认 false）：对 `!useful` 形参用类型零值替换
  uses 再删形参（不新增裸读）；对 `useful && !fed` 形参在 callee entry 补同寄存器
  裸读再删形参；调用点删实参、重建函数类型。
- 成本模型：只有 `removed_bare_reads > added_reads` 或 `!useful` 才裁。
- hexx64：
  - 2,411 个 `useful && !fed` 形参全部被成本模型拒绝（M1 之后剩下的都是
    单调用点透传，删掉只会把裸读从调用点搬到 callee，净亏/持平）；
  - 326 个 `!useful` 形参裁掉 313 个 → 裸读 5622 → **5023**（local 4472 +
    boundary 551），unknown 22，verify ok。
- 结论：形参裁剪保留为可选；hexx64 的主要收益来自 M2，形参侧只适合
  “没人用”的通道。

### 当前状态（2026-11-24）

- **默认配置**（`apply_justified_params=false`）：裸读 10013 → **5622**（−43.8%）；
  unknown 22 不变；verify 通过。
- **可选形参裁剪**（`apply_justified_params=true`）：5622 → **5023**（−49.8%，
  仍比 <5000 目标多 23 条）；unknown 22 不变；verify 通过。
- 默认已打开 `justify_interface`/`apply_justified_interface`；形参裁剪默认关闭，
  因为 hexx64 上 2411 个 useful-unfed 候选全被成本模型拒绝，只有 326 个
  “完全没人用”的形参可裁。
- 与计划目标的差距：<5000 只在打开形参裁剪时达到 5023（未严格 <5000）；
  <2000 未达到，剩余主要是 `native_frame.keep` 保护的帧槽死 store 所带的读。
- 后续：M4（useful 裸读的载体/range 对齐）按数据未触发；若要继续降，需要单独的
  帧槽级 liveness/可观察性分析，而不是继续裁接口。

### 验证结果（全量 + 回归）

- 全量 hexx64（`--all-confirmed --gtirb ...`）：
  - 默认配置（返回字段裁剪，形参裁剪关闭）：`local=5000 boundary=622`，合计 5622；
    unknown 22；
  - 可选配置（`apply_justified_params=true`，额外裁 313 个 unused 形参）：
    `local=4472 boundary=551`，合计 5023；unknown 22；
  - 两者 `llvm-as` + `opt -passes=verify` 都通过；`FUN_2300a0` 已是 `void (i64)`。
- 单测：`ctest` 20/20；新增 `notdec.native_register_justification` 覆盖
  “外部返回是 sink / 有用返回字段 / 没用返回字段 / fed 形参 / 单调用点 unfed
  形参被成本模型拒绝 / unused 形参删除 + 零值替换”。
- `scripts/native-fortune-i386-regression.sh`：默认配置（返回字段裁剪、形参裁剪关闭）
  通过（fortune：55 函数、9 个 unused 形参、17 个返回字段被裁，裸读 33）；
  形参裁剪开启的 fortune 未单独跑回归，只跑过 hexx64 全量 verify。
- 性能：同一 snapshot 从 register-elimination 起跑，
  `justify off 221.9s → on 230.4s`（+3.8%），不是 2–3×；全量 lift 中占比更小。
- 默认开关：`justify_interface=true`、`apply_justified_interface=true`、
  `apply_justified_params=false`（形参裁剪保留给“完全没人用”的通道；
  hexx64 上 useful-unfed 候选全被成本模型拒绝）。
