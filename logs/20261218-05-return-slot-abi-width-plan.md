# 恢复整型返回槽 ABI 宽度（仅收窄亚字宽输入槽）修复计划

## 用户原始 Prompt
> 1. 当前的bin2llvm方面接下来怎么继续推进，看看当前还存在什么问题
> 2. 作为Reviewer，都推进试试吧，让dsh去执行

## 1. 归属判定与根因分析

- **归属**：`30ec6ca` 引入的整型返回槽宽度回归修复（不增减 `Arch2.md` 分析阶段，属于 Reviewer 阶段 D 情况 1）。
- **现象**：`30ec6ca` 合流后，三平台回归均出现 `RAX` / `x0` 高 32 位 `clobber_read`：
  - MSVC2022：`O1/Oscar` 等 4 处 `@__stdio_common_vfprintf(...)`（`TypedReturn=I32`）返回后出现 `%RAX.clobber_read = load i64, ptr @RAX` + `and -4294967296`；
  - GCC13：61 处 `RAX` 读；
  - AArch64：70 处 `x0` 读。
- **根因**：
  - `30ec6ca` 在 `lib/passes/register/RegisterSignatureSlots.cpp:331-334` 的 `signatureSlotFromAbi()` 中对所有 `IntegerRegister` 按 `LlvmType` 收窄了 `slot.SizeBits`，导致所有 `TypedReturn=I32` 的外部函数返回槽在 64 位 ABI 下 `SizeBits` 从 `64` 缩成 `32`。
  - 在 x86-64 / AArch64 ABI 下，32 位整型返回值写入 `EAX` / `W0` 后整个 64 位寄存器均由该返回值定义（高位零扩展），原设计中返回槽保持 `SizeBits = abiSlot.SizeBits (64)`、`LlvmType = i32`。收窄成 32 后，`rewriteCallOuts` 将 `RAX[32:64)` / `x0[32:64)` 视为未定义 gap，在 caller 观察 64 位返回时硬插 `clobber_read`。

## 2. 精确修改规格

### 允许修改的文件白名单
1. `lib/passes/register/RegisterSignatureSlots.cpp`
2. `tests/native_register_interface_test.cpp`

### 修改细节
1. **`lib/passes/register/RegisterSignatureSlots.cpp`（约 L325–L355, L1210, L1265）**：
   - 在 `signatureSlotFromAbi` 中恢复只对 `FloatRegister` 按 `LlvmType` 覆盖 `SizeBits` 的逻辑，不再收窄 `IntegerRegister` 返回槽；
   - 将 `preserveAbiWidthForWordIntegerParam` 替换为 `narrowSubWordIntegerParamSlot(NativeSignatureSlot &slot)`：仅在 `shapeForKnownExternal` 构造**输入参数槽 `Params`** 时，对 `slot.Kind == NativeSignatureSlotKind::IntegerRegister && slot.Unit != nullptr && slot.LlvmType != nullptr && slot.LlvmType->isIntegerTy() && slot.LlvmType->getIntegerBitWidth() < 32`（即 `I8`）将 `slot.SizeBits = std::min<uint64_t>(slot.SizeBits, slot.LlvmType->getIntegerBitWidth())`。
2. **`tests/native_register_interface_test.cpp`**：
   - 新增正例 `testI32ExternalReturnDoesNotEmitHigh32ClobberRead`：构造 x86-64 函数调用 `TypedReturn=I32` 的外部函数（如 `@close` 或 `@open`）并将完整 64 位 `RAX` 经 `exit` 返回，验证经 `register-interface-rewrite` 后不产生任何 `@RAX` 高 32 位 `clobber_read`、`ret` 正常零扩展且 `verifyFunction` 通过。

## 3. 轻量验收标准

1. `ninja -C build native_register_interface_test native_pe_test native_register_vararg_test` 编译 0 错误；
2. 3 个测试二进制全部退出码 0；
3. 禁止重链 `notdec-native-llvm` 或跑全量 `ctest`。

## 4. 实施与验收结果（2026-12-18）

- **改动文件**：
  - `lib/passes/register/RegisterSignatureSlots.cpp`（+6/-12）：恢复 `signatureSlotFromAbi` 仅对 `FloatRegister` 覆盖 `SizeBits`，使整型返回槽保持 64 位 ABI 宽度；将 `preserveAbiWidthForWordIntegerParam` 替换为 `narrowSubWordIntegerParamSlot`，仅在 `shapeForKnownExternal` 对亚字宽输入槽（`< 32` 位，即 `I8`）收窄 `SizeBits`。
  - `tests/native_register_interface_test.cpp`（+68）：新增 `testI32ExternalReturnDoesNotEmitHigh32ClobberRead` 验证调用返回 `I32` 的外部函数且 caller 观察 64 位 `RAX` 时不产生高 32 位 `clobber_read`。
- **二次审计与独立复测**：
  - `git diff` 审计通过（2 个白名单文件，无越界）；
  - 独立复跑 `native_register_interface_test`、`native_pe_test`（150/150）、`native_register_vararg_test` 全部 PASS。
