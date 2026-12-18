# 修复 AArch64 128 位浮点输出槽导致未知外部/间接调用丢失浮点返回值的计划

## 用户原始 Prompt
> /goal 作为 Reviewer 持续迭代推进 NotDec-bin2llvm，遵循 AGENTS.md、Arch2.md、workflow/Reviewer.md 和 workflow/DSH-AGENT.md。连续 2 轮无新静态根因或仅剩待审批项则停止。

## 1. 归属判定与根因分析

- **归属**：AArch64 ABI 浮点返回槽构造缺失（不增减 `Arch2.md` 分析阶段，属于 Reviewer 阶段 D 情况 1）。
- **现象**：在 `c25f6fc` 的 AArch64 106 样本中，存在 8 处 `z0` 残留读（6 个 case，如 `O1/tail` 的 `xstrtod` 间接调用 `strtod`）：
  ```llvm
  call void %1(i64 %x0.arg, i64 %notdec_stack.native.int88)
  %z0.clobber_read = call i64 @notdec.partial_read.i256.i64(ptr nonnull @z0, i64 0)
  %4 = bitcast i64 %z0.clobber_read to double
  ```
  不仅残留 `z0` 读，更丢失了间接调用的 `double` 返回值语义。
- **根因**：
  1. `AARCH64.cspec:156` 定义浮点输出槽为 `<pentry minsize="1" maxsize="16" storage="float"><register name="q0"/></pentry>`，故 `abi.FloatOutputsInOrder` 中 `z0` 槽的 `SizeBits == 128`（区别于 SysV x86-64 `XMM0_Qa` 的 `SizeBits == 64`）。
  2. `lib/passes/register/RegisterSignatureSlots.cpp:1142-1159` 的 `floatReturnSlotForUnit` 调用 `floatTypeForSlot(ctx, slot)` → `floatTypeForSizeBits(ctx, 128)`（L482–494），该函数仅处理 `<= 32` (`float`)、`<= 64` (`double`)、`<= 80` (`x86_fp80`)，对 `128` 直接返回 `nullptr`。
  3. 因此 `addConservativeUnknownReturnSlots` 在 AArch64 上为未知外部函数与间接调用构造 `z0` 返回槽时永远得到 `std::nullopt`，把所有标量浮点返回静默丢成 `void`。

## 2. 精确修改规格

### 允许修改的文件白名单
1. `lib/passes/register/RegisterSignatureSlots.cpp`
2. `tests/native_register_demand_test.cpp`

### 修改细节
1. **`lib/passes/register/RegisterSignatureSlots.cpp`（约 L1142–L1159，`floatReturnSlotForUnit`）**：
   - 当 `floatTypeForSlot(unit.Global->getContext(), slot)` 返回 `nullptr` 且 `slot.SizeBits == 128`（如 AArch64 `q0` 128 位向量浮点输出通道）时，回退选用 `llvm::Type::getDoubleTy(unit.Global->getContext())`（与 SysV `XMM0_Qa` 保守标量 `double` 返回槽语义对齐；经 `signatureSlotFromAbi` 后 `FloatRegister` 槽 `SizeBits` 自动设为 `64`，既覆盖 `double` 也可由 `assembleRange` 无损切出低 32 位 `float`）。
2. **`tests/native_register_demand_test.cpp`**：
   - 新增正例单元测试（并注册到 `main()`）：构造 AArch64 ABI（`q0`/`z0` 为 128 位浮点输出槽）函数，通过函数指针间接调用并在调用后观测 `z0[0:64)`（`bitcast` 为 `double` 返回或参与 `fcmp`），运行 `local-register-ssa` + `register-interface-rewrite`，验证间接调用类型化为返回 `double`、无 `@z0` 残留读且 `verifyFunction` 通过；
   - 同步验证若仅观测 `x0`（整型输出）则不误选 `z0`（保持互斥规则）。

## 3. 轻量验收标准

1. `ninja -C build native_register_demand_test native_register_interface_test` 编译 0 错误；
2. `./build/bin/native_register_demand_test` 与 `./build/bin/native_register_interface_test` 全部退出码 0；
3. 禁止重链 `notdec-native-llvm` 或跑全量 `ctest`。

## 4. 独立只读复审发现与纠偏规格（2026-12-18）

提交前独立只读 `dsh` 复审（`/tmp/dsh-aarch64-float-ret-review.jsonl`）指出：无条件把 `slot.SizeBits == 128` 回退为 `double`（64 位）会截断 AArch64 合法的 128 位返回（如 `long double`/binary128 或 128 位向量）。

### 精准纠偏规格（按实际观察掩码动态选择 32/64/128 位返回类型）
1. **`lib/passes/register/RegisterEliminationInternal.h`、`lib/passes/register/RegisterSignatureSlots.cpp`（`floatReturnSlotForUnit`）**：
   - 为 `floatReturnSlotForUnit` 增加可选参数 `const llvm::APInt *observedMask = nullptr`（默认 `nullptr`）；
   - 当 `slot.SizeBits == 128` 时：
     - 若 `observedMask != nullptr && !observedMask->isZero()`：取 `unsigned activeBits = observedMask->getActiveBits()`；`activeBits <= 32` 选 `float`，`activeBits <= 64` 选 `double`，`activeBits <= 128` 选 `i128`（`llvm::IntegerType::get(ctx, 128)`），`> 128` 返回 `std::nullopt`；
     - 若 `observedMask == nullptr`：仍回退 `double`（兼容旧路径）。
2. **`lib/passes/register/RegisterEliminationInternal.h`、`lib/passes/register/RegisterExternalShapes.cpp`（`addConservativeUnknownReturnSlots`）**：
   - 增加可选回调参数 `const std::function<llvm::APInt(llvm::StringRef)> &observedMaskForRegister = {}`；调用 `floatReturnSlotForUnit` 时若回调返回非空非零掩码则传入 `&mask`。
3. **`lib/passes/register/NativeRegisterInterfaceRewrite.cpp`（L1541, L1649）**：
   - 在 `appendObservedExternalReturns` 与 `gatherIndirectCallsiteShapes` 调用 `addConservativeUnknownReturnSlots` 时，传入基于 `facts->ExternalReturn` / 汇总 `observedMasks` 的精确 `observedMaskForRegister` 回调。
4. **`tests/native_register_demand_test.cpp`**：
   - 补齐 128 位 `z0[0:128)` 间接调用返回正例（验证重建为返回 `i128`，高 64 位完整保留且无 `@z0` 残留读）；
   - 加强 `x0` 整型互斥测试，断言调用者中无 `@x0` 残留读。

## 5. 实施、复审纠偏与验收结果（2026-12-18）

- **改动文件**：
  - `lib/passes/register/RegisterEliminationInternal.h`、`lib/passes/register/RegisterSignatureSlots.cpp`、`lib/passes/register/RegisterExternalShapes.cpp`、`lib/passes/register/NativeRegisterInterfaceRewrite.cpp`：按独立只读复审反馈，为 `floatReturnSlotForUnit` 与 `addConservativeUnknownReturnSlots` 接入调用点实际观察掩码（`observedExternalReturnMasks` / `facts->ExternalReturn`），对 128 位浮点输出槽（AArch64 `q0/z0`）按 `activeBits` 精确选择 `float`（≤32 位）/ `double`（≤64 位）/ `i128`（≤128 位），避免截断合法 128 位返回。
  - `tests/native_register_demand_test.cpp`：覆盖 AArch64 128 位 `q0/z0` 间接调用返回 `double`、`i128`（高 64 位完整保留）及 `x0` 整型互斥（无 `@x0`/`@z0` 残留读）三类场景。
- **二次审计与独立复测**：
  - `git diff` 审计通过（5 个白名单文件，无越界）；
  - `./build/bin/native_register_demand_test` 与 `./build/bin/native_register_interface_test` 独立复跑全部 PASS（exit 0）。
