# CalleeSavedSaveAnalysis 中 `Or` 跳过高位 `Shl` 无关操作数修复计划

## 用户原始 Prompt
> C. 同时继续 AArch64 52 条 / MSVC 8 条残留读：先用 --register-read-audit / --register-read-trace 分诊（AArch64 top: sp 11、x28 10，case du/tac/csplit/expr/nl/ptx 等；MSVC: RSP 6、O2/strcat 等），简单明确根因派 dsh 到独立 worktree 修，独立只读复审后合流；复杂/涉及架构分析步骤变化的写规划和 worktrees/messages.md，继续做其它工作。

## 1. 归属判定与根因分析

- **归属**：`CalleeSavedSaveAnalysis.cpp` 中 `Or` 指令在窄观察位宽（`observedBits > 0`）下未跳过高位 `Shl` 无关操作数的纯 bug 修复（不增减 `Arch2.md` 分析阶段，属于 Reviewer 阶段 D 情况 1）。
- **现象**：AArch64 `du`/`csplit`/`expr`/`nl`/`ptx`/`tac` 的 `FUN_1b610` 同构函数（6 处 `x28`）以及 `who` 的 `FUN_26d8`（`x27`）中，preserved callee-saved 寄存器的封闭死保存/恢复环未被 `eraseDeadNativeFrameSaves` 清除。
- **精确根因**：
  1. 在 `register-interface-rewrite`（PHI 合并前），64 位保存值由低 32 位与高 32 位拼装而成：`S1 = or disjoint (shl (zext hi32), 32), (zext lo32)`，`S3` 同型。
  2. `eraseDeadNativeFrameSaves` 校验 `S3` 时，`S3` 的低 32 位支路经 `zext` → `phi` → `trunc i64 %load to i32` 以 `observedBits = 32` 要求 `%load`，再经 `collectFrameLoadReachingStores` 以 `observedBits = 32` 要求到达写 `S1` 的值。
  3. `lib/passes/register/CalleeSavedSaveAnalysis.cpp:193-209` 处理 `Or` 时无条件将所有非常量操作数以 `observedBits = 32` 压入工作表，导致 `S1` 的高位项 `shl(..., 32)` 以 `observedBits = 32` 展开并命中 `CalleeSavedSaveAnalysis.cpp:242-244`（`observedBits <= shift`）直接 `return nullptr`。
  4. `S3` 因此被拒出 `candidateStores`，随后 `NativeRegisterInterfaceRewrite.cpp:830-845` 的 `overlapsNonCandidateStore` 把同槽 `[296, 304)` 的 `S1`/`S2` 一并踢出，整环残留。

## 2. 精确修改规格

### 允许修改的文件白名单
1. `lib/passes/register/CalleeSavedSaveAnalysis.cpp`
2. `tests/native_register_interface_test.cpp`

### 修改细节
1. **`lib/passes/register/CalleeSavedSaveAnalysis.cpp`**：
   - 在 `Or` 分支（约 L193–209）：当 `observedBits != 0` 且某个操作数为 `BinaryOperator::Shl` 且其右操作数为常量移位量 `shift >= observedBits`（或 `shift >= operandWidth`）时，该操作数在低 `observedBits` 位上恒为 0，对当前观察位宽无任何贡献，直接跳过不要求（不计入 `sawNonConstant`）。
   - 保持 `Shl` 分支自身的 `if (observedBits != 0 && observedBits <= shift) return nullptr;` 不变，同时保持 `if (!sawNonConstant) return nullptr;` 护栏：若 `Or` 的所有操作数均为常量或高位无关 `Shl`，仍返回 `nullptr` 拒绝。
   - **再展开边记录修正**（约 L105–116）：将 `dependents` 边去重从 `firstExpansion` 改为按 `(operand, value)` 对去重（例如 `llvm::DenseSet<std::pair<const llvm::Value *, const llvm::Value *>> recordedEdges;`），确保当 `Or` 先以 `observedBits = 32` 展开跳过 `Shl`、后续再因高半支路以 `observedBits = 64` 重新展开并要求 `Shl` 时，`Shl -> Or` 的依赖边仍能正确登记，避免 `reachableFromBase` 漏边。
2. **`tests/native_register_interface_test.cpp`**：
   - 新增正例 `testAArch64ClosedCycleSplitHiLoOrShlErased`：构造与 `du::FUN_1b610` 同构的 split low32/high32 拼装封闭死保存/恢复环（`S1`/`S3` 均用 `or disjoint (shl (zext hi32), 32), (zext lo32)`，`S3` 的低 32 位 `trunc` load 到达 `S1`）；验证 `register-interface-rewrite` 完整清除该 `x28` 封闭死环及 `@x28` 读，且 `verifyFunction` 通过。
   - 新增负例 `testAArch64ClosedCycleSplitHiLoOrShlNonPreservedHiKept`：同构 `S1` 的高位 `shl` 混入非 preserved 寄存器（如 `x0`），验证 `S1`（按 64 位证明）被拒绝且同槽环不被误删。

## 3. 轻量验收标准

1. `ninja -C build native_register_interface_test` 编译 0 错误；
2. `./build/bin/native_register_interface_test` 退出码 0；
3. 禁止重链 `notdec-native-llvm` 或跑全量 `ctest`。

## 4. 独立复审与验收结果（2026-12-21）

- **改动摘要**：
  - `lib/passes/register/CalleeSavedSaveAnalysis.cpp`（+52/-11）：
    1. `Or` 分支在 `observedBits != 0` 时，跳过 `operandWidth != 0 && shift < operandWidth && shift >= observedBits && !shl->hasNoSignedWrap()` 的常量左移操作数（若带 `nuw`，额外要求被移位操作数是 `ZExtInst` 且 `srcBitWidth + shift <= operandWidth`，保证数学上永不溢出产生 poison），不计入 `sawNonConstant`；`shift >= operandWidth`（LLVM poison）及不安全的 `nsw`/`nuw` 仍落入 `requireOperand` 由 `Shl` 分支拒绝。
    2. `dependents` 正向边改为按 `(operand, user)` 对用 `DenseSet` 去重，取代 `firstExpansion` 门控，避免先窄后宽再展开时漏边。
  - `tests/native_register_interface_test.cpp`（+333）：新增 `testAArch64ClosedCycleSplitHiLoOrShlErased`、`testAArch64ClosedCycleSplitHiLoOrShlNonPreservedHiKept`、`testCalleeSavedSaveAnalysisOrShlGuard`（含 overwide `shl i64 ..., 64`、`nsw`/`nuw` 护栏负例）。
- **独立只读复审**：首轮独立只读 `dsh` 复审（`/tmp/dsh-callee-saved-or-shl-review.jsonl`）指出 `shift >= operandWidth` poison 边界与 `nsw`/`nuw` 标志风险，已在第二轮工单（`/tmp/dsh-callee-saved-or-shl-fix2.jsonl`）完整加固并补齐负例单测。
- **独立复跑验证**：
  - `native_register_interface_test`：退出码 `0`；
  - `native_register_demand_test`：退出码 `0`；
  - 真实样本增量验证（AArch64 `O1/du`，输入 `/tmp/du-stages/002-local-register-ssa-after.bc` `--start-stage register-interface-rewrite`）：
    - `reads`: `6 -> 2`（`FUN_116a8` 的 `x23`/`x24`/`x26` 与 `FUN_1b610` 的 `x28` 全部清零，仅余 `FUN_1e6d0`/`FUN_1fb78` 的 `sp=2` VLA 读）；
    - LLVM 22 `llvm-as` + `opt -passes=verify`：`DU_VERIFY_OK`。

