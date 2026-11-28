# 内部 vararg 调用点收窄与 interface-pruning 尾参清理规划（2026-11-28）

## 用户原始 prompt

> 签名重建阶段确实是想保守一点，但是还是期望interface-pruning阶段去重新删去得到合适的签名。这个思路可以吗？和appendAbiVarArgSlots 收窄的思路比怎么样？
>
> 按照这个方式写个规划，并改进一下吧

## 计划

1. **Part 1（主力）：调用点侧收窄内部 vararg 实参槽（替代无条件 `appendAbiVarArgSlots`）**
   - 在 `NativeRegisterSummary` 第一遍前向证据收集（`collectExternalCallsiteEvidence`）中，新增对内部 vararg 调用点（`!callee->isDeclaration() && isNativeVarArgFunction(*callee)`）的证据收集（`NativeRegisterExternalCallsiteKind::InternalVarArg`），复用 `Options.ExternalEvidenceSlots` 记录调用点前每个 ABI 整型/浮点/栈槽的来源（`LocalDefinition` / `ForwardedEntry` / `CallClobber` / `Mixed` 及 `ConsumedLocal`）。
   - `inferExternalCallShapes` 跳过 `InternalVarArg`（不把它当外部函数推断原型）。
   - 在 `SignatureRewriteState` 中按 `const llvm::CallBase *` 保存内部 vararg 调用点证据表，在 `FunctionBuilder::callParamSlots` 中按已有的 `shape.Params`（固定参数）排除已覆盖的寄存器后：
     - **整型尾参**：对剩余 ABI 整型寄存器调用 `localDefinitionPrefix`（与外部 vararg / 未知外部推断一致：允许 `LocalDefinition` 前导的 `ForwardedEntry`，排除尾部已消费的 `ConsumedLocal`，遇到 `CallClobber` / 后续 `ForwardedEntry` / `Mixed` 截断）；
     - **浮点尾参**：优先读取调用点前 `%al`（`RAX` 低 8 位）常量值（`constantLowByteBeforeCall`）：若为 0 则不追加任何浮点槽；若为 `k > 0` 则按 `LocalDefinition`（`FloatLocal`）前缀追加最多 `k` 个浮点槽；若 `%al` 非静态常量，则按 `localDefinitionPrefix` 追加有真实浮点写入的槽；
     - **栈尾参**：继续复用已有的 `appendAbiStackVarArgSlots`（本身只追加调用前确有栈 store 的槽）；
     - **兜底**：若调用点不在证据表中，回退到原有 `appendAbiVarArgSlots`。
2. **Part 2（补充）：`interface-pruning` 清理 `Unused` 内部 vararg callee 的尾参**
   - 修复 `classifyVarArgFunction`（`RegisterReadProvenance.cpp`）：若函数内存在多条 `llvm.va_start`，扫描全部 `va_start` 而非第一条就 `break`。
   - 在 `InterfacePruning.cpp` 中，对非 pinned、非外部 ABI、且 `classifyVarArgFunction(fn).Kind == VarArgConsumptionKind::Unused` 的内部 vararg 函数：
     - `initializeSinkSet` 不再将其调用点的 vararg 尾参（`index >= callee->arg_size()`）标为 sink 根；
     - `FunctionMaterializer::cloneCall` 重建其直接调用点时不再拷贝 vararg 尾参（保持 callee `isVarArg() == true` 以维持函数体内 `llvm.va_start` 合法，同时在调用点传 0 个尾参）。
3. **测试与验证**
   - 在 `tests/native_register_vararg_test.cpp`（及相关单测）补充单元测试，覆盖：
     - 内部 vararg 调用点 `AL=0` + 仅写部分整型实参时，不再补齐未写的 `R8`/`R9` 和 XMM 槽；
     - 内部 vararg 调用点 `AL=1` + 浮点实参时保留对应 XMM 槽；
     - `Unused` 内部 vararg callee 在 `interface-pruning` 后调用点尾参被裁掉。
   - 跑 `ctest` 全量单测；
   - 复用 `/tmp/hexx-cur2/snap/000-stack-pad-slot-after.bc` 跑 `hexx64` 全量对比（`--register-read-audit`、`--metrics-json`、LLVM 22 `llvm-as` + `opt -passes=verify`、耗时）；
   - 对比 `fortune`（x86_64 / i386）回归验证。

## 实现与验证记录

### 实现改动

1. **内部 vararg 调用点证据收集与收窄**：
   - `include/notdec-bin2llvm/passes/register/NativeRegisterSummary.h`：新增 `NativeRegisterExternalCallsiteKind::InternalVarArg`。
   - `lib/passes/register/RegisterSummaryFlow.cpp`：`collectExternalCallsiteEvidence` / `recordExternalCallsite` 为内部 vararg 调用点记录 `Options.ExternalEvidenceSlots` 前向来源证据。
   - `lib/passes/register/RegisterExternalShapes.cpp`：`inferExternalCallShapes` 跳过 `InternalVarArg`。
   - `lib/passes/register/RegisterEliminationInternal.h` & `lib/passes/register/NativeRegisterElimination.cpp`：在 `SignatureRewriteState` 中保存 `InternalVarArgCallsites`，并在 IR 改写前预计算每个调用点的 `SseVarArgCount`（`constantLowByteBeforeCall(..., "RAX")`）。
   - `lib/passes/register/FunctionBuilderSignature.cpp`：新增 `appendNarrowedInternalVarArgSlots`（整型按 `localDefinitionPrefix`、浮点按 `SseVarArgCount` / `FloatLocal` 并通过 `signatureSlotForCallInput` 生成精确浮点槽），在 `callParamSlots` 中优先使用。
2. **`interface-pruning` 清理 `Unused` 内部 vararg 尾参 & 顺带修复 `clonePhi` 插入位置**：
   - `lib/passes/register/RegisterReadProvenance.cpp`：`classifyVarArgFunction` 改为扫描函数内全部 `llvm.va_start`。
   - `include/notdec-bin2llvm/passes/register/NativeInterfacePruning.h` & `lib/passes/register/InterfacePruning.cpp`：对非 pinned/非外部 ABI 的 `Unused` 内部 vararg 函数不将尾参标为 sink 根，并在 `FunctionMaterializer::cloneCall`（按旧 `Function*` 索引 `PrunedVarArgTailsOf`）丢弃尾参及对应 `paramAttrs`。
   - 修复 `FunctionMaterializer::clonePhi`：当 `materializeField` 先向后继块插入 `extractvalue` 后，`clonePhi` 传 `block->getFirstNonPHI()` 避免 PHI 落到非 PHI 指令之后。
3. **单元测试**：
   - `tests/native_register_vararg_test.cpp` 新增 3 个测试：
     - `testInternalVarArgCallsiteNarrowsIntegerAndZeroAlFloatSlots`
     - `testInternalVarArgCallsiteKeepsFloatSlotWhenAlNonZero`
     - `testInterfacePruningDropsUnusedInternalVarArgTail`

### 验证结果

- **单测与 `fortune`**：`notdec.register_elimination.vararg`、`notdec.native_register_read_provenance`、`notdec.native_interface_materialize`、`notdec.native_interface_closure`、`notdec.native_llvm.realworld_fortune_x86_64`（0.74 s）、`notdec.native_llvm.realworld_fortune_i386`（0.80 s）全部通过。
- **`hexx64` 快照（`/tmp/hexx-cur2/snap/000-stack-pad-slot-after.bc`，`--start-stage register-elimination`）**：
  - LLVM 22 `llvm-as` + `opt -passes=verify`：通过（`verify.ok: true`）；耗时 `261.20 s`（基线 ~247 s）。
  - 指标对比（`full.ll` → `vararg-narrow.ll`）：
    - 总寄存器读：`6,538 → 3,171`（**-51.5%**）
    - `entry`：`917 → 552`；`range_entry`：`512 → 361`；`post_call`：`4,801 → 2,160`（**-55.0%**）；`placeholders`：`308 → 98`（**-68.2%**）
    - `vararg` sink 读：`3,750 → 84`（**-97.8%**）
    - `R9`：`1,937 → 679`；`R8`：`1,078 → 160`；`RCX`：`976 → 164`；`RDX`：`540 → 242`；`RSI`：`840 → 759`
    - `unused` 内部 vararg 调用点读：`25 → 0`（`FUN_296910` 全部收成 `call void (i8, ...) @FUN_296910(i8 0)`）
    - `interface-pruning` 裁剪返回字段：`2,175 → 2,357`（+182）
    - `notdec.unknown.`：`25 → 25`（无回退）；`poison_operand_instructions`：`0`；`abi_undefined.calls`：`0`。
  - 手工抽查 `FUN_4e530` 调用点：按调用点保留各自真实的 1 个 / 2 个变参实参，不再补齐未写的 `R8`/`R9`。
