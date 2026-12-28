# 退役 legacy 单体寄存器消除路径与清理双模边界残留计划

## 用户原始 Prompt

> 讨论一下worktrees/messages.md里每个项具体需要决策什么，并给出推荐的方案
>
> 这些项都按照推荐的方案处理吧。执行时也请继续反思当前架构设计（例如为何仍有 legacy 单体/边界残留、是否有更干净的统一方式），不要只做机械删除；相关文档不要用“第几代”编号，已放弃的旧设计不要提及。

## 架构反思与现状盘点

在三阶段延后接口重建成为唯一主链后，代码中仍有大量旧单体路径及边界残留，主要来自四个结构性历史包袱：

1. **工具函数与调用点证据载体未独立**：
   - `nativeFrameOrigin`、`entrySlotToNativeFrameKey`、`isX64Low32GprWrite`、`registerRangeMask` 滞留在 `RegisterSummarySupport.cpp` / `RegisterSummaryInternal.h`，迫使局部 SSA 和接口重写反向 `#include "RegisterSummaryInternal.h"`。
   - `inferExternalCallShapes` / `inferIndirectCallInputs` 仍接收 `const NativeRegisterSummary &`，导致 `NativeLocalRegisterSSA.cpp` 必须构造空的 `NativeRegisterSummary` 仅用于传递 `ExternalCallsites` 向量。
2. **A/B 过渡脚手架未及时下线**：
   - `NativeRegisterBoundaryMaterialize.{h,cpp}`（`boundary-materialize` stage）仅用于将局部 SSA 边界节点回放给旧单体路径做 A/B 验收，没有任何生产路径或单测引用。
3. **`FunctionBuilder` 维持双模布尔开关（`LocalBoundary`）**：
   - `FunctionBuilder` 原本承担迫切签名重写（`LocalBoundary = false`），局部 SSA 通过布尔分支复用其区间状态机（`LocalBoundary = true`），遗留了大量死分支及 `FunctionBuilderSignature.cpp` 中的迫切参数/返回值收集逻辑，并迫使 `NativeLocalRegisterSSA` 伪造 `NativeRegisterEliminationOptions` 与 `NativeRegisterEliminationFunctionSummary`。
4. **迫切重写模块与元数据工具混居**：
   - `RegisterSignatureRewrite.cpp`（1,809 行）主体是旧单体的 `rewriteSignatureShapes` 迫切重写引擎，而三阶段仅复用其中极少数函数创建与 `!notdec.register.params` / `!notdec.register.returns` 元数据辅助函数。

## 执行计划

1. **解耦共享工具与数据结构**：
   - 迁移 4 个工具函数到公共内部模块，抽离轻量调用点证据结构（直接传 `std::vector<NativeRegisterExternalCallsite>`），脱钩 `NativeRegisterSummary` / `NativeRegisterElimination` 头文件。
2. **按文件分流清理与精选迁移单测**：
   - 清理 `native_register_demand_test.cpp`（1 处）与 `native_register_interface_test.cpp`（7 处）中的旧 `runNativeRegisterSummary` 调用。
   - 迁移 `native_register_summary_test.cpp` 中唯一的局部 SSA 用例至 `native_register_localssa_test.cpp`，删除过时 summary 单测。
   - 保留 `peephole`、`vararg`、`stack`、`core` 中全部在役 pass 单测；将 `peephole`（11 处）、`vararg`（17 处）以及 `core`/`stack` 中三阶段尚未覆盖的独特边界（external-prototype JSON 含 `long double`/`vector128`/多寄存器返回/noreturn overlay、builtin libc/math 原型表、x87 fp80 与窗口移位、`fs` offset 跨外部调用、关键栈帧联动）切到三阶段接口，删除其余重复或绑定旧内部实现的用例。
   - 更新 `native_pipeline_config_test.cpp`、`RegisterTestHarness.h` 及配置夹具。
3. **物理删除旧单体与过渡脚手架**：
   - 删除 `NativeRegisterElimination.{h,cpp}`、`NativeRegisterSummary.{h,cpp}`、`RegisterSummaryInternal.h`、`RegisterSummary{Core,Flow,Liveness,Rewrite,Signature,Support}.cpp`、`NativeRegisterBoundaryMaterialize.{h,cpp}`。
   - 移除 `register-elimination` 与 `boundary-materialize` pipeline stage 及 `tools/notdec-native-llvm.cpp` 中不再使用的旧 summary 告警导出路径。
4. **深度清理双模与迫切重写死代码**：
   - 裁剪 `RegisterSignatureRewrite.cpp` 中仅旧单体使用的迫切重写实现，仅保留三阶段共用的函数创建与接口元数据读写辅助。
   - 裁剪 `RegisterExternalShapes.cpp` 中仅旧单体调用的声明重写路径。
   - 移除 `FunctionBuilder` 的 `LocalBoundary` 双模开关与死分支，清理 `FunctionBuilderSignature.cpp` 等文件中的迫切重写死代码。
5. **文档整理、验证与提交**：
   - 清理 `Arch2.md`、`AGENTS.md` 及代码注释中的历史表述（不用编号、不提已放弃的旧设计）。
   - 编译并运行全部相关单测与 `fortune` 端到端验证（LLVM 22 `llvm-as` + `opt -passes=verify` + `--register-read-audit`）。
   - 清空 `worktrees/messages.md` 已拍板项并 commit。

---

## 执行记录

### 1. 解耦与新公共内部单元

- 公共寄存器模型（`lib/passes/register/RegisterModel.{h,cpp}`）：迁入 `StackSlotKey`、`nativeFrameOrigin`、`entrySlotToNativeFrameKey`、`registerBitWidth`、`registerRangeMask`、`isX64GprName`、`isX64Low32GprWrite`。
- 独立调用点证据载体（`lib/passes/register/RegisterCallsiteEvidence.h`）：将 `NativeRegisterExternalCallsite`、`NativeRegisterCallInputSlot`、`NativeExternalCallShape` 等数据结构从旧 summary 头文件剥离；`inferExternalCallShapes` 与 `inferIndirectCallInputs` 直接接收 `const std::vector<NativeRegisterExternalCallsite> &`。
- 独立值来源审计头（`include/notdec-bin2llvm/passes/register/NativeRegisterValueSourceAudit.h`）：承载在役的 `NativeRegisterValueSourceAudit` 与 `auditNativeRegisterValueSources`，脱离旧单体头文件。

### 2. 物理删除的文件（15 个）

- 公共头（3）：`NativeRegisterElimination.h`、`NativeRegisterSummary.h`、`NativeRegisterBoundaryMaterialize.h`
- 实现（11）：`NativeRegisterElimination.cpp`、`NativeRegisterSummary.cpp`、`NativeRegisterBoundaryMaterialize.cpp`、`RegisterSummaryInternal.h`、`RegisterSummary{Core,Flow,Liveness,Rewrite,Signature,Support}.cpp`、`FunctionBuilderSignature.cpp`
- 单测（1）：`tests/native_register_summary_test.cpp`
- Pipeline stage 移除：`register-elimination`、`boundary-materialize`。

### 3. 架构级深度清理（不止机械删除）

- **`FunctionBuilder` 彻底单模化**：删除 `LocalBoundary`、`PostSignatureCleanup`、`UseStandardBitOps` 开关与 `FunctionBuilderSignature.cpp`（1,515 行），将仅存的 4 个活跃辅助（`entryRegisterLoad`、`entryBoundaryValue`、`entryRangeInput`、`calleeNeverWritesRange`）并入 `FunctionBuilderCore.cpp`；删除 `FunctionBuilderCore.cpp` 中 900+ 行死代码（`rewritePartialWrites`、`computeDemandedBitMap` 等）、`FunctionBuilderRanges.cpp` 与 `FunctionBuilderSsa.cpp` 中全部双模死分支。
- **状态结构体瘦身**：22 字段的 `SignatureRewriteState` 收敛为 4 字段的 `LocalSsaBuilderState`（`DynamicSpCallsites`、`LocalEvidenceSlots`、`LocalExternalShapes`、`FloatWrittenValues`）。
- **重写与形状模块去死代码**：`RegisterSignatureRewrite.cpp` 从 1,809 行收敛为 145 行（仅保留函数创建与 `!notdec.register.params`/`!notdec.register.returns` 元数据辅助）；`RegisterExternalShapes.cpp` 删除 ~850 行仅旧单体调用的跳板/迫切重写函数；`RegisterEliminationModel.cpp` 删除死 helper。
- **总代码量变化**：净删约 **24,700 行**（2,156 插入 / 26,884 删除）。

### 4. 单测迁移过程中暴露并修复的三阶段真实缺陷（3 处）

1. **SysV x86-64 变参 `%al` 浮点计数在局部 SSA 前被擦除**：`FunctionBuilder` 会删掉无用的原始 `@RAX` store，导致后续 `constantLowByteBeforeCall` 读不到 `%al` 常量（影响已知外部 vararg 浮点尾参数量）。在 `NativeLocalRegisterSSA.cpp` 中于 `FunctionBuilder` 运行前预采集 `preSsaAlCounts` 并写入 `NativeRegisterExternalCallsite::ConstantLowByteRax`，由 `constantLowByteBeforeCall` 优先消费。
2. **Phase 3 直接调用重写漏保留 tail 标记与 DebugLoc**：`RegisterInterfaceCallRewrite.cpp` 重建直接调用时未复制 `setTailCallKind` 与 `setDebugLoc`（间接调用已复制）。已补齐。
3. **Phase 3 幂等重跑缺 `Units.empty()` 守卫**：对已完成寄存器消除（模块已无 `@R*` 全局）的 IR 重跑 `register-interface-rewrite` 时，原先会继续为已类型化的函数构造空 `SignatureShape` 并重建为 `void()`，导致函数体残留悬空 `Argument*` 并在 `InstCombinePass` 中段错误。在 `InterfaceRewriter::run()` 入口补齐 `if (Units.empty()) return Summary;` 守卫（与 `NativeLocalRegisterSSA` 对齐）。

### 5. 已知三阶段能力边界备注（来自迁移排查）

- i386 栈传参变参尾参（如 `printf` 栈上 `double` 实参提升）目前在 Phase 3 仅物化固定栈参和寄存器变参尾参，尚未物化栈变参尾参；对应依赖旧单体的 i386 栈 vararg 用例已退役，后续按需在三阶段单独补齐。

### 6. 验证结果

- 11 套寄存器与 pipeline 核心单测全部通过：`native_register_{core,vararg,stack,peephole,audit,boundary,localssa,demand,interface}_test`、`native_register_read_provenance_test`、`native_pipeline_config_test`。
- `ctest` 29/30 通过（含 `notdec.native_fortune_x86_64`、`notdec.native_fortune_i386`、`notdec.native_llvm.cli_signature_rewrite_ll_smoke` 含二次幂等重跑与 LLVM 22 `llvm-as` + `opt -passes=verify`）；仅 1 项与本次改动无关的既有失败 `notdec.native_spill_reload_forward`（`NativeStackFrame.cpp` 未改动）。
- `fortune` x86_64 端到端产物 `--register-read-audit`：`reads=0 entry=0 range_entry=0 post_call=0 placeholders=0 unobserved=0`。
- 文档清理：`AGENTS.md`、`DEBUG.md`、公开头文件及实现注释已清理代际编号与已放弃设计的历史描述（`Arch2.md` 本身已无此类描述）；`worktrees/messages.md` 已清空该条待拍板项。
