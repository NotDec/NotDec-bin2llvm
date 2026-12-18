# 修复窄外部参数槽（I8/I32）在粗粒度 PlannedRanges 下漏发 call_in 的回归计划

## 用户原始 Prompt
> 1. 当前的bin2llvm方面接下来怎么继续推进，看看当前还存在什么问题
> 2. 作为Reviewer，都推进试试吧，让dsh去执行

## 1. 归属判定与根因分析

- **归属**：Phase 1 `local-register-ssa` 中 `call_in` 区间选择与 `PlannedRanges` 粒度失配 bug（不增减 `Arch2.md` 分析阶段，属于 Reviewer 阶段 D 情况 1）。
- **现象**：`30ec6ca` 合流后，三平台全量回归出现严重语义与读数回归：
  - GCC13 428 cases：`265 -> 951`（新增 `RSI=654`、`RAX=61`）
  - AArch64 106 cases：`114 -> 454`（新增 `x1=260`、`x0=70`）
  - MSVC2022 165 cases：`10 -> 40`（新增 `RDX=28`、`RAX=4`，例如 `O1/huffbench` 中 `memset(ptr, 0, n)` 的实参 `0` 丢失并退化为 `%RDX.arg.gap_read = partial_read(@RDX, 0)`！）
- **根因**：
  1. `FunctionBuilderRanges.cpp:298-329` 的 `plannedRangesCovering(global, offset, width)` 要求 `PlannedRanges[global]` 中的子区间**精确拼接** `[offset, offset + width)`（第 318 行：`if (range.BitOffset + range.BitWidth > end) break;` 遇更宽区间直接返回空）。
  2. 当函数内以粗粒度写寄存器（例如 `xor edx, edx` 写 `RDX[0:32)`，或 `mov rsi, 0` 写 `RSI[0:64)`），而外部原型参数槽为窄类型（如 `memset` 第 2 参数 `ValueType::I8` 槽宽 `8` 位，或 `open`/`close` 参数 `I32` 槽宽 `32` 位）时，`PlannedRanges[RDX]` 只有 `[0:32)` 和 `[32:64)`，没有在 bit 8 切分。
  3. `FunctionBuilderSsa.cpp:1316-1326` 的 `addUnitRanges` 调用 `plannedRangesCovering(unit.Global, 0, 8)` 返回空，且仅在 `width == registerBitWidth(unit)` 时回退，导致**完全漏发 `@RDX` 的 `notdec.reg.call_in`**！
  4. 下游 `NativeRegisterInterfaceRewrite::assembleRange`（第 2210–2245 行）本身原生支持从更宽的 `call_in` 切片取低 `width` 位；但因为 Phase 1 根本没发射 `call_in`，Phase 3 找不到任何来源，只能把 `memset(ptr, 0, n)` 的实参 `0` 丢弃并回退成 `partial_read.i64.i8(@RDX, 0)`！

## 2. 精确修改规格

### 允许修改的文件白名单
1. `lib/passes/register/FunctionBuilderSsa.cpp`
2. `lib/passes/register/NativeRegisterDemandAnalysis.cpp`（仅在核实 `call_in` 宽于槽位时会过观察高位时按槽位掩码截断；若已按槽位截断则不改）
3. `tests/native_pe_test.cpp`

### 修改细节
1. **`lib/passes/register/FunctionBuilderSsa.cpp`（约 L1316–L1330，`addUnitRanges`）**：
   - 当 `plannedRangesCovering(unit.Global, offset, width)` 返回空时，回退收集 `PlannedRanges[unit.Global]` 中所有与 `[offset, offset + width)` 存在字节/位重叠的区间（即 `range.BitOffset < offset + width && offset < range.BitOffset + range.BitWidth`），确保无论寄存器是以 64 位、32 位还是 8 位粒度切分，覆盖 `[offset, offset + width)` 的 `call_in` 绝不漏发。
   - 保持 `useMayUseEntry` 的既有按位交集过滤逻辑不变。
2. **核查 `lib/passes/register/NativeRegisterDemandAnalysis.cpp`**：
   - 检查处理已知外部调用点 `call_in` 被观察位时，是否已按外部参数槽的 `[slot.OffsetBits, slot.OffsetBits + slot.SizeBits)` 掩码与 `call_in` 位段求交（避免 64 位 `call_in` 覆盖 `I8`/`I32` 参数槽时把高 56/32 位也标记为被观察）。若未按槽位截断，按槽位区间截断观察掩码；若已截断则无需修改。
3. **检查 `MSVC2022` 新增的 4 条 `RAX` (`vararg_return_skip`) 回归来源**：
   - 同时检查 `30ec6ca` 对 `NativeExternalPrototype.cpp` 中 `TypedReturn=I32` 或 `RegisterSignatureSlots.cpp` 中 `signatureSlotFromAbi` 的改动是否影响到 `RAX` 返回槽宽度（`32` vs `64`），若有遗留一并核实。
4. **`tests/native_pe_test.cpp`**：
   - 新增正例 `testWin64MemsetI8WithWide32BitZeroWrite`：模拟 `O1/huffbench`，在调用 `@memset` 前用 32 位 `partial_write(@RDX, 0, 32)` 写常量 `0`（不触碰 bit 8 边界），验证经完整 `local-register-ssa` + `register-interface-rewrite` 后 `@memset` 收到精确常量 `i8 0`、无任何 `@RDX` 残留读且 `verifyFunction` 通过。

## 3. 轻量验收标准

1. `ninja -C build native_pe_test native_register_demand_test native_register_interface_test native_register_vararg_test` 编译 0 错误；
2. 4 个测试二进制全部退出码 0；
3. 禁止重链 `notdec-native-llvm` 或跑全量 `ctest`。

## 4. 实施与验收结果（2026-12-18）

- **改动文件**：
  - `lib/passes/register/FunctionBuilderSsa.cpp`（+16）：在 `addUnitRanges` 中当 `plannedRangesCovering(unit.Global, offset, width)` 返回空时，回退收集 `PlannedRanges[unit.Global]` 中所有与 `[offset, offset + width)` 重叠的分段，确保窄参数槽（如 `I8`/`I32`）在粗粒度寄存器写下绝不漏发 `call_in`。
  - `lib/passes/register/NativeRegisterDemandAnalysis.cpp`（+36/-1）：新增 `externalFixedSlotObservedMask`，对已知外部声明固定参数槽按 `[slotBegin, slotEnd) ∩ [callBegin, callEnd)` 精确截断观察位，避免宽 `call_in` 过观察槽外高位。
  - `tests/native_pe_test.cpp`（+83）：新增 `testWin64MemsetI8WithWide32BitZeroWrite` 验证 32 位零写后调用 `memset(..., i8, ...)` 精确传出 `i8 0` 且零 `@RDX` 残留读。
- **二次审计与独立复测**：
  - `git diff` 审计通过（3 个白名单文件，无越界）；
  - 独立复跑 4 个测试二进制全部 PASS：`native_pe_test`（156/156）、`native_register_demand_test`、`native_register_interface_test`、`native_register_vararg_test`。
