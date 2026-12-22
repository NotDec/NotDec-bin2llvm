# 间接尾调用跳板转发入口实参推断规划与路线决策（待审批，2026-12-21）

> **审批状态**：覆盖 `clang22/{O2,O3,Os}/du :: call_addfn` 共 **3 处 `target_more_undefined` NEQ**，涉及纯间接尾调用跳板的转发参数推断口径（静态启发式 vs `--semantic-hints` 语义输入），按流程登记 `worktrees/messages.md` 等待决策。

## 1. 根因分析

- **机器码（`du` `O2:FUN_6710`, `O3:FUN_69f0`, `Os:FUN_634e`）**：
  ```asm
  movq (%rcx), %rax
  jmpq *%rax
  ```
- **Ground-Truth IR**：`call_addfn(ptr %0, ptr %1, i32 %2, ptr %3)` 从第 4 参 `%3` 加载函数指针并 `tail call void %fnptr(ptr %0, ptr %1, i32 %2)`。
- **反编译结果与源码链**：
  - `lib/passes/register/RegisterExternalShapes.cpp:438-511, 1400-1435`：`inferIndirectCallInputs` 检查跳板内 `RDI`/`RSI`/`RDX` 时，三者均为未触碰的 `ForwardedEntry` 且 `CallerInput=false`（`MayUseEntry=0`），`localDefinitionPrefix` 返回 0；`inferTwoLevelVcallIntegerPrefix` 不匹配简单 `load(%rcx); jmp`，输出 `!notdec.indirect_inputs = !{!"inputs="}`（空列表，显式 0 参）。
  - `FunctionBuilderSsa.cpp:1386-1394`、`NativeRegisterDemandAnalysis.cpp:3415-3427, 6631-6634`、`NativeRegisterInterfaceRewrite.cpp:4299-4320`：跳板被重建为仅 1 参 `(%RCX.arg)` 并 `call i64 %fp()`（0 参）。
  - 反证：手动把目标调用改回 `tail call void %fp(ptr %gt_arg0, ptr %gt_arg1, i32 %gt_arg2)` 后，Alive2 立即 **EQ**。

## 2. 候选路线（待决策）

- **路线 A（静态调用图/间接调用点联合推断）**：当某函数是纯间接尾调用跳板（仅加载目标地址并 `jmp *%reg`，无其他副作用）且所有直接 caller / 函数指针取用点提供一致的 ABI 参数前缀时，从 caller 端或目标表推断转发前缀（排除 receiver 寄存器 `RCX`）。风险：对地址被取走且无内部直接 caller 的跳板（如 `call_addfn` 作为回调函数传给 `fts`/`hash`），仍无法仅凭静态调用图获知参数个数，盲转发未触碰 ABI 寄存器会污染同模板 0 参 thunk。
- **路线 B（走 AGENTS 既定 `--semantic-hints` 间接调用签名输入）**：按 `AGENTS.md` 设计初衷，对地址逃逸的纯间接尾调用跳板通过语义输入指定间接调用点签名（输入寄存器集合与返回类型）。
- 请决策采用路线 A（限有内部 caller 证据的跳板）、路线 B，还是 A+B 组合。

## 3. 决策与落地验收记录（2026-12-22，已采用路线 B 并合入 `main`：`ec45b6a`）

- **决策**：采用 **路线 B（`--semantic-hints` 间接调用点签名输入）**。
- **C++ 补齐与修复（提交 `ec45b6a`）**：
  1. 补齐 `hint->Returns`（含空列表 `returns: []` 表示 `void`）贯穿 Phase 1 → Phase 2 → Phase 3（固化临时 metadata `!notdec.callsite_indirect_returns_hint`，Phase 2 `NativePipeline` 与 `NativeRegisterDemandAnalysis` 消费，Phase 3 `gatherIndirectCallsiteShapes` fallback 消费并在 `finalize()` 清理）。
  2. 在 `NativeRegisterPostRewritePeephole.cpp` 新增 `liftIndirectCallPointerLoads`，对安全槽上的间接调用目标 `load i64 + inttoptr` 提升为 `load ptr`（带 `SmallPtrSet` 去重、`stripPointerCastsSameRepresentation()`、AS0 校验与逃逸 alloca/写内存调用保守别名护栏）。
- **验证**：
  - 经独立只读 `dsh` 复审并完成全部 5 项阻塞项加固；
  - 6 个目标单测二进制（`native_register_interface_test`、`native_register_peephole_test`、`native_register_demand_test`、`native_pipeline_config_test`、`native_register_localssa_test`、`native_register_vararg_test`）393/393 全部通过；
  - `du O2/O3/Os :: call_addfn`（`FUN_6710`/`FUN_69f0`/`FUN_634e`）配合 `--semantic-hints`（`indirect: true, params: ["RDI","RSI","RDX"], returns: []`）全部证明 **EQ**。
