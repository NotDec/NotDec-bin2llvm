# 跨块 `ConsumedLocal` 与 devirtualization 比较消费判定修复规划（2026-11-30）

## 用户原始 prompt

> 先不急着修复具体问题，修复一下第一点里面LivenessOriginReports的问题吧。然后，针对几个具体的问题，分别在log/写出修复的规划文档，我用其他便宜的模型去修复。

## 计划总览

本规划建议在 [20261130-01-native-external-prefix-stack-slot-plan.md](file:///sn640/NotDec/external/NotDec-bin2llvm/logs/20261130-01-native-external-prefix-stack-slot-plan.md)（特别是 `localCount == trailingConsumed` 修复）之后执行：

1. **识别 `icmp` / 比较消费（`loadValueIsConsumed`）**：扩展 [RegisterSummaryCore.cpp:391-416](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/register/RegisterSummaryCore.cpp#L391-L416) 的 `registerValuePendingAtCall()`，不仅将 `loadValueIsMovedAway`（拷到别的寄存器/栈）视为“已消费”，也将 `ICmpInst`（如 GCC devirtualization 的 `cmp rax, rdx`）视为已消费。
2. **将“局部写是否已被消费”纳入前向数据流状态（跨基本块传播）**：当前 `registerValuePendingAtCall()` 只在 `call.getParent()` 单基本块内向回扫描，导致 `entry` 块里 `lea rdx, @FUN_49840; cmp rax, rdx; jne bb_4b1d5` 后在 `bb_4b1d5` 发起 `call rax` 时直接失效。将其改造成 `State` 中的按寄存器 `ConsumedLocal` 标记（写时清 `false`，消费读时置 `true`，多前驱汇合取 `&&`），跨块精确生效。
3. **验证 `FUN_4b090` 等 devirtualization 虚函数调用不再误推 3 参 `(RDI, RSI, RDX)`，消除 ~18 条虚假 `RSI` 入口读**。

---

## 1. 已有 native 状态与问题复现

- **现象（`hexx64.so` 最新基线 `/tmp/q4.ll`）**：
  - `RSI` 残留 12 条 `[32:64)` + 6 条 `[0:32)` `range_entry` 读，典型如 `FUN_4b090`：
    ```llvm
    define internal void @FUN_4b090(i64 %0) {
      %1 = call i32 @notdec.partial_read.i64.i32(ptr nonnull @RSI, i64 32)
      %2 = call i32 @notdec.partial_read.i64.i32(ptr nonnull @RSI, i64 0)
      ...
      %143 = call i64 %138(i64 %0, i64 %142, i64 ptrtoint (ptr @FUN_49840 to i64))
    }
    ```
  - 对应汇编（`4b092`）：
    ```asm
    4b092: lea rdx, [rip + ...]   ; &FUN_49840（写 RDX）
    4b0a8: mov rax, [rdi]
    4b0b6: mov rax, [rax+0x38]
    4b0ba: cmp rax, rdx           ; GCC devirtualization 检查：是否等于已知实现 FUN_49840？
    4b0bd: jne 4b1d5              ; 不相等 -> 跳到 bb_4b1d5 执行 call rax（实际只传 RDI = this）
    ```
- **代码根因**：
  1. [RegisterSummaryFlow.cpp:95-102](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/register/RegisterSummaryFlow.cpp#L95-L102) 用 `!registerValuePendingAtCall(*unitIt->second, call)` 计算 `evidence.ConsumedLocal`。
  2. [RegisterSummaryCore.cpp:391-416](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/register/RegisterSummaryCore.cpp#L391-L416) 的 `registerValuePendingAtCall` 有两个局限：
     - **只扫描 `call` 所在的单个基本块**：`cmp rax, rdx` 在 `entry`，`call rax` 在 `bb_4b1d5`，跨块直接返回 `true`（未消费）；
     - **只认 `loadValueIsMovedAway(*load)`**：即使在同块里，`cmp rax, rdx` 生成的是 `icmp`，不是寄存器间搬运，也不会把 `RDX` 标记为已消费。
  3. 于是 `localDefinitionPrefix` 看到 `RDI=ForwardedEntry, RSI=ForwardedEntry, RDX=LocalDefinition(ConsumedLocal=false)`，硬生生把 1 参虚函数调用推成了 3 参 `(RDI, RSI, RDX)`，强行把从未使用的 `RSI` 拉成 `FUN_4b090` 的入口读。

---

## 2. Ghidra 对照与策略取舍

- **Ghidra 参考**：
  - `/sn640/ghidra/Ghidra/Features/Decompiler/src/decompile/cpp/action.cc`（`ActionActiveParam`、`ActionInputPass`）：Ghidra 通过 SSA 数据流检查调用点前寄存器的定值是否被局部比较/算术消费且不再为该调用准备。
- **复刻策略（本轮做）**：
  - 在 `RegisterSummaryFlow.cpp` 的正向数据流 `State` 中为每个寄存器维护 `bool` 集合 `ConsumedLocals`（或 `std::set<llvm::GlobalVariable *>`）：
    - 写该寄存器（`store` / `partial_write`）或调用 clobber → `state.ConsumedLocals.erase(global)`；
    - 读该寄存器（`load` / `partial_read`）且其值被消费（满足现有 `loadValueIsMovedAway(*load)`，**或**其使用者中包含 `llvm::ICmpInst` 且**不包含**把该值写回同一寄存器的自更新）→ `state.ConsumedLocals.insert(global)`；
    - 多前驱汇合（`joinState`）：只有**所有前驱**都在 `ConsumedLocals` 中（交集）才保留 `ConsumedLocal`（保守：只要有一条路径重新写了该寄存器未消费，就不算已消费）。
  - 在 `callsiteEvidence()` 中：`evidence.ConsumedLocal = state.ConsumedLocals.count(global) != 0`（可直接替代或与 `registerValuePendingAtCall` 合并）。
- **保守暂缓（本轮不做）**：
  - 暂不把所有算术指令（如 `add`/`sub`）都当成消费——因为常见 `mov edx, eax; test edx, edx; jz ...; call foo(rdi, rsi, edx)` 中，`test edx, edx`（`icmp eq %edx, 0`）可能是在检查即将传入 `foo` 的参数是否为空！
  - **关键辨析（非常重要！）**：
    - `test rdx, rdx` 是 `icmp eq %rdx, 0`（单变量判零），很可能是检查参数非空后再传给 `call`；
    - `cmp rax, rdx`（devirtualization）是 `icmp eq %rax, %rdx`（其中 `%rdx` 是常量地址 `ptrtoint @FUN_...` 或刚与调用目标 `%rax` 比较的**非零/函数指针**！）。
    - 因此，**判定 `icmp` 消费时必须收窄到“与非零值/另一变量比较且该寄存器当前存放的是函数指针/常量地址（或另一操作数就是间接调用目标的前驱）”**，或者至少排除 `icmp eq/ne %reg, 0`（判空检查）！否则会误伤 `if (arg != NULL) foo(a, b, arg)`！

---

## 3. 具体实现步骤

### 步骤 1：在 `RegisterSummaryInternal.h` 的 `State` 中增加 `ConsumedLocals`

找到 `Analyzer::State` 定义，添加：
```cpp
std::set<llvm::GlobalVariable *> ConsumedLocals;
```
并在 `State::operator==` 和 `joinState(State &dest, const State &src)` 中正确处理（`joinState` 取交集：仅当 `dest` 和 `src` 同时包含 `global` 时保留）。

### 步骤 2：在 `RegisterSummaryFlow.cpp` 中维护 `ConsumedLocals`

1. 编写辅助函数 `isNonNullCheckComparisonConsumer(const llvm::Instruction &loadInst)`：
   - 遍历 `loadInst.users()`：
     - 若存在 `llvm::ICmpInst *cmp`：
       - 检查另一个操作数 `otherOp`：若 `otherOp` 是 `ConstantInt(0)` 或 `ConstantPointerNull`（即 `test reg, reg` / `cmp reg, 0` 判空检查），则**不算**消费，跳过；
       - 若 `otherOp` 不是 0 常量（例如 `cmp rax, rdx` 比较两个寄存器/函数指针），则视为已消费，返回 `true`。
2. 在正向转移函数 `transferBlock` 中：
   - 遇到 `store @G` / `partial_write(@G, ...)`：`state.ConsumedLocals.erase(global)`；
   - 遇到调用 clobber `G`：`state.ConsumedLocals.erase(global)`；
   - 遇到 `load @G`（且当前 `state` 中 `G` 是 `LocalDefinition`）：若 `loadValueIsMovedAway(*load) || isNonNullCheckComparisonConsumer(*load)`，则 `state.ConsumedLocals.insert(global)`。
3. 在 `callsiteEvidence()`（[RegisterSummaryFlow.cpp:95-102](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/register/RegisterSummaryFlow.cpp#L95-L102)）中：
   ```cpp
   evidence.ConsumedLocal =
       unitIt != UnitsByName.end() &&
       (state.ConsumedLocals.count(unitIt->second) != 0 ||
        !registerValuePendingAtCall(*unitIt->second, call));
   ```

### 步骤 3：补充单元测试

在 `tests/native_register_summary_test.cpp` 或 `tests/native_register_core_test.cpp` 新增两个单测：
1. `testDevirtCmpConsumesLocalAcrossBlock`：构造 `FUN_4b090` 形态（`entry`：`rdx = @fn; cmp rax, rdx; jne bb_call`；`bb_call`：`call rax`），断言 `RDX` 在调用点标记为 `ConsumedLocal == true`，间接调用推断为 1 参（不带 `RSI`/`RDX`）。
2. `testNullCheckTestDoesNotConsumeArg`：构造对照用例（`entry`：`rdx = 42; icmp eq rdx, 0; jne bb_call`；`bb_call`：`call ext`），断言 `RDX` 的 `ConsumedLocal == false`（判空检查不误杀真参数）。

---

## 4. 判断标准与验证命令

```bash
ninja -C build native_register_summary_test native_register_core_test notdec-native-llvm
ctest --test-dir build --output-on-failure -R native_register

build/bin/notdec-native-llvm /tmp/sfr-final.bc \
  --start-stage register-elimination --register-ssa-summary \
  --metrics-json /tmp/fix4.metrics.json \
  -o /tmp/fix4.ll 2>/tmp/fix4.err

/sn640/NotDec/llvm-22.1.0.obj/bin/llvm-as /tmp/fix4.ll -o /tmp/fix4.bc
/sn640/NotDec/llvm-22.1.0.obj/bin/opt -passes=verify /tmp/fix4.bc -o /dev/null
build/bin/notdec-native-llvm /tmp/fix4.ll --register-read-audit
```

### 验收指标
- `FUN_4b090` 中不再残留 `RSI[0:32)` / `RSI[32:64)` 入口读，其间接调用还原为单参 `call i64 %138(i64 %0)`；
- `RSI` 单元寄存器读总量显著下降；
- `notdec.unknown` 不上升，`verify.ok == true`；
- `fortune` 回归通过，确认无真实参数因判空检查被误删。

## 5. 风险与不做什么

- **风险**：如果存在 `if (arg != sentinel) foo(a, b, arg)`（与非零哨兵比较后仍把 `arg` 当作最后一个参数传入），把非零 `icmp` 当消费可能会漏掉该尾参。落地时在 `hexx64.so` 上重点核对 `call_arg_rewrite_missing_binding` 和未知外部函数 arity 变化；若出现误伤，可进一步收窄到“仅对间接调用（`callsite.Indirect`）或 `RDX` 存放的是函数/全局地址（`Constant` / `GlobalValue` / `ptrtoint`）时生效”。
- **不做什么**：不将 `test reg, reg`（与 0 比较）视为消费；不修改已有已知原型外部函数的参数绑定。

---

## 6. 实现记录（2026-11-30，按本规划落地；依赖的 01 已先提交）

### 6.1 已实现内容

1. **`State::ConsumedLocals` 跨块消费事实**（`RegisterSummaryInternal.h`）
   - 写寄存器（`writeRegister` / `restoreRegister` / 调用 effect）清除；
     `joinState` 取交集（所有前驱都消费才算）；
   - `callsiteEvidence` 里
     `ConsumedLocal = ConsumedLocals.count(global) || !registerValuePendingAtCall(...)`。
2. **非判零比较消费**（`RegisterSummaryFlow.cpp`）
   - 完整 load / partial read 的值被 `ICmpInst` 使用、且**对端是函数/全局地址
     常量**时，标记该寄存器已消费（devirtualization 的 `cmp rax, rdx` 形态）；
   - 判零比较（`test reg,reg`）和与普通整数立即数的比较（符号位测试
     `icmp sgt %c, -1`、位测试等）不算消费。
3. **lift 后常量被折进 icmp 的 devirt 形态**（规划未覆盖，必须补）
   - 规划的前提是 `cmp rax, rdx` 会留下 `load @RDX`。hexx64 实际 IR 里
     `%RDX = ptrtoint @FUN_49840` 的 load 被折掉，比较直接用常量：
     `%22 = icmp eq i64 %loaded_rax, ptrtoint(@FUN_49840)`，`RDX` 在函数里
     根本没人读。
   - 因此增加 `constantIsComparedAfter`：`store <函数/全局地址常量>, @REG`
     之后同一基本块里有 icmp 用到同一常量（且不是与 0 比较）时，认为该寄存器
     是死定义、不是调用实参。
4. **前导透传段的"函数自有输入"过滤**（`NativeRegisterSummary.h` 的
   `CallerInput` + `localDefinitionPrefix`）
   - 规划 04 的验收要求 `FUN_4b090` 的 devirt 调用还原成**单参**
     `call i64 %138(i64 %0)`；但规划 01 的 `localCount == trailingConsumed
     → return 0` 会得到 0 参（连 `this` 一起丢掉），两份规划在这个形状上
     结论不一致。
   - 折中实现：全消费分支返回 `max(copiesPrefix, inputPrefix)`，其中
     `inputPrefix` 只统计"当前函数自己读过其入口值（forward 状态
     `MayUseEntry` 覆盖该槽）"或"显式入口值拷贝"的前导寄存器。转发函数
     自己的输入是免费的；转发函数从未当输入用过的寄存器会凭空造入口读。
     于是 `FUN_4b090`：RDI（函数输入）保留、RSI（未使用）与 RDX（被 devirt
     比较消费）丢弃 → 1 参。
5. **`loadValueIsMovedAway` 不做跨块传播**
   - 规划要求的跨块传播如果把"读到值后搬到栈上"也算消费，会误伤
     spill/reload：`store @RSI ... load @RSI ... store 到栈帧` 之后寄存器值
     仍然要传给 callee。hexx64 `FUN_1cc580` 的
     `_Rb_tree_rebalance_for_erase(__z, __header)` 第二实参（`lea` 出来的
     `rdi+824`）就是这样被误删的。同块的 moved-away 判定继续由
     `registerValuePendingAtCall` 负责。

### 6.2 单元测试（`tests/native_register_core_test.cpp`）

- `testDevirtConstantCompareConsumesLocalAcrossBlock`：entry 里
  `store <函数地址常量>, @RDX` + `icmp %target, <同一常量>`，调用在下一个
  基本块；断言间接调用只剩 1 参（`this`），RDX 不被当实参。
- `testNullCheckDoesNotConsumeArgument`：`store 42, @RDX; icmp %v, 0;
  br; call ext`；断言 RDX 仍是实参（判零不消费）。
- 既有的 `testAllConsumedLocalsDropLeadingEntryArguments`
  （RDI/RSI 未使用 → 0 参）继续通过，验证 `inputPrefix` 没有把未使用的
  入口寄存器重新拉回来。

`ctest -E register_elimination.core` 23/23 通过（core 里
`mixed call boundary` 是基线既有失败）；`fortune` x86_64/i386 通过。

### 6.3 hexx64 快照 A/B（相对 01 落地后的 `/tmp/fix1c.ll`）

| 指标 | 01 之后 | 04 之后 |
|---|---:|---:|
| 寄存器读总量 | 358 | **342** |
| RSI 读 | 39 | **27** |
| `indirect` sink | 33 | **21** |
| `local` / `boundary` | 226 / 113 | **219 / 104** |
| `notdec.unknown` | 18 | 18（不变） |
| `poison_operand_instructions` | 0 | 0 |
| `verify.ok` | true | true |

- `FUN_4b090` 的 devirt 调用：
  `call i64 %138(i64 %0, i64 %142, i64 ptrtoint(@FUN_49840))` →
  **`call i64 %137(i64 %136(i64 %0)`**（单参，与规划验收一致）；
  另一个间接调用（`FUN_4b090` 循环里的 2 参调用）不变。
- 对齐后逐调用点比较：仅 14 个调用点元数变化（5 个 callee），全部是把
  之前的过估收敛到真实 arity，例如 `_ZdlPvm`（`operator delete(void*,
  size_t)`）3→2、`under_debugger` 3→2/1、`get_flags_ex` 4→3；
  没有发现把真实实参误删的调用点（`bitcount`/`isalnum`/`_ZdlPv`/
  `_Rb_tree_rebalance_for_erase` 等误删都已在实现中修掉）。

### 6.4 未做/后续

- 消费判定仍是保守近似：只认"与函数地址常量比较"和"常量折进 icmp"的
  devirt 形态；一般变量比较不参与，避免误删真参数。
- `qvector_reserve`/`copy_tinfo_t`/`_Rb_tree_rebalance_for_erase` 等仍有
  过估（例如 `copy_tinfo_t` 实际 2 参、当前 3 参），属其它根因（实参绑定
  与返回槽），不在本规划范围。
