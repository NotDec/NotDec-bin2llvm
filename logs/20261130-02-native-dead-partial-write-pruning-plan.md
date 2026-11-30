# `applyPartialWidthNarrowing` 清理值层 0 位被观察的死 `partial_write` 修复规划（2026-11-30）

## 用户原始 prompt

> 先不急着修复具体问题，修复一下第一点里面LivenessOriginReports的问题吧。然后，针对几个具体的问题，分别在log/写出修复的规划文档，我用其他便宜的模型去修复。

## 计划总览

1. **在 `WidthPlans` 中收集“被观察位为 0”的死 `partial_write`**：在 [RegisterSummaryRewrite.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/register/RegisterSummaryRewrite.cpp#L599-L760) 的宽度窄化计划收集阶段，记录第一遍值层两层定点（`UseDemandedBitsLayer = true`）已证明 `observed == 0` 的非 ignored 寄存器 `partial_write`。
2. **在 `applyPartialWidthNarrowing()` 中删除这些死 `partial_write` 并级联清理死读**：在 [RegisterSummaryRewrite.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/register/RegisterSummaryRewrite.cpp#L806-L950) 中删除死 `partial_write`，并沿单向工作表级联删除因此变为 `use_empty()` 的纯 SSA 运算（`and`/`or`/`xor`/cast/`select`/`phi`）和死 `partial_read`。
3. **验证重跑第二遍 `runBottomUp()` + `runTopDownLiveness()` 后，`R10`/`R11`/`R8`/`R9` 的 70 节点死读透传链直接归零**。

---

## 1. 已有 native 状态与问题复现

- **现象（`hexx64.so` 最新基线 `/tmp/q4.err`）**：
  - `R10 nodes=70 sources=1 pass_through=45`：唯一源头 `FUN_1d52d0(reach=70): bb_1d5bda[8:32) local_read/dead_write(and->dead@R8[8:32))`
  - `R11 nodes=69 sources=1 pass_through=43`：唯一源头 `FUN_1d01c0(reach=69): bb_1d0521[8:32) local_read/dead_write(and->dead@R8[8:32))`
  - `R8` / `R9` 同样各有 `FUN_1d52d0(reach=70/73)`、`FUN_1d01c0(reach=70)`、`FUN_1c72c0(reach=3)`。
  - 典型汇编（`FUN_1d52d0` `1d5be5`）：
    ```asm
    1d5be5: setne  r8b
    1d5bec: setbe  r10b
    1d5bf0: and    r8d, r10d      ; PreSummaryPeephole 拆成 [0:8) 和 [8:32)
    1d5bfb: test   r8b, r8b       ; 只读 R8[0:8)！R8[8:32) 从未被读
    ```
- **代码根因**：
  1. `splitWideBitwiseRegisterOps` 已把 `and r8d, r10d` 拆成低 8 位和高 24 位两段。
  2. 在 [RegisterSummaryCore.cpp:36-70](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/register/RegisterSummaryCore.cpp#L36-L70) 中，第一遍 `UseDemandedBitsLayer = true` 的两层定点已经算出 `partial_write(@R8, and_hi, 8, 24)` 的 `observedWrites == 0`（0 位被观察）。
  3. 但 `applyPartialWidthNarrowing()`（[RegisterSummaryRewrite.cpp:806](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/register/RegisterSummaryRewrite.cpp#L806)）只处理 `0 < target < declared` 的窄化，**对 `observed == 0` 的死 `partial_write` 什么也不做**。
  4. 紧接着第 67 行将 `UseDemandedBitsLayer = false` 重跑 `runBottomUp()` + `runTopDownLiveness()`，这些 100% 死的 `partial_read(@R10, 8, 24)` 重新进入 `MayUseEntry` 并沿调用图扩散到 70 个函数，直到最终 `final-cleanup` + `BDCE` 才在 `FUN_1d52d0` 体内删掉（`FUN_1d52d0` 最终 0 条寄存器读，但 70 个 caller 已受污染）。

---

## 2. Ghidra 对照与策略取舍

- **Ghidra 参考**：
  - `/sn640/ghidra/Ghidra/Features/Decompiler/src/decompile/cpp/coreaction.cc`（`ActionDeadCode`）与 `/sn640/ghidra/Ghidra/Features/Decompiler/src/decompile/cpp/heritage.cc`：Ghidra 在死代码消除中会直接删除无人消费的子寄存器定值（dead `SUBPIECE`/varnode），使其依赖的高位输入不再作为函数入口参数传播。
- **复刻策略（本轮做）**：
  - 仅删除第一遍值层定点已证明 `observed == 0` 的**非 ignored 寄存器 `partial_write`**（或限制在通用整数寄存器；注意跳过 `RSP`/`FS_OFFSET`/ignored 寄存器），并在删除后级联清理因此变成 `use_empty()` 且无副作用的纯 SSA 指令及 `notdec.partial_read`。
  - **关键安全约束**：
    - 绝不删除 `isX64Low32GprWrite`（`off == 0 && width == 32 && fullWidth == 64`）除非其隐含的 `[32:64)` 清零位也未被观察！更稳妥的做法：如果 `isX64Low32GprWrite` 且 `observed == 0`，只当其本身（含 `[32:64)`）在 `liveBeforeBlock` 里真的全部 `observed == 0` 才删，或者**首版只删中段 `partial_write`（`BitOffset > 0`）以及非低 32 位的死 `partial_write`**（`FUN_1d52d0` / `FUN_1d01c0` / `FUN_1c72c0` 全是 `BitOffset == 8` 的高 24 位写，100% 不影响低 32 位清零语义！）。
    - **绝不删除整寄存器 `store @REG`**（防止误删 callee-saved 保存恢复或未知外部调用前的准备写——因为第一遍时未知外部调用已带入外部签名，但保守起见首版只针对 `partial_write` 即可，且检查 `BitOffset > 0` 或完整检查 `observed` 覆盖全写范围）。
- **保守暂缓（本轮不做）**：
  - 暂不在 `applyPartialWidthNarrowing()` 里删除整寄存器 `store @REG`（留给后续 `NativeRegisterElimination` 的死存储清理阶段）。

---

## 3. 具体实现步骤

### 步骤 1：在 `PartialWidthPlan` 中增加死 `partial_write` 列表

查看 [RegisterSummaryInternal.h](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/register/RegisterSummaryInternal.h) 中 `PartialWidthPlan` 的定义，新增字段：
```cpp
std::vector<llvm::CallBase *> DeadPartialWrites;
```

### 步骤 2：在 `analyzeCallerLiveness()` 收集 `DeadPartialWrites`

在 [RegisterSummaryRewrite.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/register/RegisterSummaryRewrite.cpp#L655-L755) 的 `if (UseDemandedBitsLayer && Options.NarrowPartialAccesses)` 块内：
- 遍历函数指令时，遇到 `partial_write`（`parseNativeRegisterPartialWrite(*call)`）：
  - 若 `write->Global` 对应非 ignored 寄存器（且非 `RSP`/`RBP`/segment base），
  - 且 `observedWrites.find(&inst)` 存在且 `observed.isZero()`，
  - 且 `!isX64Low32GprWrite(*write, unit)`（或确认 `liveBits` 在 `[32:64)` 也为 0；建议直接要求 `write->BitOffset > 0 || !isX64Low32GprWrite(*write, unit)`，同时排除 `write->Global` 为 `RSP`/`RBP`），
  - 则 `plan.DeadPartialWrites.push_back(call);`。
- 注意确认 `liveBeforeBlock` 对 `partial_write` 写入 `observedWrites` 的逻辑（[RegisterSummarySignature.cpp:75-90](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/register/RegisterSummarySignature.cpp#L75-L90)）：确认 `observedWrites[&inst]` 记录的是该写覆盖位段上所有后续活跃位，当它全为 0 时，删除该 `partial_write` 严格等价！
- **特别核查**：在 `FUN_1d52d0` 里 `partial_write(@R8, and_hi, 8, 24)` 删除后，`R8[8:32)` 的 `MayBeDefined` 变为 0、`MayBeEntry` 保持 1（对调用者而言本来就是未写位，反而更准确，因为原汇编中 `R8[8:32)` 写的是垃圾值且没人用）。

### 步骤 3：在 `applyPartialWidthNarrowing()` 中执行删除与级联清理

在 [RegisterSummaryRewrite.cpp:806](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/register/RegisterSummaryRewrite.cpp#L806) 的 `applyPartialWidthNarrowing()` 末尾（或在窄化之前/之后）：
1. 对 `plan.DeadPartialWrites` 中的每条 `call`（检查 `call->getParent() != nullptr`）：
   - 先取出 `write->Value`（如果是 `llvm::Instruction *`，入队 `deadWorklist`）；
   - `call->eraseFromParent(); ++changed;`
2. 级联清理 `deadWorklist`：
   - 弹出 `inst`，若 `inst->getParent() == nullptr || !inst->use_empty()` 则跳过；
   - 仅当 `inst` 是纯无副作用指令（`BinaryOperator`、`CastInst`、`SelectInst`、`FreezeInst`）或 `parseNativeRegisterPartialRead(*call).has_value()` 时：
     - 将其操作数中的 `llvm::Instruction *` 入队；
     - `inst->eraseFromParent();`（注意：跳过 `PHINode` 以免破坏循环块结构，或仅删非循环无用 PHI）。
3. 因为 `changed != 0`，[RegisterSummaryCore.cpp:56-64](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/register/RegisterSummaryCore.cpp#L56-L64) 会自动触发重跑 `runBottomUp()`，再跑最终 `runTopDownLiveness()`！

### 步骤 4：补充单元测试

在 [tests/native_register_summary_test.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/tests/native_register_summary_test.cpp) 新增单测 `testNarrowPartialAccessesPrunesDeadPartialWriteAndRead`：
- 构造与 `FUN_1d52d0` 同构的模块：`reader` 读 `R10[8:32)` 和 `R8[8:32)` 做 `and` 写回死位 `R8[8:32)`，只把 `R8[0:8)` 写到 `RAX`；`caller` 调用 `clobberer`（写 `R10`）再调用 `reader`。
- 开启 `Options.NarrowPartialAccesses = true` 运行 `runNativeRegisterSummary`。
- 断言：
  1. `reader` 中不再有 `R10` 的 `MayUseEntry`；
  2. `R10` 不再出现在 `summary.LivenessOrigins` 中（0 透传！）；
  3. 模块通过 `llvm::verifyModule`。

---

## 4. 判断标准与验证命令

```bash
ninja -C build native_register_summary_test native_register_core_test notdec-native-llvm
ctest --test-dir build --output-on-failure -R native_register

build/bin/notdec-native-llvm /tmp/sfr-final.bc \
  --start-stage register-elimination --register-ssa-summary \
  --metrics-json /tmp/fix2.metrics.json \
  -o /tmp/fix2.ll 2>/tmp/fix2.err

/sn640/NotDec/llvm-22.1.0.obj/bin/llvm-as /tmp/fix2.ll -o /tmp/fix2.bc
/sn640/NotDec/llvm-22.1.0.obj/bin/opt -passes=verify /tmp/fix2.bc -o /dev/null
grep -A 8 "^Native register liveness: R1[01]" /tmp/fix2.err
```

### 验收指标
- `R10`（原 70 节点 / 45 透传）和 `R11`（原 69 节点 / 43 透传）的透传链**直接归零**（或完全从 `LivenessOrigins` 消失）；
- `FUN_1d52d0` / `FUN_1d01c0` / `FUN_1c72c0` 从 `R8`/`R9` 的 `LivenessOrigins` 源头列表消失；
- `verify.ok == true`，`notdec.unknown` 不上升，`poison_operand_instructions == 0`；
- `fortune` 回归通过。

## 5. 风险与不做什么

- **风险**：若某个 `partial_write` 的目标寄存器在第二遍之后被某个未建模的外部调用/间接调用隐式读取，删除该写会导致该位变成 `MayBeEntry=1`。但 `NarrowPartialAccesses` 在**第二遍 `NativeRegisterSummary`** 中运行（此时外部签名与间接调用输入已经注入），所以 `observed == 0` 是精确的。需用 `hexx64.so` + `fortune` 验证 `unknown` 和寄存器读不能恶化。
- **不做什么**：不删除整寄存器 `store @REG`；不删除 `RSP`/`RBP`/segment 寄存器的写；不改动 `UseDemandedBitsLayer = true` 的两层定点算法本身。
