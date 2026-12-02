# 调用点栈指针偏移传递与可变入口栈参数重写规划（2026-12-02）

## 0. 用户原始 prompt

> 阅读Arch2.md，充分理解代码。当前架构已经改进成了新的三阶段模式，旧的链路已经清理掉了。
> 当前在hexx64.so上还剩下一点寄存器访问没有消除掉，继续找问题分析，然后看看怎么修复合适。之前修复的都是代码自身的问题，如果还存在这种问题的话，就继续找到原因修复。对于这最后一点寄存器访问，还可能是有一些语义信息从外界之中恢复不出来。
> 我们的项目本身就是希望它能够和 AI 交互，其实也就是提供一些命令行的人工接口，去输入一些代码自身的语义信息。比如说函数、外部函数的参数数量、调用约定，以及变参函数的每个调用点的具体参数量等。从这个角度可以去分析一下hexx64里面的二进制语义，然后针对这种分析不出来的情况，可以输入一些信息进去。
> 找hexx64.so上残留的根源问题再分析思考怎么解决。因为一个问题可以会导致对某个寄存器的需求透传出去，导致大量其他的寄存器读。所以不能随便找到一个寄存器读就开始分析，大概率分析不到根因，注意要使用AGENTS.md里面介绍的RegisterReadProvenance的--register-read-audit --register-read-trace功能。其次，当前时间比较紧迫，因此需要加快迭代的速度，参考AGENTS.md里面的分级验收和多worktree并行。
> logs/20261201-01-local-ssa-deferred-interface-plan.md 里面很多的修复都挤在一起，不要这样，这次开始每次修复都创建新的单独的log文件。
> 只需要分析问题并规划怎么修复，不要实际去做，而是将规划的修复步骤分解，写个独立的规划文件到log/下，再交由dsh去执行。阅读DSH-AGENT.md了解dsh的用法。

## 1. 根因定位与语义影响

在当前 `hexx64` 三阶段产物（`16e749c`，`/tmp/w3-hexx.bc`）中，残留 **30 条 `%RSP.entry = load i64, ptr @RSP`**（占全部 177 条残余读的 17%）。逐个分类后，25/30 条由以下两项清晰的 P0 语义与实现缺口造成（剩余 5 条为 4 个 GCC `.cold` 拆分块与 1 个 vararg 溢出区函数）：

1. **根因 R8（15 个第 7/8 栈参数函数丢失栈形参：`FUN_6ef10`、`FUN_1115f0`、`FUN_329c70`、`FUN_53c00`、`FUN_54a00`、`FUN_55140`、`FUN_ebef0`、`FUN_135f80`、`FUN_f2220`、`FUN_effc0`、`FUN_76560`、`FUN_13aa80`、`FUN_1ccbc0`、`FUN_1f5fa0`、`FUN_2c7500`）**：
   - **铁证**（对照 `001-stack-frame-rewrite-after.bc` 与 `000-local-register-ssa-after.bc` 中的 `FUN_76980 -> FUN_6ef10`）：
     - 在 `001-stack-frame-rewrite-after.bc` 中，`FUN_76980` 在调用 `FUN_6ef10` 前完整保留了 `sub rsp, 8; store @RSP; store i64 1, ptr %notdec_stack.native+16; call @FUN_6ef10(); add rsp, 8; store @RSP`；
     - 在 Phase 1（`NativeLocalRegisterSSA`）中，构建局部 SSA 时将所有 `store @RSP` 清理掉，却没有在调用指令上保存当时 `RSP` 相对 `notdec_stack.native` 的偏移（`+16`）；
     - 到了 Phase 2（`NativeRegisterDemandAnalysis::callerFrameOffsetForStackSlot`）与 Phase 3（`NativeRegisterInterfaceRewrite::callerFrameOffsetForStackSlot`），`NativeStackAddressAnalysis::stackPointerBefore(call)` 看不到任何 `@RSP` 写，只能退回默认偏移 `0`，到 `notdec_stack.native+0` 找实参槽失败 → `refineInternalStackParams` 对所有调用者取 `std::min`，只要任意 1 个调用者找不到就将 `FUN_6ef10`（乃至有 195 个调用者的 `FUN_329c70`）的栈形参全部裁成 0，导致函数体残留 `%RSP.entry`！
     - 更严重的是：若 `notdec_stack.native+0` 恰好存了别的局部值，还会静默读错实参槽。

2. **根因 R9（P0 语义：10 个原地修改入口栈参数的函数丢失写语义并残留 `%RSP.entry`：`FUN_72fd0`、`FUN_8e220`、`FUN_a6b50`、`FUN_e31a0`、`FUN_f1ab0`、`FUN_f1a00`、`FUN_15b3b0`、`FUN_174c00`、`FUN_206d20`、`FUN_2b3900`）**：
   - **铁证**（`FUN_f1ab0`）：
     - `FUN_f1ab0` 既以 `i8` 又以 `i32` 读 `[RSP_entry + 8]`，同时在 `bb_f1b78` 中执行 `store i32 (flags | 2), ptr [RSP_entry + 8]`（C 代码按值修改第 7 个栈参数 `flags |= 2;`）；
     - 当前 `appendInternalStackParams` 以 `(offset, sizeBits)` 为键，生成了两个重叠栈形参 `i8 %"stack+8.arg", i32 %"stack+8.arg1"`；
     - `rewriteStackParamLoads` 只把 `load [RSP_entry + 8]` 替换成不可变 `Argument*`，**既未检查同一偏移是否存在 `store`，也未重写 `store [RSP_entry + 8]`**，导致后续调用读到的是修改前的旧形参值（**P0 语义错误**），同时 `store` 吊住 `%RSP.entry` 无法消除！

## 2. 修复方案

1. **在 Phase 1 固化调用点栈指针偏移 `!notdec.callsite_sp_offset`**：
   - 在 `lib/passes/register/NativeLocalRegisterSSA.cpp`（运行局部 range SSA、删除 `@RSP` 写之前）：
     - 若模块存在 `StackPointer` 全局（如 `@RSP`/`@ESP`），对每个包含 `notdec_stack.native` `AllocaInst` 的函数，用 `NativeStackAddressAnalysis` 查询每条 `isAnalyzableCall(*call)` 之前的 `stackPointerBefore(*call)`；
     - 若结果解析为 `NativeFrame + offset`（或可通过该函数的 `NativeStackAddressAnalysis` 折算为 `NativeFrame + offset`：即找任意 `store`/`load` 或 `entryFrameOffset` 建立 `EntryStackPointer -> NativeFrame` 换算关系），则在 `call` 上挂元数据 `!notdec.callsite_sp_offset !{i64 <offset>}`；
   - 在 `NativeRegisterDemandAnalysis.cpp`（L793–815）与 `NativeRegisterInterfaceRewrite.cpp`（L1699–1718）的 `callerFrameOffsetForStackSlot()` 中：
     - 优先读取 `call.getMetadata("notdec.callsite_sp_offset")` 里的 `i64` 偏移 `spOffset`，返回 `spOffset + delta`；无该元数据时再回退到现有 `stackPointerBefore(call)` 逻辑；
   - 同时将 `NativeRegisterInterfaceRewrite.cpp`（L1719–1766）的 `findStackStoreBefore()` 升级为支持沿前驱块收集最近到达写（与 Phase 2 保持一致，避免分支内写入实参槽时因不支配调用点而漏找）；
   - 在 `NativeRegisterInterfaceRewrite.cpp` 收尾元数据清理中同步擦除 `!notdec.callsite_sp_offset`。

2. **合并同偏移重叠栈参数槽（`lib/passes/register/RegisterSignatureSlots.cpp` L473–499 `appendInternalStackParams`）**：
   - 按 `StackOffset` 分组（而非 `(StackOffset, SizeBits)`）：若同一 `StackOffset` 同时存在多个不同宽度的整数读（如 `i8` 与 `i32` 在 `+8`），合并为单一最宽槽（`i32` at `+8`），避免生成重复重叠形参 `stack+8.arg` / `stack+8.arg1`。

3. **支持原地修改的入口栈参数槽重写（`lib/passes/register/NativeRegisterInterfaceRewrite.cpp` L2480–2620 `rewriteStackParamLoads`）**：
   - 在 `rewriteStackParamLoads(function, shape)` 中同时扫描针对 `EntryStackPointer + offset`（`offset >= 0`）的所有 `LoadInst` 与 `StoreInst`；
   - 对每个匹配了某个栈形参 `slot` 的偏移区间 `[slot.StackOffset, slot.StackOffset + slotSize)`：
     - **只读槽**（无任何重叠 `StoreInst`）：沿用现有逻辑，直接把 `load` 替换为 `Argument*`（窄读用 `trunc`/`lshr` 从合并后的宽形参提取）；
     - **被写槽**（存在至少一条重叠 `StoreInst`）：在函数入口块头部插入一个局部 `alloca`（类型与 `slot` 相同，如 `%stack+8.local = alloca i32`），立即插入 `store <slotTy> %stack+8.arg, ptr %stack+8.local`，然后将该区间内所有 `LoadInst` 和 `StoreInst` 的指针操作数重写为指向 `%stack+8.local`（若子字段有相对字节偏移则插入 `getelementptr i8, ptr %stack+8.local, i64 rel`）！
     - 随后 Phase 3 末尾的标准 `InstCombine + SimplifyCFG`（必要时辅以 `PromotePass` / 局部 mem2reg）即可将 `%stack+8.local` 自动提升为干净 SSA，`%RSP.entry` 随之彻底消除且写后读语义 100% 精确！

## 3. 分解实施步骤（交由 `dsh` 在主 worktree 执行，Wave 2，待 Wave 1 合流后启动）

- **范围**：仅允许修改 `lib/passes/register/NativeLocalRegisterSSA.cpp`、`lib/passes/register/RegisterSignatureSlots.cpp`、`lib/passes/register/NativeRegisterDemandAnalysis.cpp`、`lib/passes/register/NativeRegisterInterfaceRewrite.cpp`、`tests/native_register_interface_test.cpp`、`tests/native_register_local_ssa_test.cpp`（或对应测试文件）；禁止修改 `logs/`、禁止 `git commit`/`git push`、禁止重链 `notdec-native-llvm`、禁止跑全量 `ctest`。
- **步骤**：
  1. 在 `NativeLocalRegisterSSA.cpp` 局部 SSA 构建前记录 `!notdec.callsite_sp_offset`；
  2. 在 `NativeRegisterDemandAnalysis.cpp` 与 `NativeRegisterInterfaceRewrite.cpp` 消费 `!notdec.callsite_sp_offset` 并在 Phase 3 收尾清理；
  3. 在 `RegisterSignatureSlots.cpp` 合并同偏移重叠栈参数槽；
  4. 在 `NativeRegisterInterfaceRewrite.cpp` 实现可变入口栈参数槽的 `alloca` 初始化 + 读写统一重写；
  5. 新增 3 项单测：
     - 调用者在 `notdec_stack.native + 16`（非 0 偏移）传第 7 个栈参数，经 Phase 1→2→3 后正确恢复 `stack+8.arg` 且 0 条 `%RSP.entry`；
     - 同偏移 `i8` + `i32` 读合并为单个 `i32` 栈形参；
     - 被调函数原地修改 `[RSP_entry + 8]` 后再读回，生成局部 `alloca` 并保持修改后的值且 0 条 `%RSP.entry`。
  6. 轻量验收：编跑 `native_register_demand_test`、`native_register_interface_test`、`native_register_local_ssa_test`（如有）并全绿。

## 4. 实测与验收记录

### 4.1 实施提交
- **`ff603d4`**：
  - `lib/passes/register/NativeLocalRegisterSSA.cpp`：新增 `captureCallsiteStackPointerOffsets`（在 vararg/spill/局部 SSA 删写 `@RSP` 之前对非叶函数固化 `!notdec.callsite_sp_offset`）；
  - `lib/passes/register/NativeRegisterDemandAnalysis.cpp` & `NativeRegisterInterfaceRewrite.cpp`：`callerFrameOffsetForStackSlot` 优先消费 `!notdec.callsite_sp_offset`；`findStackStoreBefore` 升级为有界（256 块）反向 CFG 到达写搜索；收尾清理 `!notdec.callsite_sp_offset`；
  - `lib/passes/register/RegisterSignatureSlots.cpp`：`appendInternalStackParams` 按 `StackOffset` 分组合并同偏移重叠栈参读（保留最宽槽）；
  - `lib/passes/register/NativeRegisterInterfaceRewrite.cpp`：`rewriteStackParamLoads` 对原地修改的入口栈参槽插入入口 `alloca` 初始化并重写全部读写指针；
  - `tests/native_register_interface_test.cpp`：新增 3 项回归单测并全部通过。

### 4.2 验收结果（合流 `e1f7dfa`）
- **单测**：`native_register_demand_test`、`native_register_interface_test`、`native_register_localssa_test` 全部通过；`fortune i386` 残余读 **`19 → 14`（-5）**。
- **`hexx64` 纯静态里程碑对比**（`16e749c` → `e1f7dfa`，LLVM 22 `llvm-as` + `opt -passes=verify` 通过）：
  - `RSP` 残留读：**`30 → 14`（-16，-53.3%）**；
  - 真实 IR 抽检确认：
    - `FUN_f1ab0` 同偏移重叠槽合并为单个 `i32 %"stack+8.arg"`，原地写入改写至 `%"stack+8.local" = alloca i32`，读回值精确保持修改后语义，**0 条 `%RSP.entry`**；
    - `FUN_6ef10` 成功从非零帧偏移调用者 `FUN_76980` 恢复 `i32 %"stack+8.arg"`，**0 条 `%RSP.entry`**；
    - `FUN_53c00`、`FUN_54a00`、`FUN_55140`、`FUN_ebef0`、`FUN_135f80`、`FUN_f2220`、`FUN_effc0`、`FUN_13aa80`、`FUN_1ccbc0`、`FUN_2c7500`、`FUN_72fd0`、`FUN_8e220`、`FUN_a6b50`、`FUN_e31a0`、`FUN_f1a00`、`FUN_15b3b0`、`FUN_174c00`、`FUN_206d20` 均彻底消除 `%RSP.entry`；
    - 剩余 14 条 `RSP` 包含 4 个 GCC `.cold` 拆分块（`FUN_2975a`/`328ec`/`34bd2`/`3b37e`）与 1 个 vararg（`FUN_2ad560`）。
