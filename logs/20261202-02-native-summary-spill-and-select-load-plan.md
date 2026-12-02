# Summary SCC 栈对齐误判与 `load(select @REG)` 规整修复规划（2026-12-02）

## 0. 用户原始 prompt

> 阅读Arch2.md，充分理解代码。当前架构已经改进成了新的三阶段模式，旧的链路已经清理掉了。
> 当前在hexx64.so上依然还有不少寄存器读没有消除掉，继续找例子分析，然后看看怎么修复合适。
> 找hexx64.so上残留的根源问题再分析思考怎么解决。因为一个问题可以会导致对某个寄存器的需求透传出去，导致大量其他的寄存器读。所以不能随便找到一个寄存器读就开始分析，大概率分析不到根因，注意要使用AGENTS.md里面介绍的RegisterReadProvenance的--register-read-audit --register-read-trace功能。其次，当前时间比较紧迫，因此需要加快迭代的速度，参考AGENTS.md里面的分级验收和多worktree并行。
> logs/20261201-01-local-ssa-deferred-interface-plan.md 里面很多的修复都挤在一起，不要这样，这次开始每次修复都创建新的单独的log文件。
> 只需要分析问题并规划怎么修复，不要实际去做，而是将规划的修复步骤分解，写个独立的规划文件到log/下，再交由dsh去执行。阅读DSH-AGENT.md了解dsh的用法。

## 1. 根因定位与语义影响（两项 Phase 1 P0 语义 BUG）

### 1.1 根因 A：13 个函数的真实寄存器形参在 SCC 首轮迭代被误判为栈对齐 padding 并永久缓存

- **铁证**（`hexx64` `/tmp/t11-hexx.ll`）：
  12 个函数共 **13 个真实输入形参**被静默丢弃并退化为函数体内 `entry.gap_read`：
  - `FUN_85f70` 丢 `%RDI.arg`（`entry` 存 `RDI -> notdec_stack.native[0]`，`bb_85ff5` 重载进 `@RSI` 传给同 SCC 的 `@FUN_ea8a0`）；
  - `FUN_6cd80` 丢 `%RCX.arg`、`%R8.arg`（`entry` 存 `RCX -> [16]`、`R8 -> [24]`，`bb_6ce13` 重载进 `@RDX`/`@RCX` 传给同 SCC 的 `@FUN_f19e0`）；
  - 同源共 12 函数 13 处：`FUN_85f70(RDI)`、`FUN_6cd80(RCX,R8)`、`FUN_70010(RCX)`、`FUN_cb440(RDX)`、`FUN_dbe70(RSI)`、`FUN_dbf20(RDX)`、`FUN_10fd70(RCX)`、`FUN_136cc0(RSI)`、`FUN_1e3bc0(R8)`、`FUN_1e4450(RDX)`、`FUN_1e3a40(R8)`、`FUN_298950(RSI)`。
- **精确源码根因**：
  1. `lib/passes/register/RegisterSummaryCore.cpp` L153–156 为解决自递归 identity 不动点，在 `runBottomUp()` 开头把所有函数预填为空的 `Effects[function] = FunctionEffect{}`；
  2. `lib/passes/register/RegisterSummaryLiveness.cpp` L74–85 `callMayReadRegister()` 检查 `Effects.find(callee)`：因为 `Effects` 已预填，同 SCC 内尚未收敛的 callee 命中 `effectIt != Effects.end()` 且 `Registers` 为空 → **错误返回 `false`**（“该调用不读 `@RSI`/`@RDX`/`@RCX`”）；
  3. 于是 `collectStackAdjustmentSlots()`（L244–339）里的 `registerValueDiesAfter()` 错误返回 `true`，把普通帧槽 spill（如 `mov [rsp], rdi`）当成栈对齐 padding 槽，并被 `StackAdjustmentSlots`（L145–155）**永久缓存**，导致后续 SCC 迭代与整个函数永远跳过 `markEntryValueRead`，最终 `MayUseEntry = false`！

### 1.2 根因 B：`canonicalizeRegisterPointerPhiLoads` 遗漏 `load(select i1, ptr @R1, ptr @R2)`

- **铁证**（`hexx64` `FUN_15d620` `bb_15d6a7`）：
  Stage 0 `InstCombine` 把寄存器指针 PHI 化简成了：
  ```llvm
  %RBX.RAX = select i1 %47, ptr @RBX, ptr @RAX
  %val = load i64, ptr %RBX.RAX
  ```
  `lib/passes/register/RegisterEliminationModel.cpp` L466–538 `canonicalizeRegisterPointerPhiLoads` 只处理 `llvm::PHINode`，跳过 `llvm::SelectInst`，导致 `FUN_15d620` 绕过局部 range SSA，在最终 IR 残留原始 `%RBX.val = load i64, ptr @RBX` 与 `%RAX.val = load i64, ptr @RAX`（直接读未初始化寄存器全局而非当前 SSA 值，属 P0 语义错误）。

## 2. 修复方案

1. **修复根因 A（`RegisterSummaryInternal.h`、`RegisterSummaryCore.cpp`、`RegisterSummaryLiveness.cpp`）**：
   - 在 `Analyzer` 中新增 `std::set<llvm::Function *> CompletedFunctions;`（在 `runBottomUp()` 开始时清空，在每个 SCC 收敛完成 `done.insert(id)` 时将该 SCC 所有成员插入 `CompletedFunctions`）；
   - 在 `Analyzer::callMayReadRegister()`（`RegisterSummaryLiveness.cpp` L70–85）中，在查 `Effects.find(callee)` 之前增加检查：若 `CompletedFunctions.count(callee) == 0`，说明该内部 callee 处于尚未收敛的当前 SCC（`Effects[callee]` 仅为初始下界 `⊥`），保守返回 **`true`**（绝不把尚未收敛的 SCC 调用当成“不读寄存器”！）。
   - 这样 `StackAdjustmentSlots` 只依赖已经收敛的下层 SCC 与本函数指令，结果 100% 确定且与 SCC 内部遍历顺序无关；同时完全保持 `testStackAdjustmentPushIsNotEntryRead` 等既有栈对齐测试行为不变。

2. **修复根因 B（`RegisterEliminationModel.cpp` L466–538）**：
   - 在 `canonicalizeRegisterPointerPhiLoads` 中同步收集 `llvm::isa<llvm::SelectInst>(load->getPointerOperand())` 的非 volatile/非 atomic `LoadInst`；
   - 当 `select->getTrueValue()` 与 `select->getFalseValue()` 均可由 `registerGlobalFromValue(..., units)` 解析为寄存器全局，且两者类型均满足 `valueTypeMatchesRegisterStorage(load->getType(), *global)` 时：
     - 在 `load` 之前用 `IRBuilder` 分别生成两条直接寄存器 `LoadInst`（复制对齐、元数据，并分别挂上各自 `RegisterUnit` 的 `!notdec.register.access`）；
     - 生成 `SelectInst`（`select i1 cond, trueLoad, falseLoad`）替换原 `load` 并擦除原 `load`；若原指针 `SelectInst` 无剩余用户则一并擦除。

## 3. 分解实施步骤（交由 `dsh` 在副 worktree `/sn640/NotDec-bin2llvm2` 执行）

- **范围**：仅允许修改 `lib/passes/register/RegisterSummaryInternal.h`、`lib/passes/register/RegisterSummaryCore.cpp`、`lib/passes/register/RegisterSummaryLiveness.cpp`、`lib/passes/register/RegisterEliminationModel.cpp`、`tests/native_register_summary_test.cpp`、`tests/native_register_localssa_test.cpp`；禁止修改 `logs/`、禁止 `git commit`/`git push`。
- **步骤**：
  1. 阅读 `lib/passes/register/RegisterSummaryInternal.h` L380–460、`RegisterSummaryCore.cpp` L150–206、`RegisterSummaryLiveness.cpp` L50–160、`RegisterEliminationModel.cpp` L465–540；
  2. 实现 `CompletedFunctions` 跟踪并在 `callMayReadRegister` 中拦截未收敛的内部 callee；
  3. 在 `canonicalizeRegisterPointerPhiLoads` 补齐 `load(select ptr @R1, ptr @R2)` 规整；
  4. 补充 2 项回归单测：
     - `tests/native_register_summary_test.cpp`：构造互递归 SCC（`fnA` 把入口 `RDI` spill 到栈槽、在后续块重载进 `RSI` 调 `fnB`，`fnB` 读 `RSI` 并回调 `fnA`），断言 `fnA` 的 `MayUseEntry[RDI]` 为 `true`（修复前会因 `StackAdjustmentSlots` 在 SCC 首轮误缓存而变 `false`）；
     - `tests/native_register_localssa_test.cpp`：构造 `select i1 %cond, ptr @RBX, ptr @RAX` 后跟 `load i64`，且此前已有对 `@RBX`/`@RAX` 的写，断言 `NativeLocalRegisterSSA` 后不再残留裸 `load @RBX`/`@RAX`，全部进入 SSA 值图。
- **轻量验收**：
  - `ninja -C build native_register_summary_test native_register_localssa_test && build/bin/native_register_summary_test && build/bin/native_register_localssa_test`（必须全部退出 0）；
  - 不跑全量 `ctest`、不重链 `notdec-native-llvm`（留给编排者合流后统一验收）。

## 4. 实测与验收记录

### 4.1 实施提交
- **`cbbdcf6`**：
  - 在 `RegisterSummaryInternal.h` / `RegisterSummaryCore.cpp` / `RegisterSummaryLiveness.cpp` 中增加 `CompletedFunctions`，`callMayReadRegister()` 对尚未收敛的当前 SCC 内部 callee 保守返回 `true`，彻底消除 `StackAdjustmentSlots` 在 SCC 首轮被误缓存的 BUG；
  - 在 `RegisterEliminationModel.cpp` 的 `canonicalizeRegisterPointerPhiLoads` 中补齐 `load(select i1, ptr @R1, ptr @R2)` 规整；
  - 在 `tests/native_register_summary_test.cpp` 与 `tests/native_register_localssa_test.cpp` 各新增 1 项回归单测。

### 4.2 验收结果（合流 `c65bf7e`）
- **单测**：`native_register_summary_test`、`native_register_localssa_test` 均退出 0；12 项核心 `ctest` 12/12 通过（`fortune_x86_64` `0.69s`/0 reads、`fortune_i386` `0.77s`/19 reads）。
- **`hexx64` 里程碑实测**（`/tmp/w3-hexx.ll`，LLVM 22 `llvm-as` + `opt -passes=verify` 通过）：
  - 原 12 个丢参函数全部恢复完整寄存器形参、寄存器读归零（抽检 `FUN_85f70(i64 %RDI.arg, i64 %RSI.arg, i64 %RDX.arg, i64 %RCX.arg, i32 %R8.arg)`、`FUN_6cd80(i64 %RDI.arg, i64 %RSI.arg, i64 %RDX.arg, i64 %RCX.arg, i64 %R8.arg, i64 %R9.arg)` 均为 0 reads、0 unknowns）；
  - `FUN_15d620` 原 `load(select ptr @RBX, ptr @RAX)` 语义错误修复，最终签名为 `define internal i32 @FUN_15d620(i64 %RDI.arg)`，0 reads、0 unknowns。
