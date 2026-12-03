# Phase 1/3 入口观察位回退、间接调用实参保活、多写栈实参与多跳帧清理规划（2026-12-03）

## 0. 用户原始 prompt

> 阅读Arch2.md，充分理解代码。当前架构已经改进成了新的三阶段模式，旧的链路已经清理掉了。
> 当前在hexx64.so上还剩下一点寄存器访问没有消除掉，继续找问题分析，然后看看怎么修复合适。之前修复的都是代码自身的问题，如果还存在这种问题的话，就继续找到原因修复。对于这最后一点寄存器访问，还可能是有一些语义信息从外界之中恢复不出来。
> 我们的项目本身就是希望它能够和 AI 交互，其实也就是提供一些命令行的人工接口，去输入一些代码自身的语义信息。比如说函数、外部函数的参数数量、调用约定，以及变参函数的每个调用点的具体参数量等。从这个角度可以去分析一下hexx64里面的二进制语义，然后针对这种分析不出来的情况，可以输入一些信息进去。
> 最新的日志logs/20261202-08-native-semantic-hints-cli-and-3stage-wiring-plan.md底部提到了，hexx64 墙钟耗时从 ~126s 增至 ~252s（集中在 local-register-ssa），主要来自 captureCallsiteStackPointerOffsets
> 在未简化前对超大函数（如 6 万行 FUN_2b3900）额外跑了一遍 NativeStackAddressAnalysis，这个也看看怎么降低耗时。
>
> 找hexx64.so上残留的根源问题再分析思考怎么解决。因为一个问题可以会导致对某个寄存器的需求透传出去，导致大量其他的寄存器读。所以不能随便找到一个寄存器读就开始分析，大概率分析不到根因，注意要使用AGENTS.md里面介绍的RegisterReadProvenance的--register-read-audit --register-read-trace功能。其次，当前时间比较紧迫，因此需要加快迭代的速度，参考AGENTS.md里面的分级验收和多worktree并行。
> logs/20261201-01-local-ssa-deferred-interface-plan.md 里面很多的修复都挤在一起，不要这样，这次开始每次修复都创建新的单独的log文件。
> 只需要分析问题并规划怎么修复，不要实际去做，而是将规划的修复步骤分解，写个独立的规划文件到log/下，再交由dsh去执行。阅读DSH-AGENT.md了解dsh的用法。

## 1. 根因定位（共覆盖 `hexx64.so` 12/48 条代码根因残留读 + 配合 Plan 2 彻底清理 11 条多跳重保存）

### 1.1 `buildEntryValue` 的 `FactIndex` 悬空查找导致 `EntryObserved` 全局失效（3 条读：`FUN_ed520:%RCX[32:32]`、`FUN_e7a50:%RCX[32:32]`、`FUN_1fbb90:%RSI[32:32]`）
- **铁证**（`lib/passes/register/NativeRegisterInterfaceRewrite.cpp` L1802 vs L2765）：
  - `rebuildFunctions()` 重建带新签名的 `llvm::Function*` 后，`FactIndex`（按旧 `Function*` 键索引）已失配；`rewriteCallOuts`（L2765）已补了 `FactIndexByName` 回退，但 `buildEntryValue`（L1802）仍只查 `FactIndex.find(&function)`，导致所有重建后的函数都拿不到 `EntryObserved`；
  - 因此 `FUN_ed520`、`FUN_e7a50`、`FUN_1fbb90` 中 Phase 2 已证明仅观察低 32 位（`EntryObserved = 0xFFFFFFFF`）的 64 位 `notdec.reg.entry.i64` 仍对死位 `[32:64)` 生成了 `notdec.partial_read.i64.i32(@RCX/@RSI, 32)`（跨块 `lshr + trunc` 或 `mul -256` 使后续 `InstCombine` 无法删掉该 call）。

### 1.2 P0 语义 bug：`pruneClobberDerivedCallEvidence` 误删间接调用实参 `call_in`（1 条读：`FUN_161400:%RDX.arg.gap_read`）
- **铁证**（`lib/passes/register/FunctionBuilderSsa.cpp` L1652–1658 与 `FUN_161400:bb_161620`）：
  - `FUN_161400:bb_161620` 在虚调用 `call %188()` 前明确写入了 `movzx edx, dl` 作为第 3 实参，`!notdec.indirect_inputs` 已登记 `RDX`；
  - 但 `pruneClobberDerivedCallEvidence()` 只豁免了 `isInternalArgumentChannel` 与 `isExternalFixedArgumentChannel`（提交 `e1f7dfa`），漏掉了间接调用通道；结果在 `InstCombine` 化简之前把 `RDX[0:32]` 的 `call_in` 误删，导致 Phase 3 丢失真实第 3 实参并回退生成 `%RDX.arg.gap_read`。

### 1.3 多前驱分支写 / 结构体多 `store` 拼装栈实参 + 包含式重叠栈形参合并（8 条 `%RSP.entry`：`FUN_76560`、`FUN_132c10`、`FUN_1115f0`、`FUN_1f5fa0`、`FUN_329c70`、`FUN_163e40`、`FUN_30cd00`、`FUN_20c910`）
- **铁证**（273/273 个调用点均已成功携带 `!notdec.callsite_sp_offset`！）：
  1. **多分支写入冲突**（`FUN_76980 -> FUN_76560`、`FUN_138ab0 -> FUN_132c10`、`FUN_112e30 -> FUN_1115f0` 及 `FUN_1f5fa0`/`FUN_329c70` 的多前驱调用块）：两条前驱路径各自 `store` 不同值到同一出参槽后汇合到调用块，`findStackStoreBefore`（L2078）因 `conflict = true` 返回 `nullptr`，导致 `refineInternalStackParams` 取 `std::min` 把整个 callee 的栈形参裁成 0；
  2. **按值大结构体栈实参**（`FUN_164040 -> FUN_163e40`、`FUN_30cf10 -> FUN_30cd00`、`FUN_20ced0 -> FUN_20c910`）：
     - caller 连续 `push` 5 个 `i64`（`+0,+8,+16,+24,+32`），callee 用 `load i128` 读 `[RSP+8]`/`[RSP+24]` 并夹杂子字段 `load i64`（`+32`）、`load i32`（`+24`/`+28`）；
     - `findStackStoreBefore` 对 `size=16` 遇到两个 8 字节 `store i64` 直接判 `conflict` 返回 `nullptr`；
     - `RegisterSignatureSlots.cpp::appendInternalStackParams` 仅按完全相同 `StackOffset` 合并，未把完全包含在更宽槽 `[24, 40)` 内的窄读（`+24` i32、`+28` i32、`+32` i64）折叠进同一个 `i128` 栈形参。

### 1.4 配套 Plan 2：Phase 3 `eraseDeadNativeFrameSaves` 的多跳到达写与位重组支持（配合彻底清除 11 条 `RBX`/`R12` 重保存）
- **铁证**（`lib/passes/register/NativeRegisterInterfaceRewrite.cpp` L154–271）：
  - `isPurePreservedCalleeSavedSaveValue` L231 对 `LoadInst` 扫描**全函数所有**重叠 `stores`，把 `FUN_2655b0:bb_265480` 尾合块在弹栈之后对 `+80` 的局部变量复用写误当成先前 `bb_265613` reload 的写入者；
  - 同时未穿透 `Or`/`Shl`/`LShr`/`ZExt`/`Trunc` 位拆分重组（`FUN_296b70`），且 `collectPreservedCalleeSavedRegisters` L162 未同步 `!MayUseEntry[0]` 规则。

## 2. 修复方案

1. **`NativeRegisterInterfaceRewrite.cpp::buildEntryValue`（L1802）**：
   - 查 `FactIndex.find(&function)` 未命中时回退查 `FactIndexByName.find(function.getName().str())`，让 `EntryObserved` 真正生效。
2. **`FunctionBuilderSsa.cpp::pruneClobberDerivedCallEvidence`（L1652）**：
   - 新增 helper `isIndirectArgumentChannel(llvm::CallBase *owner, llvm::GlobalVariable *global)`：检查 `owner->getCalledFunction() == nullptr` 且 `owner->getMetadata("notdec.indirect_inputs")` 中包含 `Units[global].Name`；若命中则豁免，绝不剪掉间接调用已确认的输入寄存器通道。
3. **多前驱/多写栈实参回退 `load` + 包含式重叠栈形参合并**：
   - `NativeRegisterInterfaceRewrite.cpp`（L2040–2245）：
     - 新增 `canLoadStackSlotFromFrameBefore(llvm::CallBase &call, int64_t frameOffset, uint64_t size, llvm::AllocaInst *&outFrame)`：反向遍历前驱块（有界预算，如 512 块），在每条路径上追踪 `[frameOffset, frameOffset + size)` 的已覆盖字节集合；当每条到达写路径（在遇到函数入口前）都完整覆盖了目标 `[frameOffset, frameOffset + size)` 的全部字节（含单条宽 store、两条相邻 `i64` store 拼成 `i128`、或多前驱分别写入不同值），且 `frameOffset >= 0 && frameOffset + size <= frameSize` 时，允许通过 `notdec_stack.native` 帧读取；
     - `canReadStackSlotBefore`：先尝试现有 `stackStoreForSlot` + `stackValueFitsSlot` 快速路径；失败时尝试 `canLoadStackSlotFromFrameBefore`；
     - `buildStackArgForSlot`：优先走单支配 `StoreInst` 快速路径（不破坏现有干净 SSA）；回退路径在 `call` 之前生成 `gep i8, ptr %frame, i64 frameOffset` + `load <slotTy>, ptr %ptr, align 1`（若是浮点槽且仅需类型匹配直接按 `slotType(slot)` load）。
   - `RegisterSignatureSlots.cpp`（L473–505 `appendInternalStackParams`）与 `NativeRegisterInterfaceRewrite.cpp`（`rewriteStackParamLoads`）：
     - 在 `appendInternalStackParams` 中收集完按偏移去重后的候选栈参槽后，按 `StackOffset` 升序（同偏移按 `StackSize` 降序）扫描：若当前槽 `[off, off+sz)` 完全包含在前一个已保留的更宽槽 `[prevOff, prevOff+prevSz)` 内（且两者均为整型槽），丢弃冗余子槽，仅保留外层宽槽；
     - 在 `rewriteStackParamLoads` 中匹配 load/store 时改为按**包含区间**匹配（`loadOff >= slot.StackOffset && loadOff + loadSize <= slot.StackOffset + slot.StackSize`）：
       - 只读槽：按相对位偏移 `(loadOff - slot.StackOffset) * 8` 用 `lshr` + `trunc`（支持 `i128 -> i64`/`i32` 提取）替代原 load；
       - 可变槽：已在 Plan 7 中支持 `gep i8, ptr %localAlloca, i64 relOff`，直接复用并确认非 0 相对偏移读写正确。
4. **`NativeRegisterInterfaceRewrite.cpp` 多跳 callee-saved 死保存清理（L154–271）**：
   - `collectPreservedCalleeSavedRegisters`：在 `!Options.Sound` 下同步按 `MayBeDefined == 0 && !(MayUseEntry & lowByte)` 判定 preserved 寄存器；
   - `isPurePreservedCalleeSavedSaveValue`：
     - 对 `LoadInst` 改为仅沿反向 CFG 收集对 `[loadOffset, loadOffset + loadSize)` 的**到达写**（复用/封装简单有界反向 CFG 到达写搜索，只看覆盖区间前的最近写），避开 `bb_265480` 后续对同偏移的局部变量复用写；
     - 放宽 `ZExt`/`Trunc`/`Or`/`Shl`/`LShr`（所有非常量操作数均满足 `isPurePreservedCalleeSavedSaveValue`）。

## 3. 分解实施步骤（Wave 2，交由 `dsh` 在主 worktree `/sn640/NotDec/external/NotDec-bin2llvm` 执行，待 Wave 1 合流后启动）

- **范围**：仅允许修改 `lib/passes/register/FunctionBuilderSsa.cpp`、`lib/passes/register/RegisterSignatureSlots.cpp`、`lib/passes/register/NativeRegisterInterfaceRewrite.cpp`、`tests/native_register_interface_test.cpp`、`tests/native_register_localssa_test.cpp`；禁止修改 `logs/`、禁止 `git commit`/`git push`、禁止重链 `notdec-native-llvm`、禁止跑全量 `ctest`。
- **步骤**：
  1. 修复 `NativeRegisterInterfaceRewrite.cpp::buildEntryValue` 的 `FactIndexByName` 回退；
  2. 修复 `FunctionBuilderSsa.cpp::pruneClobberDerivedCallEvidence` 豁免 `!notdec.indirect_inputs` 间接调用实参通道；
  3. 实现多前驱/多写栈实参回退 `load` + `RegisterSignatureSlots.cpp`/`rewriteStackParamLoads` 包含式重叠栈形参合并与子字段提取；
  4. 升级 `NativeRegisterInterfaceRewrite.cpp` 的 `isPurePreservedCalleeSavedSaveValue` 为到达写 + 位重组支持；
  5. 新增 4 项回归单测：
     - 仅观察低 32 位的 64 位 `notdec.reg.entry.i64` 重建后不再生成 `[32:64)` `gap_read`；
     - 间接调用带 `!notdec.indirect_inputs` 的输入通道在局部 SSA 中不被 `pruneClobberDerivedCallEvidence` 误删；
     - 多前驱分别写不同栈实参值的调用点 + 两次 `store i64` 拼 `load i128`（含重叠 `load i64` at `+32`）的按值结构体栈参均能恢复栈形参且 0 条 `%RSP.entry`；
     - 尾合块弹栈再压栈 + 后续复用旧保存槽（以及 32 位位重组重保存）被 Phase 2+3 完整清除；
  6. 轻量验收：`ninja -C build native_register_demand_test native_register_interface_test native_register_localssa_test` 并全部运行通过。

## 4. 实测与验收记录

### 4.1 实施提交
- **`ea24e23`**（主 worktree `dsh` 执行，编排者 `git diff` 审计发现 3 处边界细节并由聚焦 `dsh` 小单修正后提交）：
  - `lib/passes/register/NativeRegisterInterfaceRewrite.cpp`：
    - `buildEntryValue` 增加 `FactIndexByName` 回退，恢复 `EntryObserved` 对重建后函数的生效；
    - 新增 `canLoadStackSlotFromFrameBefore`（有界 512 块反向 CFG + `uint64_t` 字节掩码，含入口块空前驱保护）并在 `buildStackArgForSlot` 中以 `CreateAlignedLoad(..., Align(1))` 回退读取多前驱/多 `store` 拼装的栈实参；
    - 升级 `collectPreservedCalleeSavedRegisters` 与 `isPurePreservedCalleeSavedSaveValue`（按块索引 + 反向 CFG 到达写 + `ZExt`/`Trunc`/`Or(>=1 非常量)`/`Shl`/`LShr` 位重组）；
    - `rewriteStackParamLoads` 非零相对偏移写 local alloca 时按需降对齐至 `align 1`；
  - `lib/passes/register/FunctionBuilderSsa.cpp`：新增 `isIndirectArgumentChannel` 豁免 `!notdec.indirect_inputs` 输入通道；
  - `lib/passes/register/RegisterSignatureSlots.cpp`：`appendInternalStackParams` 合并包含式重叠整型栈形参槽；
  - `tests/native_register_interface_test.cpp` & `tests/native_register_localssa_test.cpp`：新增 4 项回归单测并全部通过。

### 4.2 验收结果（合流 `679209a`，LLVM 22 verify 通过）
- **单测**：`native_register_demand_test`、`native_register_interface_test`、`native_register_localssa_test` 全部通过；`fortune i386` 残余读 **`14 → 11`（-3）**；
- **`hexx64.so` 真实 IR 抽检**：
  - `FUN_ed520`、`FUN_e7a50`、`FUN_1fbb90` 全部 **3 条** `[32:64)` 死位 `gap_read` 彻底归零；
  - 全部 **8 个**栈参数函数恢复完整栈形参并彻底消除 `%RSP.entry`：
    - 标量多前驱栈参：`FUN_76560`（`+8/+16/+24`）、`FUN_132c10`（`+8`）、`FUN_1115f0`（`+8/+16`）、`FUN_1f5fa0`（`+8`）、`FUN_329c70`（`+8`）；
    - 按值大结构体栈参：`FUN_163e40`（`i128 +8, i128 +24, i64 +40`）、`FUN_30cd00`（`i128 +8, i128 +24, i64 +40`）、`FUN_20c910`（`i128 +8, i128 +24`）；
  - 遗留观察：`FUN_161400:%RDX.arg.gap_read` 在 `emitLocalCallEvidence` 侧本身被跳过（非 `pruneClobberDerivedCallEvidence` 删除），留待后续排查 `emitLocalCallEvidence` 即可彻底收口。
