# Win64 尾部残余清尾计划（`Od` thunked `__chkstk` 与 `memset`/`memchr` 原型）

## 用户原始 Prompt
> 对，继续推进吧，按照你推荐的顺序来。同样只需要规划，让dsh执行

## 1. 归属判定与根因分析

- **归属**：静态分析与外部原型表补全（`NativeStackFrame.cpp`、`NativeExternalPrototype.cpp`，不增减 `Arch2.md` 阶段）。
- **现象**：Win64 165 个 PE Wave 3 仅剩 **15 条读**（8 个样本），其中：
  1. `Od/fp-convert`（`GS_OFFSET=1`）与 `Od/huffbench`（`GS_OFFSET=1`）：MSVC `/Od` 通过 1 跳 `internal` `jmp` thunk（如 `FUN_140001055 -> call @FUN_140001830; ret`）调用 `__chkstk`，`foldWin64ChkstkCalls` 未解包 1 跳 thunk 导致跳过折叠；
  2. `O1/sieve`（`RDX=2`）与 `O2/sieve`（`RDX=2`）：`memset(void *, int, size_t)` 在 `NativeExternalPrototype.cpp:720` 未声明第 2 参为 `Int32`，默认全 64 位导致 32 位 `EDX` 实参补出 `RDX[32:32]` 高 32 位假读。

## 2. 精确修改规格

### 允许修改的文件白名单
1. `lib/passes/stack/NativeStackFrame.cpp`
2. `lib/abi/NativeExternalPrototype.cpp`
3. `tests/native_pe_test.cpp`

### 详细修改点
1. **`lib/passes/stack/NativeStackFrame.cpp`**：
   - 在 `foldWin64ChkstkCalls` 中增加 1 跳 `internal` thunk 识别（仅含单个无参 `call`/`tail call` 至已识别的 `__chkstk` helper + `ret void` 的 `internal` 函数，不允许有其他指令或副作用）；
   - 将直接调用该 thunk 的调用点一并按 `__chkstk` 折叠，并在清理死 helper 时先删 `use_empty()` 的 `internal` thunk，再删 `use_empty()` 的 `internal` `__chkstk` helper。
2. **`lib/abi/NativeExternalPrototype.cpp`**：
   - 将 `memset`（line 720）与 `memchr`（line 717）的原型补齐精确参数类型 `{ValueType::PointerSized, ValueType::Int32, ValueType::PointerSized}`（返回 `ValueType::PointerSized`）。
3. **`tests/native_pe_test.cpp`**：
   - 新增单测：Win64 模块中调用方通过 1 跳 `internal` thunk 调用 `__chkstk`，验证 `runNativeStackFrameRewrite` 成功折叠 `sub rsp, rax` 并清理死 thunk 与死 `__chkstk` helper。

## 3. 轻量验收标准
1. `ninja -C build native_pe_test` 编译 0 错误（轻量验收，无需重链 `notdec-native-llvm`）；
2. `./build/bin/native_pe_test` 全部 PASS。

## 4. 实施与验收结果（2026-12-16）

- **改动文件**：
  - `lib/passes/stack/NativeStackFrame.cpp`（+50 / -1）：在 `foldWin64ChkstkCalls` 中新增 `isWin64ChkstkSingleCallThunk`（识别仅含单条无参 `call` 至 `__chkstk` helper + `ret void` 的 1 跳 `internal` thunk），将其调用点纳入折叠并在清理时先删 `use_empty()` 的 `internal` thunk 再删 helper。
  - `lib/abi/NativeExternalPrototype.cpp`（+16 / -2）：为 `memset` 与 `memchr` 补齐 `{ValueType::PointerSized, ValueType::I32, ValueType::PointerSized}` 与返回 `ValueType::PointerSized`。
  - `tests/native_pe_test.cpp`（+94）：新增 `testWin64ChkstkOneHopThunkFold`。
- **二次审计与独立复验**：
  - `./build/bin/native_pe_test`：107/107 PASS（exit 0）。
