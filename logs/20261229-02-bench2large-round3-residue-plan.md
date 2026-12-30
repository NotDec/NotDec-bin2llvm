# Bench2-Large 第三轮残留寄存器读分诊、修复与架构评估计划

## 原始 Prompt

> 继续以减少 bench2-large 18 件大件寄存器残留、保持语义等价为主目标。当前基线（main 6747e74，a64b349）：bench2-large 18 件 verify 18/18、总残留读 682、0-read 5/18、unobserved 6、unknown 3（python）。剩余主要残留：libavcodec 203、libavfilter 137、vim 107、libavformat 91、libavutil 37、libswscale 34、wolfssl 27、python 18、tmux 17。
>
> 请先只读分诊当前最大簇，优先做简单、正交、收益大的根因修复；能修的先修并按流程完成独立复审、线性合流。架构、相位或口径问题写入 worktrees/messages.md 并给出推荐方案。上一轮遗留的“未知 D 变参调用点（如 av_log）的顶槽 clobber 对齐 push 识别”可单独立项评估，不与无关改动混做。

---

## 1. 基线全量只读分诊（`main 6747e74` / `a64b349`，总残留 682 reads）

按 SSA 命名形态与终结原因对全部 682 条残留读（精确匹配 682/682，0 误差）聚合如下：

| 形态类别 | 读数 | 占比 | 主要寄存器 / 样本 |
|---|---:|---:|---|
| `clobber_read`（`load` 237 + `pr@8` 57 + `pr@0` 39 + `pr@16` 24 + `pr@64` 8 + `pr@32` 4） | 369 | 54.1% | `RDX=132, RSI=49, R10=40, R8=30, R9=27, RDI=24, RCX=12, ZMM*=19` |
| `entry.gap_read`（`load` 146 + `pr@0` 36 + `pr@32` 19 + `pr@8` 16 + `pr@1/62/59` 18 + 其余 3） | 238 | 34.9% | `RAX=48, FS_OFFSET=27, R15=23, RBX=22, R13=21, RDX=23, R12=18, RBP=16, R10=12, R14=11` |
| `RSP` `load:entry` | 66 | 9.7% | `libavcodec=28, wolfssl=18, python=6, vim=6, libswscale=4, libavfilter=2, memcached=2` |
| 其余（`val` 4 + `range_summary_ssa` 3 + `ST0 ret_bits.gap_read` 2） | 9 | 1.3% | `libavcodec`, `libavfilter`, `libavutil`, `tmux` |

同时存在：
- `unobserved = 6`：`ffmpeg-libavfilter` (`FUN_6575a0` x2 `R9`, `FUN_9533e0` x1 `RAX`)、`tmux` (`FUN_674f0` x2 `RAX`)、`vim` (`FUN_26f2a0` x1 `RAX`)；
- `unknown = 3`：仅 `python :: FUN_39d530`（`poison_phi_incoming` x2 + `poison_terminator_value` x1）。

### 1.1 明确归类为纯 Bug 修复（正交、100% sound、不改 `Arch2.md` 阶段顺序）

1. **工单 1 — `fix-canary-ptrtoint-and-clash-loop`（预期消除 ~25/27 `FS_OFFSET` 读，并修复 `FUN_a80cd0` 真实语义误删 Bug）**：
   - **子根因 1a（真实语义 Bug）**：`lib/passes/stack/NativeStackCanaryCleanup.cpp:2487` `orphanCanaryStoreIsSafe` 未检查 `!functionCallsStackCheckFail(*function)`。当函数通过保存的栈基址寄存器（如 `libavcodec::FUN_a80cd0` 的 `mov r14, rsp; ...; mov rax, [r14+40]`）在尾声读取 canary 时，Phase 1 pre-SSA 清理阶段尚未把 `[r14+40]` 局部化到 `alloca`，`orphanCanaryStoreIsSafe` 误删序言 canary store，导致尾声 `__stack_chk_fail` 读未初始化栈内存！
   - **子根因 1b（6 件 `chk=True`，`FUN_9c4a00`..`FUN_a80cd0`）**：SSA 之后 `[r12/r14 + off]` 变成 `inttoptr(add(ptrtoint(gep %alloca, C1), C2))`，而 `stackAllocaPointer`/`loadIsSavedCanarySlot`/`findSavedCanaryStore`/`nativeFrameConstantOffset` 未解析 `inttoptr(nativeFrameIntegerConstantOffset)`，导致晚期 canary 清理未命中。
   - **子根因 1c（19 件 `-fstack-clash-protection` 大帧探测循环孤儿 canary store，`libavcodec` 11 件 + `libavformat` 8 件）**：全部 19 件 `__stack_chk_fail` 已删，仅剩循环退出后的序言 store `gep i8, ptr %ptrPhi, i64 constOff`。退出边条件 `icmp eq %stepInt, ptrtoint(%alloca)` 精确证明退出时 `%ptrPhi == %alloca + (-step)`，解析该固定编译器模式即可安全清理。
   - 白名单：`lib/passes/stack/NativeStackCanaryCleanup.cpp`、`tests/native_register_stack_test.cpp`。

2. **工单 2 — `fix-split-calleesaved-frame-store`（预期消除 ~19+ 分段 callee-saved `entry.gap_read`：`R15@32`/`RBX@32`/`R13@32`/`R12@32`/`RBP@32`/`R13@8`/`RBX@8`）**：
   - **根因**：Phase 2 `lib/passes/register/RegisterDemandFrame.cpp:807`（`computeProvenPreservedCalleeSavedGlobal`）与 Phase 3 `lib/passes/register/RegisterInterfaceCleanup.cpp:604`（`eraseDeadFrameSaves`）的 `matchLeaf` 均硬拒 `BitOffset != 0`。当已证保留的 callee-saved 寄存器被 `FunctionBuilder` 拆成 `[0:32)` 与 `[32:64)` 再 `or(shl(zext entry@32, 32), zext entry@0)` 存进逃逸帧序言保存槽时（如 `libavcodec::FUN_1f8ca0`），匹配失败导致全 64 位被拉入 `EntryDemanded`，进而产出假 `i32 %R15.arg` 与 `partial_read(@R15, 32)`。
   - 白名单：`lib/passes/register/RegisterDemandFrame.cpp`、`lib/passes/register/RegisterInterfaceCleanup.cpp`、`tests/native_register_demand_test.cpp`、`tests/native_register_interface_test.cpp`。

3. **工单 3 — `fix-or-const-may-use-entry-bit0`（预期消除 `ffmpeg-libavutil` 全部 18 条 `RDX` 读及其他二进制同型读）**：
   - **根因**：`lib/passes/register/NativeLocalSsaEffectSummary.cpp:1737-1745` 中，`And` 常量在 `maskNonZero(mask & c)` 时推送完整 `mask`（保留 bit 0 使 `RegisterSignatureSlots.cpp:814` 识别 `and %rdi, 0x600` 为 bit-0 起点 ABI 参数），但紧邻的 `Or` 常量却推送 `mask & (~c)`，把 `or %rdx, 0x2400000000000001`（`ffmpeg-libavutil` `FUN_21ac5` / `FUN_1dc81` 等 8 个函数）的 `RawMayUseEntryMask` 截成 `0xDBFFFFFFFFFFFFFE`（bit 0 = 0），导致 `RegisterSignatureSlots` 丢弃真实 ABI 形参 `RDX` 并退化为 3 条 `partial_read(@RDX, 1/59/62)`。
   - 白名单：`lib/passes/register/NativeLocalSsaEffectSummary.cpp`、`tests/native_register_localssa_test.cpp`。

4. **工单 4 — `fix-drfe-dead-non-abi-scalar-return`（消除 `ffmpeg-libavfilter::FUN_6575a0` 2 条 `unobserved R9` 读及同类死非 ABI 单标量返回）**：
   - 待批次 1 收口后进一步核查 `NativeDeadInterfaceElimination.cpp` 与 `FUN_6575a0` 后实施。

### 1.2 架构 / 相位 / 口径决策项（评估后写入 `worktrees/messages.md`）

1. **未知 `D` 变参调用点（如 `av_log`、`av_bprintf`、`FUN_53561`）的顶槽 clobber 对齐 `push` 识别**（上一轮遗留，单独立项评估，涉及 `libavformat::FUN_100090` 17 `R10`、`FUN_fc420` 6 `R9` 等 ~45–60+ 读）。
2. **`void` 函数 `RAX` 透传级联与单标量死返回裁剪口径**（`libuv`、`vim`、`libavfilter`、`tmux`、`php-ffi` 等 ~35–45 读 + 4 `unobserved`）。
3. **手写 SIMD 汇编辅助函数的 128-bit 非 ABI 向量返回（Tier 2）**（`ffmpeg-libavcodec::FUN_9ebdf7` 等 16 条 `ZMM2..5` 读）。
4. **`vim::FUN_bbe40` 簇（~60 `RDX` 读）与 `libavfilter::FUN_62f720` 簇（~20 `RSI` 读）**的根因分析与方案评估。

---

## 2. 执行与线性合流记录（`944eb47..8ac1e98`）

全部 5 路根因修复均按独立 worktree（`scripts/get-worktree.sh`）→ `dsh` 实现 → Reviewer 二次审计 → 独立只读 `dsh` 复审（收口至 0 Blocker / 0 Major）→ `worktrees/MERGE-LOCK` 严格线性 `rebase main` + `merge --ff-only` 落地：

1. **常量 `Or` 低字节保留与完整杀位判据（`944eb47` + `2510a3f`）**：
   - 文件：`lib/passes/register/NativeLocalSsaEffectSummary.cpp`、`tests/native_register_localssa_test.cpp`。
   - 根因与演进：`944eb47` 初步在常量 `Or` 改为推送完整 `mask`，但触发 `native_register_interface_test` 3 条中段读负例（`partialWrite(i8 7, 0); partialRead(i32, 0)` 经 InstCombine 折叠成 `and ~0xFF; or disjoint 7`）；`2510a3f` 经独立复审收口为统一判据 `dead = selfZero | c`、`kept = mask & (~dead)`：当 `width >= 8 && (dead & lowByte) == lowByte` 时推送 `kept`（同时兼容无前置 `and` 的 `or %entry, 0xFF` 与高位常量覆写），否则与 `And` 对称推送完整 `mask` 保留 bit-0 ABI 起点。
   - 效果：`native_register_localssa_test` / `native_register_demand_test` / `native_register_interface_test` 全部通过；`ffmpeg-libavutil` 全部 18 条 `RDX` 读清零（`37 → 18`）。

2. **DRFE 裁剪死非 ABI 单标量返回（`8b47204`）**：
   - 文件：`lib/passes/register/NativeDeadInterfaceElimination.cpp`、`lib/passes/register/RegisterInterfaceCleanup.cpp`、`lib/passes/register/RegisterEliminationInternal.h`、`tests/native_register_interface_test.cpp`。
   - 独立复审收口 3 个 Major + 1 个 Minor：要求 `AbiOutputRegisters != nullptr && !empty()`（fail-closed）、大小写规范化比对与模块值承载寄存器单元校验、严格校验 `!notdec.register.returns` 5-tuple 与 `retTy->isIntegerTy()`、函数体内含 `musttail` 调用时禁止改写签名、统计口径归入专用 `DeadScalarReturnsRemoved`。
   - 效果：`ffmpeg-libavfilter` `unobserved` `3 → 1`（`FUN_6575a0` 2 条 `R9` 死返回清零；全套 `6 → 4`）。

3. **栈 Canary `inttoptr(ptrtoint)` / `-fstack-clash-protection` 探测循环与序言 store 护栏（`e51438b` + `2a7da69` + `8ac1e98`）**：
   - 文件：`lib/passes/stack/NativeStackCanaryCleanup.cpp`、`tests/native_register_stack_test.cpp`（`102/102` 通过）。
   - 修复与架构反思：`e51438b` 修复 `orphanCanaryStoreIsSafe` 缺失 `!functionCallsStackCheckFail` 检查导致 `libavcodec::FUN_a80cd0` 真实语义误删序言 store 的 Bug，补齐 `inttoptr(nativeFrameIntegerConstantOffset)` 与 stack-clash 退出偏移解析，并收口 alias/pointer-cast `resolveDirectCallTarget`、`stackAllocaPointer` 宽度校验与 `findSavedCanaryStore` 类型/覆写检查；全量 `bench2-large` 验收中捕获到已匹配 canary 序言 store 的 `canSafelyEraseSavedCanaryStore` 因沿用 `pointerDerivesFromAlloca` 与逃逸循环而误杀两类 `-fstack-protector-strong` 固有 C 模式——用户动态局部数组（`memcached::FUN_14bd0`）与紧贴 canary 槽下方的局部数组尾后哨兵 `&buf[N]`（`libavutil::FUN_83920` offset 552 存入 `@RBX`、`wolfssl::wc_RNG_HealthTest_ex` offset 152 存入 `@RCX`）。随后通过 `2a7da69` + `8ac1e98` 明确分层：未匹配孤儿 store 仍由 `orphanCanaryStoreIsSafe` 保持全保守检查，而已匹配编译期 canary store 仅拦截显式重叠活跃 `LoadInst`（含 `PHI`/`Select` 递归），`libavcodec` 全部 6 件 `chk=True` canary 清零。

4. **间接调用目标链与接收者无损位重组剥离（`3ba789d`）**：
   - 文件：`lib/passes/register/NativeQuickPreScanAndEvidence.cpp`、`lib/passes/register/RegisterExternalShapes.cpp`、`lib/passes/register/RegisterEliminationInternal.h`、`tests/native_register_localssa_test.cpp`（`173/173` 通过）。
   - 新增有界只读 `peelLosslessBitReassembly`（`MaxBitWidth=512`，严禁剥离 `Trunc`/`ZExt`/`SExt`/`FPToUI` 有损 cast），补齐 `collectIndirectCallTargetChainIntermediates`、`valueUsedAsIndirectCallTarget`、`slot0Values` 与 `matchBoundedVcallReceiverLoad` 的 pre-InstCombine 位重组剥离。同时复现定位 `ffmpeg-libavfilter::FUN_620650` `bb_6206c0` 在整模块仍保留 `RSI` 的深层原因：调用者 `FUN_62f720` 让 `QuickPreScan` 对 `FUN_620650` 标了 `CallerInput(RSI)=true`，导致 `hasUntouchedEntryGapBefore` 为假而跳过 `indirectCallChainIntermediates` 检查（属跨函数 `CallerInput` 过近似，后续单列分析）。

5. **分段 callee-saved 帧保存识别与纯 Exit 恢复读豁免（`f30ba3e`）**：
   - 文件：`lib/passes/register/RegisterDemandInternal.h`、`lib/passes/register/RegisterDemandFrame.cpp`、`lib/passes/register/RegisterInterfaceCleanup.cpp`、`tests/native_register_demand_test.cpp`、`tests/native_register_interface_test.cpp`。
   - 根因与收口：放开 Phase 2/3 `matchLeaf` 对 `BitOffset != 0` 分段重组的支持；实测 `FUN_1f8ca0` 暴露真实根因是逃逸帧尾声 `pop` 恢复读触发 `frameSlotHasOverlappingLoad`，因此新增 `loadOnlyFeedsPreservedExit` + `frameSlotHasOverlappingSemanticLoad`，并经独立复审收口 `LiveOut` 恒为 0 护栏（`!Options.Sound`、无 `PinnedSignatures[F]`、非 ABI 输出且非非-Unaffected `InternalReturnRegisters`、且 `MayBeDefinedMask == 0`），同时在 `indexLoadAccess` 新增 64 节点有界 `collectDerivedFrameAllocas` 补全 `PHI`/`Select`/`inttoptr` 未解析帧读索引。
   - 效果：`ffmpeg-libavcodec::FUN_1f8ca0` 全部 19 条分段 callee-saved 读清零（`libavcodec 203 → 191`、`libavformat 91 → 89`）。

---

## 3. 最终全量验收结果（`8ac1e98`）

### 3.1 主分支 6 套核心单测

`native_register_localssa_test`、`native_register_demand_test`、`native_register_interface_test`、`native_register_stack_test`（102/102）、`native_register_core_test`、`native_stack_pad_slot_test` 6/6 全部 0 失败通过。

### 3.2 `bench2-large` 全套 18 件（`20261229-8ac1e98-bench2large-all18`，已更新 `runs/latest-bench2large` 与 `PROGRESS.md`）

- 运行配置：`/tmp/notdec-native-llvm-8ac1e98`，`HEAVY_MEMORY_MAX=12G HEAVY_MEMORY_HIGH=10G /sn640/run-heavy.sh`，`--all --start-stage stack-frame-rewrite --jobs 1 --timeout 900`，总墙钟 `1287.78s`（21m28s），单件峰值 RSS ≤ `8111.5 MiB`。
- 汇总：**`verify_ok 18/18`**、0-read **`5/18`**（`fortune`/`php-calendar`/`php-sockets`/`vsftpd`/`wrk`）、总残留读 **`682 → 652`（`-30` / `-4.4%`）**、`unobserved` **`6 → 4`**、`unknown=3`（仅 `python`）。
- 重点变化：`ffmpeg-libavutil` **`37 → 18`（`-19`）**、`ffmpeg-libavcodec` **`203 → 191`（`-12`）**、`ffmpeg-libavformat` **`91 → 89`（`-2`）**、`ffmpeg-libavfilter` `137 → 137`（`unobserved 3 → 1`）；残留 `FS_OFFSET=29`（0 例 `chk=True`，主要为多出口 check 或动态帧读保守保留的孤儿 store）。

### 3.3 全量 `clang22` 428 `sem-equiv` 语义护栏（`20261229-8ac1e98-clang22-all428-sem-equiv`）

- 运行配置：`/tmp/notdec-native-llvm-8ac1e98`，`--compiler clang22 --all --jobs 4 --sem-equiv --sem-equiv-workers 4 --no-update-latest`（复用 `d3` 内容寻址 `alive2_cache` 加速未变更函数，所有变更函数执行实时 Alive2 验证）。
- 汇总：**`428/428 verify OK`**、`unknown=0`、`audit_reads=291`、`EQ=10,745`（相对 `8148d76` `10,735` `+10`）。
- 逐函数状态迁移矩阵（共 28,166 函数）：**`EQ → NEQ = 0` 例**；全部变化为 `TIMEOUT → NEQ` 109 例（`locale_charset` 66、`argmatch_invalid` 41、`mulredc` 1、`freeline` 1，均为既有已知 NEQ 函数在较低并发下完成求解）、`TIMEOUT → EQ` 32 例、`EQ → TIMEOUT` 22 例、`TIMEOUT → ERROR` 1 例。语义等价护栏 100% 通过。

---

## 4. 架构 / 相位 / 口径提案详析（已登记 `worktrees/messages.md`）

### 4.1 提案 1（单独立项评估，预计 -70~-80 reads）：未知 `D` 变参调用点的顶槽 clobber 对齐 `push` 识别

- **实证范围**：`8ac1e98` 剩余 `clobber_read` 中 `variadic_callsite causal=store_before_call` 约 129 读，其中真变参未知 `D` 子集约 **80 读**：`av_log`（~48 读，如 `libavformat::FUN_100090` `bb_1031df` 17 `R10`、`FUN_ff2e0` `bb_ffe2f` 7 `R9`）与 `vim` 内部变参 `FUN_53561`/`FUN_53698`（~32 读，如 `FUN_2b9de0` `bb_4fe82` 7 `R9`）。
- **IR 与格式串双证据**：
  - `libavformat::FUN_100090` `bb_1031df`：`RDX=0x229808` 格式串实测为 `"Invalid bounding rectangle coordinates %u,%u,%u,%u\n"`（3 固定 + 4 整型变参 = 7 参，`D=8`），指令序列为 `push %r10; mov ebx,r9d; ...; push %rbp; call av_log; pop %r11; pop %rbx`；
  - `libavformat::FUN_ff2e0` `bb_ffe2f`：`RDX=0x229350` 格式串实测为 `"Invalid length 0x%lx > 0x%lx for element with ID 0x%X at 0x%lx\n"`（`D=8`），指令序列为 `push %r9; mov r14d,r9d; push [rsp+24]; call av_log; pop %r10; pop %r11`；
  - `vim::FUN_2b9de0` `bb_4fe82`：同样为 `push %r9; ...; mov ..., r9d; push <arg7>; call FUN_53698; pop; pop`。
  - 共同模式：GCC 为满足 SysV x86-64 调用点 16 字节栈对齐，在奇数个真实栈实参前插入一条 `push <dead_caller_saved_reg>` 作为顶槽填充，并在调用后以对称死 `pop`/`add rsp, 8*N` 回收。
- **方案对比**：
  - **方案 A（只读段格式串解析）**：在 `NativeStackPadSlot` 解析 `.rodata` 格式串推导精确 `D`。优点：100% sound；缺点：需要 `NativeStackPadSlot` 读取原始映像只读段，且仅能覆盖 `printf`/`av_log` 家族，无法覆盖 `vim::FUN_53561`/`FUN_53698` 等自定义内部变参函数。
  - **方案 B（默认模式顶槽先导调用 clobber 对齐 `push` 识别）**：仅在 `!Options.Sound` 且针对 `Unknown`/`Variadic` 调用点，当满足全部 4 个严格条件时将最高地址顶槽判为 16B 对齐填充：(1) 传出 `push` 槽数为偶数 `N >= 2` 且调用后有精确对称死 `pop`/`add rsp, 8*N`；(2) 顶槽（最先 `push`）装入的是前序真实调用已 clobber 的非返回 caller-saved 寄存器（`R9`/`R10`/`R11`/`R8`/`RCX`/`RSI`/`RDI`，不含 `RAX`/`RDX`/callee-saved，更不含入口未定义值或局部计算值）；(3) 顶槽下方紧邻至少一条承载 live 值的真实传出 `push`；(4) 顶槽在调用后无任何活跃语义读者。必须经全量 `clang22` 428 `sem-equiv` 0 `EQ→NEQ` 验收。
  - **方案 C（纯 `--semantic-hints` 人工/Agent 标定）**：零启发式风险，但无法自动化处理 80 条跨库高频模式。
- **推荐方案**：采用 **方案 B（默认模式严格四条件 + `clang22` 428 `sem-equiv` 护栏）+ 方案 C（Sound 模式兜底）**；与非 libc 固定外部原型（`av_tx_init` 13 读、`av_expr_parse` 10 读）完全解耦。

### 4.2 提案 2（活跃性/接口口径，预计 -35~-45 reads + 4 `unobserved`）：`void` 函数 `RAX` 透传级联与死 ABI 单标量返回口径

- **现状**：`vim`（19 `RAX`）、`ffmpeg-libavfilter`（17 `RAX`）、`tmux`（4 `RAX`）、`libuv`（3 `RAX`）、`php-ffi`（3 `RAX`）、`python`（3 `RAX`）存在一批实际 `void` 函数因 `MayBeEntry[RAX] == ~0`（如 `libuv::FUN_13b30` 的 `cmove rax, [stderr]` 使 `MayUseEntry[RAX]=true` 绕过 `initializePrimaryIntegerAbiReturnLive` 抑制，或 `vim::FUN_2639e0`/`libavfilter::FUN_56ae90` 被极少数调用者 `ret` PHI 软观察），沿调用链扩散 `LiveOut[RAX]`；同时剩余 4 条 `unobserved`（`libavfilter::FUN_9533e0`、`tmux::FUN_674f0` x2、`vim::FUN_26f2a0`）均为死 ABI 单标量 `RAX` 返回。
- **推荐方案**：(1) 维持 DRFE 不裁剪死 ABI 单标量返回（守护单函数语义与 `clang22` `sem-equiv`）；(2) 评估在默认模式对 `MayBeEntry[RAX] == ~0` 且仅受 `ret` PHI 软观察的 `RAX` 透传级联增加 Phase 2 软拦截，并以全量 `clang22` 428 `sem-equiv` 0 `EQ→NEQ` 为硬护栏。

### 4.3 提案 3（接口槽准入，预计 -16 reads）：手写 SIMD 汇编内部辅助函数的 128-bit 非 ABI 向量返回（Tier 2）

- **现状**：`ffmpeg-libavcodec::FUN_9ec060`/`FUN_9eb6a0` 调用内部手写 SIMD 汇编辅助函数 `FUN_9ebdf7` 等，后者对 `ZMM2..5[0:128]` 满足本地 Must-Def（`MayBeEntry == 0`）且调用点有 Hard 语义观察，但当前 `RegisterSignatureSlots` 对非 ABI 向量寄存器直接拒收，留下 16 条 `ZMM2..5` 读。
- **推荐方案**：对 `AbiConvention::Internal` 函数的 Tier 2 返回槽放开满足 `Must-Def` + `Hard` 观察 + 128/256 位合法对齐向量段的 `ZMM*` 槽，过 `clang22` 428 `sem-equiv` 验收。

### 4.4 提案 4（默认模式启发式与外部原型边界，预计 -80~-100 reads）

- **(4a) `vim::FUN_2954b0` 窄字节合并尾调未知 `.cold` stub（~60 `RDX` 读）**：GCC 生成 `sete al; sete dl; or eax, edx; mov esi, eax; test sil, sil; jz ...` 后尾调未知 stub `@notdec_native_4dbfd`（`.cold` 分离块），`inferExternalCallShapes` 把带垃圾高位 `EDX[8:32]` 的 64 位 `RSI` 整体传给未知外部 stub，沿 8 个调用者（`FUN_bbe40`/`bba00`/`bd160` 等）逆向扩散 24-bit `RDX[8:32]` 活跃性。**推荐**：优先从 `.cold` 块恢复内部函数边界或评估未知外部 stub 对窄值高位垃圾的传播界定，避免局部打补丁。
- **(4b) `ffmpeg-libavfilter::FUN_768850` 整数版跨间隙帧溢出（6 `RSI` 读）**：与浮点跨间隙帧溢出（`8148d76`）完全对称（`lshr %pair, 32` 写入 `notdec_stack.native` 后紧接间接调用）。**推荐**：评估在默认模式将跨未触碰入口间隙的本地帧溢出阻断对称扩展至整数槽，并过全量 `clang22` 428 `sem-equiv` 0 回归验证。
- **(4c) 非 libc 固定外部原型（`av_tx_init` 13 读、`av_expr_parse` 10 读，共 23 读）**：属于 FFmpeg 私有固定多参函数，**推荐**通过 `--external-prototypes` / `--semantic-hints` 注入而非硬编码进内建 libc 表。
