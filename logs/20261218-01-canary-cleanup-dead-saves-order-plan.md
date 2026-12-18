# 晚期 Canary/栈帧清理后先化简再清死保存修复计划

## 用户原始 Prompt
> 1. 当前的bin2llvm方面接下来怎么继续推进，看看当前还存在什么问题
> 2. 作为Reviewer，都推进试试吧，让dsh去执行

## 1. 归属判定与根因分析

- **归属**：既有 Phase 3 收尾清理顺序缺陷（不增减 `Arch2.md` 分析阶段，属于 Reviewer 阶段 D 情况 1）。
- **现象**：在 `08edf6a` 的 AArch64 106 样本里程碑基线（`20261218-milestone-aarch64-all106-08edf6a`）中，残留寄存器读总计 `152` 条，其中 `z8(19) + z9(19) + x23..x28(39)` 合计超过一半（例如 `gcc13-aarch64/O1/du` 的 `FUN_b9ac` 残留 `z8`/`z9` 读）。
- **根因**（以 `du` 的 `FUN_b9ac` 为代表，已对照 `002-local-register-ssa-after.bc` 与 `003-register-interface-rewrite-after.bc` 验证）：
  1. `FUN_b9ac` 具有逃逸帧 `notdec_stack.native`，在缩包路径 `bb_ba3c`/`bb_ba48` 保存 preserved callee-saved `z8`/`z9` 低 64 位到偏移 `64`/`72`，在出口恢复并有 `__stack_chk_fail` 冷块 `bb_bba0` 将恢复值经 PHI 再次写回偏移 `64`/`72`。
  2. `lib/passes/register/NativeRegisterInterfaceRewrite.cpp:4981-4987` 的收尾顺序为：
     ```cpp
     (void)runNativeStackFrameCleanup(Module, cleanupOptions);
     (void)runNativeStackCanaryCleanup(Module);
     eraseDeadNativeFrameSaves(Module, Units, preservedCalleeSaved);
     runInterfaceSimplification(Module);
     ```
  3. `runNativeStackCanaryCleanup(Module)` 将 `__stack_chk_fail` 条件分支折为无条件跳转，使冷块 `bb_bba0` 变为不可达，但**不会自行删除不可达块及其内部的死 store / 死 PHI / 死恢复 load**。
  4. 紧接着调用的 `eraseDeadNativeFrameSaves` 仍然在函数 IR 中看到这些来自不可达冷块链条的恢复 `load`（`!load->use_empty()`），将其计入 `loadRanges`，导致 `read == true` 跳过 `bb_ba3c`/`bb_ba48` 中的死保存 `store`。
  5. 随后 `runInterfaceSimplification(Module)` 才删掉不可达冷块、死 PHI 与全部恢复 `load`，此时 `eraseDeadNativeFrameSaves` 已结束，导致完全无 reader 的 preserved callee-saved 死保存与入口寄存器读残留至最终 `out.ll`。

## 2. 精确修改规格

### 允许修改的文件白名单
1. `lib/passes/register/NativeRegisterInterfaceRewrite.cpp`
2. `tests/native_register_interface_test.cpp`

### 修改细节
1. **`lib/passes/register/NativeRegisterInterfaceRewrite.cpp`（约 L4980–L4988）**：
   - 记录 `bool postCleanupChanged = runNativeStackFrameCleanup(Module, cleanupOptions);`
   - `postCleanupChanged |= runNativeStackCanaryCleanup(Module);`
   - 若 `postCleanupChanged` 为真，在调用 `eraseDeadNativeFrameSaves(Module, Units, preservedCalleeSaved)` 之前先执行一次 `runInterfaceSimplification(Module)`，以删除刚暴露出来的不可达 `__stack_chk_fail` 冷块、死 PHI 与死恢复 `load`；
   - 随后继续执行 `eraseDeadNativeFrameSaves(Module, Units, preservedCalleeSaved)` 与 `runInterfaceSimplification(Module)`。
2. **`tests/native_register_interface_test.cpp`**：
   - **正例**：构造 AArch64 风格逃逸 `notdec_stack.native` 函数：
     - 保存 preserved callee-saved `z8` 低 64 位到帧偏移 `64`；
     - 尾声存在 `@__stack_chk_guard` 比较跳转至 `@__stack_chk_fail()` 冷块，且冷块通过 `load`（偏移 `64`）→ `phi` → `store` 吊住偏移 `64` 的恢复 `load`；
     - 验证运行完整 `register-interface-rewrite` 后，`@__stack_chk_fail` 不可达块、恢复 `load` 与逃逸帧上的 `z8` 死保存全部被清除，最终 IR 无 `@z8` 残留读且 `verifyFunction` 通过。
   - **负例**：相同保存与 canary 结构，但在正常可达返回路径上真实观测（例如通过 `ret` 或外部调用）偏移 `64` 的 `load`，验证不得误删偏移 `64` 的保存 `store`。

## 3. 轻量验收标准

1. `ninja -C build native_register_interface_test` 编译 0 错误；
2. `./build/bin/native_register_interface_test` 全部退出 0；
3. 禁止重链 `notdec-native-llvm` 或跑全量 `ctest`。

## 4. 实施、复审与验收结果（2026-12-18）

- **改动文件**：
  - `lib/passes/register/NativeRegisterInterfaceRewrite.cpp`（+23/-2）：记录 `runNativeStackFrameCleanup` 与 `runNativeStackCanaryCleanup` 的全部变更计数字段；当任一计数非零时，在 `eraseDeadNativeFrameSaves` 之前先执行一次 `runInterfaceSimplification(Module)` 清理不可达冷块、死 PHI 与死恢复 `load`。
  - `tests/native_register_interface_test.cpp`（+218）：新增正例 `testAArch64D8CanaryCleanupDeletesDeadSaveAfterSimplification` 与负例 `testAArch64D8CanaryCleanupKeepsObservedSave`。
- **二次审计与独立复测**：
  - `git diff` 审计通过（无越界文件）；
  - `./build/bin/native_register_interface_test` 独立复跑 PASS（exit 0）。
- **提交前独立只读 `dsh` 复审（`/tmp/dsh-canary-dead-saves-review.jsonl`）**：
  - 确认核心修复正确、无 soundness 隐患，既有 9+3 个变更计数字段全部覆盖，正例确实复现“缺中间化简则失败”的场景，负例有效防止误删。
  - 审阅提示的 `eraseOrphanPrologueCanaryStores` 未递增 summary 计数属既有统计细节，不影响本修复（删除孤儿 prologue store 不涉及释放恢复 `load`），暂不扩大修改范围。
