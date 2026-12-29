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

## 2. 执行记录（待持续追加）
