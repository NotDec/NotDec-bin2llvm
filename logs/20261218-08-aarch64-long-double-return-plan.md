# 修复 AArch64 已知外部原型 LongDouble 返回槽（strtold 等）计划

## 用户原始 Prompt
> /goal 作为 Reviewer 持续迭代推进 NotDec-bin2llvm，遵循 AGENTS.md、Arch2.md、workflow/Reviewer.md 和 workflow/DSH-AGENT.md。连续 2 轮无新静态根因或仅剩待审批项则停止。

## 1. 归属判定与根因分析

- **归属**：AArch64 AAPCS64 `long double`（IEEE 754 binary128）外部返回槽缺失（不增减 `Arch2.md` 分析阶段，属于 Reviewer 阶段 D 情况 1）。
- **现象**：在 `9501f6a` 的 AArch64 106 样本中，剩余 4 条 `z0` 读全部分布在 `O1/printf`（2 条）与 `O1/sort`（2 条）调用 `@strtold` 之后：
  ```llvm
  call void @strtold(i64 %x0.arg, i64 %notdec_stack.native.int102)
  %z0.clobber_read = call i128 @notdec.partial_read.i256.i128(ptr nonnull @z0, i64 0)
  ```
- **根因**：`lib/passes/register/RegisterSignatureSlots.cpp:1077-1087` 的 `typedReturnSlot` 处理 `ValueType::LongDouble` 时只查找 `ST0`（x86 x87 80 位返回）；AArch64 没有 `ST0`，其 `long double` 走 128 位 `q0/z0[0:128)`，因此 `typedReturnSlot` 返回 `std::nullopt`，把 `@strtold` 错重建成 `void` 并丢失 128 位返回值。

## 2. 精确修改规格

### 允许修改的文件白名单
1. `lib/passes/register/RegisterSignatureSlots.cpp`
2. `tests/native_register_demand_test.cpp`

### 修改细节
1. **`lib/passes/register/RegisterSignatureSlots.cpp`（`typedReturnSlot`，约 L1072–L1090）**：
   - 在 `type == NativeExternalPrototype::ValueType::LongDouble` 分支中：
     - 优先查找 `ST0`（保持 x86-64 / i386 SysV 80 位 `x86_fp80` 语义不变）；
     - 若未找到 `ST0` 且 `!abi.FloatOutputsInOrder.empty() && abi.FloatOutputsInOrder.front().SizeBits == 128`（AArch64 `q0/z0` 128 位 binary128 通道），调用 `signatureSlotFromAbi(abi.FloatOutputsInOrder.front(), units, llvm::IntegerType::get(module.getContext(), 128), NativeSignatureSlotKind::FloatRegister)` 返回 128 位浮点输出槽；
     - 其余 ABI（如 Win64 `XMM0_Qa` 64 位）仍返回 `std::nullopt`。
2. **`tests/native_register_demand_test.cpp`**：
   - 新增正例单元测试（并注册到 `main()`）：构造 AArch64 ABI 函数调用 `@strtold`（默认原型 `TypedReturn = ValueType::LongDouble`）并将返回值 `z0[0:128)` 写入内存/返回；运行 `local-register-ssa` + `register-interface-rewrite`，验证 `@strtold` 重建为返回 `i128`、无 `@z0` 残留读且 `verifyFunction` 通过。

## 3. 轻量验收标准

1. `ninja -C build native_register_demand_test native_register_interface_test` 编译 0 错误；
2. `./build/bin/native_register_demand_test` 与 `./build/bin/native_register_interface_test` 退出码 0；
3. 禁止重链 `notdec-native-llvm` 或跑全量 `ctest`。

## 4. 实施、复审与验收结果（2026-12-18）

- **改动文件**：
  - `lib/passes/register/RegisterSignatureSlots.cpp`（+10）：在 `typedReturnSlot` 的 `ValueType::LongDouble` 分支找不到 `ST0` 且 `abi.FloatOutputsInOrder.front().SizeBits == 128` 时，返回 128 位 `i128` `FloatRegister` 槽（AArch64 AAPCS64 binary128 `q0/z0[0:128)`）。
  - `tests/native_register_demand_test.cpp`（+106）：新增 `testAArch64LongDoubleExternalReturnSlot` 验证 `@strtold` 重建为返回 `i128` 且无 `@z0` 残留读。
- **二次审计与独立复测**：
  - `git diff` 审计通过（无越界文件）；
  - `./build/bin/native_register_demand_test` 与 `./build/bin/native_register_interface_test` 独立复跑全部 PASS（exit 0）。
- **提交前独立只读 `dsh` 复审（`/tmp/dsh-aarch64-longdouble-review.jsonl`）**：
  - **通过**：确认不影响 x86-64 SysV / Win64 / i386，下游 `rewriteCallOuts` / `functionTypeForShape` 类型与位宽完全匹配（另记后续可单独补齐 AArch64 `typedParamSlot` 对 `LongDouble` 如 `sqrtl` 参数的支持）。
