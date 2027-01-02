# 双轨路线 Round 8 规划与执行日志：间接调用 `stack_arg_bytes` Phase 1 消费、DRAP 对齐帧传出栈实参修复、共享底座收口、FFmpeg 原型沉淀与严格 Soundness 增量精化

## 原始 Prompt

> 继续按静态确定分析与 Agent 语义交互协同的定位，以及当前静态/Agent 硬分工，推进架构重构与 AGENT 交互式 lifting 两条线。当前 main 65ee50d：Round 7 已完成——bench2-large 纯静态 591→548（vim 40→38；18/18 FS_OFFSET=0）；18 件 Agent 闭环在严格 soundness 门禁下总读 591→220（-371 / -62.8%），18/18 verify、13/13 unmatched=0、soundness_warnings=0；libavcodec 190→78（-22）、libswscale 30→12（-18）、libavutil 14→11（-3）、vim 21→19（-2）；全量 clang22 428 通过且与已过全量 Alive2 的 3748546 基线逐函数严格 α-等价 428/428（0 EQ→NEQ）。上一轮新增 sound preserves 与 4 条反伪造护栏（preserves_forbidden_register / preserves_conflicts_with_returns / preserves_standard_c_library / function_preserves_internal_defined_suspect），Bench 侧 preserves schema 校验与 --strict-soundness 已上线。
>
> 重要原则（本轮及后续每轮都要强调并遵循）：能交给 Agent 理解语义而合法消除的寄存器，交由 Agent 语义交互（--semantic-hints 的 callsites/functions/prototypes/preserves 等）处理；不要为了压读数在静态分析里堆叠脆弱启发式，或强行用静态分析解决本应由语义判断的寄存器。静态侧只做确定性、可证明的机械模式与全程序传播，并保持 --strict-soundness 与反伪造红线。
>
> 下一轮请继续（按上一轮留下的切口，顺序可自行调整）：
> - 线 A：排查 ffmpeg-libavcodec 残余中属确定性静态模式的机械簇（如 FUN_83e340 等高扇出函数的 callee-saved/寄存器切片、ZMM0 高 32 位 lane 提取与残余 @RSP 边界），并继续把零散跨 pass 栈/寄存器辅助沉淀至 NativeFrameUtils；
> - 线 B：将 avpriv_float_dsp_alloc 等高复用 FFmpeg 内部原型沉淀回 prototypes/ffmpeg.json；并在 --strict-soundness 门禁下评估/推进对 ffmpeg-libavfilter（32 读）与 wolfssl（26 读，含手写汇编密码原语）的 preserves + --refine 精化。
>
> 要求：先读清现状与最新日志；改动走独立 worktree、独立复审、线性合流；Reviewer 只规划/复审/验收，具体执行交 dsh；构建默认 -j2、显式最多 -j4、同时最多 2 个 build，重任务用 /sn640/run-heavy.sh；需要语义护栏时单独跑全量 clang22 428 sem-equiv；文档只用现行架构口径，不用“第几代”编号，不提及已放弃设计。不要中途停下问是否继续，完成或被真正阻塞时汇总。

---

## 1. 现状核查与静态/Agent 硬分工归属判定

基线提交：`65ee50d`（`bench2-large` 18 件纯静态 `591 → 548`；18 件 100% Sound Agent 闭环总读 `591 → 220`、`18/18 verify OK`、`13/13 unmatched=0`、`13/13 soundness_warnings=0`、`18/18 FS_OFFSET=0`；全量 `clang22` 428 `sem-equiv` 428/428 严格 alpha 等价、`0` 回归）。

### 1.1 `ffmpeg-libavcodec`、`ffmpeg-libavfilter` 与 `wolfssl` 残余逐簇归因

严格按 `AGENTS.md` 硬分工核查，结论如下：

1. **`ffmpeg-libavfilter` 11 处间接调用（12 读）根因 — 静态语义提示传播缺口（归线 A，Cut A1）**：
   - `FUN_232730`、`FUN_10b114`、`FUN_1131a9`、`FUN_125cde`、`FUN_2188a0`、`FUN_23ad60`、`FUN_33a1a0`、`FUN_354220`、`FUN_3af970`、`FUN_41cc30`、`FUN_11f207` 共 11 处间接调用点 `call *8(%rax)`，Agent 在既有 `semantic-hints.json` 中均已正确给出 `"stack_arg_bytes": 8`（调用前 `push %rdx/%rsi` 为对齐补位，`push <arg7>` 为唯一栈实参，调用后 `pop %rcx; pop %rsi`）；
   - 在 `stack-frame-rewrite` 中，因错误返回路径上存在未提示的第二个间接调用 `call *24(%rax)`，`NativeStackPadSlot::isRegisterDeadAfter` 保守保留了 `pop %rsi` 与对应 `push %rdx/%rsi`；
   - 进入 Phase 1 后，**`NativeLocalRegisterSSA.cpp:2886-2925` 完全未消费 `callsites[].stack_arg_bytes`**，`inferIndirectCallInputs` 仍将位于 `[SP+8]`（`StackOffset=16`）的补位槽纳入间接调用栈实参，强行把 `av_bprintf` 后的 `%RDX.clobber_read`/`%RSI.clobber_read` 拉入调用点参数列表；
   - **Sound 修复（Cut A1）**：在 `NativeLocalRegisterSSA.cpp` 中，当间接调用点匹配到携带 `StackArgBytes`（且未写显式 `Params` 整表覆盖、且为 8 字节倍数）的 `NativeCallsiteHint` 时，将 `inferIndirectCallInputs` 推断出的栈输入槽（`Kind == NativeRegisterCallInputSlotKind::Stack`）严格裁剪至调用方相对偏移 `[slotOffset - shift, slotOffset - shift + slotBytes) ⊆ [0, *hint->StackArgBytes)`（尾调用 `shift = 0`，普通调用 `shift = Abi.StackShift`，含溢出/下溢防护）。此规则不猜测任何未知语义，仅让 Phase 1 严格遵守已声明的 `stack_arg_bytes` 契约。

2. **DRAP AVX 对齐帧调用者传出栈实参丢失 — 确定性编译器模式（归线 A，Cut A2）**：
   - `ffmpeg-libavcodec` 残余 10 处 `@RSP` 读拆解：
     - `FUN_1c4ac0`、`FUN_5860b0`、`FUN_59a3a0`（3 读）：直接调用者 `FUN_1c4da0`、`FUN_586840`、`FUN_59dc40` 全部是 DRAP AVX 对齐帧（`and $-32, %rsp`，仅含 `%notdec_stack.aligned` alloca 而无 `notdec_stack.native`）；
     - `FUN_48d250`、`FUN_48f630`、`FUN_48fc20`（3 读）：尾调用覆写栈槽与 `tail call` 之间存在非帧 RAM 读，Round 7 已证属诚实保守保留；
     - `FUN_9ec47d`、`FUN_9ec592`、`FUN_9ecdce`、`FUN_9ece2a`（4 读）：手写 VP9/H264 汇编直接读写调用者帧上偏移 `+12` 的非 ABI 缓冲区，属诚实保守保留。
   - `wolfssl` 在 `65ee50d` 上直接重跑既有 hints 已由 `26 → 17` 读（`-9` 读，`@RSP: 18 → 9`），剩余 9 处 `@RSP` 中 `FUN_5f550` 同样源于 DRAP 对齐帧调用者 `wc_AesGcmInit`（仅含 `%notdec_stack.aligned`）；
   - **根因**：`NativeStackFrame.cpp` 在局部化 `notdec_stack.aligned` 后未记录对齐帧调用点的 SP 偏移，且 Phase 1–3（`NativeLocalRegisterSSA.cpp`、`RegisterModel.cpp::nativeFrameOrigin`、`NativeQuickPreScanAndEvidence.cpp`、`RegisterDemandFrame.cpp`、`RegisterInterfaceCallRewrite.cpp`、`RegisterInterfaceBodyRewrite.cpp`）均只认 `notdec_stack.native`（`includeAligned = false`），导致对齐帧调用者的全部传出栈实参在 `refineInternalStackParams()` 中判定不可读，整条内部栈形参前缀被裁光；
   - **Sound 修复（Cut A2）**：
     - 严禁把 `notdec_stack.aligned` 伪装成 `EntrySP - size`（因 `and $-32, %rsp` 相对入口 SP 存在动态对齐余数）；
     - 在 `NativeStackFrame.cpp` 确认 `alignedEligible && alignedRewritten > 0` 时，利用已精确求出的 `addresses.stackPointerBefore(*call)`，仅当 `Kind == RelativeStackPointer && Base == alignedBaseValue` 且 `frameOffset = Offset - *alignedLow` 落在 `[0, alignedSize)` 内时，在调用指令上写入 `!notdec.callsite_sp_offset = !{i64 frameOffset, !"aligned"}`（`RegisterInterfaceCleanup.cpp` 既有清理逻辑自动移除）；
     - 在 `NativeFrameUtils` 提供 `readNativeCallsiteSpInfo(const CallBase &)`（区分普通 1 元组 `native` 与 2 元组 `"aligned"`），在 `RegisterModel` 提供 `alignedFrameOrigin(Function &)`；
     - `NativeLocalRegisterSSA::captureCallsiteStackPointerOffsets` 保留既有对齐帧 `!notdec.callsite_sp_offset` 且不把该调用放入 `dynamicSpCallsites`；
     - `NativeQuickPreScanAndEvidence`、`RegisterDemandFrame`、`RegisterInterfaceCallRewrite`、`RegisterInterfaceBodyRewrite` 按 `spInfo->Aligned` 精确选择目标帧 alloca（`aligned` 或 `native`），并在 `findStackStoreBefore`/`canLoadStackSlotFromFrameBefore`/帧读取中强制比对 `address->Base == targetFrame`，彻底杜绝 `native`/`aligned` 双帧共存时的跨帧混叠。

3. **明确归 Agent 语义交互负责（严禁写静态启发式硬压）**：
   - **`ffmpeg-libavcodec::FUN_83e340` → `FUN_83d530`（8 读）**：stripped 反汇编与 IR 核证 `FUN_83e340` 入口仅使用 `RDI`、`RSI`；`bb_83e990` 从 `.rodata` 常量表 `0xd486a0` 加载索引并做 `cmp $4; ja bb_83eaca` 跳转，`default` 不可达边绕过 `switch` 落入 `bb_83eaca` PHI 引入未定值 `RCX`/`RDX`，经调用图反灌至 `FUN_83d530` 间接尾调用产生 8 条读。证明 `.rodata` 表值域 `<= 4` 属程序语义判断，交由 Agent 通过 `functions[]` 声明 `FUN_83e340` 签名（`params: ["RDI", {"register":"RSI","width":32}], returns: []`）处理；
   - **`ffmpeg-libavcodec::FUN_10e930`（`ZMM0@32` 1 读）**：`powf` 返回 32 位 `float` 后 `movaps %xmm0,%xmm1; maxss; minss` 保留 `xmm1[32:64]`，唯一消费者为 `bb_10f54d` 未提示的间接调用 `%480`，静态推断保守将其型为 `double`（64 位）；不透明间接调用参数宽度属典型 Agent 语义职责；
   - **`wolfssl::wc_Des3Free`（`RAX` 1 读）**：stripped 反汇编证实 `if (!rdi) return; zero_memory(rdi+0x190, 24); return;` 为 `void` 导出 API（`abi_return_root`），交由 Agent 声明 `returns: []`；
   - **`wolfssl::FUN_18a1e0`（6 读：`RDI`x4, `RSI`x1, `RDX`x1）**：反汇编证实为动态 VLA 帧中调用 7 参内部函数 `FUN_99a40`（`D = 8`）的 `push <pad>; push $0; call FUN_99a40; pop; ... pop`（因 `FUN_99a40` 含 `incomplete-stack-inputs`），可在 `--strict-soundness --refine` 中评估对应调用点 `stack_arg_bytes: 8` 及其他残余。

4. **共享底座收口（归线 A，Cut A3）**：
   - 将零散重复的寄存器全局与区间重叠辅助函数统一收口到 `NativeFrameUtils`：
     - `lib/passes/stack/NativeStackPadSlot.cpp`：`isRegisterGlobal` / `registerNameOf` / `overlapsRange` → `nativeRegisterGlobalFromPointer` / `nativeRegisterName` / `nativeByteRangesOverlap`；
     - `lib/passes/stack/NativeStackCanaryCleanup.cpp`（L1461 裸 `notdec.register` 判定）→ `nativeRegisterGlobalFromPointer`；
     - `lib/passes/register/NativeRegisterFinalCleanup.cpp`：`isRegisterGlobal` → `isNativeRegisterGlobal`；
     - `lib/passes/register/RegisterReadProvenance.cpp`：`isRegisterGlobal` → `nativeRegisterGlobalFromPointer`；
     - `lib/passes/stack/NativeStackFrame.cpp`：`registerName` → `nativeRegisterName`（随 Cut A2 一并收口，避免波次 1/2 文件冲突）。

---

## 2. 执行波次规划（严格零文件交集、独立 worktree + 只读复审 + 线性快进合流）

- **波次 1（并行，零文件交集，最多 2 路 `-j2`）**：
  - **Cut A1**（`fix-indirect-callsite-stack-arg-bytes`）：`lib/passes/register/NativeLocalRegisterSSA.cpp` + `tests/native_register_interface_test.cpp`；
  - **Cut A3**（`refactor-consolidate-native-frame-utils`）：`lib/passes/stack/NativeStackPadSlot.cpp`、`lib/passes/stack/NativeStackCanaryCleanup.cpp`、`lib/passes/register/NativeRegisterFinalCleanup.cpp`、`lib/passes/register/RegisterReadProvenance.cpp`；
  - 独立只读 `dsh` 复审收口至 `0 Blocker / 0 Major`，`MERGE-LOCK` 线性快进合流。
- **波次 2（并行，零文件交集）**：
  - **Cut A2**（`fix-drap-aligned-frame-callsite-stack-args`）：`include/notdec-bin2llvm/passes/stack/NativeFrameUtils.h`、`lib/passes/stack/NativeFrameUtils.cpp`、`lib/passes/stack/NativeStackFrame.cpp`、`lib/passes/register/RegisterModel.{h,cpp}`、`lib/passes/register/NativeLocalRegisterSSA.cpp`、`lib/passes/register/NativeQuickPreScanAndEvidence.cpp`、`lib/passes/register/RegisterDemandFrame.cpp`、`lib/passes/register/RegisterInterfaceCallRewrite.cpp`、`lib/passes/register/RegisterInterfaceBodyRewrite.cpp` + `tests/native_register_stack_test.cpp`；
  - **Cut B1**（Bench 原型沉淀）：将 `avpriv_float_dsp_alloc` 等高复用 FFmpeg 内部原型沉淀回 `/sn640/NotDec-bin2llvm-Bench/prototypes/ffmpeg.json`，同步清理单二进制重复声明并用 `verify_agent_hints.py --soundness-only --strict-soundness` 全检 6 件 `ffmpeg-*`；
  - 独立只读 `dsh` 复审收口至 `0 Blocker / 0 Major`，`MERGE-LOCK` 线性快进合流。
- **波次 3（主仓重编 + 全量 `clang22` 428 `sem-equiv` 语义护栏 + 静态基线核查）**：
  - `/sn640/run-heavy.sh ninja -C build -j4 notdec-native-llvm ...`；
  - 全量 `clang22` 428 `sem-equiv` 复测并与 `7e9e788`/`3748546` 逐函数严格 alpha 等价校验（若有差异立即跑 Alive2 确保 `0 EQ→NEQ`）；
  - 复核 `ffmpeg-libavcodec` 与 `wolfssl` 纯静态基线（验证 DRAP 对齐帧调用者栈实参恢复）。
- **波次 4（线 B `--strict-soundness --refine` + 反汇编二次审计 + 汇总与文档收尾）**：
  - 在最新静态底座 + `--strict-soundness` 门禁下推进 `ffmpeg-libavfilter`、`wolfssl`、`ffmpeg-libavcodec` 增量精化与逐条 stripped `objdump -d` 二次审计；
  - 刷新 `agent_closure_summary.{md,tsv}`、更新 `Arch2.md` 与本日志并提交。
