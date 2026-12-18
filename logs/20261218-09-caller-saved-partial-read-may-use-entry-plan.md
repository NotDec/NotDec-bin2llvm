# 修复 Caller-Saved 窄入口寄存器 partial_read 存传出栈实参槽漏记 MayUseEntry 的计划

## 用户原始 Prompt
> /goal 作为 Reviewer 持续迭代推进 NotDec-bin2llvm，遵循 AGENTS.md、Arch2.md、workflow/Reviewer.md 和 workflow/DSH-AGENT.md。连续 2 轮无新静态根因或仅剩待审批项则停止。

## 1. 归属判定与根因分析

- **归属**：`NativeRegisterSummary` 效应事实 `MayUseEntry` 漏记 bug（不增减 `Arch2.md` 分析阶段，属于 Reviewer 阶段 D 情况 1）。
- **现象**：在 `9501f6a` 的 AArch64 106 样本中，`date`/`dir`/`ls`/`pr`/`touch`/`vdir` 6 个样本的 `nstrftime`（`FUN_10148`）全部丢失第 6 个参数 `int ns`（`w5` / `x5[0:32)`）并残留 `%x5.entry.gap_read = partial_read(@x5, 0)`（全量 6 条 `x5` 读）。
- **根因**：
  1. `FUN_10148` 读取 `w5`（`%w5 = call i32 @notdec.partial_read.i64.i32(ptr nonnull @x5, i64 0)`）并直接写入本地栈帧偏移 `8`（`store i32 %w5, ptr %notdec_stack.native.ptr18`），作为传出栈实参传给内部 callee `FUN_e960`；本函数内没有 `load (frame+8)`。
  2. `lib/passes/register/RegisterSummaryFlow.cpp:603-607`：
     ```cpp
     bool feedsDeadFrameSlot =
         partialReadFeedsOnlyDeadFrameSlots(*call) &&
         !partialReadFeedsLoadedFrameSlot(*call);
     if (unitIt != Units.end() && !isIgnored(unitIt->second, Options) &&
         !feedsDeadFrameSlot)
     ```
     `feedsDeadFrameSlot` 未限定仅适用于 callee-saved 寄存器（`canTrackSavedEntryRegister(partialRead->Global)`），误将 caller-saved 参数寄存器 `x5` 写入传出栈实参槽当成了“死保存槽”，跳过了 `MayUseEntry` 记账。
  3. 到 Phase 2/3 时，`EntryDemanded` 正确识别到 `x5[0:32)` 被 `FUN_e960` 的栈实参消费，但 `paramMask = (EntryDemanded & MayUseEntry)` 因 `MayUseEntry(x5) == 0` 拒绝建形参，只能退回 `%x5.entry.gap_read`。

## 2. 精确修改规格

### 允许修改的文件白名单
1. `lib/passes/register/RegisterSummaryFlow.cpp`
2. `tests/native_register_interface_test.cpp`

### 修改细节
1. **`lib/passes/register/RegisterSummaryFlow.cpp`（约 L600–L615）**：
   - 将 `feedsDeadFrameSlot` 限定为仅对 callee-saved 寄存器生效：
     ```cpp
     bool feedsDeadFrameSlot =
         canTrackSavedEntryRegister(partialRead->Global) &&
         partialReadFeedsOnlyDeadFrameSlots(*call) &&
         !partialReadFeedsLoadedFrameSlot(*call);
     ```
   - 说明：对于未逃逸且无读取的 caller-saved 帧槽（如 `-O0` 死参数存栈），Phase 2 `NativeRegisterDemandAnalysis` 的使用闭包不会把该槽拉进 `EntryDemanded`，因此不会产生假形参；而当该槽确实作为传出栈实参或逃逸帧内容被消费时，`MayUseEntry` 与 `EntryDemanded` 共同闭合，正确恢复形参。
2. **`tests/native_register_interface_test.cpp`**：
   - 新增正例单元测试 `testAArch64CallerSavedPartialReadToOutgoingStackArgBecomesParam`（并注册到 `main()`）：构造 AArch64 内部函数 `wrapper`（读 `partial_read(@x5, 0, 32)` 存入 `notdec_stack.native` 传出栈实参槽后调用读该栈参数的内部 `callee`）及 `caller`（写 `x5` 后调 `wrapper`）；验证经 `local-register-ssa` + `register-interface-rewrite` 后，`wrapper` 正确恢复 `x5`（`i32`）形参、无 `@x5` 残留读且 `verifyModule` 通过。

## 3. 轻量验收标准

1. `ninja -C build native_register_interface_test native_register_demand_test` 编译 0 错误；
2. `./build/bin/native_register_interface_test` 与 `./build/bin/native_register_demand_test` 退出码 0；
3. 禁止重链 `notdec-native-llvm` 或跑全量 `ctest`。

## 4. 实施、复审与验收结果（2026-12-18）

- **改动文件**：
  - `lib/passes/register/RegisterSummaryFlow.cpp`（+1）：将 `feedsDeadFrameSlot` 限定为 `canTrackSavedEntryRegister(partialRead->Global) && partialReadFeedsOnlyDeadFrameSlots(*call) && !partialReadFeedsLoadedFrameSlot(*call)`。
  - `tests/native_register_interface_test.cpp`（+201）：新增 `testAArch64CallerSavedPartialReadToOutgoingStackArgBecomesParam`（经先红后绿验证，恢复 `i32 x5.arg` 且消除 `@x5` 残留读）。
- **二次审计与独立复测**：
  - `git diff` 审计通过（无越界文件）；
  - `./build/bin/native_register_interface_test` 与 `./build/bin/native_register_demand_test` 独立复跑全部 PASS（exit 0）。
- **提交前独立只读 `dsh` 复审（`/tmp/dsh-caller-saved-mayuse-review.jsonl`）**：
  - **主改动通过**：确认默认三阶段路径对未逃逸死保存不会产生多余形参、`RegisterSummarySignature.cpp:28` 不需要同步，单测有效覆盖目标回归。
