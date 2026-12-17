# 最近 Commit 审查缺陷逐项修复计划

> 用户原始 prompt：
> 1. "回顾一下最近的一些 commit，思考代码写得对不对"
> 2. "参考workflow/Reviewer.md的流程，按照推荐的方式和顺序逐个修复吧。只需要规划，让dsh去具体执行。"

## 总体计划（按推荐顺序逐个在独立 worktree 执行、审计并线性合流）

本轮修复不涉及 `Arch2.md` 分析阶段的增减，全部属于静态分析 soundness / 边界缺陷修复（Reviewer 阶段 D 情况 1）。按模块和影响面拆分为 3 个正交工单顺序推进：

1. **工单 1（寄存器侧）**（branch: `fix/reg-review-soundness`）
   - `RegisterSummarySupport.cpp`：`entrySlotToNativeFrameKey` 在同时存在 `notdec_stack.native` 与 `notdec_stack.shadow.*` 时对 `entryKey.Offset >= 0` 错映射到 `native` 帧越界偏移的问题。
   - `NativeRegisterDemandAnalysis.cpp`：`provenPreservedCalleeSavedGlobalImpl` 共归纳回边未校验 `maxObservedBits` 扩张（`phi` + `lshr` 反例）、`And` 常量 0 掩码误当无限制、及菱形 DAG 无步数保护问题。
   - `NativeRegisterInterfaceRewrite.cpp`：`isPurePreservedCalleeSavedSaveValue` 补齐与 Phase 2 对称的 `maxObservedBits` 跟踪、回边宽度校验以及深度/步数保护。
2. **工单 2（Win64 / Pcode 侧）**（branch: `fix/win64-pcode-review-soundness`）
   - `NativeStackFrame.cpp`：`foldWin64ChkstkCalls` 对 `IRBuilder::CreateAdd` 强转 `BinaryOperator*` 的常量折叠崩溃/UB。
   - `NativeStackCanaryCleanup.cpp`：`saltValuesEquivalent` 忽略函数调用 clobber 与检查区间错误；`cleanupWin64GsCallSite` 先无条件删 `call` 再检查 `RCX` 是否死。
   - `PcodeLowererOps.cpp`：`lowerBinary` 移位算子先 `resize` 截断 `rhs` 再判 overshift 导致宽常量漏判。
3. **工单 3（AArch64 vararg 侧）**（branch: `fix/aarch64-vararg-review-soundness`）
   - `NativeVarArgRewrite.cpp`：`llvm.va_start` 插入点支配关系修复、`scanScratchRegisterUses` 对 `x0..x8` 误删修复、入口保存前寄存器覆写校验与保存区非序言 store 护栏、`isFoldedGrTopMinus8PointerForAnyWindow` GEP 复制粘贴 bug、`matchFoldedGrTopMinus8Pointer` 位置校验、`isDeadFoldedAddressRegisterStore` GEP 偏移校验、以及相邻 `store i32 0` 误拒与 `savedGpCount==0 && savedFpCount==0` 误判修复。

---

## 工单 1：寄存器侧 Soundness 修复（`fix/reg-review-soundness`）

### 根因与精确修改规格

1. **`lib/passes/register/RegisterSummarySupport.cpp`（约 L126–L177）**
   - 根因：`entrySlotToNativeFrameKey` 在 `frame && frame->second <= 0`（函数存在 `notdec_stack.native`，`frame->second = -frameSize`）时只检查 `entryKey.Offset < frame->second`，没有检查上界 `entryKey.Offset < 0`。因此 Win64 shadow 槽（`entryKey.Offset` 在 `[8, 40)`）会被错映射到 `notdec_stack.native` 的越界偏移，直接跳过后续 `notdec_stack.shadow*` 桶匹配。
   - 修改：仅当 `entryKey.Offset >= frame->second && entryKey.Offset < 0` 时返回 `StackSlotKey{frame->first, entryKey.Offset - frame->second}`；否则 fall through 到下面的 `notdec_stack.shadow` / `notdec_stack.shadow.<offset>` 扫描循环。`else` 分支显式检查 `alloca->getName().starts_with("notdec_stack.shadow.")` 后再 `drop_front`。

2. **`lib/passes/register/NativeRegisterDemandAnalysis.cpp`（约 L1185–L1448）**
   - 根因：
     - `provenPreservedCalleeSavedGlobalImpl` 的 `visiting` 仅存 `const llvm::Value *`，遇回边直接返回 `true`，当环中包含 `lshr` 导致 `maxObservedBits` 扩张时（例如 `p = phi(entry(z8), lshr(p, 64))`，外层 `trunc p to i64`），回边以 `maxObservedBits=128` 命中栈上 `64` 位假设直接通过，属 unsound。
     - `And` 分支当 `maskConst->getValue().isZero()` 时 `activeBits == 0`，传入 `capObservedBits(current, 0)` 被误当成“不限制”。
     - 返回时 `visiting.erase(value)` 且无步数上限，深度 32 的菱形 DAG 可能退化为指数级回溯。
   - 修改：
     - 将 `visiting` 改为 `llvm::DenseMap<const llvm::Value *, unsigned>`（记录入栈时的 `maxObservedBits`，`0` 表示全宽/无上限）。遇回边时，仅当 `stackedBits == 0 || (maxObservedBits != 0 && maxObservedBits <= stackedBits)` 才返回 `true`，否则返回 `false`。
     - `And` 分支若 `activeBits == 0` 直接返回 `false`。
     - 增加 `unsigned &visitedSteps` 预算（上限如 `512`），超限时保守返回 `false`。

3. **`lib/passes/register/NativeRegisterInterfaceRewrite.cpp`（约 L230–L495, L755–L775）**
   - 根因：`isPurePreservedCalleeSavedSaveValue` 与 `frameLoadReadsPureReachingStores` 未同步实现 `maxObservedBits` 跟踪、回边宽度校验与深度/步数上限，导致：
     - `trunc(load i256 @z8 to i64)`、`and(partial_read @z8 0 128, 0xffffffffffffffff)` 在 `d8` 低 64 位 preserved 时 Phase 2 已抑制需求但 Phase 3 删不掉死保存；
     - 无深度/步数上限，深层菱形 DAG 有指数级回溯风险。
   - 修改：
     - 为 `isPurePreservedCalleeSavedSaveValue` 与 `frameLoadReadsPureReachingStores` 增加 `unsigned maxObservedBits`、`unsigned depth`（上限 32）、`unsigned &visitedSteps`（上限 512），并将 `visiting` 改为 `llvm::DenseMap<const llvm::Value *, unsigned>`（回边宽度校验规则与 Phase 2 完全一致）。
     - 在 `load @global` 与 `partial_read`（`BitOffset == 0`）叶节点按 `effectiveBits = (maxObservedBits > 0 && maxObservedBits < readWidth) ? maxObservedBits : readWidth` 构造 `effectiveMask`，校验 `(preservedMask & effectiveMask) == effectiveMask`。
     - 在 `Trunc`/`ZExt`/`And`/`Shl`/`LShr` 同步维护 `maxObservedBits`（`And` 掩码 0 返回 `false`、`Shl` 移出观察范围返回 `false`、`LShr` 累加 `shift` 扩宽 `maxObservedBits`）。

### 允许修改的文件白名单
- `lib/passes/register/RegisterSummarySupport.cpp`
- `lib/passes/register/NativeRegisterDemandAnalysis.cpp`
- `lib/passes/register/NativeRegisterInterfaceRewrite.cpp`
- `tests/native_register_demand_test.cpp`
- `tests/native_register_interface_test.cpp`

### 单元测试规格
- `tests/native_register_demand_test.cpp`：
  1. 负例：循环 PHI + `lshr 64` 移入 `z8[127:64]` 再 `trunc to i64` 存逃逸帧槽，必须拒绝证明为 preserved callee-saved 保存。
  2. 负例：`and (entry @z8), 0` 必须拒绝。
  3. 正例：同函数同时存在 `notdec_stack.native` 与 `notdec_stack.shadow.8` 时，`entry_sp + 8` 上的 callee-saved 保存/恢复能正确映射到 `notdec_stack.shadow.8`（避免被错映射到 `native` 帧越界偏移）。
- `tests/native_register_interface_test.cpp`：
  1. 正例：`trunc i256 (load i256, ptr @z8) to i64` 与 `and (partial_read @z8, 0, 128), 0xffffffffffffffff` 存帧槽，在 `d8` 低 64 位 preserved 时死保存被清除且无残留 `@z8` 读。
  2. 负例：`trunc i256 (lshr (load i256, ptr @z8), 64) to i64` 及循环 PHI `lshr 64` 存帧槽，在仅 `d8` 低 64 位 preserved 时必须保留帧保存（不得误删）。

### 轻量验收命令
- `ninja -C build native_register_demand_test native_register_interface_test native_pe_test`
- `./build/bin/native_register_demand_test`
- `./build/bin/native_register_interface_test`
- `./build/bin/native_pe_test`

### 工单 1 验收与合流结论（已通过）
- 实际修改文件：`lib/passes/register/RegisterSummarySupport.cpp`、`lib/passes/register/NativeRegisterDemandAnalysis.cpp`、`lib/passes/register/NativeRegisterInterfaceRewrite.cpp`、`tests/native_register_demand_test.cpp`、`tests/native_register_interface_test.cpp`（无越界文件）。
- 独立复跑结果：
  - `./build/bin/native_register_demand_test`：exit 0（含 `testAArch64D8LoopLshrRejectsPreservedDemand`、`testAArch64D8ZeroAndRejectsPreservedDemand`、`testWin64ShadowEntrySlotMapsToShadowAlloca`）
  - `./build/bin/native_register_interface_test`：exit 0（含 `testAArch64D8TruncLoadAndPartialReadMaskDeadSaves`、`testAArch64D8HighSliceAndLoopLshrSavesKept`）
  - `./build/bin/native_pe_test`：exit 0（`107 passed, 0 failed`）
- 审计结论：回边宽度校验（`stackedBits == 0 || (maxObservedBits != 0 && maxObservedBits <= stackedBits)`）、`And` 零掩码拒绝、512 步预算、Phase 2/3 对称性及 `entrySlotToNativeFrameKey` 上界修复均符合预期，线性快进合入 `main`。
