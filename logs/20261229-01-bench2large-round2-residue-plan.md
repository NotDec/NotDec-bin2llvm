# 2026-12-29 bench2-large 第二轮大件寄存器残留治理与架构反思规划日志

## 原始 Prompt

> 上一轮大件优先改进已全部合流 main 286c7bd（3A/3B/决策项 1/2，最终 docs 286c7bd）。全量 bench2-large 18 件基线（8c9272c）：verify 18/18、0-read 5/18、reads 2,274→1,176（-48.3%）、unknown 3、unobserved 27；messages.md 已清空，6 个 worktree FREE。现在继续以 bench2-large 大件寄存器残留为优先，推进时同步反思当前架构设计。
>
> 当前残留排序：libavcodec 285（RSP 28、R10 40、RDX 27、RSI 24）、libavfilter 215（RAX 68、RDX 38、RSI 33、ZMM0/1 27）、vim 189（RDX 62、RAX 45）、wolfssl 117、libswscale 101、libavutil 93（RAX 58）、libavformat 91、python 51；unknown 3 仅 python，unobserved 27。请先只读分诊这些剩余 top 聚类，优先做简单、正交、收益大的根因修复；能修的按流程复审合流，架构/算法/口径问题写入 worktrees/messages.md 并给推荐。
>
> 要求：改动走独立 worktree、独立复审、线性合流；先基于 8c9272c 基线分诊，不必立刻重跑全量，完成一批修复后再在最新 main 上后台复跑 bench2-large 18 件（/sn640/run-heavy.sh、大件一次一个、--jobs 1）并刷新 PROGRESS/latest；需要语义护栏时单独跑全量 clang22 428 sem-equiv。构建默认 -j2、显式最多 -j4、同时最多 2 个 build。推进时同步反思架构设计，不要只修表象；文档只用现行架构，不用“第几代”编号，不提及已放弃设计。Reviewer 只规划/复审/验收，具体执行交 dsh；不要中途停下问是否继续，完成或被真正阻塞时汇总。

---

## 0. 基于 `8c9272c` 基线的只读分诊与总体计划

基于 `runs/latest-bench2large`（`20261229-8c9272c-bench2large-all18`，18/18 verify OK，1,176 reads，27 unobserved，3 unknown），通过 `--register-read-audit`、`--register-read-trace`、stage `.bc` 快照与 `objdump` 反汇编对照，定位出以下四大 **100% 声音/ABI 正确、文件集正交、高杠杆的简单根因修复** 以及 **三项架构/算法/口径决策项**：

### 第一批：4 项简单、正交、100% sound 根因修复（预计消除 ~350–400 reads，unobserved 27→6）

1. **Workstream A（`fix-pad-slot-nonreturn-call-clobber`）— `NativeStackPadSlot` 误将非返回 caller-saved 寄存器的调用 clobber 当作 live 值**
   - **定位证据**：`NOTDEC_TRACE_PAD` 实测 `wolfssl :: wolfSSL_accept`（65 reads：`R11=24, R8=23, RDI=18`）与 `ffmpeg-libavcodec :: FUN_21e7a0`（驱动 `FUN_215fa0` 16 reads、`FUN_216d30` 15 reads 等大量衍生读）在内部已知 `D=8` 的 callee（`FUN_cfaf0`、`FUN_215fa0`）上命中 `PADTRACE ... D=8 pad_off=... pad-carries-live-value`。反汇编证实均为 GCC 16 字节栈对齐补位 `push %r11` / `push %r8` + `push arg` + `call` + `pop %r13; pop %r14`。
   - **精确根因**：`lib/passes/stack/NativeStackPadSlot.cpp:2346-2399`（`registerLoadHasReachingDefinition`）遇任意真实 `CallBase`（`!isLifterHelper(*call)`）一律 `stopped = true; break;` 并返回 `true`（认定承载 live 返回值），完全未区分“可能承载返回值的 ABI 输出寄存器（`RAX`/`RDX` 等）”与“调用后必被 clobber 为垃圾的 `isClobberEligibleRegister` 非输出 caller-saved 寄存器（`RDI`/`RSI`/`RCX`/`R8`/`R9`/`R10`/`R11`）”以及“调用保持不变的 `CalleeSaved` 寄存器”。
   - **允许修改白名单**：`lib/passes/stack/NativeStackPadSlot.cpp`、`tests/native_stack_pad_slot_test.cpp`。

2. **Workstream B（`fix-vector-register-load-store-canonicalize`）— 寄存器全局的同宽 `FixedVectorType` 访存绕过局部 Range SSA**
   - **定位证据**：`ffmpeg-libswscale` 67 条 `MM2..MM7` 读（`FUN_74600` 22、`FUN_7a350` 17、`FUN_7b7a0`/`7b360`/`7af20`/`7bc40` 各 7）与 `ffmpeg-libavcodec` 7 条 `MM2..MM7` 读（合计 **74 reads**）均表现为原始 `load <2 x i32>, ptr @MM2` / `store <4 x i16> %v, ptr @MM2` 穿透全部三阶段留存至最终 IR。
   - **精确根因**：`RegisterModel.cpp:277,296` 对 `load.getType() != global->getValueType()`（`<2 x i32>` ≠ `i64`）标记 `IsStorageValue = false`，`FunctionBuilder::collectAccesses` 跳过所有非 storage-type 的向量 `load`/`store`。
   - **修复规格**：在 `lib/passes/register/NativeLocalRegisterSSA.cpp` 的 pre-SSA 规整段（与 `canonicalizeRegisterPointerPhiLoads` / `canonicalizeX87WindowAccesses` 同层，位于 `computeQuickRegisterPreScan` 和 `FunctionBuilder` 之前）新增 `canonicalizeVectorRegisterAccesses`，将非 volatile/非 atomic、与寄存器全局整宽精确相等（`DataLayout::getTypeSizeInBits` 相同）的 `FixedVectorType` `load`/`store` 100% 位精确改写为标量整型 `load`/`store` + `bitcast`（保留对齐与 `!notdec.register.access` 元数据）。
   - **允许修改白名单**：`lib/passes/register/NativeLocalRegisterSSA.cpp`、`tests/native_register_localssa_test.cpp`。

3. **Workstream C（`fix-float-external-non-int-return-clobber`）— `RegisterDemandExitSources` 将已知纯浮点返回外部调用的 `RAX` clobber 误当成整型返回值**
   - **定位证据**：`ffmpeg-libavutil` `RAX=58`（`av_display_rotation_get` 调 `hypot`/`atan2`、`FUN_2f790`/`FUN_2fb10` 调 `pow`、`FUN_1c876..` 调 `cos`）、`ffmpeg-libavfilter` `RAX=68`（`FUN_137ff0` 16 条 `RAX` 调 `cos`/`sin`/`pow`、`FUN_19d9b0..19dc20` 调 `fmax`→`llvm.maxnum.f64`、`FUN_1293c0` 调 `sin`）、`vim` `FUN_119f60` 调 `fmod`（合计 **~100–130 reads**）。
   - **精确根因**：`lib/passes/register/RegisterDemandExitSources.cpp` 中 `isProvenVoidReturnCallee`（882 行）、`exitValueHasAnyKnownVoidClobber`（1606 行）与 `exitValueIsVoidOrEntrySource`（1701 行）仅认 `prototype->MaxReturnRegisters == 0 || prototype->NoReturn`，漏掉了已知纯浮点外部原型（如 `TypedReturn` 为 `Float`/`Double`/`LongDouble` 且未通过 `ReturnSlots` 声明整型输出寄存器）——它们返回值走 `XMM0`/`ST0`/`v0`，对整型主输出寄存器 `RAX`/`x0` 同样是纯 clobber。
   - **修复规格**：新增辅助函数 `externalPrototypeDoesNotReturnInRegister(const NativeExternalPrototype &proto, const AbiFacts &abi, llvm::StringRef unitName)`，除 `MaxReturnRegisters == 0 || NoReturn` 外，当 `unitName` 属于整型 ABI 输出（非浮点单元）时，若 `ReturnSlots` 非空且不含 `unitName`，或 `ReturnSlots` 为空且 `TypedReturn` 为 `Float`/`Double`/`LongDouble` 且 `MaxReturnRegisters <= 1`，亦判定为不通过该寄存器返回；在三处统一调用并补正/负例单测。
   - **允许修改白名单**：`lib/passes/register/RegisterDemandExitSources.cpp`、`tests/native_register_demand_test.cpp`。

4. **Workstream D（`fix-drfe-recursive-dead-return-fields`）— `NativeDeadInterfaceElimination` 支持递归/SCC 死返回字段的全局最小不动点裁剪**
   - **定位证据**：`python :: FUN_137330`（`define internal { i64, i64 } @FUN_137330(i64 %RDI.arg)`）全模块 100 个调用点全部为直接调用且 `non_call_uses=0`，其中 99 个外部调用点均未使用字段 1（`R10`），唯一 `extractvalue ..., 1` 位于 `FUN_137330` 自身递归调用（L119）并只回灌到自身 `ret { i64, i64 }` 字段 1，导致 **21 条 `unobserved` 读**（占 `python` 全部 51 读的 41%，占全套件 27 条 `unobserved` 的 78%）。
   - **精确根因**：`lib/passes/register/NativeDeadInterfaceElimination.cpp:143-195` 仅逐函数局部扫描直接调用点的 `extractvalue`，遇到自递归/互递归死返回环无法消除。
   - **修复规格**：在每轮 `runDeadInterfaceElimination` 中引入全局最小不动点 liveness worklist（节点为 `(EligibleFunction*, fieldIdx)`）：仅当某 `extractvalue` 到达真实外部消费者（非纯经 `phi`/`select`/`insertvalue` 回灌到另一 eligible 结构体返回函数的返回字段）或不可追踪时标活，否则记录反向依赖边 `(Caller, callerField) -> (Callee, calleeField)`；不动点后所有仍为 dead 的字段 100% sound 删除，重写时对移除字段的残留递归 `extractvalue` 先以 `poison` 替换并由 `simplifyCallback` 清除死自环。
   - **允许修改白名单**：`lib/passes/register/NativeDeadInterfaceElimination.cpp`、`tests/native_register_interface_test.cpp`。

### 架构 / 算法 / 口径决策项（待写入 `worktrees/messages.md`）

1. **根函数浮点 ABI 返回初始化（`initializeAbiReturnLive` 覆盖 `FloatOutputsInOrder`）**：现行 `initializeAbiReturnLive` 只初始化主整型输出 `RAX`/`x0`，不初始化主浮点输出 `ZMM0`/`v0`，导致 `av_display_rotation_get` / `FUN_2f790` 等 `.so` 导出或地址取用 `double`/`float` 根函数丢失浮点返回值（在 Workstream C 去掉假 `RAX` 后会退化为 `void`）。
2. **跨未触碰浮点间隙的已溢出 `FloatLocal` 阻断（`vim` `FUN_132cf0` 46 reads、`libavfilter` `FUN_153fd0` 34 reads、`libswresample` `FUN_a4a0` 8 reads，合计 ~88 reads）**：`PcodeToLLVM` 同块 CSE 消除了 `movsd/movss %xmmN, stack` 中的 `partial_read(@ZMMN)`（且 `preScanConsumedBeforeCall` 当前未处理 `partial_read`），导致被溢出到 `notdec_stack.native` 的 `ZMM2/3/4` 跨未触碰 `ZMM0/1` 架桥；拟结合 `preScanConsumedBeforeCall` 补齐 `partial_read` 与默认模式跨间隙栈溢出 `FloatLocal` 阻断（需全量 `clang22` 428 `sem-equiv` 护栏）。
3. **其余残留聚类记录**：
   - `python` `FUN_39d530` 唯一 3 条 `unknown`（`bb_39db28` 路径相关除零 `udiv i32 %ESI, 0` 折叠为 `poison` 后转为 `notdec.unknown`）；
   - 未知 `D` 变参调用点（如 `libavformat :: FUN_100090` `push %r10; push %rbp; call av_log; pop %r11; pop %rbx`，17 reads；`libavcodec :: FUN_237a60` 10 reads）的顶槽 clobber 对齐 `push` 识别策略；
   - `vim` `FUN_2954b0`（`RDX=62`）跨冷块尾调用 `notdec_native_4dbfd` 的高位 `or eax, edx` 与剩余 `unobserved=6` 单标量死返回口径。

---

---

## 1. 第一批 4 项修复实施、多轮独立复审与线性合流记录

所有 4 项改动均在独立 worktree 中由 `dsh` 实施、经独立只读 `dsh` 多轮复审至 `LGTM` 后持 `worktrees/MERGE-LOCK` 线性快进合流 `main`，所有 6 个 worktree 已归还为 `FREE`：

1. **`9bf95a6`（Workstream C）** `fix(register): treat float/vector-only external prototypes as non-integer return clobbers`
   - **改动**：`lib/passes/register/RegisterDemandExitSources.cpp`、`lib/passes/register/RegisterEliminationInternal.h`、`tests/native_register_demand_test.cpp`（+559/-9）。
   - **复审纠偏**：一轮复审发现未解析 `ReturnSlots` 不可静默跳过（改保守返回 `false`）、`ReturnSlots` 须优先于 `MaxReturnRegisters == 0`、共享 `resolveRegisterUnitByName` 避免代码漂移、用 `units.find(global)` 替代线性扫描、`LongDouble` 须校验 `ST0` 与 Win64 口径对齐；二轮独立只读复审 `LGTM`。
   - **单测与真机效果**：`native_register_demand_test` 全绿；`ffmpeg-libavutil` `93 → 37`（`RAX: 58 → 2`）、`ffmpeg-libavfilter` `215 → 166`（`RAX: 68 → 19`，`FUN_137ff0` 恢复为 `double`、`FUN_19d9b0` 恢复为 `void`）、`vim` `189 → 170`（`RAX: 45 → 28`）。

2. **`381552b`（Workstream D）** `fix(register): compute global least-fixed-point dead return field liveness in DRFE`
   - **改动**：`lib/passes/register/NativeDeadInterfaceElimination.cpp`、`tests/native_register_interface_test.cpp`（+952/-31）。
   - **复审纠偏**：一轮初审+只读复审发现直接 `ret %call` 在 `G` 先于 `F` 重写时会触发 `call->eraseFromParent()` 悬空使用崩毁，以及预采 `CallSites` 潜在失效问题；修订后对任何非单索引 `ExtractValueInst` 用户保持保守全活、每函数重写前实时重采 `collectCallSitesStable` 并加 `assert(call->use_empty())`、补齐双向模块顺序回归单测；二轮独立只读复审 `LGTM`。
   - **单测与真机效果**：`native_register_interface_test` 全绿；`python` `51 → 30`（`FUN_137330` 从 `{i64, i64}` 恢复为 `i64`，全套 `unobserved: 27 → 6`，`python` `unobserved: 21 → 0`）。

3. **`e91623f`（Workstream A）** `fix(stack): recognize ABI-clobbered non-return registers in stack pad live-value guard`
   - **改动**：`lib/passes/stack/NativeStackPadSlot.cpp`、`tests/native_stack_pad_slot_test.cpp`（+718/-24）。
   - **复审纠偏**：一轮复审指出内部 callee 须结合 `ClobberInfo` 尊重 `-fipa-ra` `Preserves`、入口仅对非 `Abi.Inputs`/非 `CalleeSaved` 寄存器判未定义、间接调用/inline asm 须保守；二轮复审又精准捕获 `externalCallClobbersRegister` 对 `RAX` 恒返真会误伤 `malloc`/`strlen` 返回值 `push` 及 `MayExternalClobber` 不能单独判 don't-care 两处漏洞；三轮独立只读复审 `LGTM`。
   - **单测与架构发现**：`native_stack_pad_slot_test` 全绿；同时暴露 `NativeStackPadSlot` 早于 `NativeVarArgRewrite` 的深层相位耦合（见下方架构反思与 `worktrees/messages.md` 决策项 2）。

4. **`fd72bd7`（Workstream B）** `fix(register): canonicalize equal-width vector register loads and stores before local SSA`
   - **改动**：`lib/passes/register/NativeLocalRegisterSSA.cpp`、`tests/native_register_localssa_test.cpp`（+1220）。
   - **复审纠偏**：一轮复审捕获 `copyMetadata` 复制 `!range`/`!fpmath` 到 `i64` 触发 verifier 报错、放 `forwardNativeSpillReloads` 之前会破坏向量 spill/reload 前向、指针 PHI/select 向量 load 需联动展开；二轮复审捕获混合寄存器/RAM 指针 PHI/select 须显式拒绝及辅助函数收进匿名命名空间；三轮独立只读复审 `LGTM`。
   - **单测与真机效果**：`native_register_localssa_test` 全绿；`ffmpeg-libswscale` `101 → 34`（全部 67 条 `MM2..MM7` 读彻底清零）、`ffmpeg-libavcodec` `285 → 279`。

主工作树统一构建 `notdec-native-llvm` 与 6 套核心单测（`native_stack_pad_slot_test`、`native_register_localssa_test`、`native_register_demand_test`、`native_register_interface_test`、`native_register_core_test`、`native_register_stack_test`）全部通过。

---

## 2. `fd72bd7` 全量 `bench2-large` 18 件验收结果（`20261229-fd72bd7-bench2large-all18`）

- 运行配置：`/tmp/notdec-native-llvm-fd72bd7`，`HEAVY_MEMORY_MAX=12G HEAVY_MEMORY_HIGH=10G /sn640/run-heavy.sh`，`--start-stage stack-frame-rewrite --jobs 1 --timeout 900`，耗时 `1154.732s`（19m15s）。
- 汇总：**`18/18 verify_ok`**、0-read **`5/18`**、总残留读 **`1,176 → 960`（-216 / -18.4%，首次跌破 1,000）**、**`unobserved: 27 → 6`（-77.8%）**、`unknown: 3 → 3`（仅 `python :: FUN_39d530` 路径相关除零 `poison`）。
- 真实 IR 抽检：
  - `ffmpeg-libavfilter :: FUN_137ff0`：`{ i64, double }`（16 条 `RAX` 读）→ `double`（0 读）；
  - `ffmpeg-libavfilter :: FUN_19d9b0`：`i64`（1 条 `RAX` 读）→ `void`（0 读）；
  - `python :: FUN_137330`：`{ i64, i64 }`（21 条 `unobserved` `R10` 读）→ `i64`（0 读）；
  - `ffmpeg-libswscale :: FUN_74600`：22 条原始 `load <2 x i32>, ptr @MM2..@MM7` → 0 读；
  - `ffmpeg-libavutil :: av_display_rotation_get`：`i64`（4 条 `RAX` 读）→ `void`（0 读，印证根函数浮点返回初始化缺失，见决策项 1）；
  - `memcached :: main`：`2 → 4`（`R9=2`），因 `--start-stage stack-frame-rewrite` 启用更严格的入口 `Abi.Inputs` 护栏，印证决策项 2。

---

## 3. 架构反思与登记 `worktrees/messages.md` 的 3 项决策项

1. **决策项 1（语义正确性，高优先级）— 根函数主浮点 ABI 返回初始化（`initializeAbiReturnLive` 覆盖 `FloatOutputsInOrder`）**：
   - `9bf95a6` 消除 `av_display_rotation_get` / `FUN_2f790` / `FUN_1c876..` 的假 `RAX` 返回后，它们在 IR 中呈现 `void`，因为现行 `initializeAbiReturnLive` 只初始化 `Abi.IntegerOutputsInOrder.front()`（`RAX`/`x0`），从未对无内部调用者的浮点根函数初始化 `Abi.FloatOutputsInOrder.front()`（`ZMM0`/`v0`/`ST0`）。
   - **推荐方案**：当无内部 caller 的根函数未初始化整型主返回（`RAX`/`x0` 被抑制）且主浮点输出寄存器（`ZMM0`/`v0`）满足 must-def（低 32/64 位 `MayBeEntry == 0`）且 `!ExitOnlyNonFloatClobberOrEntry`（排除非浮点外部调用 clobber）时，注入主浮点 ABI 返回活跃性（按实际写宽度区分 `float` 32 位与 `double` 64 位），并在全量 `clang22` 428 `sem-equiv` 上验收 0 `EQ→NEQ` 回归。

2. **决策项 2（相位架构，预计 -130 至 -180 reads）— `NativeStackPadSlot` 与 `NativeVarArgRewrite` 的相位耦合（`wolfSSL_accept` 65 reads、`libavcodec` `FUN_21e7a0` ~60–90 reads、`memcached` `R9=2`）**：
   - `NativeStackPadSlot` 当前位于 `stack-frame-rewrite`（早于 Phase 1 `NativeVarArgRewrite`），因此无法确知内部 callee 是否变参，只能把静态扫描到的栈实参字节数 `D` 当成**下界**，被迫引入保守的 `padStoreCarriesLiveValue` 护栏，进而被 `MayExternalClobber` 与入口 `Abi.Inputs` 挡掉 `wolfSSL_accept`（`FUN_cfaf0`, `D=8`）、`libavcodec` `FUN_21e7a0`（`FUN_215fa0`, `D=8`）与 `memcached::main` 的合法 16 字节对齐 `push`。
   - **推荐方案**：拆分或调整相位——先运行轻量 `NativeVarArgRewrite`（或至少在 `stack-frame-rewrite` 阶段运行与 Phase 1 统一的变参序言判定），对已证非变参、无栈逃逸、无未解析帧读的内部 callee 将 `D` 确认为精确上界，并在调用后伴随死 `pop` 回收或确定对齐布局时免除 `padStoreCarriesLiveValue` 误杀（仍保留 `hasPushAbovePadInOutgoingRun` 与溢出护栏）；可选第二阶段再评估对未知 `D` 变参调用点（如 `libavformat::FUN_100090` `av_log` 17 reads）的顶槽 clobber 对齐 `push` 识别。

3. **决策项 3（默认模式启发式 + `sem-equiv` 护栏，预计 -80 至 -88 reads）— 跨未触碰浮点间隙的栈溢出 `FloatLocal` 阻断（`vim` `FUN_132cf0`→`FUN_133750` 46 reads、`libavfilter` `FUN_153fd0`→`FUN_1fdce0`/`1afe30` 34 reads、`libswresample` `FUN_a4a0` 8 reads）**：
   - 根因：`PcodeToLLVM` 同块 CSE 消除了 `movsd/movss %xmmN, stack` 中的 `partial_read(@ZMMN)`（且 `preScanConsumedBeforeCall` 当前仅扫 `LoadInst` 未扫 `partial_read`），导致被溢出/拷贝至 `notdec_stack.native` 的 `ZMM2/3/4` 跨未触碰 `!CallerInput` 浮点间隙（`ZMM0`/`ZMM1`）架桥，将 `av_malloc_array`、`av_frame_is_writable` 与 `FUN_132cf0` 间接调用误推为多浮点实参调用。
   - **推荐方案**：分两步实施：（3A，100% sound）扩展 `FunctionBuilder::preScanConsumedBeforeCall` 同步支持 `notdec.partial_read`；（3B，默认模式 `!Options.Sound` + 全量 `clang22` 428 `sem-equiv` 0 `EQ→NEQ` 护栏）当高编号浮点槽 `j > 0` 之前存在未触碰 `!CallerInput` 浮点入口间隙、且写入 `ZMM_j` 的 SSA 值（穿透 `bitcast`）已由支配该调用的 `store` 写入 `notdec_stack.native` 局部栈帧时，记为 `ConsumedLocal` 阻断跨间隙架桥。
