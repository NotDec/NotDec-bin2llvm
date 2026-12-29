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

---

## 4. 用户确认的 3 项决策执行计划（2026-12-29）

### 4.0 用户确认与执行口径

> 这些项都按照推荐的方案处理吧。按推荐总体顺序推进：决策项 1（根函数主浮点 ABI 返回：互斥回退 + 严格标量浮点判据 + 32/64 位落点 + 只覆盖 ZMM0/v0 不碰 ST0）→ 决策项 3（取消无条件 3A，按 3A/3B 合并口径，仅在默认模式且有未触碰浮点入口间隙 + 支配 store 写入本地 notdec_stack.native 时阻断）→ 决策项 2（方案 A：共享只读变参检测器 + 补齐尾调用 Incomplete，先写清设计再实施）；决策项 1/3 合流前都要跑全量 clang22 428 sem-equiv 且 0 例 EQ→NEQ 回归。未知 D 变参调用点（如 av_log）的顶槽 clobber 对齐 push 留到后续单独立项。

### 4.1 决策项 1 精确规格（`feat-root-float-abi-return`）

- **问题根因与真实样本核查**：
  - `lib/passes/register/RegisterDemandPropagation.cpp:1823-1971`（`DemandAnalyzer::initializeAbiReturnLive`）仅处理 `Abi.IntegerOutputsInOrder.front()`；当 `9bf95a6` 抑制浮点根函数的假整型返回后，导出或地址取用的 `double`/`float` 根函数（如 `ffmpeg-libavutil` 的 `av_display_rotation_get`、`av_bessel_i0`、`FUN_2f550`..`FUN_2fb10`）退化为 `void`。
  - 扫描 `ffmpeg-libavutil` 全模块 98 个 `ZMM0` 低 32 位 must-def 且 `!ExitOnlyNonFloatClobberOrEntry` 的 `void` 根函数，确认了三类必须拦截的真实假阳性：
    1. 调未知外部函数的 `void` 根函数（`av_aes_ctr_free`/`av_buffer_default_free`/`av_hash_freep` 尾调未知 `@av_free`）：`valueMayHaveRealFloatSource` 对未知外部保守返回 `true`，不能直接当“肯定有浮点返回”；
    2. 体内 `cos()` / `sqrt()` 计算结果已被真实消费的 `void` 根函数（`FUN_1c876` 将 `cos()` 存入全局表 RAM、`av_bmg_get` 将 `sqrt()` 经 `fmul` 写入 `out[0..1]`）；
    3. SSE 128 位向量清零/拷贝 `void` 函数（`xorps %xmm0, %xmm0; movups %xmm0, (%rdi)`）。
  - 同时 `lib/passes/register/RegisterSignatureSlots.cpp:494-531`（`floatSlotForLiveMask`）仅在 `abiSlot.SizeBits <= 64` 时按 `liveMask` 收口，对 AArch64 `q0`/`z0`/`v0`（`SizeBits == 128`）在 32/64 位标量活跃掩码下未收口为 `float`/`double`。
- **修改规格**：
  1. `RegisterDemandPropagation.cpp` / `RegisterDemandExitSources.cpp` / `RegisterDemandInternal.h`：
     - 将 `initializeAbiReturnLive` 改为“整型主输出优先；仅当 `!Options.Sound && !isNativeVarArgFunction(function)` 且主整型返回未被注入活跃性（整型列表为空或整型返回被抑制）时，回退调用 `initializeFloatAbiReturnLive(function)`”。
     - `initializeFloatAbiReturnLive(function)` 规则：
       - 取 `Abi.FloatOutputsInOrder.front()`；若为空或 `isX87StackRegisterName(slot.UnitName)`（跳过 `ST0`）直接返回；经 `resolveRegisterUnitByName` 找到 `global`。
       - 检查 `factFor(&function, global)`：`!fact->ExitOnlyNonFloatClobberOrEntry`，且低 32 位满足 `(mayDefined & low32) == low32` 与 `(mayEntry & low32).isZero()`。
       - 遍历 `ExitNodes[&function]` 中所有覆盖 `global` bit 0（`BitOffset == 0`）的 `notdec.reg.exit` 节点（至少 1 个）：
         - 任一节点 `BitWidth > 64`（如 128 位向量写）或不是 32/64 位，直接放弃；
         - 沿 `PHI`/`Select`/`BitCast`/`ZExt`/`Trunc`/`Freeze` 追溯所有叶来源（含深度/循环上限保护与内部 callee 递归查表）：
           - 任一叶为本函数 `global` 的 `entry`、未知外部/间接调用的 `call_out`、已知非浮点外部调用的 `call_out`、或无实浮点源的内部 callee `call_out`，直接放弃；
           - 统计“正向标量浮点叶”与“未消费正向标量浮点叶”：正向标量浮点叶包括标量 `float`/`double` 浮点算术（`FAdd`/`FSub`/`FMul`/`FDiv`/`FRem`/`FNeg`）、浮点转换（`UIToFP`/`SIToFP`/`FPExt`/`FPTrunc`）、标量浮点 LLVM intrinsic（`llvm.sqrt`/`fma`/`fabs`/`copysign`/`minnum`/`maxnum`/`minimum`/`maximum`/`floor`/`ceil`/`round`/`trunc`/`rint`/`nearbyint`/`sin`/`cos`/`exp`/`log`/`pow` 的 `float`/`double` 重载）、已知 `Float`/`Double` 返回或显式声明该浮点返回槽的外部原型 `call_out`、以及通过同一判据确证的内部浮点 callee `call_out`；纯常量（`ConstantInt`/`ConstantFP`，如 `NaN`/`0.0`/`1.0`）允许出现在其他分支上但不单独提供正向证据；
           - 必须至少存在 1 个正向标量浮点叶，且至少存在 1 个**未消费**的正向标量浮点叶（“已消费”指穿透 `bitcast`/`freeze` 后直接作为非 `notdec_stack.native` 内存 `StoreInst` 的值操作数、真实非 boundary `CallBase` 实参、或后续 `FAdd`/`FSub`/`FMul`/`FDiv`/`FRem`/`FPToSI`/`FPToUI` 的操作数；允许被 `FCmpInst` 比较或经 `PHI`/`Select` 汇入 `exit`）。
       - **32/64 位宽度落点**：若全部 bit-0 出口节点均为 32 位，或（全部正向标量浮点叶均为 32 位 `float` 来源、且所有 bit-0 64 位出口值的高 32 位 `[32:64)` 均为零扩展/常量 0 或入口未写 `mayEntry` 仅低 32 位为 0），则注入 32 位活跃掩码 `rangeMask(width, 0, 32)`；否则若 `(mayEntry & low64).isZero()` 且 `(mayDefined & low64) == low64` 则注入 64 位 `rangeMask(width, 0, 64)`。
  2. `RegisterSignatureSlots.cpp`（`floatSlotForLiveMask`）：当 `!isX87StackRegisterName(abiSlot.UnitName)` 且 `abiSlot.SizeBits <= 128` 时，若相对槽起点的 `activeBits` 满足 `0 < activeBits <= 64`，将 `slotBits` 收口为 `activeBits`（使 AArch64 128 位 `q0`/`z0`/`v0` 在 32/64 位观察掩码下分别落 `float`/`double`，而 `>64` 位继续回落 `i128`）。
- **允许修改白名单**：
  - `lib/passes/register/RegisterDemandInternal.h`
  - `lib/passes/register/RegisterDemandPropagation.cpp`
  - `lib/passes/register/RegisterDemandExitSources.cpp`
  - `lib/passes/register/RegisterSignatureSlots.cpp`
  - `tests/native_register_demand_test.cpp`
- **单测与验收规格**：
  - 正例单测：x86_64 `double` 根函数（含 `pow` / `fmul` + 常量分支）、x86_64 `float` 32 位根函数（`fmul float` 落 `float`）、AArch64 `z0` `double`/`float` 根函数、允许 `fcmp` 比较后返回自身；
  - 负例单测：整型返回根函数互斥不加 `double`、调未知外部 `void` 根函数保持 `void`、混合路径含 `free()` clobber 保持 `void`、`sqrt` 经 `fmul` 存 RAM 的 `av_bmg_get` 形态保持 `void`、`cos()` 直接存 RAM 的 `FUN_1c876` 形态保持 `void`、128 位 `xorps`/`movups` 向量清零保持 `void`、x87 `ST0` 不触发、`Options.Sound` 不触发；
  - 真实样本抽检：`ffmpeg-libavutil`（`--start-stage register-interface-rewrite`）确认 `av_display_rotation_get`、`av_bessel_i0`、`FUN_2f790` 恢复 `double`，而 `av_aes_ctr_free`、`av_buffer_default_free`、`av_bmg_get`、`FUN_1c876` 均保持 `void`；
  - 合流前硬护栏：全量 `clang22` 428 `sem-equiv` 0 例 `EQ→NEQ` 回归。

- **决策项 1 实施、复审与验收结果**：
  - **独立复审收口**：一轮只读复审捕获 B1（32/64 位落点与 `[32:64)` 分段出口）、B2（`entryHighZero` 反转）、M1（`scalarFloatValueHasConsumingUse` 穿透 PHI/Select + FPExt/FPTrunc + CallIn）、M2–M5（4 处单测假通过）、M6（`floatSlotForLiveMask` 仅对返回槽传 `allowNarrow128=true` 保护 AArch64 参数）、Minor 1–3；二轮只读复审捕获 1 个 Major（新增多值索引 `CallOutsByKey` 解决单值 `CallOuts` map 顺序覆盖）与 2 个 Minor（`ReturnSlots` 优先级与回归测试），全部修复并通过 `native_register_demand_test`、`native_register_interface_test`、`native_register_core_test`。
  - **真实样本抽检**：`ffmpeg-libavutil`（`--start-stage local-register-ssa`）verify PASS、`reads=37`（零新增读），24 个根函数签名恢复真实 `float`/`double`（`av_display_rotation_get`、`av_bessel_i0`、`FUN_2f550..FUN_2fb10` 恢复 `double`，10 个浮点回调恢复 `float`），`av_aes_ctr_free`/`av_buffer_default_free`/`av_bmg_get`/`FUN_1c876` 全部保持 `void`。
  - **全量 `clang22` 428 `sem-equiv` 护栏**（`20261229-d1-root-float-clang22-all428-sem-equiv`，428/428 verify OK、`unknown=0`、`audit_reads=289`、`EQ=10,719`、`NEQ=439`）：相对 `20261228-363212e-clang22-all428-item1-sem-equiv`（`NEQ=447`）**0 例 `EQ→NEQ` 回归**（`NEQ` 净降 8 例）。

### 4.2 决策项 3 精确规格与验收结果（`feat-float-gap-spill-block`）

- **问题根因与修正口径（取消无条件 3A，按 3A/3B 合并）**：
  - 不在 `FunctionBuilder::preScanConsumedBeforeCall` 无条件把 `partial_read -> store` 标成 `ConsumedLocal`（否则会误杀无间隙调用点 `movsd %xmm0, [rsp+8]; call unknown_ext` 跨调用 spill 真实实参模式）。
  - 因 `FunctionBuilder` 已将 `partial_read(@ZMM_j)` 替换为与 `call_in` 同源的 SSA 值，在 `lib/passes/register/NativeQuickPreScanAndEvidence.cpp` 统一实现 `EvidenceClassifier::spilledToLocalNativeFrameBeforeCall`：仅在默认模式（`!options.Sound`）下，当候选调用点（未知外部、间接、内部变参）的高编号浮点槽之前存在未触碰 `!CallerInput && !ExplicitCopy && !ConsumedLocal` 浮点入口间隙，且所有非零段（跳过零扩展常量段、`nullptr` 保守拒绝）向上沿非常量/非 `notdec.reg.*` 边界的 `BitCast`/`Freeze` 或标量 ≤64 位字节对齐 `Trunc`/`LShr` 追溯并向下沿 `BitCast`/`Freeze` 命中支配调用点（同块 `comesBefore` 或可达跨块 `domTree.dominates`）的非 volatile/atomic `StoreInst` 写入 `notdec_stack.native*` 本地栈帧时，记 `ConsumedLocal` 阻断跨间隙架桥。
- **独立复审与验收结果**：
  - 一轮只读复审捕获 M1（不可达块 `DomTree::dominates` 恒真）、M2(a/b)（向上剥离常量绕过与非字节对齐 `LShr` 过宽）与 m1/m2/m3；二轮只读复审确认 0 Blocker / 0 Major，收口 1 处边界节点防护对称性与测试断言；15 个正/负例回归单测（含 mutation 验证）与 `native_register_localssa_test`、`native_register_demand_test` 全绿。
  - **真实样本抽检**：`ffmpeg-libswresample` `reads: 8 → 2`（`FUN_a4a0` 归零、`av_malloc_array(i64, i64)` 恢复 2 参整型调用）；`vim` `reads: 170 → 122`（-48，`FUN_132cf0`/`FUN_133750` `ZMM0/1/2` 读归零）。
  - **全量 `clang22` 428 `sem-equiv` 护栏**（`20261229-d3-float-gap-spill-clang22-all428-sem-equiv`，428/428 verify OK、`unknown=0`、`audit_reads=289`、`EQ=10,735`、`NEQ=439`）：相对决策项 1（`b29e8c0`）与 `363212e` 基线均 **0 例 `EQ→NEQ` 回归**。

### 4.3 决策项 2（方案 A）详细设计与实施规格（`feat-stack-pad-exact-upper-bound`）

#### 1. 现状与相位架构诊断

- **为何不能直接把 `NativeVarArgRewrite` 改写阶段前移至 `NativeStackPadSlot` 之前**：
  - `lib/passes/stack/NativeStackFrame.cpp:5291-5312` 中 `NativeStackPadSlot`（`phase 1`）必须在 `rewriteFunctionStackAccesses`（`phase 2`）之前运行，因为调用点对齐补位 `sp_call + D` 的坐标仅在 pre-frame 形式上存在；
  - 而 `lib/passes/vararg/NativeVarArgRewrite.cpp` 的 `analyzeFunction` / `applyPlan` 强依赖 `phase 2` 生成的 `notdec_stack.native` alloca（经 `frameSlot()` 识别）。直接调换大阶段顺序会让 `NativeVarArgRewrite` 失效并破坏所有 stage 快照。
- **为何现行 `padStoreCarriesLiveValue` 会误杀 `wolfSSL_accept` / `libavcodec::FUN_21e7a0` / `memcached::main`**：
  - GCC 的 16B 对齐 `push %reg` 选的寄存器在语义上是任意值，完全可以借用活寄存器（入口参数如 `R9`、或外部调用后 `MayExternalClobber` 寄存器如 `R11`/`R8`/`RDI`），只要 callee 确实不读 `sp + D`、caller 传出区不逃逸且调用后无回读，删除该补位 `store`（保留 SP 变化）即 100% 语义等价。
  - `NativeStackPadSlot.cpp:2759-2783` 与 `4151-4186` 被迫启用保守的 `padStoreCarriesLiveValue` 护栏，根因是现行 `computeCalleeStackInfo` 计算的 `D` 仅为**下界**而非**精确上界**，存在四处确凿的 sound 缺口：
    1. **pre-frame 变参检测不完备**（`isPreFrameVarArg` 仅查分离的 `i32` `(gp_offset, fp_offset)` 对与 AL 测试，漏掉 Clang 22 打包 `i64` `(gp_offset | fp_offset<<32)` 与 GCC 纯整型三元组 `matchIntegerOnlyPrologue`——无 `fp_offset`、无 XMM 保存区、无 AL 测试，如 `hostid :: FUN_2890`）；
    2. **尾调用漏报 `Incomplete`**（`NativeStackPadSlot.cpp:1947-1965` 遇到间接尾调用 `callee == nullptr`、外部尾调用 `callee->isDeclaration()`、或 `sp->Offset != 0` 的自递归尾调用时直接 `continue` 而未置 `Incomplete = true`；不动点达 `MaxPropagationRounds` 仍 `changed` 时亦未置 `Incomplete`）；
    3. **整型形态 `EntryStackPointer >= stackShift` 逃逸漏检**（`NativeStackPadSlot.cpp:1810-1834` 只查 `IntToPtrInst` 用户，漏掉 `va_start` 的 `store i64 (EntrySP+8), ptr [va_list+8]` 以及把 `&stack_arg` 存进内存或非 SP/RBP 寄存器的整型逃逸）；
    4. **基于 `@RSP` 的动态/下标读漏检**（`LoadInst` 的 `IntToPtrInst` 指针 `addressForPointer` 返 `nullopt` 时，未检查其整型运算链是否派生自 `@RSP`，例如 `[rsp + rcx*8 + 16]`）。

#### 2. 方案 A 架构设计（不改大阶段顺序，3 大支柱）

遵循 `docs/MatchingCompiler.md` 原则（编译器固定模式统一单点维护、要么完整命中要么保守放弃、零半改）：

1. **支柱 1 — 统一只读 pre/post-frame x86-64 SysV 变参检测器（`NativeVarArgRewrite.h` / `NativeVarArgRewrite.cpp`）**：
   - 在 `NativeVarArgRewrite.cpp` 中引入轻量局部栈槽解析抽象 `SysVLocalSlot`（`const llvm::Value *Base; int64_t Offset;`）与 `SysVSlotResolver`（提供 `slotForPointer(Value*)` 与 `slotForAddressInt(Value*)` 两个回调）：
     - **post-frame 路径**（`runNativeVarArgRewrite` 现行 `analyzeFunction`）：包装既有 `frameSlot()`，行为 100% 不变；
     - **pre-frame 路径**（导出只读接口 `bool isPreFrameSysVVarArgFunction(llvm::Function &function, const NativeStackAddressAnalysis &addresses)` 于 `include/notdec-bin2llvm/passes/vararg/NativeVarArgRewrite.h`）：将 `addresses.addressForPointer` / `addresses.addressForIntegerValue` 中 `Kind == EntryStackPointer && Offset < 0` 映射为 `{nullptr, address->Offset}`（`NativeFrame` 映射为 `{address->Base, address->Offset}`）。
   - 复用同一套 SysV 变参模式检测（分离 `i32` `(gp_offset, fp_offset)`、Clang 22 打包 `i64` `(gp_offset | fp_offset<<32)`、GCC 纯整型三元组 `gp_offset + overflow_arg_area(EntrySP+8*m, m>=1) + reg_save_area(local_save_area)` + GP/XMM 保存区 + AL 测试），同时保留保守兜底信号（`isVarArg()`、`!notdec.vararg`、`llvm.va_start`、`hasAlTest && hasXmmSaveArea`、`hasVaListPair && (hasSaveArea || hasAlTest)`），保证 pre-frame 检测集合严格覆盖既有 `NativeVarArgRewrite` 与旧 `isPreFrameVarArg` 的并集。
   - `NativeStackPadSlot.cpp` 删除重复手写的 `isPreFrameVarArg`，统一调用 `isPreFrameSysVVarArgFunction(function, addresses)`。

2. **支柱 2 — 补齐 `computeCalleeStackInfo` 精确上界证明（`NativeStackPadSlot.cpp`）**：
   - 在 `CalleeStackInfo` 增加 `bool ExactUpperBound = false;`；仅对内部函数且同时满足以下全部条件时为 `true`：
     - `Known && !Variadic && !Escaped && !Incomplete`；
     - **尾调用完备性**：在 `computeCalleeStackInfo` 遍历 `CallInst`（跳过 `isLifterHelper(*call)`）：
       - 间接尾调用（`callee == nullptr`）→ `info.Incomplete = true`；
       - 外部尾调用（`callee->isDeclaration()`）→ 若外部原型已知且非变参且固定栈字节数 `extD` 可得且 `sp` 为 `EntryStackPointer` 且 `sp->Offset >= 0`，则将 `extent = std::max(extent, extD + static_cast<uint64_t>(sp->Offset))`（需传入 `options` 查 `lookupPadExternalPrototype`）；否则（未知外部、变参、或 `sp` 不可解析/负偏移）→ `info.Incomplete = true`；
       - 自递归尾调用（`callee == &function`）→ 若 `!sp || sp->Kind != EntryStackPointer || sp->Offset != 0` → `info.Incomplete = true`；
       - 尾调用不动点传播（`runNativeStackPadSlotPhase:6545-6593`）：若 `MaxPropagationRounds` 结束后仍有 `changed`，对尾调用链上未收敛函数保守置 `info.Incomplete = true`；传播 `ExactUpperBound` 时任一尾调用目标 `!callee.ExactUpperBound` 亦清除 `info.ExactUpperBound`。
     - **整型 `EntryStackPointer >= stackShift` 逃逸检查**：遍历函数内 `StoreInst`，若其值操作数（剥离 `CastInst`）经 `addresses.addressForIntegerValue` 解析为 `EntryStackPointer` 且 `Offset >= stackShift`，且存储目标不是 `@RSP` 或 `@RBP` 寄存器全局（排除正常尾声 `add rsp, N` 与已单独追踪的帧指针），则置 `info.Escaped = true`；同时检查任意非 helper `CallBase` 实参若解析为 `EntryStackPointer >= stackShift` 亦置 `info.Escaped = true`。
     - **动态/下标 `@RSP` 读检查**：遍历函数内 `LoadInst`，若 `addresses.addressForPointer(load->getPointerOperand())` 为空，且沿指针的 `IntToPtrInst`/算术/cast/PHI/select 向上有界追溯（上限 32 节点）触及对 `@RSP` 的 `LoadInst`，则置 `info.Incomplete = true`（拦截 `[rsp + rcx*8 + 16]` 等下标栈参读）。

3. **支柱 3 — 已证精确上界内部 callee 安全解除 `padStoreCarriesLiveValue`（`NativeStackPadSlot.cpp`）**：
   - 在 `identifyCallsitePads()`（L2766-2783）：继续严格保留 `hasPushAbovePadInOutgoingRun(*call, *pad)`、`!outgoingEscaped`、`!defs.Unresolved`、`allPush` 及后续 `applyPairFixpoint()` 无活读者校验；仅当 `!info.ExactUpperBound` 时才调用 `padStoreCarriesLiveValue(store)`（对已证 `info.ExactUpperBound == true` 的内部非变参 callee 豁免 `padStoreCarriesLiveValue`）。
   - 在 `knownDHitAllowsPadStore()`（L4157-4187）：同样当 `forwardCall` 指向内部 callee 且 `CalleeInfo` 中 `ExactUpperBound == true` 时豁免 `padStoreCarriesLiveValue(&store)`（仍保留 `hasPushAbovePadInOutgoingRun` 护栏）；外部/未知/未证精确上界调用点保持原护栏不变。
   - **明确不做**：未知 `D` 变参调用点（如 `av_log`）的顶槽 clobber 对齐 `push` 不在本工单范围内，留作后续单独立项。

#### 3. 允许修改白名单与验收规格

- **允许修改白名单**：
  - `include/notdec-bin2llvm/passes/vararg/NativeVarArgRewrite.h`
  - `lib/passes/vararg/NativeVarArgRewrite.cpp`
  - `lib/passes/stack/NativeStackPadSlot.cpp`
  - `tests/native_stack_pad_slot_test.cpp`
  - `tests/native_vararg_rewrite_test.cpp`（如存在，补充 pre/post-frame 一致性测试）
- **正/负例单测规格**：
  - 正例：内部非变参精确上界 `D=8` callee，调用点用活入口 `Abi.Inputs`（如 `R9`）或 `MayExternalClobber`（如 `R11`/`R8`）或局部计算值做 16B 对齐 `push`（且上方无其他传出 push、传出区不逃逸、调用后无活读）→ 识别并改写为 pad push；
  - 负例 1（GCC 纯整型三元组内部变参 callee，无 `fp_offset`/无 XMM/无 AL 测试，`hostid::FUN_2890` 形态）→ pre-frame 统一变参检测器判 `Variadic = true`，`ExactUpperBound = false`，**绝不**误删真实传出栈实参；
  - 负例 2（Clang 22 打包 `i64` `(gp_offset | fp_offset<<32)` 变参 callee）→ pre-frame 检测器判 `Variadic = true`，**绝不**误删；
  - 负例 3（内部 callee 含间接尾调用、或未知外部尾调用、或 `sp->Offset != 0` 自递归尾调用）→ `Incomplete = true`，`ExactUpperBound = false`，保持保守拒绝；
  - 负例 4（内部 callee 将 `EntrySP + 8` 作为 `i64` 存入本地槽或非 SP/RBP 寄存器）→ `Escaped = true`，`ExactUpperBound = false`，保持保守拒绝；
  - 负例 5（内部 callee 含下标栈读 `[rsp + rcx*8 + 16]`）→ `Incomplete = true`，`ExactUpperBound = false`，保持保守拒绝；
  - 负例 6（`hasPushAbovePadInOutgoingRun` 夹在实参之间的 pad）→ 即使 `ExactUpperBound == true` 仍拒绝。
- **真实样本抽检**：
  - `wolfssl`（`000-instcombine-after.bc` + `--start-stage stack-frame-rewrite`）：`wolfSSL_accept` 65 reads 显著下降，verify PASS；
  - `memcached`（`000-instcombine-after.bc` + `--start-stage stack-frame-rewrite`）：`R9=2` 消除，verify PASS；
  - `ffmpeg-libavcodec`（`000-instcombine-after.bc` + `--start-stage stack-frame-rewrite`）：`FUN_21e7a0` / `FUN_215fa0` 簇显著下降，verify PASS；
  - `gcc13` `O2/hostid`（经典回归防线）：verify PASS 且不误删 `FUN_2890` 变参栈实参！

#### 4. 决策项 2 实施、两轮独立复审与验收结果

- **一轮与二轮独立只读复审收口**：
  - 一轮复审捕获 B1/B2（反向动态读检查负基址与负常量覆写、32 节点 BFS 截断与环路误返安全）、B3（跳过 volatile/atomic load 与跨 `stackShift` 宽 load）、B4（整型逃逸漏 PHI/Select/ReturnInst/partial_write/原子指令）与 M1–M4（pre-frame `overflow_arg_area` 缺同块临时寄存器转发、`RelativeStackPointer` 未标 `Incomplete`、无 `TypedParams` 外部尾调用原型直接给 0、非精确 callee live-value 护栏回归覆盖）及 Minor 2/4/6；
  - 彻底重构为**保守前向 `@RSP` 污点传播**（`hasUnresolvedStackDerivedMemoryAccess`，512 节点上限保守返回 `true`，彻底移除负基址豁免；二轮收口补充对地址宽度未解析/相对污点值在 Store/Return/Atomic/CallBase 消费处标 `Incomplete`）与**前向 `EntrySP >= stackShift` 整型逃逸传播**（`integerEntryStackPointerEscapes`，二轮收口穿透 `BinaryOperator` 并移除 `@RBP` 豁免、仅豁免 `@RSP`），并统一 `checkedOffsetAdd`/`checkedOffsetSub` 与 `registerGlobalName`。
- **单测与真实样本验收**：
  - 6 套核心单测（`native_stack_pad_slot_test`、`native_register_vararg_test`、`native_register_localssa_test`、`native_register_demand_test`、`native_register_interface_test`、`native_register_stack_test`）全部通过；
  - `wolfssl`（`000-instcombine-after.bc`，`--start-stage stack-frame-rewrite`）：verify PASS，`reads: 117 → 27`（`-76.9%`，`wolfSSL_accept: 65 → 0`）；
  - `memcached`（同上）：verify PASS，`reads: 4 → 2`（`main` `R9: 2 → 0`）；
  - `gcc13/O2/hostid`（同上）：verify PASS，`reads: 0 → 0`；
  - `ffmpeg-libavcodec` 单 `stack-frame-rewrite` stage + `NOTDEC_TRACE_PAD=FUN_21e7a0`：`FUN_215fa0` 的 `pad-carries-live-value=0`，verify PASS。

---

## 5. `a64b349`（决策项 1 → 3 → 2 全部合流后）全量 `bench2-large` 18 件验收结果

- **合流提交顺序**（全部线性快进，无 merge commit；6 个 worktree 全部归还 `FREE`，`worktrees/messages.md` 已清空）：
  1. `b29e8c0` `feat(register): initialize root function primary scalar float ABI returns`（决策项 1，合流前全量 `clang22` 428 `sem-equiv` 0 `EQ→NEQ`）
  2. `8148d76` `feat(register): block cross-gap spilled FloatLocal values in non-sound mode`（决策项 3，合流前全量 `clang22` 428 `sem-equiv` 0 `EQ→NEQ`）
  3. `a64b349` `feat(stack,vararg): unify pre-frame SysV vararg detection and prove exact stack arg upper bound`（决策项 2 方案 A）
- **运行配置**：`/tmp/notdec-native-llvm-a64b349`，`HEAVY_MEMORY_MAX=12G HEAVY_MEMORY_HIGH=10G /sn640/run-heavy.sh`，`--all --start-stage stack-frame-rewrite --jobs 1 --timeout 900`，`run_id=20261229-a64b349-bench2large-all18`，耗时 `1167.04s`（19m27s），已更新 `runs/latest-bench2large` 与 `PROGRESS.md`。
- **汇总指标**：
  - **`18/18 verify_ok`**、0-read **`5/18`**、**0 例回归**；
  - 总残留读：**`960 → 682`（`-278` / `-29.0%`）**（较 `8c9272c` `1,176` 累计降 `-42.0%`，较 `89d90d7` `2,274` 累计降 `-70.0%`）；
  - `unobserved`: `6`（不变）、`unknown`: `3`（仅 `python :: FUN_39d530`）。
- **逐件变化（有变化项）**：
  - `wolfssl`：`117 → 27`（`-90` / `-76.9%`，`wolfSSL_accept` `65 → 0`）；
  - `ffmpeg-libavcodec`：`279 → 203`（`-76` / `-27.2%`）；
  - `vim`：`170 → 107`（`-63` / `-37.1%`）；
  - `ffmpeg-libavfilter`：`166 → 137`（`-29` / `-17.5%`）；
  - `python`：`30 → 18`（`-12` / `-40.0%`）；
  - `ffmpeg-libswresample`：`8 → 2`（`-6` / `-75.0%`）；
  - `memcached`：`4 → 2`（`-2` / `-50.0%`，`R9: 2 → 0`）；
  - `ffmpeg-libavutil`：`37 → 37`（零新增读，恢复 24 个真实 `float`/`double` 根函数签名）。
- **留待后续单独立项**：未知 `D` 变参调用点（如 `av_log`）的顶槽 clobber 对齐 `push` 识别。
