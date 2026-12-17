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

---

## 工单 2：Win64 / Pcode Soundness 修复（`fix/win64-pcode-review-soundness`）

### 根因与精确修改规格

1. **`lib/passes/stack/NativeStackFrame.cpp`（约 L4695–L4728）**
   - 根因：`foldWin64ChkstkCalls` 对 `addBuilder.CreateAdd(sub->getOperand(0), negFrameSize, "")` 的返回值直接执行 `llvm::cast<llvm::BinaryOperator>`。当 `sub->getOperand(0)` 为常量时，`IRBuilder` 的 `ConstantFolder` 会折叠返回 `llvm::ConstantInt*`，导致 Debug assert 崩溃 / Release 类型混淆 UB。
   - 修改：用 `llvm::Value *add = addBuilder.CreateAdd(...)` 接收，仅在 `if (auto *addInst = llvm::dyn_cast<llvm::Instruction>(add))` 时调用 `takeName(sub)` 与 `setDebugLoc(sub->getDebugLoc())`。

2. **`lib/passes/stack/NativeStackCanaryCleanup.cpp`（约 L1395–L1445, L3635–L3666, L3930–L4085）**
   - 根因 A：`saltValuesEquivalent` 依赖 `registerUnmodifiedBetween`（该函数显式忽略所有 `CallBase`，仅适用于 callee-saved/栈指针），但 `saltValuesEquivalent` 允许任意带 `notdec.register` 的寄存器（含 volatile 寄存器如 `RAX/RCX/...`），且检查区间为 `[slotStore, slotLoad]` 而非 `[lhsLoad, rhsLoad]`，漏检了 `[lhsLoad, slotStore]` 与 `[slotLoad, rhsLoad]` 之间对 salt 寄存器的修改（例如尾声先 `load` 槽再 `add rsp, 0x40` 再 `xor rcx, rsp`）。
   - 修改 A：在 `saltValuesEquivalent` 中（1）仅允许 Win64 callee-saved 或栈指针寄存器（可通过 `abi` 的 `Unaffected` / `StackPointer` 判定，或检查 Win64 callee-saved 集合 `{RSP, RBP, RBX, RDI, RSI, R12, R13, R14, R15}`）；（2）将 `registerUnmodifiedBetween` 的检查区间修正为 `registerUnmodifiedBetween(*lhsLoad, *rhsLoad, *lhsGlobal)`。
   - 根因 B：`cleanupWin64GsCallSite` 在第 4067 行无条件删除 `call __security_check_cookie` 后，才在 4073 行检查 `rcxStore` 是否死。因为 `__security_check_cookie` 会执行 `rol rcx, 16`，若 `call` 之后存在读取 `RCX` 的路径，删掉 `call` 而保留 `rcxStore` 会导致后续代码读到未旋转的值。
   - 修改 B：在删除 `call` 之前（最好直接在 `matchWin64GsCookieCallSite` 或 `cleanupWin64GsCallSite` 入口）验证 `call` 之后 `RCX` 必然死亡（复用 `registerStoreDeadAfterRemoval` 的底层逻辑，从 `call` 之后开始扫描）；若 `RCX` 在 `call` 之后仍活跃，保守跳过该调用点（不删 `call`）。

3. **`lib/core/PcodeLowererOps.cpp`（约 L745–L815）**
   - 根因：`lowerBinary` 在 `switch` 前统一执行 `rhs = resize(read(op.Inputs[1]), op.Output->Size)`。在 Sleigh 语义中移位量 `Inputs[1]` 允许宽于 `Output`（如 `i8` 左/右移 `i32 256`），先截断会把 `256` 截成 `i8 0`，逃过 `rhsConst->getValue().uge(bitWidth)` 检查，产出 `lshr %lhs, 0` 而非按 Sleigh 语义折为 `0`。
   - 修改：对 `PcodeOpCode::IntLeft`、`PcodeOpCode::IntRight`、`PcodeOpCode::IntSRight`，先取未截断的 `llvm::Value *rhsRaw = read(op.Inputs[1])`；若 `rhsRaw` 是 `ConstantInt`，直接用 `rhsRaw->getValue().uge(bitWidth)` 判定 overshift 并折叠；仅在未 overshift（或非常量）时再 `resize(rhsRaw, op.Output->Size)` 发射移位指令。

### 允许修改的文件白名单
- `lib/passes/stack/NativeStackFrame.cpp`
- `lib/passes/stack/NativeStackCanaryCleanup.cpp`
- `lib/core/PcodeLowererOps.cpp`
- `tests/native_pe_test.cpp`
- `tests/pcode_to_llvm_test.cpp`

### 单元测试规格
- `tests/pcode_to_llvm_test.cpp`：
  - 宽移位量常量 overshift：`i8` 配合 `const:4 = 256`（以及 `257`）执行 `INT_LEFT` / `INT_RIGHT` / `INT_SRIGHT`，验证不会因截断漏判，分别折为 `0`、`0`、`ashr i8 %lhs, 7`。
- `tests/native_pe_test.cpp`：
  - `foldWin64ChkstkCalls` 常量 `sub i64 0, %rax_load` 不崩溃且正确折叠。
  - Win64 `/GS` 负例 1：序言与尾声用 volatile 寄存器（如 `RAX`）做 salt 且中间存在 `call @foo()`，必须拒绝清理。
  - Win64 `/GS` 负例 2：尾声在 `slotLoad` 与 `epilogueSaltLoad(RSP)` 之间修改了 `RSP`，必须拒绝清理。
  - Win64 `/GS` 负例 3：`call @__security_check_cookie` 之后有 `load @RCX` 消费旋转后的 `RCX`，必须拒绝删掉该 `call`。

### 轻量验收命令
- `ninja -C build pcode_to_llvm_test native_pe_test native_register_stack_test`
- `./build/bin/pcode_to_llvm_test`
- `./build/bin/native_pe_test`
- `./build/bin/native_register_stack_test`

### 工单 2 验收与合流结论（已通过）
- 实际修改文件：`lib/passes/stack/NativeStackFrame.cpp`、`lib/passes/stack/NativeStackCanaryCleanup.cpp`、`lib/core/PcodeLowererOps.cpp`、`tests/native_pe_test.cpp`、`tests/pcode_to_llvm_test.cpp`（无越界文件）。
- 独立复跑结果：
  - `./build/bin/pcode_to_llvm_test`：exit 0（含 `testPcodeWideConstantOvershiftSemantics`）
  - `./build/bin/native_pe_test`：exit 0（`127 passed, 0 failed`，含 `testWin64ChkstkConstantSubFold` 与 `testWin64MsvcGsCookieCleanupGuardsSaltAndRcxLiveness`）
  - `./build/bin/native_register_stack_test`：exit 0
- 审计结论：`foldWin64ChkstkCalls` 安全接收 `llvm::Value *`、`isWin64StableSaltRegister` + `registerUnmodifiedBetween(*lhsLoad, *rhsLoad, ...)` + 支配/同块序校验、`registerDeadAfterInstruction(call, *rcxGlobal, &abi)` 前置守卫、以及 `lowerBinary` 移位前按原始 `rhsRaw` 判 overshift 均严密无误，线性快进合入 `main`。

---

## 工单 3：AArch64 vararg Soundness 与边界修复（`fix/aarch64-vararg-review-soundness`）

### 根因与精确修改规格

1. **`lib/passes/vararg/NativeVarArgRewrite.cpp` — `applyAArch64Plan`（约 L3518–L3550）**
   - 根因：`llvm.va_start` 插在 `window.OrderedFieldStores.front()`，但参数 `vaListPointer` 取自 `window.Fields[0]->getPointerOperand()`。当 5 个字段 store 乱序（如先写 `+24/+28` 再计算 `Fields[0]` 的 GEP）时，`va_start` 会插在 GEP 定义之前，触发 LLVM Verifier 支配错误。
   - 修改：在 `builder`（位于 `window.OrderedFieldStores.front()`）处直接从入口块 `plan.Frame` 构造 `vaListPointer`（`window.VaListOffset == 0` 用 `plan.Frame`，否则 `CreateInBoundsGEP(i8, plan.Frame, i64(window.VaListOffset))`），供 `va_start` 与 `CreateVAArg` 共用。

2. **`lib/passes/vararg/NativeVarArgRewrite.cpp` — `scanScratchRegisterUses`（约 L1259–L1299）**
   - 根因：AArch64 的 `x0..x18` 加入 `isCallerSavedScratchRegisterName` 后，遇 `ReturnInst` 只保护 `"RAX"`（漏保护 `x0..x7`），遇普通 `CallBase` 直接返回 `Safe`（漏保护未经覆写即流向调用实参的 `x0..x8`）。
   - 修改：`ReturnInst` 分支补充保护 AArch64 返回寄存器 `x0..x7`（返回 `Unsafe`）；`!isNativeHelperCall(*call)` 分支对 AArch64 实参/间接返回寄存器 `x0..x8` 返回 `Unsafe`（若调用前有覆写，前面 `StoreInst` 分支已提前返回 `Safe`）。

3. **`lib/passes/vararg/NativeVarArgRewrite.cpp` — 入口保存前覆写与保存区非序言 store 护栏（约 L2475–L2545, L3400–L3445）**
   - 根因：`collectAArch64EntrySaves` 未跟踪入口块中已写入的 `@x0..@x7`/`@z0..@z7`，可能把修改后的寄存器 spill 误当入口变参保存；保存区护栏仅检查重叠 `LoadInst` 未检查重叠非序言 `StoreInst`，若保存区在序言后被覆写，改写为 `va_start`/`va_arg` 会静默改变语义。
   - 修改：在 `collectAArch64EntrySaves` 中记录已写寄存器集合（`StoreInst` 与 `partial_write`），已写过的寄存器不再计为入口保存，同时在 GP `partial_read` 分支补齐 `read->BitOffset == 0`；在保存区护栏（L3404–L3443）同步拒绝任何与 `[gpStart, gpTop)` 或 `[vrStart, vrTop)` 重叠的非序言 `StoreInst`（排除 `entrySaveStoreSet` 自身）。

4. **`lib/passes/vararg/NativeVarArgRewrite.cpp` — `isDeadFoldedAddressRegisterStore`（约 L2350–L2385）**
   - 根因：后续覆写检查用 `accessPointerIsRegister`（基于 `getUnderlyingObject` 会剥掉 GEP），非零偏移 GEP store 可能被误判为完整覆写。
   - 修改：仅当 `otherStore->getPointerOperand()->stripPointerCasts() == global` 且写宽覆盖满宽时判定完整覆写；若经非零偏移 GEP 别名到 `global` 则保守返回 `false`。

5. **`lib/passes/vararg/NativeVarArgRewrite.cpp` — `matchFoldedGrTopMinus8Pointer` 与 `isFoldedGrTopMinus8PointerForAnyWindow`（约 L3005–L3170）**
   - 根因：`isGrTopLoad` 未检查 `grTopLoad->getParent() == window.Block` 及 `window.Fields[1]->comesBefore(grTopLoad)`；`isFoldedGrTopMinus8PointerForAnyWindow` 的 GEP `-8` 分支将 `intToPtr->getOperand(0)` 赋给 `integer` 后又落入 `sub 8` 检查，实际匹配了 `gr_top - 16`。
   - 修改：在 `isGrTopLoad` 中补齐同块与顺序检查；抽出共享 helper 或直接修复 GEP `-8` 分支，使其在匹配 `gep(inttoptr(grTopLoad), -8)` 时直接返回 `true`。

6. **`lib/passes/vararg/NativeVarArgRewrite.cpp` — 候选筛选与纯栈变参误判（约 L2700–L2825）**
   - 根因：任意相邻两个 `store i32 0` 栈写进入 `candidateKeys` 后在 `parseAArch64VaListBlock` 返回 `std::nullopt` 会直接 `return std::nullopt` 放弃整个函数；`*savedGpCountValue == 0 && *savedFpCountValue == 0` 无条件设 `savedGpCount = 1` 进入 folded 模式，误伤“8 个固定 GP 参 + 0 浮点变参”的合法纯栈变参函数。
   - 修改：`parseAArch64VaListBlock` 返回 `std::nullopt` 时跳过该无关候选（`continue`）而非放弃整个函数；`*savedGpCountValue == 0 && *savedFpCountValue == 0` 时仅当入口确实存在 `x7` 单槽 GP 入口保存（且不存在纯栈普通模式所需条件）时才启用 `foldedSingleGpVaArgMode`，否则保持 `savedGpCount = 0` 走普通纯栈变参模式。

### 允许修改的文件白名单
- `lib/passes/vararg/NativeVarArgRewrite.cpp`
- `tests/native_register_vararg_test.cpp`

### 单元测试规格（`tests/native_register_vararg_test.cpp`）
1. 正例：AArch64 `va_list` 5 个字段 store 乱序（先写 `+24/+28` 再计算 `Fields[0]` GEP 并写 `+0`），验证 `llvm.va_start` 插入后通过 LLVM verifier（支配关系合法）。
2. 正例：AArch64 函数除合法 `va_list` 外另有相邻两个 `store i32 0` 局部清零，验证不被误拒且正确改写。
3. 正例：AArch64 8 个固定 GP 参 + 0 浮点变参（`__gr_offs = 0`, `__vr_offs = 0` 且无 `x7` 变参保存），验证按普通纯栈变参改写而非误入 folded 模式失败。
4. 负例 1：AArch64 中转寄存器 `@x0` 写入后未经覆写直接流向 `ret` 或普通 `call`，验证不误删 `@x0` 的 store。
5. 负例 2：AArch64 入口块先改写 `@x7` 再存栈，或序言保存区在保存后被其他 `store` 覆写，验证保守拒绝改写。
6. 负例 3：AArch64 folded `va_arg` 中 `grTopLoad` 位于 `window.Fields[1]` 之前（或非零偏移 GEP 写别名到地址寄存器），验证保守拒绝。

### 轻量验收命令
- `ninja -C build native_register_vararg_test`
- `./build/bin/native_register_vararg_test`

### 工单 3 验收与合流结论（已通过）
- 实际修改文件：`lib/passes/vararg/NativeVarArgRewrite.cpp`、`tests/native_register_vararg_test.cpp`（无越界文件）。
- 独立复跑结果：
  - `./build/bin/native_register_vararg_test`：exit 0（全部 79 个顶层用例通过，含 9 个新增正/负例：`testAArch64VaListFieldsOutOfOrderIsRewritten`、`testAArch64UnrelatedAdjacentI32ZeroStoresAreIgnored`、`testAArch64FixedGpPureStackVarArgIsRewritten`、`testAArch64ScratchX0StoreBeforeReturnIsKept`、`testAArch64ScratchX0StoreBeforeCallIsKept`、`testAArch64OverwrittenX7EntrySaveIsRejected`、`testAArch64SaveAreaOverwrittenAfterPrologueIsRejected`、`testAArch64FoldedGrTopLoadBeforeFields1IsSkipped`、`testAArch64FoldedAddressStoreAliasedByGepIsSkipped`）。
- 审计结论：6 处 AArch64 vararg soundness 与边界修复全部符合规格，无越界改动，线性快进合入 `main`。
