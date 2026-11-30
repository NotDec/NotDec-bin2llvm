# 外部/间接调用 `localDefinitionPrefix` 跨寄存器槽误吸栈局部写修复规划（2026-11-30）

## 用户原始 prompt

> 先不急着修复具体问题，修复一下第一点里面LivenessOriginReports的问题吧。然后，针对几个具体的问题，分别在log/写出修复的规划文档，我用其他便宜的模型去修复。

## 计划总览

1. **修复 `localDefinitionPrefix` 跨槽边界 bug**：在 [RegisterExternalShapes.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/register/RegisterExternalShapes.cpp#L203-L239) 中，禁止 `leadingEntry` 在“前面全部是 `Register` 槽且没有任何 `LocalDefinition`”的情况下，凭后续 `Stack` 槽的局部栈变量初始化写（`[rsp+0..0x18]`）反向点亮全部 6 个未写整数寄存器（`RDI..R9`）。
2. **修复 `localCount == trailingConsumed` 边界 bug**：当所有 `LocalDefinition` 均已被消费（`localCount == trailingConsumed`）时，直接返回 `0`，避免仅凭已消费的局部写把前面的 `leadingEntry` 保留为参数。
3. **（可选二期，仅在验证有残留时做）排除调用后仍被本函数读/取地址的栈槽**：若 `[rsp+off]` 在调用后立即被本函数读取或取地址传给其他函数（如 `mov rsi, rsp`），则它属于本地栈对象而非 outgoing stack arg。
4. **单测 + `hexx64.so` 快照回归验证**：确保 `FUN_fb2e0`（`get_func`）、`FUN_51620`（虚函数调用）不再误推 10 参，且 `R8`/`R9` 的 70 节点透传链与 `FUN_2a9cf0` 的虚假 `R8`/`R9` 读消失。

---

## 1. 已有 native 状态与问题复现

- **现象（`hexx64.so` 最新基线 `/tmp/q4.ll` / `/tmp/q4.err`）**：
  - `LivenessOriginReports` 显示 `FUN_fb2e0(external_arg, reach=70): entry[0:64) external_arg/external_call(get_func)` 同时污染 `R8`（reach=70）、`R9`（reach=70）、`RCX`（reach=12），导致 5 行小函数 `FUN_2a9cf0` 返回 `{ i64, i64, i64, i64, i64 }` 并在调用点/体内残留 68+ 条 `R8`/`R9` 读。
  - `FUN_fb2e0` 汇编（`fb2e0`）：
    ```asm
    fb2e5: mov rdi, rsi                ; RDI 来自入口 RSI（ForwardedEntry）
    fb2ed: sub rsp, 0x30
    fb301: mov QWORD PTR [rsp],    0x0 ; 本地结构体初始化
    fb309: mov QWORD PTR [rsp+8],  0x0
    fb312: mov QWORD PTR [rsp+10], 0x0
    fb31b: mov QWORD PTR [rsp+18], 0x0
    fb324: call get_func@plt           ; 实际 1 参：func_t *get_func(ea_t)
    fb32c: mov QWORD PTR [rsp], rax
    fb33a: mov rsi, rsp                ; 把本地结构体地址传给 FUN_fb280
    ```
  - 最终 IR 误推成 10 参：`call i64 (...) @get_func(i64 %1, i64 %1, i64 %2, i64 %3, i64 %4, i64 %5, i64 0, i64 0, i64 0, i64 0)`。
  - 同样，`FUN_51620` 的间接调用 `5166a: call [rax+0x50]` 前只设了 `RDI`（来自 `RSI`）并初始化 `[rsp+0..0x18]`，同样被推成 10 参，产生 7 条入口寄存器读（`R9`/`R8`/`RCX`/`RDX`）。
- **代码根因**：
  - [RegisterExternalShapes.cpp:203-239](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/register/RegisterExternalShapes.cpp#L203-L239) 的 `localDefinitionPrefix`：
    1. `leadingEntry` 统计开头连续的 `ForwardedEntry`；在函数入口第一次调用前，`RDI..R9` 6 个寄存器槽全是 `ForwardedEntry`，于是 `leadingEntry = 6`。
    2. 接下来的 `slots[6..9]` 是 `Stack` 槽（`[rsp+0..0x18]`），本地变量初始化使其成为 `LocalDefinition`，于是 `localCount = 4`。
    3. 函数返回 `leadingEntry + localCount - trailingConsumed = 10`，把 6 个未写的寄存器槽全拉进参数！
    4. 此外第 235 行只检查 `if (localCount == 0) return 0;`，当 `localCount == trailingConsumed`（所有局部写都被消费）时，依然错误返回 `leadingEntry`。

---

## 2. Ghidra 对照与策略取舍

- **Ghidra 参考**：
  - `/sn640/ghidra/Ghidra/Features/Decompiler/src/decompile/cpp/fspec.cc`（`ProtoModel::possibleInputParam`、`FuncCallSpecs::commitNewInputs`）与 `/sn640/ghidra/Ghidra/Features/Decompiler/src/decompile/cpp/action.cc`（`ActionActiveParam`）：Ghidra 依赖显式输入参数模型和调用后栈存活分析，不会仅凭栈帧局部写反推全部未写寄存器参数。
- **复刻策略（本轮做）**：
  - 在 `localDefinitionPrefix` 内部严格区分 `Register` 槽和 `Stack` 槽：如果 `leadingEntry > 0` 且 `leadingEntry < slots.size()` 且 `slots[leadingEntry].Kind == NativeRegisterCallInputSlotKind::Stack`（即前面全部是 `ForwardedEntry` 寄存器槽，寄存器槽里没有任何 `LocalDefinition`），直接返回 `0`（不跨越寄存器→栈边界）。
  - 注意 i386 cdecl 没有整数寄存器输入槽，`slots[0]` 本身就是 `Stack` 槽，此时 `leadingEntry == 0`，不会触发该拦截，i386 栈传参完全不受影响。
  - 修复 `if (localCount == 0 || localCount == trailingConsumed) return 0;`。
- **保守暂缓（本轮不做）**：
  - 不做复杂的别名分析来区分“6 个寄存器全是 `LocalDefinition` 后的第 7 个栈槽到底是真栈参还是局部变量”（此类情况极少，且仅在真的填满 6 个局部寄存器写时才会进入栈槽）。
  - 不把 IDA 专有函数 `get_func` 写死到通用内置原型表（通过修复通用推断逻辑自然解决）。

---

## 3. 具体实现步骤

### 步骤 1：修改 `localDefinitionPrefix`

打开 [RegisterExternalShapes.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/register/RegisterExternalShapes.cpp#L203-L239)，修改 `localDefinitionPrefix`：

```cpp
unsigned localDefinitionPrefix(
    llvm::ArrayRef<NativeRegisterCallsiteSlotEvidence> slots) {
  unsigned leadingEntry = 0;
  for (const NativeRegisterCallsiteSlotEvidence &slot : slots) {
    if (slot.Index != leadingEntry) {
      break;
    }
    if (slot.Origin != NativeRegisterCallsiteValueOrigin::ForwardedEntry) {
      break;
    }
    ++leadingEntry;
  }
  // 如果 leadingEntry 已经跨过了全部寄存器槽，直接落在 Stack 槽上，
  // 说明没有任何寄存器槽存在 LocalDefinition；此时 Stack 槽上的写极可能是
  // 本地栈对象初始化（如 mov [rsp], 0），不能借此把全部未写寄存器槽拉为参数。
  // 注：i386 cdecl 没有寄存器参数槽，leadingEntry == 0，不受影响。
  if (leadingEntry > 0 && leadingEntry < slots.size() &&
      slots[leadingEntry].Kind == NativeRegisterCallInputSlotKind::Stack) {
    return 0;
  }
  unsigned localCount = 0;
  unsigned trailingConsumed = 0;
  for (const NativeRegisterCallsiteSlotEvidence &slot : slots.drop_front(
           std::min<size_t>(leadingEntry, slots.size()))) {
    if (slot.Origin != NativeRegisterCallsiteValueOrigin::LocalDefinition) {
      break;
    }
    ++localCount;
    trailingConsumed = slot.ConsumedLocal ? trailingConsumed + 1 : 0;
  }
  if (localCount == 0 || localCount == trailingConsumed) {
    return 0;
  }
  return leadingEntry + localCount - trailingConsumed;
}
```

### 步骤 2：检查 `FUN_fb2e0` 中 `mov rdi, rsi` 的 `RDI` 归类（验证是否会退化成 0 参）

- 注意：`FUN_fb2e0` 入口有 `mov rdi, rsi`（把入口 `RSI` 拷进 `RDI`），在 `RegisterSummaryFlow.cpp` 里 `RDI` 若记为 `ForwardedEntry` 而非 `LocalDefinition`，拦截栈槽后 `FUN_fb2e0` 这一处 `call get_func` 的 `integerCount` 会变成 `0`（而 `hexx64.so` 其他几十处调用 `get_func` 时 `RDI` 是 `LocalDefinition`，仍会推出 `1` 参）。
- 如果 `hexx64.so` 验证中发现有**唯一调用点**是 `mov rdi, rsi; call ext` 导致退化成 0 参的情况，检查 `RegisterSummaryFlow.cpp` 中“跨寄存器拷贝入口值（`mov rdi, rsi`，源寄存器 != 目标寄存器）”是否应标记为 `LocalDefinition`（因为 `mov rdi, rsi` 本身就是显式准备参数 `RDI` 的指令，不是“未触碰的原位透传”！）。
- 先单独测步骤 1；若出现 `mov rdi, rsi` 漏参，再把“异寄存器拷贝”标为 `LocalDefinition` 作为子步骤 1b 补上并加单测。

### 步骤 3：补充单元测试

在 `tests/native_register_elimination_test.cpp`（或 `tests/native_register_core_test.cpp`）新增两个单测：
1. `testUnknownExternalStackInitDoesNotPullEntryRegisters`：x86-64 函数入口未写 `RDI..R9`（全是 `ForwardedEntry`），仅往 `[rsp+0]`、`[rsp+8]` 写 0 后调用未知外部函数，断言推断实参数为 0（绝不能是 8），且函数不产生 `R8`/`R9` 入口形参或寄存器读。
2. `testLocalDefinitionPrefixAllConsumedReturnsZero`：入口 `RDI`/`RSI` 为 `ForwardedEntry`，`RDX` 为已消费的 `LocalDefinition`（`ConsumedLocal = true`），断言推断实参数为 0（而非 2）。

---

## 4. 判断标准与验证命令

### 单元测试与全量测试
```bash
ninja -C build native_register_core_test native_register_summary_test notdec-native-llvm
ctest --test-dir build --output-on-failure -R native_register
```

### `hexx64.so` 快照 A/B 验证（复用 `/tmp/sfr-final.bc`）
```bash
build/bin/notdec-native-llvm /tmp/sfr-final.bc \
  --start-stage register-elimination --register-ssa-summary \
  --metrics-json /tmp/fix1.metrics.json \
  -o /tmp/fix1.ll 2>/tmp/fix1.err

/sn640/NotDec/llvm-22.1.0.obj/bin/llvm-as /tmp/fix1.ll -o /tmp/fix1.bc
/sn640/NotDec/llvm-22.1.0.obj/bin/opt -passes=verify /tmp/fix1.bc -o /dev/null
build/bin/notdec-native-llvm /tmp/fix1.ll --register-read-audit
```

### 验收指标
- `verify.ok == true`，`notdec.unknown` 不上升（<= 18），`poison_operand_instructions == 0`；
- `/tmp/fix1.err` 中 `FUN_fb2e0(external_arg, reach=70)` 从 `R8`/`R9`/`RCX` 源头列表消失；
- `FUN_2a9cf0` 不再返回 `R8`/`R9`，最终寄存器读总量较基线 487 显著下降（预计下降 60~90 条）；
- `FUN_51620` 间接调用不再是 10 参；
- `fortune`（i386 与 x86_64）回归通过且 IR 语义正确。

## 5. 风险与不做什么

- **风险**：极少数真实的“7+ 参转发包装函数”如果前 6 个参数完全原位透传、只额外压第 7 个栈参，会被保守判为 0 参。可通过 `hexx64.so` + `fortune` + `ctest` 验证是否存在误伤（检查 `unknown.calls` 和 `call_arg_rewrite_missing_binding` 是否增加）。
- **不做什么**：不修改 i386 cdecl 栈参数推断；不把特定二进制（IDA）函数硬编码进内置原型表。

---

## 6. 实现记录（2026-11-30，按本规划落地）

### 6.1 已实现内容

1. **`localDefinitionPrefix` 重写**（`lib/passes/register/RegisterExternalShapes.cpp`）
   - 前导透传段改为数 `ForwardedEntryLike` 槽（未触碰入口值 / 整寄存器入口值拷贝）。
   - 新增 `copiesPrefix`：透传段内显式拷贝过的最右位置 + 1，作为实参个数下界。
   - 栈槽拦截：透传段直接走到栈槽时（`slots[leadingEntry].Kind == Stack`），
     栈槽按本地栈对象初始化处理，只返回 `copiesPrefix`（`FUN_fb2e0` 的
     `mov QWORD PTR [rsp], 0` 不再把 RSI..R9 点亮）。
   - 连续本地段之后的 "全部 local 已被消费" 分支返回 `copiesPrefix` 而不是
     规划里的 `0`（若前面有显式拷贝，那些仍是实参；没有拷贝时就是 0，
     与规划一致）。
   - i386 cdecl（无寄存器槽）整段按栈槽数，行为不变。

2. **跨寄存器入口拷贝按 LocalDefinition 记**（规划步骤 1b，`RegisterSummaryRewrite.cpp`）
   - `registerOriginKindForStoredValue` 增加 `target` 参数：只有"原样入口值写回
     同一个寄存器"才是 `Entry`；`mov rdi, rsi` 这类跨寄存器拷贝记 `Local`，
     这样 `mov rdi,rsi; call f` 的 RDI 会计入实参（`FUN_2a8f60` 的
     `get_func` 从 0 参修成 1 参）。

3. **新增"显式拷贝"事实**（实现中发现的必要补充，规划未覆盖）
   - 规划只做了 1b 时，`FUN_e13c0` 的 `call *0x10(%rax)` 从基线 4 参退化成 2 参：
     `mov rdi,rsi / mov rsi,rdi` 交换后 RDI/RSI 变成 Local，打断了
     `leadingEntry` 前导段，中间的透传实参 RDX 被当成入口残留截断。
   - 因此 `State` 增加 `EntryCopies`（整寄存器入口值拷贝的目标寄存器集合，
     `joinState` 取交集、调用/部分写/其它写一律清除），调用点证据增加
     `ForwardedEntryLike` / `ExplicitCopy` 两个字段：
     - `ForwardedEntryLike`：值仍全是入口值（未触碰或整寄存器拷贝），用于
       前导透传段计数；
     - `ExplicitCopy`：该槽是显式整寄存器拷贝，用于 `copiesPrefix`。
   - 效果：`FUN_e13c0` 的间接调用恢复 4 参；`FUN_fb2e0`/`FUN_2a8f60` 仍是 1 参。

### 6.2 单元测试（`tests/native_register_core_test.cpp`）

- `testExternalStackInitDoesNotPullEntryRegisters`：6 个寄存器全未写 + 本地帧
  `[rsp+0..0x18]` 清零 + 未知外部调用 → 0 参、无 R8/R9 读。
- `testAllConsumedLocalsDropLeadingEntryArguments`：RDI/RSI 透传、RDX 本地写且
  已被读 → 0 参（而不是 2 参）。
- `testCrossRegisterEntryCopyCountsAsArgument`：`mov rdi,rsi; call f` → 1 参。
- `testEntryCopiesKeepForwardedMiddleArgument`：交换 RDI/RSI、RDX 未触碰、
  RCX 本地写 → 4 参（防止上面第 3 条的退化）。
- `testEntryCopyBeforeStackInitKeepsSingleArgument`：
  `mov rdi,rsi` + 本地栈清零 + 调用 → 1 参（不是 10 参）。

`ctest -R "register_elimination|native_register_summary|native_spill"` 除
`notdec.register_elimination.core` 里既有的
`mixed call boundary unknown was not attributed to the call`（基线代码同样失败，
与本改动无关）外全部通过；`notdec.native_llvm.realworld_fortune_x86_64/i386`
通过。

### 6.3 hexx64 快照 A/B（`/tmp/sfr-final.bc`，`register-elimination` + 下游）

| 指标 | 基线 | 修复后 |
|---|---:|---:|
| 寄存器读总量（`--register-read-audit`） | 491 | **358** |
| `local` / `boundary` | 331 / 131 | **226 / 113** |
| R8 / R9 / RCX / RDX 读 | 75 / 64 / 44 / 53 | **22 / 12 / 27 / 37** |
| `external` sink | 61 | **12** |
| `notdec.unknown` | 18 | 18（不变） |
| `poison_operand_instructions` | 0 | 0 |
| `verify.ok` | true | true |

关键函数：
- `FUN_fb2e0`：从 `{i64,i64,i64}`、6 参、`get_func(10 参)`变成 `i64`、2 参、
  `get_func(i64 %1)`；不再是任何寄存器的 `external_arg` 源头。
- `FUN_2a9cf0`：返回值从 5 个寄存器字段变成 `i64`（不再有 R8/R9 返回槽）。
- `FUN_2a8f60`：`call get_func()`（0 参）变成 `call get_func(i64 %1)`。
- `FUN_51620`：`call [rax+0x50]` 从 10 参变成 1 参。
- `FUN_a3d80`：`invoke_callbacks(0)` 变成 `invoke_callbacks(0, %arg1, &va_list)`，
  与其汇编一致（`mov %edi,%esi; mov %rsp,%rdx; xor %edi,%edi`）。

调用点实参变化（对齐后逐点比较）：增加集中在 `pack_dd`/`copy_tinfo_t`/
`qvector_reserve`/`qsnprintf`/`_Rb_tree_*` 等真实需要更多实参的调用点；
减少只有基线里被 R8/R9/R10/R11 透传链污染的 `FUN_fb2e0`/`FUN_fb420`/
`FUN_2ac090`/`FUN_103120`/`FUN_103a20` 以及 `get_func` 的 10→1。

### 6.4 未做/后续

- 规划步骤 3（调用后仍被本函数读/取地址的栈槽不算栈参数）没有单独做：
  当前栈槽只在"寄存器参数区被占满"时参与计数，`FUN_fb2e0` 类问题已消除；
  变参函数（`FUN_a3d80` 等）的栈实参仍会跟着函数体里的帧写扩张，属既有机制，
  留待后续单独处理。
- `notdec.register_elimination.core` 的 `mixed call boundary` 失败是基线既有，
  与本规划无关。
