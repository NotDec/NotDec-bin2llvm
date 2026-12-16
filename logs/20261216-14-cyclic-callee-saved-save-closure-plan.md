# 逃逸帧循环 Callee-Saved 保存/恢复链协同归纳闭合计划（修复 `x23..x28`）

## 用户原始 Prompt
> 对，这些都按照推荐的方式来吧，开始推进吧

## 1. 归属判定与根因分析

- **归属**：静态分析算法修复（已有 `NativeRegisterDemandAnalysis` 与 `NativeRegisterInterfaceRewrite` pass 内部，不增减 `Arch2.md` 分析阶段）。
- **现象**：AArch64 Wave 4 中 `x23..x28` 合计残留 **~48 条读**（集中在 `tac`/`du`/`ptx`/`nl`/`expr`/`csplit` 等 gnulib regex 函数，如 `O1/tac::FUN_7e18`）。
- **精确根因**（实测 `O1/tac::FUN_7e18`）：
  - `x23..x28` 已在 `!notdec.register.summary.preserves` 中且 `may_use_entry` 为空，属于已证保留的 callee-saved 寄存器。
  - 由于函数存在 shrink-wrapping 与多路循环汇合，保存槽 `frame+160..200` 形成了多跳环路：`store %x23.entry -> frame+160` → `load frame+160` → `%phi = phi [%x23.entry, %bb_entry], [%load, %bb_loop]` → `store %phi -> frame+160`。
  - 现有两处递归判据均只接受 1 跳自环或直接拒绝所有回边：
    1. `lib/passes/register/NativeRegisterDemandAnalysis.cpp:1183-1310`（`provenPreservedCalleeSavedGlobal`）：`!visiting.insert(value).second` 直接返回 `nullptr`，仅在 `sameGlobal` 里特判了 `incoming == value`（1 跳自环），遇到 `phi -> load -> store(%phi)` 多跳环即误判为非保留保存；
    2. `lib/passes/register/NativeRegisterInterfaceRewrite.cpp:338-435`（`isPurePreservedCalleeSavedSaveValue`）：`!visiting.insert(value).second` 直接返回 `false`，同样在多跳环路上保守拒绝，导致 `eraseDeadNativeFrameSaves` 无法清理这 6 条死保存。

## 2. 精确修改规格

### 允许修改的文件白名单
1. `lib/passes/register/NativeRegisterDemandAnalysis.cpp`
2. `lib/passes/register/NativeRegisterInterfaceRewrite.cpp`
3. `tests/native_register_demand_test.cpp`
4. `tests/native_register_interface_test.cpp`

### 详细设计（协同归纳 / 最大不动点证明）

1. **`lib/passes/register/NativeRegisterDemandAnalysis.cpp`（`provenPreservedCalleeSavedGlobal`，第 1180–1370 行）**：
   - 将递归主体拆为 `bool provenPreservedCalleeSavedGlobalImpl(llvm::Value *value, llvm::Function &function, llvm::AllocaInst *frame, unsigned depth, std::set<const llvm::Value *> &visiting, bool allowLowByteUsed, llvm::GlobalVariable *&resolvedGlobal)`：
     - 深度护栏放宽至 `depth > 32`（超限返回 `false`）；
     - 遇到 `Constant` 返回 `false`；
     - 遇到栈上回边 `visiting.count(value) != 0`：返回 `true`（回边由其余非回边叶节点决定 `resolvedGlobal`）；
     - 保留 `EraseOnReturn`（从当前 DFS 栈退出时移出 `visiting`，确保 DAG 共享节点不会被误当成回边）；
     - `PHINode` / `SelectInst` / `Or`（忽略常量操作数）/ `LoadInst`（所有 `reachingStores`）：要求**全部**入边/操作数/到达写均返回 `true`（任意一条非保留或常量来源立即返回 `false`）；
     - `CallInst` 边界 `entry` 叶节点：沿用 P1 已实现的 `Unaffected` + `UnaffectedMasks` + `MayBeDefined` + `lowByteUsed` 校验；校验通过后若 `resolvedGlobal != nullptr && resolvedGlobal != boundary->Global` 返回 `false`，否则置 `resolvedGlobal = boundary->Global` 并返回 `true`。
   - 顶层 `provenPreservedCalleeSavedGlobal(...)` 初始化 `llvm::GlobalVariable *resolved = nullptr;`，仅当 `provenPreservedCalleeSavedGlobalImpl(..., resolved) && resolved != nullptr` 时返回 `resolved`，否则返回 `nullptr`（确保**纯环无基例**或**混入两个不同寄存器**绝对被拒绝）。

2. **`lib/passes/register/NativeRegisterInterfaceRewrite.cpp`（`isPurePreservedCalleeSavedSaveValue` 与 `frameLoadReadsPureReachingStores`，第 220–450 行）**：
   - 为 `isPurePreservedCalleeSavedSaveValue` 与 `frameLoadReadsPureReachingStores` 增加 `bool &sawBase` 引用参数（顶层调用提供包装或传入局部 `bool sawBase = false;` 并要求返回值 `&& sawBase`）：
     - 当 `!visiting.insert(value).second`（命中当前 DFS 栈回边）时返回 `true`（不设置 `sawBase`）；
     - 仅当命中真实的已证保留寄存器 `LoadInst` 或 `notdec.partial_read` 叶节点时设置 `sawBase = true; pure = true;`；
     - 若整条子图是无真实寄存器叶节点的纯环（`sawBase == false`）或混入任意非保留/常量来源，顶层返回 `false`。
   - 同时检查 `frameLoadReadsPureReachingStores` 预算（256 块）与 `visiting` 传递，确保不破坏既有防复用写回护栏。

3. **正/反例单元测试**：
   - `tests/native_register_demand_test.cpp`：
     - **正例**：逃逸栈帧上的多跳环路 callee-saved 保存/恢复（`entry` 保存 `%x23.entry` 到 `frame+160`，循环块内 `%phi = phi [%x23.entry, %entry], [%reload, %loop]` 并写回 `frame+160`，`%reload = load frame+160`），确认 `isProvenCalleeSavedFrameStore` 跳过死保存，不把 `x23` 拉入 `EntryObserved`/`EntryDemanded`；
     - **负例 1（纯环无基例）**：`%phi = phi [%reload, ...]` 但无任何 `entry(@x23)` 基例，确认拒绝；
     - **负例 2（混入常量/非保留来源）**：`%phi = phi [%x23.entry, %entry], [0, %other]` 或混入 `%x24.entry`，确认拒绝。
   - `tests/native_register_interface_test.cpp`：
     - **正例**：在逃逸栈帧中构造 `store %x23 -> frame+160` + 循环 `load`/`phi`/`store` 写回，确认 `eraseDeadNativeFrameSaves` 成功清理死保存，最终 IR 无 `@x23` 残留读且 `verifyOk` 通过；
     - **负例**：环路中混入常量 `0` 或被外部观测的槽位，确认保守保留不误删。

## 3. 轻量验收标准

1. `ninja -C build native_register_demand_test native_register_interface_test` 编译 0 错误；
2. `./build/bin/native_register_demand_test` 与 `./build/bin/native_register_interface_test` 全部退出 0；
3. 禁止重链 `notdec-native-llvm` 或跑全量 `ctest`。

## 4. 实施与验收结果（2026-12-16）

- **改动文件**：
  - `lib/passes/register/NativeRegisterDemandAnalysis.cpp`（+67/-66）：将 `provenPreservedCalleeSavedGlobal` 拆为共享 `resolvedGlobal` 的协同归纳实现 `provenPreservedCalleeSavedGlobalImpl`，深度护栏 32，DFS 栈回边返回 `true`，顶层要求 `resolvedGlobal != nullptr`。
  - `lib/passes/register/NativeRegisterInterfaceRewrite.cpp`（+29/-17）：为 `isPurePreservedCalleeSavedSaveValue` 与 `frameLoadReadsPureReachingStores` 增加 `bool &sawBase`，DFS 栈回边返回 `true` 不置 `sawBase`，真实 preserved 寄存器 `LoadInst`/`partial_read` 叶节点置 `sawBase = true`，`eraseDeadNativeFrameSaves` 顶层要求返回值与 `sawBase` 均为真。
  - `tests/native_register_demand_test.cpp`（+217）、`tests/native_register_interface_test.cpp`（+285）：新增循环保存/恢复闭合正例及纯环无基例、混入常量、混入不同寄存器负例。
- **二次审计与独立复验**：
  - `git diff` 审计通过（无越界文件，协同归纳健全性护栏完备）；
  - `./build/bin/native_register_demand_test` 与 `./build/bin/native_register_interface_test` 全部 PASS（exit 0）。
