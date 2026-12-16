# 子寄存器 Callee-Saved 向量 ABI 保留与死保存识别计划（AArch64 `d8..d15` / Win64 `XMM6..XMM15`）

## 用户原始 Prompt
> 对，这些都按照推荐的方式来吧，开始推进吧，另外，之前的 agentic 交互式流程里面，模型配置也统一改成 opencode-go 的 deepseek（deepseek-v4.1-flash）

## 1. 归属判定与根因分析

- **归属**：静态分析算法修复（已有 `NativeRegisterSummary` / `NativeRegisterDemandAnalysis` / `NativeRegisterInterfaceRewrite` pass 内部，不增减 `Arch2.md` 分析阶段）。
- **现象**：
  - AArch64 Wave 4 中 `z8=22, z9=19`（合计 **~41 条读**，覆盖 `du`/`df`/`ln`/`chcon`/`cp`/`mv`/`ls`/`sort` 等 20+ 样本），例如 `O1/du::FUN_b9ac` 在逃逸栈帧中通过 `notdec.partial_read.i256.i64(@z8, 0)` / `@z9` 保存 `d8`/`d9` 到本地帧槽，却被记入 `may_use_entry` 且未能清理；
  - Win64 Wave 4 中 `O2/almabench::main` 残留 1 条 `notdec.partial_read.i512.i128(@ZMM6, 0)`（Win64 `XMM6` callee-saved 保存）。
- **精确根因（四处“整寄存器全宽”隐含假设）**：
  1. `AbiFacts`（`lib/passes/register/RegisterEliminationInternal.h:129`）与 `SummaryAbiFacts`（`lib/passes/register/RegisterSummaryInternal.h:193`）只记录了 `Unaffected` 寄存器名集合，未像 `KilledByCallMasks` 那样记录每个 `Unaffected` 寄存器实际受 ABI 保护的位掩码（`UnaffectedMasks`：AArch64 `d8..d15 -> z8..z15` 仅 `[0:64)`，Win64 `XMM6..XMM15 -> ZMM6..ZMM15` 仅 `[0:128)`，标量 `x19..x30`/`RBX`.. 为全宽）；
  2. `lib/passes/register/RegisterSummaryFlow.cpp:608-627`（`partialRead`）无条件调用 `readRegister(state, partialRead->Global, readMask)`，且 `pureEntryValue` 检查整寄存器 `isAllOnes() && isZero()`；与 `LoadInst`（line 404-414）不同，导致 `partial_read` 读取 `d8`/`XMM6` 仅存栈保存时即刻污染 `MayUseEntry`。同时 `partialWrite`（line 633-690）缺少与 `StoreInst`（line 475-493）对称的 `restoreRegister(state, partial->Global, writeMask)` 分支，导致恢复 `d8`/`XMM6` 时把对应位记成 `MayBeDefined` 而非恢复入口值；
  3. `lib/passes/register/NativeRegisterDemandAnalysis.cpp:1319-1348`（`provenPreservedCalleeSavedGlobal`）硬性要求 `boundary->BitWidth == widthIt->second` 且整寄存器 `MayBeDefinedMask.isZero()`，直接拒绝了 64 位 `z8[0:64]`（宽 256）和 128 位 `ZMM6[0:128]`（宽 512）；
  4. `lib/passes/register/NativeRegisterInterfaceRewrite.cpp:157-188`（`collectPreservedCalleeSavedRegisters`）要求整寄存器 `MayBeDefined.isZero()`，且 `isPurePreservedCalleeSavedSaveValue`（line 338-373）只处理 `LoadInst` 未处理 `notdec.partial_read`，导致逃逸帧上的 `d8`/`XMM6` 死保存无法被 `eraseDeadNativeFrameSaves` 清理。

## 2. 精确修改规格

### 允许修改的文件白名单
1. `lib/passes/register/RegisterSummaryInternal.h`
2. `lib/passes/register/RegisterSummarySupport.cpp`
3. `lib/passes/register/RegisterSummaryFlow.cpp`
4. `lib/passes/register/RegisterEliminationInternal.h`
5. `lib/passes/register/RegisterEliminationModel.cpp`
6. `lib/passes/register/NativeRegisterDemandAnalysis.cpp`
7. `lib/passes/register/NativeRegisterInterfaceRewrite.cpp`
8. `tests/native_register_demand_test.cpp`
9. `tests/native_register_interface_test.cpp`

### 详细修改点

1. **ABI `UnaffectedMasks` 建模**：
   - `lib/passes/register/RegisterSummaryInternal.h:193`：在 `SummaryAbiFacts` 新增 `std::map<std::string, llvm::APInt> UnaffectedMasks;`。
   - `lib/passes/register/RegisterSummarySupport.cpp:736-738`：在 `effect.Kind == NativeAbiEffectKind::Unaffected` 分支，用 `storageUnitMask(effect.Storage, 0, units)` 填充 `facts.UnaffectedMasks`（与下面 `KilledByCallMasks` 完全对称；若 `storageUnitMask` 返回空则回退 `fullMask`）。
   - `lib/passes/register/RegisterEliminationInternal.h:129`：在 `AbiFacts` 新增 `std::map<std::string, llvm::APInt> UnaffectedMasks;`。
   - `lib/passes/register/RegisterEliminationModel.cpp:967-972`：在 `effect.Kind == NativeAbiEffectKind::Unaffected` 分支，按 `effect.Storage` 的寄存器视图宽（利用 `defaultSlotWidth` 或 `effect.Storage.Size` + `unit.Size`）为 `name` 计算低位掩码写入 `facts.UnaffectedMasks`（支持 AArch64 `d8..d15 -> 64b`、`Win64 XMM6..XMM15 -> 128b`、标量全宽；若同一 unit 出现多个 `Unaffected` 记录则按位 `|=` 合并）。

2. **`RegisterSummaryFlow.cpp` 子寄存器 callee-saved 保存与恢复对称性**：
   - `partialRead`（line 601-631）：
     - 若 `canTrackSavedEntryRegister(partialRead->Global)` 且 `partialRead->BitOffset == 0` 且 `readMask` 是 `Abi.UnaffectedMasks[unit.Name]` 的子集：
       - 检查 `pureEntryBits`：`before.MayBeEntry.getBitWidth() != 0 && (before.MayBeEntry & readMask) == readMask && (before.MayBeDefined & readMask).isZero()`；
       - 当 `pureEntryBits` 成立时，**与 `LoadInst` 对齐**：不立即调用 `readRegister(state, partialRead->Global, readMask)`，而是将 `state.ValueOrigins[&inst] = ValueOrigin{partialRead->Global, 0, readMask}`（后续若被真实计算/调用/非保存槽消费，`markNarrowEntryValueRead` 会准确记入 `MayUseEntry`；若仅保存至固定栈槽则不污染 `MayUseEntry`）。
     - 其他情况保持原有逻辑不变。
   - `partialWrite`（line 633-690）：
     - 在调用 `markNarrowEntryValueRead(partial->Value)` 之前，先查 `std::optional<ValueOrigin> origin = entryValueOrigin(partial->Value, state);`；
     - 若 `origin && origin->Base == partial->Global && origin->Offset == 0 && partial->BitOffset == 0 && canTrackSavedEntryRegister(origin->Base)`，且 `writeMask` 是 `Abi.UnaffectedMasks[unit.Name]` 的子集且 `(origin->Mask & writeMask) == writeMask`：
       - 执行 `restoreRegister(state, partial->Global, writeMask)` 并 `setRegisterOrigin(state, partial->Global, writeMask, RegisterOriginKind::Entry)`（不调用 `markNarrowEntryValueRead`，不记 `MayBeDefined`），然后 `state.ValueOrigins.erase(&inst); return;`。
     - 其他情况保持原有逻辑不变。

3. **`NativeRegisterDemandAnalysis.cpp`（`provenPreservedCalleeSavedGlobal`，line 1310-1350）**：
   - 允许 `boundary->BitOffset == 0 && boundary->BitWidth > 0 && boundary->BitWidth <= widthIt->second`；
   - 计算 `boundaryMask = llvm::APInt::getLowBitsSet(width, boundary->BitWidth)`；
   - 查询 `Abi.UnaffectedMasks` 中 `unitIt->second.Name` 的掩码 `unaffectedMask`（若未登记则默认 `fullMask(width)`）；要求 `(unaffectedMask & boundaryMask) == boundaryMask`；
   - 将 `MayBeDefined` 检查从 `!normalize(fact->MayBeDefinedMask, width).isZero()` 细化为 `!(normalize(fact->MayBeDefinedMask, width) & boundaryMask).isZero()`（仅要求被保存的子区间未被本函数改写；高 192 位 / 高 384 位被 caller-saved 改写不影响 `d8` / `XMM6` 保留）。

4. **`NativeRegisterInterfaceRewrite.cpp`（`collectPreservedCalleeSavedRegisters` 与 `isPurePreservedCalleeSavedSaveValue`，line 157-188、338-373、441-460、710-725、4957-5005）**：
   - 将 `preservedCalleeSaved` 的值类型从 `std::set<std::string>` 升级为 `std::map<std::string, llvm::APInt>`（记录每个函数各保留寄存器的已证保留位掩码 `preservedMask`）：
     - 在 `collectPreservedCalleeSavedRegisters` 中取 `unaffectedMask`（若无则全宽），只要 `(MayBeDefined & unaffectedMask).isZero()` 且 `lowByte`（sound 模式为 `use & unaffectedMask`）未作为入口值被使用，则记入 `preserved[fn][name] = unaffectedMask`；
   - 在 `isPurePreservedCalleeSavedSaveValue` 中：
     - `LoadInst` 整寄存器读要求 `preservedMask.isAllOnes()`；
     - 新增 `CallBase` 分支识别 `parseNativeRegisterPartialRead(*call)`：若 `partialRead->BitOffset == 0` 且该寄存器在 `preserved` 中存在且 `readMask` 是 `preservedMask` 的子集，则 `pure = true`！

5. **正/反例单元测试**：
   - 在 `tests/native_register_demand_test.cpp` 与 `tests/native_register_interface_test.cpp` 中新增：
     - **正例 1（AArch64 `d8` 保存/恢复在逃逸栈帧中）**：256 位 `@z8`（ABI `Unaffected` 为 `d8` = 低 64 位），函数体在逃逸栈帧中通过 `partial_read.i256.i64(@z8, 0)` 保存并（或在 `abort` 前）保存，即使高 192 位被 clobber，确认 `z8` 不进入 `MayUseEntry`、不生成 `z8` 形参、也不残留 `partial_read(@z8)` 读；
     - **正例 2（Win64 `XMM6` 保存/恢复在逃逸栈帧中）**：512 位 `@ZMM6`（ABI `Unaffected` 为 `XMM6` = 低 128 位），`partial_read.i512.i128(@ZMM6, 0)` 保存至逃逸帧槽并恢复，确认不残留 `ZMM6` 读；
     - **负例**：若函数真实读取并观察 `d8`（例如参与浮点加法返回），或修改了 `d8` 低 64 位且未恢复，确认不得误判为死保存。

## 3. 轻量验收标准

1. `ninja -C build native_register_summary_test native_register_demand_test native_register_interface_test` 编译 0 错误；
2. 上述 3 个单测二进制全部退出 0；
3. 禁止重链 `notdec-native-llvm` 或跑全量 `ctest`（由 Reviewer 审计后统一复验）。

## 4. 实施与验收结果（2026-12-16）

- **改动文件**：
  - `lib/passes/register/RegisterSummaryInternal.h` (+1)、`lib/passes/register/RegisterSummarySupport.cpp` (+78/-1)、`lib/passes/register/RegisterEliminationInternal.h` (+1)、`lib/passes/register/RegisterEliminationModel.cpp` (+86)：为 `SummaryAbiFacts` 与 `AbiFacts` 新增 `UnaffectedMasks`，精确记录 AArch64 `d8..d15`（`z8..z15` 低 64 位）、Win64 `XMM6..XMM15`（`ZMM6..ZMM15` 低 128 位）与标量全宽受保护掩码。
  - `lib/passes/register/RegisterSummaryFlow.cpp` (+65/-5)：`partialRead` 对 `UnaffectedMasks` 覆盖的纯入口子区间延迟 `readRegister`；`partialWrite` 补齐与 `StoreInst` 对称的 `restoreRegister` 恢复分支。
  - `lib/passes/register/NativeRegisterDemandAnalysis.cpp` (+17/-4)：`provenPreservedCalleeSavedGlobal` 按 `UnaffectedMasks` 与 `boundaryMask` 校验子区间保留性，不再要求全寄存器宽度。
  - `lib/passes/register/NativeRegisterInterfaceRewrite.cpp` (+54/-16)：`preservedCalleeSaved` 升级为按位掩码映射，`isPurePreservedCalleeSavedSaveValue` 新增 `notdec.partial_read` 子区间识别。
  - `tests/native_register_demand_test.cpp` (+321)、`tests/native_register_interface_test.cpp` (+466)：新增 AArch64 `d8` 与 Win64 `XMM6` 正/反例单测。
- **二次审计与独立复验**：
  - `git diff` 审计通过（无越界文件，全部位宽与健全性护栏完备）；
  - `./build/bin/native_register_summary_test`（47/47）、`./build/bin/native_register_demand_test`（82/82）、`./build/bin/native_register_interface_test`（82/82）全部 PASS（exit 0）。

### 补充修正 P1b（2026-12-16）：追踪整宽入口经 `trunc/and/lshr+shl+or` 拼装后的实际观察位宽
- **实测发现**：在真实 `O1/du::hash_insert_if_absent` `002-local-register-ssa-after.ll` 中，入口边界为 `notdec.reg.entry.i256(@z8, 0)`（256 位），经 `trunc` + `and 0xffffffff` 与 `lshr 32` + `trunc` + `shl 32` + `or` 拼装成 `i64` 存入逃逸帧槽；原逻辑未处理 `Instruction::And` 且直接拿 `boundary->BitWidth=256` 对比 `d8` 的 64 位 `UnaffectedMask` 导致拒绝。
- **改动**：`lib/passes/register/NativeRegisterDemandAnalysis.cpp`（+101/-17）在 `provenPreservedCalleeSavedGlobalImpl` 追踪 `maxObservedBits` 并支持 `And` 常量掩码，叶节点按 `effectiveBits = min(boundary->BitWidth, maxObservedBits)` 校验 `UnaffectedMask` 与 `MayBeDefinedMask`；`lib/passes/register/NativeRegisterInterfaceRewrite.cpp`（+16）在 `isPurePreservedCalleeSavedSaveValue` 补充 `And` 常量掩码分支；两个单测文件新增正/反例（全 PASS）。
