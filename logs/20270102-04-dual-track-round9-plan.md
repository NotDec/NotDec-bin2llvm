# 双轨路线 Round 9 规划与执行日志：返回专用 `functions[].signature`、编译器栈补位延迟弹栈与跨函数死值收口、残余高 32 位 callee-saved 死帧保存清理与严格 Soundness 精化

## 原始 Prompt

> 继续按静态确定分析与 Agent 语义交互协同的定位，以及当前静态/Agent 硬分工，推进架构重构与 AGENT 交互式 lifting 两条线。当前 main 5a8c139：Round 8 已完成——纯静态 ffmpeg-libavcodec 170→167、wolfssl 27→17；18 件 Agent 闭环总读 591→195（-67.0%），18/18 verify、13/13 unmatched=0、soundness_warnings=0、FS_OFFSET=0；libavfilter 138→21、libavcodec 190→74、wolfssl 26→16；全量 clang22 428 与 Alive2 复核 0 EQ→NEQ（4 件 stat 的 EQ=149 / NEQ=7 与基线逐项一致，并修复 GNU stat print_it 第 5 实参被误丢为 0 的语义缺陷）。上一轮 Cut A1 间接调用 stack_arg_bytes 全 Phase 约束、Cut A2 DRAP 对齐帧调用点栈实参传播、Cut A3 NativeFrameUtils 共享收口、Cut B1 avpriv_float_dsp_alloc 原型沉淀均已合流。
>
> 重要原则（本轮及后续每轮都要强调并遵循）：能交给 Agent 理解语义而合法消除的寄存器，交由 Agent 语义交互（--semantic-hints 的 callsites/functions/prototypes/preserves 等）处理；不要为了压读数在静态分析里堆叠脆弱启发式，或强行用静态分析解决本应由语义判断的寄存器。静态侧只做确定性、可证明的机械模式与全程序传播，并保持 --strict-soundness 与反伪造红线。
>
> 下一轮请继续（按上一轮留下的切口，顺序可自行调整）：
> - 线 B：支持仅覆盖 returns 而保留自动推断栈形参前缀的 functions[].signature（打通 wolfssl::wc_Des3Free → FUN_1582f0 / wolfSSL_DES_ede3_cbc_encrypt 多栈参 void 链）；
> - 线 A：在 NativeStackPadSlot / Phase 1 后确定性收口 wolfssl::FUN_18a1e0（pre-SSA 假活 pop %r8）与 libavfilter::FUN_604bc0（跨二次调用延迟清栈）类编译器栈补位模式；
> - 并继续基于当前残读分布选择下一处高收益的确定性静态模式或共享分析/规范化收口。
>
> 要求：先读清现状与最新日志；改动走独立 worktree、独立复审、线性合流；Reviewer 只规划/复审/验收，具体执行交 dsh；构建默认 -j2、显式最多 -j4、同时最多 2 个 build，重任务用 /sn640/run-heavy.sh；需要语义护栏时单独跑全量 clang22 428 sem-equiv；文档只用现行架构口径，不用“第几代”编号，不提及已放弃设计。不要中途停下问是否继续，完成或被真正阻塞时汇总。

---

## 1. 现状核查、根因定位与静态/Agent 硬分工判定

基线提交：`5a8c139`（`bench2-large` 18 件 Agent 闭环总读 `591 → 195`，`18/18 verify OK`、`13/13 unmatched=0`、`13/13 soundness_warnings=0`、`18/18 FS_OFFSET=0`、`unknown=0`；全量 `clang22` 428 语义护栏 0 回归）。

### 1.1 三个高收益、100% Sound 的确定性切口

1. **Cut B1（线 B Schema 与传播）：支持部分覆盖的 `functions[].signature`（`params` 与 `returns` 各自可选）**
   - **根因**：`NativeSignaturePin`（`include/notdec-bin2llvm/abi/NativeExternalPrototype.h:22`）当前用裸 `std::vector<NativeRegisterSlotSpec>` 存 `Params` 和 `Returns`。当用户写 `{"name": "FUN_1582f0", "signature": {"returns": []}}` 省略 `"params"` 时：
     - `NativePipelineSpec.cpp:995` 把缺省 `"params"` 静默当成空数组 `[]`；
     - `NativeRegisterInterfaceRewrite.cpp:184` 的 `applyForcedAbiAndPinnedShapes()` 无条件清空并覆写 `pinned.Params`，将自动推断的寄存器形参与 `appendInternalStackParams` 产出的栈形参前缀（如 `wolfssl::FUN_1582f0` / `wolfSSL_DES_ede3_cbc_encrypt` 的 `%"stack+8.arg"`、`%"stack+16.arg"`）一并抹光；
     - `RegisterDemandPropagation.cpp:1595`、`2201`、`2556`、`2929`、`2934`、`2966`、`3004`、`RegisterDemandFrame.cpp:812`、`RegisterDemandExitSources.cpp:1920` 以 `Options.PinnedSignatures.count(name)` 一刀切替代了“参数已钉死”与“返回已钉死”的区分；同时 `processCallOut` 未对已钉死 `Returns` 的 callee 拦截超出 `*pin.Returns` 的 `writeBits`，导致对 `returns: []`（`void`）callee 的误观察反灌回其 `LiveOut`。
   - **Sound 规格**：
     - 将 `NativeSignaturePin::Params` 与 `Returns` 改为 `std::optional<std::vector<NativeRegisterSlotSpec>>`；
     - JSON 解析（`NativePipelineSpec.cpp:988`）：按 `SignatureObject->get("params") != nullptr` / `get("returns") != nullptr` 独立解析；拒绝两者均缺省的空 `"signature": {}`；序列化（`formatPipelineConfig`）仅输出有值字段；
     - 校验与 `preserves` 冲突检查（`NativePipeline.cpp:334, 439, 462, 511`；`NativeLocalRegisterSSA.cpp:1994`）：仅对 `has_value()` 侧执行；
     - Phase 2（`RegisterDemandPropagation.cpp` / `RegisterDemandFrame.cpp` / `RegisterDemandExitSources.cpp`）：
       - `initializeObservations()`：若 `!pin.Returns.has_value()` 且无内部 caller，仍调用 `initializeAbiReturnLive(function)`；`initializePinnedSignature()` 仅对有值侧初始化 `LiveOut` / `EntryDemanded`；
       - `addLiveOut` / `RegisterDemandFrame::isProvenCalleeSavedFrameStore` / `processCallOut` 护栏区分 `hasPinnedReturns`；`addEntryDemanded` / `shouldContainConditionalNonAbiEntry` 区分 `hasPinnedParams`；
       - `processCallOut` 中若内部 callee 具有 `pin.Returns.has_value()`，将可注入 `callee` 的 `LiveOut` 严格限制在 `writeBits & pinnedReturnMask` 内，超出位落 `BoundaryRead[caller]`，确保 `returns: []` 阻断 `LiveOut` 污染；
     - Phase 3（`NativeRegisterInterfaceRewrite.cpp:179`）：`applyForcedAbiAndPinnedShapes()` 仅在 `Params.has_value()` 时覆写 `pinned.Params`（缺省时完整保留自动推断的寄存器形参与栈形参前缀，随后由 `refineInternalStackParams()` 正常精化），仅在 `Returns.has_value()` 时覆写 `pinned.Returns`。

2. **Cut A1（线 A `NativeStackPadSlot`）：跨二次调用延迟清栈 + 跨函数 `NoReadBeforeOverwrite` 死寄存器判定**
   - **根因 1（`ffmpeg-libavfilter::FUN_604bc0::bb_615073`，1 读 `R10`）**：
     - stripped 反汇编 `0x6150a6..0x6150d3`：`push %r10; ...; push $0; call FUN_50c5c0 (D=8); ...; call FUN_510650 (D=0); ...; pop %r11; pop %rbx; jmp bb_605e50`（GCC `-fdefer-pop` 跨 0 栈参二次调用延迟清栈，且 `%rbx` 在 `bb_605e50` 两条后继路径 `bb_605e6a` 与 `bb_605f19` 上均被本地全宽覆写）。
     - `NOTDEC_TRACE_PAD=FUN_604bc0` 证实：`FUN_604bc0` 有动态 VLA（`no-sp`），进入 `identifyClobberedCallsitePads()`；其中 `verifyReclaim`（L3706）已支持跨最多 3 个 `isZeroStackArgCall(*otherCall)`，但 `collectClobberedPopsForCall`（L5304）遇任何非 helper 调用立即 `return`，导致 callee-saved `pop %rbx` 无法进入 `TrustedReclaimLoads`（而被 `isDeadPadReclaim` L3857 拒绝）；且 `identifyClobberedCallsitePads`（L5353）未对静态已证 `ExactUpperBound && Bytes % 16 == 8` 的内部 callee 收集回收 pop。
   - **根因 2（`wolfssl::FUN_18a1e0`，6 读 `RSI`x1/`RDI`x4/`RDX`x1）**：
     - 全部 6 条读均来自动态 VLA 帧中对 7 参内部函数 `FUN_99a40`（`D=8`，因尾调 VLA 函数 `FUN_98760` 被标 `incomplete-stack-inputs`）的 6 处对齐补位 `push`/`pop` 耦合簇；
     - 在 `bb_18b4fa`（`push %rsi; push $0; call FUN_99a40; pop %rdi; pop %r8`）中，`pop %r8` 之后全部可达路径要么本地全宽覆写 `@R8`（`bb_18b8ee`/`bb_18a7c2`/`bb_18b66f`/`bb_18b6c9`）、要么经 `FUN_996b0`（全路径覆写 `@R8`）、要么经 `sp_clear`（调 `memset@plt`，不读 `@R8`）/`sp_copy`（调 `memcpy@plt`，不读 `@R8`）后直达 `ret`/覆写；
     - 但 `isRegisterDeadAfter`（L4131）仅靠 `isLeafInternalWithoutRegisterRead` 穿透严格无非 helper 调用的叶函数，对调用 `memset`/`memcpy` 的 `sp_clear`/`sp_copy` 报错返回 `false`，且因其有早期 `if (!rdi) return;` 路径而无法满足 `MustOverwriteBeforeRead`。
   - **Sound 规格（仅改 `lib/passes/stack/NativeStackPadSlot.cpp` + `tests/native_stack_pad_slot_test.cpp`）**：
     - `collectClobberedPopsForCall`（L5304）：当 `!pending && currentDelta == 0 && crossedZeroArgCalls < 3 && !otherCall->isTailCall() && isZeroStackArgCall(*otherCall)` 时递增计数并继续前向扫描（同时拦截跨调用前对 `[currentDelta, ...)` 槽位的非 pop 栈读，防止偷读传出槽）；在 `identifyClobberedCallsitePads`（L5353）中对 `CalleeInfo` 满足 `ExactUpperBound && Bytes % 16 == 8` 的内部直接调用同样调用 `collectClobberedPopsForCall`；
     - `computeCalleeClobberInfo`：新增单调有界跨函数位掩码 `NoReadBeforeOverwrite`（与 `MustOverwriteBeforeRead` 共用 `mustOverwriteRegisterBit` 寄存器集合），通过不动点迭代证明从函数入口出发所有路径在局部全宽覆写/`externalCallClobbersWithoutReading`/`MustOverwriteBeforeRead` 之前（或抵达 `ret` 之前）绝不读该寄存器，遇读、间接调用、inline asm、未知/可能读该寄存器的外部调用、未收敛 SCC 或块/指令预算超限均 fail-closed 置 `0`；
     - `isRegisterDeadAfter`（L4131，仅 `!RequireLocalOverwriteOnly`）：对内部非声明调用，若 `(found->second.NoReadBeforeOverwrite & mustBit) != 0` 则 `continue;` 继续验证调用返回后的后续死亡性（绝不把 `NoReadBeforeOverwrite` 当作路径终止，也不触碰 `RequireLocalOverwriteOnly` 的 callee-saved 路径）。

3. **Cut A2（线 A 高收益残读共性根因 — `RegisterInterfaceCleanup.cpp`）：`eraseDeadNativeFrameSaves` 识别由 `!notdec.register.params` 标注的 preserved callee-saved `Argument*` 切片重组叶节点**
   - **根因**：全量扫描 18 件 `bench2-large` 残读分布，发现横跨 4 个二进制共 **10 条完全同源的高 32 位 callee-saved `gap_read`**（`ffmpeg-libavcodec`: 5、`ffmpeg-libavfilter`: 3、`ffmpeg-libavformat`: 1、`vim`: 1，例如 `FUN_28f9c0`/`FUN_553900`/`FUN_557c20` 的 `%RBX.entry.gap_read = call i32 @notdec.partial_read.i64.i32(ptr nonnull @RBX, i64 32)`）。
   - 核查 IR 证实：这些函数对某个已证 preserved callee-saved 寄存器（如 `RBX`/`R15`/`R12`/`R13`/`RBP`）将低 32 位提升成了函数参数 `i32 %RBX.arg`（在 `!notdec.register.params` 中记为 `RBX[0:32]`），Phase 3 重写序言 64 位保存槽时生成 `store i64 (or disjoint (shl (zext %RBX.entry.gap_read), 32), (zext %RBX.arg)), ptr %notdec_stack.native.ptr5`；该保存槽在函数内 **0 读者** 且不在 `escapedPtrOffsets` 内，但 `RegisterInterfaceCleanup.cpp:465` 的 `matchLeaf` 仅识别 `LoadInst` 与 `notdec.partial_read`，未识别 `!notdec.register.params` 对应的 `llvm::Argument*`，导致 `provePreservedCalleeSavedSaveGlobal` 返回 `nullptr`，死序言保存 store 与高 32 位 `gap_read` 整条残留在最终 IR 中。
   - **Sound 规格（仅改 `lib/passes/register/RegisterInterfaceCleanup.cpp` + `tests/native_register_stack_test.cpp`）**：
     - 在 `eraseDeadNativeFrameSaves` 中解析函数级 `!notdec.register.params` 元数据（仅接受寄存器槽且 `argIndex < arg_size()`、类型位宽与槽宽精确匹配）；
     - 扩展 `matchLeaf` 识别上述 `Argument*` 叶节点并校验对应位区间完全落在 `*preserved` 掩码内；
     - **严防误删真实局部逃逸数组写（Sound 护栏）**：若某条被删候选 store 的 `provePreservedCalleeSavedSaveGlobal` 证明过程中用到了 `Argument*` 叶节点，必须同时满足：（a）store 写入宽度等于该寄存器全宽（`range.second * 8 == fullWidth`）；（b）同一次证明中至少同时包含一个同寄存器的 `LoadInst`/`notdec.partial_read` 叶节点（即确为 Phase 3 拆拼产生的序言全宽寄存器保存重组，绝不触碰单独把 `i32 %RBX.arg` 写入局部缓冲区的普通 C 写栈）。

---

## 2. 执行波次规划（零文件交集、最多 2 路 `-j2` 并发 build）

- **波次 1（并行 2 路，零文件交集）**：
  - **Cut B1**（`feat-partial-function-signature-pin`）：独立 worktree，交付 `dsh` 实现 → 独立只读 `dsh` 复审（0 Blocker / 0 Major）→ `MERGE-LOCK` 线性快进合流；
  - **Cut A1**（`fix-stack-pad-deferred-pop-and-noread-dead`）：独立 worktree，交付 `dsh` 实现 → 独立只读 `dsh` 复审（0 Blocker / 0 Major）→ `MERGE-LOCK` 线性快进合流。
- **波次 2（1 路）**：
  - **Cut A2**（`fix-dead-frame-save-arg-leaf`）：独立 worktree，交付 `dsh` 实现 → 独立只读 `dsh` 复审（0 Blocker / 0 Major）→ `MERGE-LOCK` 线性快进合流。
- **波次 3（主 worktree 重编 + 全量 `clang22` 428 语义护栏 + 纯静态回归验证）**：
  - `/sn640/run-heavy.sh ninja -C build -j4 notdec-native-llvm` + 核心单测；
  - 运行全量 `clang22` 428 `sem-equiv` 提升并与 `8484695` 逐函数 α-等价比对（如有差异跑 Alive2 确认 `0 EQ→NEQ`）；
  - 复核 `ffmpeg-libavfilter`、`ffmpeg-libavcodec`、`ffmpeg-libavformat`、`vim`、`wolfssl` 既有 hints 在新底座上的自然收益（验证 Cut A1 + Cut A2 静态降读）。
- **波次 4（线 B `--strict-soundness --refine` + stripped `objdump -d` 二次审计 + 文档与日志收尾）**：
  - 在 `wolfssl` 上利用 Cut B1（returns-only `signature`）+ Cut A1（`NoReadBeforeOverwrite`）打通 `wc_Des3Free → FUN_1582f0 / wolfSSL_DES_ede3_cbc_encrypt` 多栈参 void 链与 `FUN_18a1e0` 6 处 `FUN_99a40` 补位调用点；
  - 同步刷新 `ffmpeg-libavfilter`（验证 `FUN_604bc0` 纯静态收口与 3 处高 32 位死保存清零）、`ffmpeg-libavcodec`（5 处高 32 位死保存清零 + 视剩余候选推进增量精化）、`ffmpeg-libavformat`、`vim` 的闭环产物与 `agent_closure_summary.{md,tsv}`；
  - 全量核查 `verify=OK`、`unmatched_hints=0`、`soundness_warnings=0`、`FS_OFFSET=0`、`unknown=0`，更新 `Arch2.md`、`docs/skills/notdec-semantic-override/SKILL.md` 与本日志并提交。
