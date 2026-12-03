# Phase 2 被观察位与活跃性四大根因修复规划（2026-12-03）

## 0. 用户原始 prompt

> 阅读Arch2.md，充分理解代码。当前架构已经改进成了新的三阶段模式，旧的链路已经清理掉了。
> 当前在hexx64.so上还剩下一点寄存器访问没有消除掉，继续找问题分析，然后看看怎么修复合适。之前修复的都是代码自身的问题，如果还存在这种问题的话，就继续找到原因修复。对于这最后一点寄存器访问，还可能是有一些语义信息从外界之中恢复不出来。
> 我们的项目本身就是希望它能够和 AI 交互，其实也就是提供一些命令行的人工接口，去输入一些代码自身的语义信息。比如说函数、外部函数的参数数量、调用约定，以及变参函数的每个调用点的具体参数量等。从这个角度可以去分析一下hexx64里面的二进制语义，然后针对这种分析不出来的情况，可以输入一些信息进去。
> 最新的日志logs/20261202-08-native-semantic-hints-cli-and-3stage-wiring-plan.md底部提到了，hexx64 墙钟耗时从 ~126s 增至 ~252s（集中在 local-register-ssa），主要来自 captureCallsiteStackPointerOffsets
> 在未简化前对超大函数（如 6 万行 FUN_2b3900）额外跑了一遍 NativeStackAddressAnalysis，这个也看看怎么降低耗时。
>
> 找hexx64.so上残留的根源问题再分析思考怎么解决。因为一个问题可以会导致对某个寄存器的需求透传出去，导致大量其他的寄存器读。所以不能随便找到一个寄存器读就开始分析，大概率分析不到根因，注意要使用AGENTS.md里面介绍的RegisterReadProvenance的--register-read-audit --register-read-trace功能。其次，当前时间比较紧迫，因此需要加快迭代的速度，参考AGENTS.md里面的分级验收和多worktree并行。
> logs/20261201-01-local-ssa-deferred-interface-plan.md 里面很多的修复都挤在一起，不要这样，这次开始每次修复都创建新的单独的log文件。
> 只需要分析问题并规划怎么修复，不要实际去做，而是将规划的修复步骤分解，写个独立的规划文件到log/下，再交由dsh去执行。阅读DSH-AGENT.md了解dsh的用法。

## 1. 根因定位（共覆盖 `hexx64.so` 28/48 条 hints 残留读，16/86 条纯静态残留读）

通过 `--register-read-audit`、`--register-read-trace`、`NOTDEC_DEMAND_DUMP` 与局部 SSA 快照（`/tmp/w4-hexx-snap/000-local-register-ssa-after.bc`）逐条溯源，锁定 `NativeRegisterDemandAnalysis.cpp` 中的 4 项独立根因：

### 1.1 非 bit-0 起点入口掩码跨函数反向传播环（4 条读：`FUN_b1d70:%R12`、`FUN_ee530:%RBX`、`FUN_edd30:%R13`、`FUN_deca0:%RAX`）
- **铁证**（`NOTDEC_DEMAND_DUMP=FUN_b1d70` 与 `FUN_b84b0` 局部 SSA IR）：
  - `FUN_b1d70` 仅有一个调用者 `FUN_b84b0`，在最终 IR 中 `%21 = call i32 @FUN_b1d70(...)` 的唯一使用是 `trunc i32 %21 to i8`（纯 `bool` 返回）；
  - `FUN_b1d70` 内 `R12` 为 preserved callee-saved 寄存器（`MayBeDefined = 0`），因某路径写 `R12B` 后做 `mov eax, r12d`，结构效应 `MayUseEntry[R12] = 0xFFFFFF00`（中段 `[8:32)`，**不包含 bit 0**）；
  - 于是 `isProvenCalleeSavedFrameStore`（L695）因 `!rawUse.isZero()` 拒绝豁免 `store i64 %R12.entry, frame`，使该保存成为观察根，拉出 `EntryDemanded[FUN_b1d70][R12] = 0xFFFFFF00`；
  - `addEntryDemanded` 将 **`0xFFFFFF00`** 反向传播到调用者 `FUN_b84b0` 的 `call_in(@R12, 8..32)`（尽管默认模式按 `Arch2.md §10.1` 槽位起点约束绝不会为不覆盖 bit 0 的掩码建形参！）；
  - `FUN_b84b0` 的 `call_in(@R12, 8..32)` 经循环 PHI 反向拉活了 `%RAX.call_out21`（`FUN_b1d70` 的 `RAX[8:32]`），形成正反馈环，把 `FUN_b1d70` 的 `LiveOut[RAX]` 撑成 `0xFFFFFFFF`（`i32`）并留下 `%R12.entry.gap_read`；
  - `FUN_effc0 -> FUN_ee530 -> FUN_edd30 / FUN_deca0` 是完全相同的正反馈环（`FUN_effc0` 的 `call_in(@R13, 8..32)` 反向拉活 `FUN_ee530` 的 `RAX[8:32]`）。

### 1.2 多跳 / PHI / 位拆分重组 callee-saved 重保存未豁免（11 条读：`FUN_2655b0`/`FUN_26de30`/`FUN_2792f0`/`FUN_27c6d0`/`FUN_27fab0` × `{RBX, R12}` + `FUN_296b70:%RBX`）
- **铁证**（`FUN_2655b0` 与 `FUN_296b70`）：
  - `FUN_2655b0`（及 4 个同构 `std::function` 实例化）入口将 `RBX`/`R12` 存入 `frame+80`/`+96`，在跳往尾合兄弟块 `bb_265480` 前从 `frame+80`/`+96` 弹回，再经 `PHI` 合并后于 `bb_265480` 重新压栈到 `frame+96`/`+112`（随后 `bb_265480` 把已释放的 `+80` 复用作普通局部变量）；
  - `FUN_296b70` 在 `bb_296b97` 保存 `RBX` 到 `frame+32` 并弹回，在 `bb_296810` 经 32 位拆分 PHI + `or(shl(zext, 32), zext)` 重组后再次存到 `frame+32`；
  - 当前 `isProvenCalleeSavedFrameStore`（L654–722）仅接受直接的 `notdec.reg.entry` 调用作为 `store.getValueOperand()`，把第二次重保存误当成普通逃逸帧观察根，进而把整条 `RBX`/`R12` 保存链全部拉活。

### 1.3 传递性已知 `void` 尾调门控缺陷（12 条 hints 模式读：`FUN_2478f0`、`FUN_2857d0`、`FUN_2aa790`、`FUN_305d90`）
- **铁证**（`NativeRegisterDemandAnalysis.cpp` L2183）：
  - 在 `exitValueHasAnyKnownVoidClobber` 中，遇到内部 callee 的 `call_out` 时调用了 `exitRegisterHasOnlyVoidOrEntrySources(*callee, global, visitedFunctions)` 而非 `exitRegisterHasAnyKnownVoidClobberPath(*callee, global, visitedFunctions)`；
  - 当 `--semantic-hints` 声明 `qfree`/`clear_tinfo_t`/`cleanup_argloc` 为 `void` 时，根函数 `FUN_248cd0 -> FUN_248ae0 -> FUN_2478f0 -> qfree`、`FUN_285a70 -> FUN_2857d0 -> qfree`、`FUN_2ab800 -> FUN_2aa790 -> qfree`、`FUN_3065f0 -> FUN_305d90 -> qfree` 的中间 callee 既有早退返回常量的路径，也有正常退前调 `qfree` 的路径，因此 `OnlyVoidOrEntrySources` 返回 `false`，4 个根函数仍被注入 64 位 `RAX` 出口活跃性，在 4 个子函数中产生 12 条 `RAX.clobber_read`。

### 1.4 根 `bool` 返回的高位 `[8:32)` 来自调用后非主输出寄存器 clobber（1 条读：`FUN_2ada30:%RDX.clobber_read128`，且修复 `FUN_2e6190` 与 `FUN_2ada30` 签名）
- **铁证**（`FUN_2e6190` L42–59 与 `FUN_2ada30`）：
  - 根函数 `FUN_2e6190` 调用 `FUN_2ada30` 后执行 `test rax, rax; setg dl; mov eax, edx; ret`；低 8 位 `[0:8)` 完全由本地 `1` 与 `zext i1 (%ret.RAX > 0)` 定值，高位 `[8:32)` 在分支 1 上是 `0`，在分支 2 上是 `FUN_2ada30` 的 `RDX.call_out[8:32)`（调用后未改写的非主返回寄存器 clobber 垃圾）；
  - `initializeAbiReturnLive` 判据 B 只检查高位 `[8:32)` 是否到达 preserved callee-saved 入口，未覆盖“高位 `[8:32)` 到达非主整型输出寄存器的 `call_out`（且低 8 位未到达任何入口/clobber）”，导致根函数 `FUN_2e6190` 被赋予 64 位 `RAX` 返回，强迫 `FUN_2ada30` 返回 `{ i64, i32 }`（拉出 `RDX.clobber_read128`）。

## 2. 修复方案（全部位于 `lib/passes/register/NativeRegisterDemandAnalysis.cpp`）

1. **修复非 bit-0 起点入口传播与 `isProvenCalleeSavedFrameStore` 低位条件**：
   - 在 `addEntryDemanded`（L2480–2555）中：在 `!Options.Sound` 模式下，仅当拟向 caller 传播的新增入口掩码所在寄存器的当前有效形参掩码覆盖 bit 0（`paramMask[0]` 为 1，或 `closedReturnEntry` 为真且覆盖 bit 0）时，才向 caller 的 `call_in` 反向传播（注意 `EntryObserved` 仍如实记录，不丢失信息）；
   - 在 `isProvenCalleeSavedFrameStore`（L695）中：在 `!Options.Sound` 模式下，将 `!rawUse.isZero()` 放宽为 `!(rawUse & lowByte).isZero()`（低 8 位未作为入口使用，即不会成为形参；若 `Options.Sound` 为真保持原 `!rawUse.isZero()`）。
2. **扩展 `isProvenCalleeSavedFrameStore` 支持多跳 / PHI / 位拆分重组 + 到达写（Reaching Stores）**：
   - 在 `NativeRegisterDemandAnalysis` 中新增 helper `provenPreservedCalleeSavedGlobal(llvm::Value *value, llvm::Function &function, llvm::AllocaInst *frame, ...)`（带 `visiting` 环保护与深度上限）：
     - 若 `value` 是 `notdec.reg.entry`（覆盖某 `Abi.Unaffected` 寄存器，且 `MayBeDefined == 0`、`(!Options.Sound ? !(rawUse & lowByte) : rawUse.isZero())`），返回该 `GlobalVariable*`；
     - 若 `value` 是 `PHINode` / `SelectInst`：所有非自环 incoming 必须解析到**同一个** preserved `GlobalVariable*`；
     - 若 `value` 是 `CastInst`（`ZExt`/`Trunc`）或常量移位/拼接（`Or`/`Shl`/`LShr`）：所有非常量操作数必须解析到同一个 preserved `GlobalVariable*`；
     - 若 `value` 是从同帧 `frame` 常量安全槽位（无 `ptrtoint` 偏移落入 `[off, off+size)`）的 `LoadInst`：调用已有 `collectReachingFrameStores`（按反向 CFG 只查**到达写**，绝不把 `bb_265480` 后续复用的写混进来！），要求到达写非空且全部到达写递归解析到同一个 preserved `GlobalVariable*`；
   - `isProvenCalleeSavedFrameStore` 只需校验目标槽在 `frame` 上无重叠 `ptrtoint` 逃逸，且 `provenPreservedCalleeSavedGlobal(store.getValueOperand(), ...)` 返回非空。
3. **修复 `exitValueHasAnyKnownVoidClobber` 内部 callee 递归（L2183）**：
   - 新增深度参数 `unsigned depth = 0`（上限 `6`，与判据 B 一致），L2183 改为调用 `exitRegisterHasAnyKnownVoidClobberPath(*callee, global, visitedFunctions, depth + 1)`；
   - 注意在 `visitedFunctions` 上防环（进入函数前插入，或按路径防环），且保持对“低字节未被 callee 定义 → 透传回 `boundary->Value`”的现有保护不变。
4. **扩展 `initializeAbiReturnLive` 判据 B 覆盖调用后非主输出寄存器高位 clobber（`FUN_2e6190`）**：
   - 当 `!narrowHighBits && width >= 32` 时，除检查 `exitUpperBitsReachPreservedCalleeSavedEntry` 外，再检查：
     - 出口 `[8:32)` 沿 `phi`/`select`/`cast`/`and`/`or`/`shl`/`lshr` 到达某条 `CallOut` 节点，其 `boundary->Global != global`（例如 `RDX`，即不是主返回寄存器 `RAX`），且该调用可能改写 `boundary->Global`（内部 callee 的 `MayBeDefined` 覆盖 `[8:32)`，或未知/间接调用的非 preserved ABI 寄存器）；
     - 同时校验**安全边界**：出口低 8 位 `[0:8)` **不**到达该非主寄存器（或任意 `Entry`/同调用 `CallOut`），并且入口 `MayBeEntry` 低字节为 0（低 8 位一定已本地定值）；
     - 满足时置 `narrowHighBits = true`，仅注入 `RAX[0:8]` 出口活跃性。

## 3. 分解实施步骤（Wave 1，交由 `dsh` 在主 worktree `/sn640/NotDec/external/NotDec-bin2llvm` 执行，与 Plan 1 零文件冲突并行！）

- **范围**：仅允许修改 `lib/passes/register/NativeRegisterDemandAnalysis.cpp` 与 `tests/native_register_demand_test.cpp`；禁止修改 `logs/`、禁止 `git commit`/`git push`、禁止重链 `notdec-native-llvm`、禁止跑全量 `ctest`。
- **步骤**：
  1. 阅读 `lib/passes/register/NativeRegisterDemandAnalysis.cpp` L649–725、L1405–1493、L1643–2210、L2475–2560；
  2. 按 §2 实现 4 项修复（注意严格遵守只读约束：`IrUnchanged == true`）；
  3. 在 `tests/native_register_demand_test.cpp` 新增 4 项单测：
     - callee 仅在 `R12[8:32)` 有 `MayUseEntry = 0xFFFFFF00`（`MayBeDefined = 0`）且带序言 `store %R12.entry, frame`，默认模式下不把 `R12[8:32)` 传播给 caller 的 `call_in`、不拉活 caller 的 `RAX[8:32)`；
     - 逃逸帧上的多跳 callee-saved 保存（`entry` 存 `+80` → 分支 reload → `PHI` → 重存 `+96`，随后 `+80` 被复用作普通局部变量；以及 32 位拆分重组重存）在 Phase 2 中被豁免，不拉出 `EntryDemanded`；
     - 2 跳根函数 `root -> mid -> qfree(void)`（`mid` 另有早退返回常量路径）被正确门控为无 `RAX` `LiveOut`；
     - 根函数调用子函数后执行 `setg dl; mov eax, edx; ret`（`RDX[8:32)` 来自调用 clobber，低 8 位本地定值）被收窄为 `LiveOut[RAX] = 0xFF`（不拉活子函数 `RDX` 返回槽）；
  4. 轻量验收：`ninja -C build native_register_demand_test && build/bin/native_register_demand_test` 退出码 0。

## 4. 实测与验收记录

### 4.1 实施提交
- **`fc6fea3`**（主 worktree `dsh` 执行，编排者审计通过提交）：
  - `lib/passes/register/NativeRegisterDemandAnalysis.cpp`：
    1. `addEntryDemanded` 在 `!Options.Sound` 下仅当有效形参掩码覆盖 bit 0 才向 caller 的 `call_in` 反向传播（若 bit 0 后续变 1 则一次性补传完整 `EntryDemanded`）；`isProvenCalleeSavedFrameStore` 在 `!Options.Sound` 下放宽为低 8 位未用；
    2. 新增 `provenPreservedCalleeSavedGlobal` 与逃逸帧惰性 `indexFrameStoresForBase` + `collectReachingFrameStores`（预算耗尽返回 `false`），支持多跳 / `PHI` / `Select` / 位拆分重组 callee-saved 重保存豁免；
    3. `exitValueHasAnyKnownVoidClobber` L2183 改调 `exitRegisterHasAnyKnownVoidClobberPath`（`depth <= 6` + 路径 `visitedFunctions` 防环）；
    4. 扩展 `initializeAbiReturnLive` 判据 B 识别调用后非主整型输出寄存器（如 `RDX`）高位 `[8:32)` clobber 的根 `bool` 返回并收窄为 `i8`；
  - `tests/native_register_demand_test.cpp`：新增 4 项回归单测并全部通过。

### 4.2 验收结果（合流 `679209a`，LLVM 22 verify 通过）
- **单测**：`native_register_demand_test` 全绿（含 4 项新增单测）；
- **`hexx64.so` 真实 IR 抽检（`/tmp/m6-hexx-hints.ll`）**：
  - `FUN_b1d70`、`FUN_ee530`、`FUN_edd30`、`FUN_deca0` 全部还原为真实 `i8`（`bool`）返回，4 条 `entry.gap_read` 彻底归零；
  - `FUN_2655b0`、`FUN_26de30`、`FUN_2792f0`、`FUN_27c6d0`、`FUN_27fab0`（`RBX`/`R12`）与 `FUN_296b70`（`RBX`）全部 **11 条**多跳 callee-saved 重保存读彻底归零；
  - `FUN_2478f0`、`FUN_2857d0`、`FUN_2aa790`、`FUN_305d90` 全部 **12 条**传递性 `void` 尾调 `RAX.clobber_read` 彻底归零；
  - `FUN_2e6190` 还原为 `i8`（`bool`）返回，`FUN_2ada30` 从 `{ i64, i32 }` 还原为真实 `i64` 返回，`%RDX.clobber_read128` 彻底归零。
  - 全部 **28 条**目标读 **28/28 归零**！
