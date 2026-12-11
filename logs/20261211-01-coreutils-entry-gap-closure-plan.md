# 20261211-01 Coreutils 入口寄存器读未闭合（entry gap）

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：
  - `/sn640/NotDec-bin2llvm-Bench/runs/verify-os-store-wave3-t4-all107`（Os 全 107 case，`git_head=244aeac`，二进制含 `63e7d96` 的 stack 修复）
  - `/sn640/NotDec-bin2llvm-Bench/runs/verify-os-store-wave3-t4-o2o3`（O2/O3 20 个重点 case，同一 `git_head`）
  - 全量旧基线为 `20261210-wave3-gcc13-all107-1b4d63b`（commit `1b4d63b`），仅作对照，不要沿用其绝对值。
- **问题类别**：函数入口处的寄存器被观察位没有对应形参，或只有半宽形参；IR 里表现为 `%REG.entry.gap_read`（`load @REG` / `notdec.partial_read(@REG, off)`）与相邻的 `zext/shl/or` 拼装，或干脆是无形参的整宽 `load @REG`。
- **受影响范围**：跨 6 个二进制族、11 个 case-run，共 **34 条**寄存器读：
  - `install` Os `FUN_b1a6`/`FUN_c4db`：R14=2（`FUN_b1a6` 有 `i32 %R14.arg` + gap@32；`FUN_c4db` 无形参、gap@0）
  - `mv` Os `FUN_a11e`/`FUN_b33b`：R14=2（同源代码）
  - `ls`/`dir`/`vdir` Os：各 RBX=1（`FUN_e66f`/`FUN_e64f` 入口整宽 `load @RBX`）
  - `ls`/`dir`/`vdir` O2：各 R14=1
  - `truncate` Os `main`：R12=1（入口整宽 `load @R12`）
  - `who` Os `FUN_726f`：RDX=1（入口整宽 `load @RDX`）
  - O3 `[`/`test` `FUN_2e80`：各 RSI=11（签名无 RSI 形参；入口 `i32 gap@0` + 多条调用后整宽 `load @RSI` 混合）
- **建议分支名**：`fix/entry-gap-closure`
- **不在本单范围**：`RSP.entry`（`wc`、O2/O3 `ls` 族的 RSP）、`RDI.clobber_read`（`ls`/`dir`/`vdir`/`df`/`du`）、`__snprintf_chk` 补位 `push`、动态格式串 RCX（135 条）、`ln`/`numfmt`。这些由其它单或后续 wave 处理，本单不要顺手扩。
- **判据边界**：先证 `install`/`mv`（4 条）的机制；若 `FUN_2e80` 的 RSI 与 callee-saved 子形态判据不同，允许停在 O3 部分并在日志记录，不硬扩。

## 1. 问题现象与关键指标

代表性 `audit.txt` 摘要：

```text
# Os/install: reads=2 entry=0 range_entry=2 unobserved=0; sinks: external=1 store=2; units: R14=2
# Os/mv:      reads=2 entry=0 range_entry=2 unobserved=0; sinks: external=1 store=2; units: R14=2
# Os/ls:      reads=3 entry=0 range_entry=3 unobserved=0; units: RBX=1 RDI=2
# Os/truncate:reads=1 units: R12=1
# Os/who:     reads=1 units: RDX=1
# O3/[:       reads=26 units: RCX=15 RSI=11
```

代表性 IR：

```llvm
; install Os FUN_b1a6
%R14.entry.gap_read = call i32 @notdec.partial_read.i64.i32(ptr nonnull @R14, i64 32)
%R14.entry.wide = zext i32 %R14.arg to i64
%R14.entry.wide2869 = zext i32 %R14.entry.gap_read to i64
%R14.entry.shl2870 = shl nuw i64 %R14.entry.wide2869, 32
%R14.entry.or2872 = or disjoint i64 %R14.entry.shl2870, %R14.entry.wide

; install Os FUN_c4db
%R14.entry.gap_read = call i32 @notdec.partial_read.i64.i32(ptr nonnull @R14, i64 0)

; O3/[/test FUN_2e80（签名只有 RDI.arg）
%RSI.entry.gap_read = call i32 @notdec.partial_read.i64.i32(ptr nonnull @RSI, i64 0)
%RSI.clobber_read = load i64, ptr @RSI, align 4
```

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
RUN=/sn640/NotDec-bin2llvm-Bench/runs/verify-os-store-wave3-t4-all107
OUT="$RUN/cases/gcc13/Os/install/out.ll"

"$TOOL" "$OUT" --register-read-audit
"$TOOL" "$OUT" --register-read-audit --register-read-trace 'FUN_b1a6:%R14.entry.gap_read'

# 单 case 增量重跑（快照已存在）
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts Os --cases install,mv,ls,dir,vdir,truncate,who \
  --run-id repro-entry-gap --jobs 4 --start-stage stack-frame-rewrite

# O2/O3 代表 case
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts O2,O3 --cases '[',test,ls,dir,vdir \
  --run-id repro-entry-gap-o2o3 --jobs 4 --start-stage stack-frame-rewrite
```

## 3. 验收要求（Reviewer 按 workflow/Reviewer.md 执行）

- 先读 `workflow/Reviewer.md`、`AGENTS.md`、`Arch2.md`、`workflow/DSH-AGENT.md`；涉及寄存器接口判据时按 `Terms.md` 的术语。
- 追根因时必须用 `--register-read-trace` / stage `.bc` / 反汇编核对，不能只按读数增减去猜。
- 只需增量重跑本日志涉及的 case，不跑全量 benchmark、不跑全量 ctest。
- 通过后按阶段 D 情况 1 合流；若发现需要改 `Arch2.md` 的分析阶段，按情况 2 写 `worktrees/messages.md` 并保留 worktree。

## 4. Reviewer 根因分析与修复规划（2026-12-11）

### 4.1 架构判定

本单涉及的 3 处修复全部位于现有 Phase 1（`NativeRegisterSummary`）与 Phase 2（`NativeRegisterDemandAnalysis`）分析逻辑内部，**不增减 `Arch2.md` 中的分析阶段或步骤**，属于**阶段 D 情况 1（纯 Bug 修复）**。

### 4.2 全量 34 条残留寄存器读的精确根因拆解（经 `--register-read-trace` + stage IR + 反汇编核对）

1. **根因 1（`Os/who` `FUN_726f` `RDX[0:64]`，1 条）—— 内部 vararg 调用在 `callMayReadRegister` 中未保守视为可能读入参**：
   - **真实语义**：`FUN_726f`（`print_line`）入口 `7291: mov %rdx, -0x78(%rbp)` 将第 3 个真实 C 参数 `RDX` spill 到本地栈槽 `notdec_stack.native.ptr6`，随后在 `73f4: mov -0x78(%rbp), %r8` reload 到 `R8` 传给内部 vararg 函数 `FUN_7172`（`asprintf` 包装函数）。
   - **缺陷位置**：`lib/passes/register/RegisterSummaryLiveness.cpp:51-90`（`Analyzer::callMayReadRegister`）。对有函数体的内部 callee，函数仅查 `Effects[callee].Registers[global].MayUseEntry`；但内部 vararg 函数在 Phase 1 第 2 步已被 `NativeVarArgRewrite` 改写为 `llvm.va_start`，其固定 `MayUseEntry` 不含变参尾寄存器 `R8`。于是 `callMayReadRegister(call @FUN_7172, @R8)` 误返回 `false` → `registerValueDiesAfter(store @R8)` 误返回 `true` → `collectStackAdjustmentSlots`（`RegisterSummaryLiveness.cpp:379`）误将非栈顶的普通参数 spill `mov %rdx, -0x78(%rbp)` 判为栈对齐 padding 槽 → `RegisterSummaryFlow.cpp:437` 跳过 `markEntryValueRead` → `FUN_726f` 丢失 `MayUseEntry(RDX)`，产生 `%RDX.entry.gap_read`。
   - **修复方案**：在 `Analyzer::callMayReadRegister` 中，若 `!callee->isDeclaration()` 且 `(callee->isVarArg() || isNativeVarArgFunction(*callee))`，对 `Abi.Inputs.count(name) != 0` 的寄存器保守返回 `true`。

2. **根因 2（`Os/install` `FUN_b1a6` & `Os/mv` `FUN_a11e` `R14[32:32]`，2 条）—— 逃逸帧上已证保留的 callee-saved 序言保存被 `lowByteUsed` 一刀切误拒**：
   - **真实语义**：`FUN_b1a6`（`copy_reg`）序言 `b1af: push %r14` 写入 `%notdec_stack.native.ptr2`（offset 576），尾声 `pop %r14` 恢复，`MayBeDefinedMask(R14) == 0`（已证保留）。函数体内因静态互斥路径（`bb_b34f -> bb_b4d1`）读了 `r14d`，故 `RawMayUseEntryMask(R14) = 0xFFFFFFFF`。在 `local-register-ssa` 后，`%notdec_stack.native.ptr2` 既无 `ptrtoint` 逃逸，全函数也**没有任何重叠的 `load`**（纯死序言保存）。
   - **缺陷位置**：`lib/passes/register/NativeRegisterDemandAnalysis.cpp:862-875`（`provenPreservedCalleeSavedGlobal`）与 `884-906`（`isProvenCalleeSavedFrameStore`）。`provenPreservedCalleeSavedGlobal` 只要发现 `lowByteUsed` 为真就直接返回 `nullptr`，导致 `isProvenCalleeSavedFrameStore` 返回 `false`，将序言保存 `store i64 %R14.entry, ptr %notdec_stack.native.ptr2` 当作逃逸初始观察点，把全 64 位注入 `EntryObserved(R14)`；而 `addEntryDemanded` 受 `MayUseEntryMask = 0xFFFFFFFF` 截断为 32 位，签名只建 `i32 %R14.arg`，`buildEntryValue` 被迫为死保存生成 `R14[32:32]` 的 `gap_read` + 4 条 `zext/shl/or` 拼装。
   - **修复方案**：在 `isProvenCalleeSavedFrameStore` 中，允许已证保留的 `Abi.Unaffected` 寄存器（`MayBeDefinedMask == 0`）在 `lowByteUsed` 为真时，若该帧槽既无 `ptrtoint` 逃逸（`!frameSlotHasPtrToIntEscape`）且全函数内**不存在任何重叠常量偏移 `load`**（`!frameSlotHasOverlappingLoad`，若存在未解析偏移的 `load` 或重叠 `load` 则保守视为可能被语义重读、不跳过），仍判定为已证死序言保存而跳过初始观察。

3. **根因 3（`Os/install` `FUN_c4db`、`Os/mv` `FUN_b33b`、`Os/ls/dir/vdir` `FUN_e66f`、`O2/ls/dir/vdir` `FUN_b040`，共 8 条）—— `applyFunctionEffect` 跳过 `Abi.Unaffected` 的 `MayUseEntry` 传播，导致调用者侧接口未闭合；同时需防止向无法承接的 `External` 调用者放大**：
   - **真实语义**：4 个内部 callee（`FUN_b1a6`、`FUN_a11e`、`FUN_c283`、`FUN_14240`）因内部静态互斥路径获得了 callee-saved 形参（`R14.arg` / `RBX.arg`）。它们的直接调用者（`FUN_c4db`、`FUN_b33b`、`FUN_e66f`、`FUN_b040`）调用前未写该寄存器。
   - **缺陷位置**：`lib/passes/register/RegisterSummaryRewrite.cpp:251-253`（`Analyzer::applyFunctionEffect`）。代码为避免 callee-saved 的 `MayBeDefined`/`MayBeEntry` 污染调用后状态，对 `Abi.Unaffected` 直接 `continue`，**连 `post.MayUseEntry = pre.MayUseEntry | (callee.MayUseEntry & pre.MayBeEntry)` 也一并跳过**。结果 Phase 1 未在调用者记入 `MayUseEntry`、也未给更上层调用点发出 `call_in`；Phase 2 反向把 callee 的 `EntryDemanded` 传到调用者时，调用者 `EntryObserved != 0` 但 `MayUseEntry == 0`，落成 `entry.gap_read`。
   - **Soundness 与防放大护栏（关键发现）**：
     - `Os/install`（`FUN_c4db -> FUN_fba2 -> main`）、`Os/mv`（同源）、`Os/ls/dir/vdir`（`FUN_e66f -> FUN_fcd3 / FUN_e8d3`）：上层调用者在调用前均局部定义了 `R14` / `RBX`，向上闭合后读数归零（7 条 → 0 条）。
     - `O2/ls/dir/vdir`（`FUN_14240 -> FUN_b040`）：`FUN_b040` 的调用者包含 4 个 `@llvm.used` 的 `qsort` 比较回调（`FUN_b0f0`、`FUN_b210`、`FUN_b340`、`FUN_b460`），属于 `AbiConvention::External`（按 `RegisterSignatureSlots.cpp:643` 不可添加非 `Abi.Inputs` 的 `R14.arg`）且体内完全不写 `R14`。若无护栏直接把 `R14` 推进 `FUN_b040` 的 `EntryDemanded`，会把 `FUN_b040` 的 1 条读放大成 4+ 条读！
   - **修复方案**：
     1. 在 `RegisterSummaryRewrite.cpp:251` 对 `Abi.Unaffected` 仍跳过 `MayBeDefined`/`MayBeEntry`/clobber 更新，但正确传播 `MayUseEntry`：`state.Cells[global].MayUseEntry = pre.MayUseEntry | (callee.MayUseEntry & pre.MayBeEntry)`。
     2. 在 `NativeRegisterDemandAnalysis.cpp` 的 `addEntryDemanded` 中，对非 `closedReturnEntry` 的 `Abi.Unaffected` 寄存器增加调用链闭合护栏 `unaffectedParamReachesUnclosableExternal(function, global)`（仅在 `!Options.Sound` 下启用）：沿 `Callers` 做带记忆化的 DFS，若发现当前函数本身为 `AbiConvention::External`，或任一调用点的 `call_in` 路径能到达 `AbiConvention::External` 调用者且该调用者未局部定义 `global`（即该 `call_in` 依赖调用者的 `notdec.reg.entry(global)`，或缺少 `call_in` 覆盖），则拒绝将该 `Abi.Unaffected` 寄存器提升为当前函数的 `EntryDemanded`（留在单点内部读，绝不向外放大到多个 `External` 调用者）。

4. **不强扩的边界项（按任务范围记录）**：
   - **`Os/truncate` `main` `R12[0:64]`（1 条）**：`main` 为 `AbiConvention::External` 导出入口，体内因静态互斥路径读了未初始化的 `R12`（`MayUseEntry(R12) = 0xFFFFFFFFFFFFFFFF`）。受 ABI 约束 `main` 不可添加 `R12.arg`，属于路径不敏感静态 CFG 在导出根函数上的固有边界读，不做不 sound 的静默置零。
   - **`O3/[` & `O3/test` `FUN_2e80` `RSI`（11×2 = 22 条）**：经反汇编与 `--register-read-trace` 确认，`FUN_2e80`（`binop`）是单参 `RDI`、返回 `i8` 的函数，体内 `MayUseEntry(RSI) == 0`，仅在 10 处 `strcmp` 调用处 clobber `RSI`，3 处早退路径保留 `RSI`。因调用者 `FUN_9ce0` 后续调用 `FUN_a050(i32 %RSI.arg)` 拉活了 `LiveOut(FUN_2e80, RSI)`，导致 `FUN_2e80` 被强行加上 `{ i8, i32 }` 返回槽并炸出 1 条 `RSI.entry.gap_read` + 10 条 `RSI.clobber_read`。该问题属于 caller-saved 寄存器的 `LiveOut` 假返回槽扩散，与本单 callee-saved / entry-gap 判据完全不同；按任务边界记录于此，停在 O3 部分不硬扩。

### 4.3 允许修改的文件白名单与单测规格

- **源码白名单**：
  1. `lib/passes/register/RegisterSummaryLiveness.cpp`（`callMayReadRegister`，约 L51-90）
  2. `lib/passes/register/RegisterSummaryRewrite.cpp`（`applyFunctionEffect`，约 L241-277）
  3. `lib/passes/register/NativeRegisterDemandAnalysis.cpp`（`provenPreservedCalleeSavedGlobal` / `isProvenCalleeSavedFrameStore` 约 L719-907，`addEntryDemanded` 约 L4179-4250）
- **测试白名单**：
  1. `tests/native_register_summary_test.cpp`：
     - 正例 1：内部 vararg callee（如 `call (i64, ...)`）前将入口 `RDX` spill 到栈槽再 reload 到 `R8` 传给 vararg callee → `MayUseEntry(RDX)` 必须为全 64 位（不被误判为栈对齐 padding）。
     - 正例 2：callee 有 `Abi.Unaffected`（如 `R14`）的 `MayUseEntry`，caller 调用前未写 `R14` → caller 传播获得 `MayUseEntry(R14)`，且 `MayBeDefined(R14)` 仍为 0、`MayBeEntry(R14)` 仍为全 1（不破坏 callee-saved 保留性）。
  2. `tests/native_register_demand_test.cpp`（或 `tests/native_register_interface_test.cpp`）：
     - 正例 3：逃逸帧函数中 `R14` 已证保留（`MayBeDefined=0`）且低 32 位 `MayUseEntry=0xFFFFFFFF`，序言 `store i64 %R14.entry` 写到无 `ptrtoint` 逃逸且无重叠 `load` 的槽位 → `EntryObserved(R14)` 仅含低 32 位，重建后无 `R14.entry.gap_read` 与高 32 位 `zext/shl/or` 拼装。
     - 负例 4（Soundness 护栏）：同上逃逸帧函数，但该槽位存在一个语义 `load`（非 `exit`）读出 64 位并存入全局内存 → 不得跳过该 `store`，高 32 位仍进入 `EntryObserved(R14)`。
     - 负例 5（防放大护栏）：`Internal` 函数 `F` 有 `MayUseEntry(R14)`，其调用者包含 `AbiConvention::External` 函数（未定义 `R14`）→ `F` 不得将 `R14` 提升进入 `EntryDemanded`，防止向 `External` 调用者放大读数。

### 4.4 实施工单拆分

合并为单个聚焦工单 `T1` 委派 `dsh` 在 `$WT` 中完成实现、单测与轻量 Bench 增量验收。

## 5. 实施记录、二次审计纠偏与验收结果（2026-12-11）

### 5.1 改动摘要（2 轮 `dsh` 工单：`T1` 实施 + `T1b` 二次审计纠偏）

- `lib/passes/register/RegisterSummaryLiveness.cpp`（`Analyzer::callMayReadRegister`）：对有函数体的内部 vararg callee（`callee->isVarArg() || isNativeVarArgFunction(*callee)`），对 `Abi.Inputs` 寄存器保守返回 `true`，修复 `Os/who` `FUN_726f` 的 `RDX` 参数 spill 被误判为栈对齐 padding。
- `lib/passes/register/RegisterSummaryRewrite.cpp`（`Analyzer::applyFunctionEffect`）：对 `Abi.Unaffected` 寄存器保持跳过 `MayBeDefined`/`MayBeEntry` 更新，但按 `callee.MayUseEntry & pre.MayBeEntry` 向上传播 `MayUseEntry`，使 Phase 1 效应摘要与 `call_in` 边界通道一致。
- `lib/passes/register/NativeRegisterDemandAnalysis.cpp`：
  - 新增 `frameSlotHasOverlappingLoad` 并在 `provenPreservedCalleeSavedGlobal` / `isProvenCalleeSavedFrameStore` 中支持 `allowLowByteUsed`：仅当已证保留（`Abi.Unaffected` + `MayBeDefinedMask==0`）且保存槽无 `ptrtoint` 逃逸、无重叠常量偏移或同 base 未解析偏移 `load` 时，放宽跳过死序言保存 `store`。
  - 新增 `valueDependsOnOwnEntry`（含 `Entry`、`CallIn` 与 `CallOut` pre-call 透传追踪）与 `unaffectedParamReachesUnclosableExternal`（带记忆化 DFS + 缓存，仅 `!Options.Sound` 且非 `closedReturnEntry` 生效）：若调用链会到达 `AbiConvention::External` 调用者或无非自递归内部调用者的根/间接回调（如 `O2/ls` `@llvm.used` 中 8 个 `qsort` 比较器），拒绝将该 `Abi.Unaffected` 寄存器提升入 `EntryDemanded`，避免放大或污染回调签名（该点由 Reviewer 二次审计 `O2/ls` 发现并在 `T1b` 中纠偏）。
- `tests/native_register_summary_test.cpp` & `tests/native_register_demand_test.cpp`：补齐 6 个正/负例单元测试（正例 1 内部 vararg 前 `RDX` spill；正例 2 `Unaffected` `MayUseEntry` 向上传播且不破坏保留性；正例 3 逃逸帧死序言保存放宽；负例 4 同槽有语义 `load` 不得跳过；负例 5 `Unaffected` 入口需求到达 `External` 调用者被阻断；负例 6 无内部调用者的回调根被阻断）。

### 5.2 单元测试与代表 Coreutils case 验收

- **目标单测（独立复跑全部 PASS）**：
  - `native_register_summary_test`：PASS（exit 0）
  - `native_register_demand_test`：PASS（exit 0）
  - `native_register_interface_test`：PASS（exit 0）
- **代表 Coreutils case 增量重跑（`000-instcombine-after.bc --start-stage stack-frame-rewrite`，全部通过 LLVM 22 `llvm-as` + `opt -passes=verify`）**：

| Case | 基线 reads / units | 修复后 reads / units | LLVM 22 verify | 真实 IR 语义抽检 |
|---|---|---|---|---|
| `Os/install` | `2` / `R14=2` | **`0`** | PASS | `FUN_b1a6` 保留 `i32 %R14.arg`，无高 32 位 `gap_read` 与 `zext/shl/or` 拼装；`FUN_c4db` 闭合无读 |
| `Os/mv` | `2` / `R14=2` | **`0`** | PASS | 同源代码，`FUN_a11e`/`FUN_b33b` 均归零 |
| `Os/who` | `1` / `RDX=1` | **`0`** | PASS | `FUN_726f` 恢复真实第 3 参数 `i64 %RDX.arg` |
| `Os/ls` | `3` / `RBX=1 RDI=2`（快照对照 `RBX=1 RDI=3`） | `3` / **`RBX=0`** `RDI=3` | PASS | `FUN_e66f` 经 `FUN_fcd3`/`FUN_e8d3` 局部定值闭合，`RBX` 归零 |
| `O2/ls` | `2` / `R14=1 RSP=1` | `2` / **`R14=1`** `RSP=1` | PASS | 8 个 `qsort` 比较器（`FUN_b0f0`/`FUN_b190` 等）均保持干净 2 参 `(i64 %RDI.arg, i64 %RSI.arg)`，无 `R14.arg` 污染且未向调用者放大 |

- **按范围留存的边界项**：`Os/truncate` `main` `R12`（1 条，`External` 根函数静态互斥路径）与 `O3/[/test` `FUN_2e80` `RSI`（22 条，caller-saved `LiveOut` 假返回槽扩散）按 §4.2 结论记录，不在本单硬扩。
