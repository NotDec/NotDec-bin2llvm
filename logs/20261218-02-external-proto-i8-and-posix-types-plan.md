# 外部原型新增 I8 字节参数类型与 POSIX 原型参数位宽补齐计划

## 用户原始 Prompt
> 1. 当前的bin2llvm方面接下来怎么继续推进，看看当前还存在什么问题
> 2. 作为Reviewer，都推进试试吧，让dsh去执行

## 1. 归属判定与根因分析

- **归属**：外部函数原型表与 `ValueType` 精度完善（不增减 `Arch2.md` 分析阶段，属于 Reviewer 阶段 D 情况 1）。
- **根因**：
  1. **MSVC Win64 `memset` / `memchr` 低 8 位写入引发假高 24 位读**：
     - 在 `20261218-milestone-msvc2022-x64-all55-08edf6a` 中，`O1/sieve` 与 `O2/sieve` 各残留 1 条 `RDX.clobber_read = partial_read.i64.i24(@RDX, 8)`（共占 MSVC 全量剩余 10 读中的 2 条）。
     - 根因：C11 标准规定 `memset(void *dst, int c, size_t n)` 与 `memchr(const void *s, int c, size_t n)` 仅观察 `(unsigned char)c`（低 8 位）；MSVC `-O1`/`-O2` 因此仅发 `mov dl, 1` 写 `RDX[0:8]`。`NativeExternalPrototype::ValueType` 此前最窄只到 `I32`，导致 `memset`/`memchr` 第 2 参数被标成 `I32`，反推要求观测 `RDX[8:32]` 从而拉出 clobber 读。
  2. **POSIX 常用外部原型缺省 `TypedParams` / `TypedReturn`**：
     - 在 Clang22 语义等价验证（`20261215-phi-coalesce-clang22-all107-sem-equiv-15e467a`）中，`mkostemp`、`close`、`fcntl`、`open`、`openat`、`dup`、`dup2`、`dup3` 等常用 POSIX 声明缺少 `TypedParams`（或 `TypedReturn`），导致 `int` 参数被默认按 `PointerSized`（`i64`）传参，引入多余 `zext` 与调用签名位宽失配（例如 `sort::mkostemp_safer` 中 `call i32 @mkostemp(i64 %RDI.arg, i64 %RSI.arg.wide)`）。

## 2. 精确修改规格

### 允许修改的文件白名单
1. `include/notdec-bin2llvm/abi/NativeExternalPrototype.h`
2. `lib/abi/NativeExternalPrototype.cpp`
3. `lib/core/NativePipelineSpec.cpp`
4. `lib/passes/register/RegisterSignatureSlots.cpp`
5. `lib/passes/stack/NativeStackPadSlot.cpp`
6. `tests/native_pe_test.cpp`

### 修改细节
1. **`include/notdec-bin2llvm/abi/NativeExternalPrototype.h`（约 L50–L66）**：
   - 在 `NativeExternalPrototype::ValueType` 枚举中新增 `I8`。
2. **`lib/abi/NativeExternalPrototype.cpp`**：
   - 约 L25–L50：在类型字符串解析函数中支持 `"i8"` -> `NativeExternalPrototype::ValueType::I8`。
   - 约 L715–L740：将 `memset` 与 `memchr` 的第 2 参数类型从 `ValueType::I32` 改为 `ValueType::I8`（保持第 1、3 参数为 `PointerSized`，返回值为 `PointerSized`）。
   - 补齐以下 POSIX 外部原型的精确 `TypedParams` 与 `TypedReturn`（不改变 `FixedArgs` / `VarArg` / `MaxArgs` 语义）：
     - `close`：`{1, false, false, 1, {ValueType::I32}, ValueType::I32}`
     - `dup`：`{1, false, false, 1, {ValueType::I32}, ValueType::I32}`
     - `dup2`：`{2, false, false, 1, {ValueType::I32, ValueType::I32}, ValueType::I32}`
     - `dup3`：`{3, false, false, 1, {ValueType::I32, ValueType::I32, ValueType::I32}, ValueType::I32}`
     - `fcntl` / `fcntl64`：`{2, true, false, 1, {ValueType::I32, ValueType::I32}, ValueType::I32, 3}`
     - `mkostemp` / `mkostemp64`：`{2, false, false, 1, {ValueType::PointerSized, ValueType::I32}, ValueType::I32}`
     - `open` / `open64`：`{2, true, false, 1, {ValueType::PointerSized, ValueType::I32}, ValueType::I32, 3}`
     - `openat`：`{3, true, false, 1, {ValueType::I32, ValueType::PointerSized, ValueType::I32}, ValueType::I32, 4}`
3. **`lib/core/NativePipelineSpec.cpp`（约 L1301–L1319）**：
   - `prototypeValueTypeName` 增加 `case NativeExternalPrototype::ValueType::I8: return "i8";`。
4. **`lib/passes/register/RegisterSignatureSlots.cpp`（约 L228–L249）**：
   - `llvmTypeForKnownValue` 增加 `case NativeExternalPrototype::ValueType::I8: return llvm::Type::getInt8Ty(context);`。
5. **`lib/passes/stack/NativeStackPadSlot.cpp`（约 L385–L395, L3505–L3518）**：
   - 两处 `switch` 均增加 `case NativeExternalPrototype::ValueType::I8:` 归入 `++fixedGP;` 分支。
6. **`tests/native_pe_test.cpp`**：
   - 新增正例单测 1：Win64 函数仅向 `RDX` 低 8 位写入常量 `1` 后调用 `@memset`，验证经 `register-interface-rewrite` 后 `@memset` 签名为 `(i64, i8, i64)`，且无 `@RDX` 残留读、`verifyFunction` 通过；
   - 新增正例单测 2：核对 `defaultNativeExternalPrototypes()` 中 `memset`/`memchr` 第 2 参数为 `ValueType::I8`，`mkostemp`/`close`/`open`/`openat`/`fcntl`/`dup`/`dup2`/`dup3` 的 `TypedParams`/`TypedReturn` 正确，且 `"i8"` 字符串可经外部原型 JSON 解析。

## 3. 轻量验收标准

1. `ninja -C build native_pe_test native_pipeline_config_test native_stack_pad_slot_test` 编译 0 错误；
2. `./build/bin/native_pe_test`、`./build/bin/native_pipeline_config_test`、`./build/bin/native_stack_pad_slot_test` 全部退出 0；
3. 禁止重链 `notdec-native-llvm` 或跑全量 `ctest`。

## 4. 独立只读复审发现与纠偏规格（2026-12-18）

提交前独立只读 `dsh` 复审（`/tmp/dsh-ext-proto-i8-review.jsonl`）检出 2 个高优先级缺陷：
1. **`RegisterSignatureSlots.cpp:324-331`（`signatureSlotFromAbi`）**：`IntegerRegister` 未按 `llvmType` 收窄 `slot.SizeBits`，导致 `I8` 仍保留 64 位槽宽，`RDX[8:64)` 仍被观察。
   - **修复**：当 `kind == NativeSignatureSlotKind::IntegerRegister` 且 `slot.LlvmType->isIntegerTy()` 时，将 `slot.SizeBits = std::min<uint64_t>(abiSlot.SizeBits, slot.LlvmType->getIntegerBitWidth())`。
2. **`NativeRegisterInterfaceRewrite.cpp:3982-3996`（`rewriteInternalCall`）**：新增 `TypedReturn=I32` 后，旧 `i64()` 声明调用 `fcntl` 在 `newCall->getType() != call.getType()` 时直接放弃改写，导致既有测试 `native_register_vararg_test`（`rpl_fcntl_dupfd_like`）失败。
   - **修复**：当 `!call.getType()->isVoidTy()` 时，若 `call.use_empty()` 直接允许替换；否则若 `newCall->getType() == call.getType()` 直接 RAUW；若两者均为整型则插入 `CreateZExtOrTrunc(newCall, call.getType())` 后 RAUW；其余保守放弃。
3. **测试与注释补强**：
   - 在 `tests/native_pe_test.cpp` 中增强 `testWin64MemsetSecondArgumentIsI8`：在写 `RDX[0:8]` 前加入 clobber（调用外部函数弄脏 `RDX`），验证真正收窄到 8 位后不产生任何 `@RDX` 残留读；
   - 更新 `lib/passes/stack/NativeStackPadSlot.cpp:167` 注释补上 `I8`；
   - 验收集合追加 `native_register_vararg_test` 与 `native_register_interface_test`。

## 5. 实施、复审纠偏与验收结果（2026-12-18）

- **改动文件**：
  - `include/notdec-bin2llvm/abi/NativeExternalPrototype.h`、`lib/abi/NativeExternalPrototype.cpp`、`lib/core/NativePipelineSpec.cpp`、`lib/passes/stack/NativeStackPadSlot.cpp`：新增 `ValueType::I8` 枚举、解析/序列化与栈槽计数，细化 `memset`/`memchr` 第 2 参数为 `I8`，补齐 `close`/`dup`/`dup2`/`dup3`/`fcntl`/`fcntl64`/`mkostemp`/`mkostemp64`/`open`/`open64`/`openat` 精确 `TypedParams` 与 `TypedReturn`。
  - `lib/passes/register/RegisterSignatureSlots.cpp`、`lib/passes/register/NativeRegisterInterfaceRewrite.cpp`：按独立只读复审反馈修复 `signatureSlotFromAbi` 与 `gatherExternalShapes` 的整型寄存器槽宽收窄（`I8` 立即收窄，字宽及以上在接口重建阶段收窄），并在 `rewriteInternalCall` 中支持旧调用 `use_empty` 及整型 `CreateZExtOrTrunc` 返回值适配。
  - `tests/native_pe_test.cpp`：新增并加强 `testWin64MemsetSecondArgumentIsI8`（先 clobber `RDX` 再仅写低 8 位调用 `memset`，验证无任何 `@RDX` 残留读）及原型表/JSON 往返测试。
- **二次审计与独立复测**：
  - `git diff` 审计通过（7 个白名单文件，无越界）；
  - 独立复跑 5 个单测二进制全部 PASS：`native_pe_test`（150/150）、`native_pipeline_config_test`、`native_stack_pad_slot_test`、`native_register_vararg_test`、`native_register_interface_test`。
