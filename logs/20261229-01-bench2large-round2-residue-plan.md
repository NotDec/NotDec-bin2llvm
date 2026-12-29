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
