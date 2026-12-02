# Phase 2 间接调用目标、乘法尾零、根函数空返回与帧逃逸修复规划（2026-12-02）

## 0. 用户原始 prompt

> 阅读Arch2.md，充分理解代码。当前架构已经改进成了新的三阶段模式，旧的链路已经清理掉了。
> 当前在hexx64.so上依然还有不少寄存器读没有消除掉，继续找例子分析，然后看看怎么修复合适。
> 找hexx64.so上残留的根源问题再分析思考怎么解决。因为一个问题可以会导致对某个寄存器的需求透传出去，导致大量其他的寄存器读。所以不能随便找到一个寄存器读就开始分析，大概率分析不到根因，注意要使用AGENTS.md里面介绍的RegisterReadProvenance的--register-read-audit --register-read-trace功能。其次，当前时间比较紧迫，因此需要加快迭代的速度，参考AGENTS.md里面的分级验收和多worktree并行。
> logs/20261201-01-local-ssa-deferred-interface-plan.md 里面很多的修复都挤在一起，不要这样，这次开始每次修复都创建新的单独的log文件。
> 只需要分析问题并规划怎么修复，不要实际去做，而是将规划的修复步骤分解，写个独立的规划文件到log/下，再交由dsh去执行。阅读DSH-AGENT.md了解dsh的用法。

## 1. 根因定位与语义影响（四项集中于 `NativeRegisterDemandAnalysis.cpp` 的根因）

1. **根因 R3（P0 语义：14 个函数的回调函数指针形参丢失）**：
   - 铁证：`hexx64` 中 `FUN_19e360(RDX)`、`FUN_19e440(R8)`、`FUN_19e5b0(RCX)`、`FUN_20c180(R8)`、`FUN_20c300(RSI)`、`FUN_28ec90(RCX)`、`FUN_28f560(RCX)`、`FUN_28fa30(RCX)`、`FUN_290260(RCX)`、`FUN_2905f0(RCX)`、`FUN_290d80(RCX)`、`FUN_30b5b0(R8)`、`FUN_30c680(RSI)`、`FUN_30ec30(R8)` 全部在 Phase 1 拥有正确的 `MayUseEntry = 0xFFFFFFFFFFFFFFFF`，却在 Phase 2 丢失了形参并留下 `inttoptr %REG.entry.gap_read -> call %fn(...)`。
   - 代码根因：`lib/passes/register/NativeRegisterDemandAnalysis.cpp` L953–960 `initializeObservations()` 对可分析调用只遍历 `call->args()` 与传出栈实参，**漏掉了间接调用的 `call->getCalledOperand()`**。

2. **根因 R5（P1 精度：3 条高 32 位 `partial_read(@RCX/@RSI, 32)`）**：
   - 铁证：`FUN_ed520`、`FUN_e7a50`（`RCX`）与 `FUN_1fbb90`（`RSI`）均有 `MayUseEntryMask = 0xFFFFFFFF`，体内经 LLVM InstCombine 生成 `%1 = lshr i64 %REG.entry, 8; %2 = trunc i64 %1 to i32; mul i32 %2, -256`（`-256` 尾随 8 个零位，实际只观察 `%2` 的低 24 位 = 原寄存器 `8..31` 位）。
   - 代码根因：`NativeRegisterDemandAnalysis.cpp` L1491–1505 把 `Instruction::Mul` 与 `Add`/`Sub` 合并处理为 `getLowBitsSet(width, bits.getActiveBits())`，未扣除常量乘数的尾随零位数 `tz = c.countr_zero()`。

3. **根因 R6a（P1 语义/级联：~40+ 条根函数 `void` 析构 / `_M_erase` 的 `RAX.entry.gap_read`）**：
   - 铁证：`FUN_2fffe0`、`FUN_53240`、`FUN_23c6a0`、`FUN_300b40`、`FUN_b78b0 -> FUN_64890`、`FUN_531b0`、`FUN_64800` 等无直接调用者（根函数）实际上是 `void` 函数：入口 `if (!p) return;` 路径从不写 `RAX`（`MayBeEntry[RAX]` 低 8 位全 1），仅另一分支调用 `_ZdlPv`/`qfree`/虚函数时 clobber 了 `RAX`（`MayBeDefined[RAX] != 0`）。
   - 代码根因：`NativeRegisterDemandAnalysis.cpp` L991–1015 `initializeAbiReturnLive()` 无条件给所有无调用者根函数注入 `LiveOut[RAX] = all-ones`，把这些 `void` 函数错变成 `i64` 返回并在入口早退分支强行产生 `RAX.entry.gap_read`；同时把虚假的 `LiveOut[RAX]` 沿尾调用传播给 `_M_erase` 等内部 callee。

4. **根因 R7a（P1 清理：`ICmpInst` 误判帧逃逸 + 逃逸帧上已证保留 callee-saved 序言保存）**：
   - 铁证：`FUN_270b80`（5 条 callee-saved 读）帧本身无任何 `ptrtoint` 逃逸，仅因死标志比较 `%9 = icmp sgt ptr %notdec_stack.native, ...` 被 `nativeFrameEscapes()`（L140–200）误判为逃逸；`FUN_1f95f0`/`FUN_2766b0`/`FUN_282830`/`FUN_2655b0` 等函数因局部缓冲区的 `ptrtoint` 逃逸，把顶部已证保留的 callee-saved 序言 `store %CS.entry, ptr %notdec_stack.native[hi]` 一并当成初始观察值。

## 2. 修复方案（全部在 `NativeRegisterDemandAnalysis.cpp`）

1. **间接调用目标初始观察值（L953–960）**：
   - 对每个 `isAnalyzableCall(*call)`，若 `call->getCalledFunction() == nullptr`（即间接调用，或 `stripPointerCasts()` 后非 `llvm::Function`），调用 `initializeAddressChain(call->getCalledOperand())`。
2. **`Mul` 常量尾随零收窄（L1491–1505）**：
   - 将 `Instruction::Mul` 从 `Add`/`Sub` 拆出：若 `bits.isZero()` 返回；令 `active = bits.getActiveBits()`。对每个操作数 `idx ∈ {0, 1}`，检查另一操作数 `other = inst.getOperand(1 - idx)`：
     - 若 `other` 是 `llvm::ConstantInt` `c`：若 `c->isZero()` 或 `active <= c->getValue().countr_zero()`，该操作数被观察位为 0（不入队）；否则入队 `APInt::getLowBitsSet(width, active - c->getValue().countr_zero())`；
     - 若 `other` 非常量，退回 `APInt::getLowBitsSet(width, active)`。
3. **根函数 `initializeAbiReturnLive` 排除未定值 `void` 路径（L991–1015）**：
   - 在 `!Options.Sound` 下，当 `slot.UnitName` 不属于 ABI 输入寄存器（`Abi.Inputs.count(slot.UnitName) == 0`，如 x86_64/i386 的 `RAX`/`EAX`）且函数非 vararg 时，查 `fact = factFor(&function, global)`：
     - 若 `fact != nullptr`：
       - 若 `normalize(fact->MayBeDefinedMask, width).isZero()`，直接跳过（从未定义过该返回寄存器）；
       - 令 `rawUse = normalize(fact->RawMayUseEntryMask.getBitWidth() != 0 ? fact->RawMayUseEntryMask : fact->MayUseEntryMask, width)`、`mayEntry = normalize(fact->MayBeEntryMask, width)`；若 `rawUse.isZero()` 且 `mayEntry` 覆盖最低字节（`width >= 8 && (mayEntry & APInt::getLowBitsSet(width, 8)).countPopulation() == 8`），说明存在完全未写返回寄存器的正常 `ret` 路径，该根函数为 `void`，跳过注入 `LiveOut`！（注：`FUN_28e570` 等 `bool` 根函数低字节必被定值，`mayEntry` 低 8 位为 0，不受影响。）
4. **`nativeFrameEscapes` 放行 `ICmpInst` + 逃逸帧上豁免已证保留 callee-saved 序言 `store`**：
   - `nativeFrameEscapes()`（L140–200）：见到 `llvm::ICmpInst` 直接 `continue`（比较返回 `i1`，绝不捕获或经该指针写内存）。
   - `initializeObservations()`（L864–878）：对写入 `notdec_stack.native` 常量偏移的 `StoreInst`，即使整个帧因其他局部缓冲区逃逸，若存储值来自 `notdec.reg.entry(@CS_REG, 0)`（整宽入口节点）且 `CS_REG ∈ Abi.Unaffected` 且该函数的 summary fact 满足 `RawMayUseEntryMask.isZero() && MayBeDefinedMask.isZero()`（已证纯 callee-saved 保存恢复），则跳过将其作为初始观察值（不拖入死 `entry` 活跃性）。

## 3. 分解实施步骤（交由 `dsh` 在主 worktree 执行）

- **范围**：仅允许修改 `lib/passes/register/NativeRegisterDemandAnalysis.cpp`、`tests/native_register_demand_test.cpp`；禁止修改 `logs/`、禁止 `git commit`/`git push`、禁止重链 `notdec-native-llvm`、禁止跑全量 `ctest`。
- **步骤**：
  1. 阅读 `NativeRegisterDemandAnalysis.cpp` L135–215、L835–1020、L1485–1515；
  2. 实现上述 4 处改动；
  3. 在 `tests/native_register_demand_test.cpp` 新增 5 项回归单测并接入 `main()`：
     - `testIndirectCallTargetOperandDemandsEntryParam`（间接调用 `inttoptr %RCX.entry` → `RCX` 进 `EntryDemanded`）；
     - `testMulByConstantTrailingZerosNarrowsDemand`（`lshr %RCX.entry, 8 -> trunc i32 -> mul -256` 只观察 `RCX[0:32)`，不观察 bit 32..39；同时验证非常量/奇数常量仍传播进位）；
     - `testRootFunctionWithUnwrittenReturnPathSkipsAbiReturnLive`（根函数 `if (cond) ret; else call ext()` 有 `MayBeEntry[RAX]=all-ones && MayBeDefined[RAX]=all-ones && RawMayUseEntry=0` → 不注入 `LiveOut[RAX]`；对照 `MayBeEntry[RAX]` 低 8 位为 0 的 `bool` 根函数仍注入 `LiveOut[RAX]`）；
     - `testFrameICmpDoesNotCauseFrameEscape`（`notdec_stack.native` 仅额外参与 `icmp ugt ptr %frame, inttoptr(-25)` 不判逃逸，死保存不入观察闭包）；
     - `testEscapedFrameSkipsProvenCalleeSavedPrologueStore`（局部偏移 `0` 经 `ptrtoint` 逃逸，但高位偏移存已证保留的 `RBX.entry` 不作为初始观察值；对照普通参数 `RDI.entry` 存进逃逸帧仍作为初始观察值）。
  4. 编译并运行：`ninja -C build native_register_demand_test && build/bin/native_register_demand_test`。

## 4. 实测与验收记录

### 4.1 实施提交
- **`a2e8814`**：在 `NativeRegisterDemandAnalysis.cpp` 落地 4 项修复（间接调用 `getCalledOperand()` 初始观察值、`Mul` 常量尾随零收窄、根函数 `initializeAbiReturnLive` 排除低字节 `MayBeEntry` 未写路径、`nativeFrameEscapes` 放行 `ICmpInst` + 逃逸帧豁免已证保留 callee-saved 序言 `store`），`tests/native_register_demand_test.cpp` 新增 5 项单测。
- **`c65bf7e`**（Wave 3 根函数 `void` 外部调用 clobber 门控）：配合 Plan 4 给 `_ZdlPvm`/`_ZdlPv` 补全 `void` 原型后，暴露出 158 个 C++ deleting destructor 根函数（如 `FUN_798c0`）以及尾调用 `void` 内部辅助函数的根函数（如 `FUN_b78b0 -> FUN_64890`）因 `MayBeEntry[RAX]=0` 且 `MayBeDefined[RAX]=all-ones`（仅由 `_ZdlPvm`/`_ZdlPv` clobber 引起）被注入虚假 `LiveOut[RAX]`；新增 `exitValueIsVoidOrEntrySource` 与 `exitRegisterHasOnlyVoidOrEntrySources`，在 `initializeAbiReturnLive()` 中排除全部低字节出口仅来自已知 void/noreturn 外部调用 clobber 或未写入入口值的根函数（间接调用、未知外部调用、真实计算值均保守放行），并在 `tests/native_register_demand_test.cpp` 新增 2 项回归单测。

### 4.2 验收结果（合流 `c65bf7e`）
- **单测**：`native_register_demand_test` 退出 0；12 项核心 `ctest` 12/12 通过。
- **`hexx64` 里程碑对比**（基线 `09d1781` → `c65bf7e`，LLVM 22 `llvm-as` + `opt -passes=verify` 通过）：
  - `indirect` sink 残留读：**`19 → 5`（-14）**，全部 14 个回调函数指针形参恢复（抽检 `FUN_28ec90(i64 %RDI.arg, i64 %RSI.arg, i64 %RDX.arg, i64 %RCX.arg)` 为 0 reads）；
  - `RAX` 残留读：**`49 → 24`（-25）**（相对 Wave 2 暴露的 185 下降 **-161**）；抽检 `FUN_798c0(i64 %RDI.arg) -> void`（仅 `call void @_ZdlPvm; ret void`）、`FUN_b78b0 -> void`、`FUN_64890 -> void`、`FUN_531b0 -> void` 均恢复为 `void` 且 0 reads；
  - `FUN_270b80` 因 `ICmpInst` 误判逃逸产生的 5 条 callee-saved 读完全消除（`define internal void @FUN_270b80(...)`，0 reads）。
- **已知遗留小项**：
  - `FUN_ed520`/`FUN_e7a50`/`FUN_1fbb90`（3 条高 32 位 `partial_read`）：Phase 2 已正确收窄形参为 `i32`，但 Phase 3 构造 `%REG.entry` 高 32 位 `gap_read` 后，LLVM `BDCE` 未化简 `mul i32 (trunc (lshr (or (shl gap, 32), arg), 8)), -256`，留待后续单独处理。
  - `FUN_87210 -> FUN_f1ab0 -> ...` 一组根 `bool` 函数（`setne dl; mov eax, edx`）仍因根函数注入 64 位 `LiveOut[RAX]` 拉入 `RDX[8:32]` 级联，留待下轮专项排查。
