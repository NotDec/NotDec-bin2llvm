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
