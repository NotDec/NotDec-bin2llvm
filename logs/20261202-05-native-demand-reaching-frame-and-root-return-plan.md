# Phase 2 非支配帧 store 到达分析与根函数返回门控/宽度收窄规划（2026-12-02）

## 0. 用户原始 prompt

> 阅读Arch2.md，充分理解代码。当前架构已经改进成了新的三阶段模式，旧的链路已经清理掉了。
> 当前在hexx64.so上还剩下一点寄存器访问没有消除掉，继续找问题分析，然后看看怎么修复合适。之前修复的都是代码自身的问题，如果还存在这种问题的话，就继续找到原因修复。对于这最后一点寄存器访问，还可能是有一些语义信息从外界之中恢复不出来。
> 我们的项目本身就是希望它能够和 AI 交互，其实也就是提供一些命令行的人工接口，去输入一些代码自身的语义信息。比如说函数、外部函数的参数数量、调用约定，以及变参函数的每个调用点的具体参数量等。从这个角度可以去分析一下hexx64里面的二进制语义，然后针对这种分析不出来的情况，可以输入一些信息进去。
> 找hexx64.so上残留的根源问题再分析思考怎么解决。因为一个问题可以会导致对某个寄存器的需求透传出去，导致大量其他的寄存器读。所以不能随便找到一个寄存器读就开始分析，大概率分析不到根因，注意要使用AGENTS.md里面介绍的RegisterReadProvenance的--register-read-audit --register-read-trace功能。其次，当前时间比较紧迫，因此需要加快迭代的速度，参考AGENTS.md里面的分级验收和多worktree并行。
> logs/20261201-01-local-ssa-deferred-interface-plan.md 里面很多的修复都挤在一起，不要这样，这次开始每次修复都创建新的单独的log文件。
> 只需要分析问题并规划怎么修复，不要实际去做，而是将规划的修复步骤分解，写个独立的规划文件到log/下，再交由dsh去执行。阅读DSH-AGENT.md了解dsh的用法。

## 1. 根因定位与语义影响

在当前 `hexx64` 三阶段产物（`16e749c`，`/tmp/w3-hexx.bc`，总计 **177** 条残留寄存器读）上，使用 `--register-read-audit` 与 `--register-read-trace` 逐类溯源，锁定以下三项集中于 `lib/passes/register/NativeRegisterDemandAnalysis.cpp` 的根因（合计覆盖约 **51** 条残留读，并包含 1 项 P0 语义正确性漏洞）：

1. **根因 R1（P0 正确性：`observeFrameLoad` 仅查支配 `store`，丢失 `if/else` 分支内未逃逸帧槽写入）**：
   - **铁证**：`FUN_56eb0`（4 条 `RAX.clobber_read`：`%64`/`%65` 两个间接调用）与 `FUN_2c6590`（1 条 `RAX.clobber_read`：`%36` 间接调用）。在 `000-local-register-ssa-after.bc` 中，`call %fn()` 位于条件分支块内（如 `FUN_2c6590:bb_2c68b0`、`FUN_56eb0:bb_57240`），其后紧接 `store i32 %RAX.call_out, ptr %notdec_stack.native.ptr`，合并块（`bb_2c65d8`/`bb_56fc9`）再从同一槽位 `load`。
   - **代码根因**：`NativeRegisterDemandAnalysis.cpp` L724–791 的 `storeReachesBefore()` / `nearestFrameStoreBefore()` 仅检查 `dominatorTree.dominates(&store, &load)`，分支内的 `store` 不支配合并块后的 `load`，被完全忽略 → `%RAX.call_out` 未进入使用闭包 → Phase 3 将间接调用错误重写为 `call void`，并在其后留下 `RAX.clobber_read`（**静默丢失返回值语义**）。

2. **根因 R2（根函数任意路径 known-void clobber 门控缺失，14 条 `RAX` 残留读）**：
   - **铁证**：`FUN_286430`（3）、`FUN_2869f0`（3）、`FUN_286fb0`（3）、`FUN_555a0`（2）、`FUN_16c680`（1）、`FUN_24ebb0 -> FUN_647b0`（2）。这些均为无直接调用者的根 `void` 函数：其中一条正常返回路径调用了已知 `void` 函数（`_ZdlPvm`/`_ZdlPv`/内部 `void` 函数）后直接合并到 `ret` 且不再写 `RAX`，另一条路径调用了尚未标注为 `void` 的未知外部函数（如 `qfree`）或 `_Rb_tree_insert_and_rebalance`。
   - **代码根因**：`NativeRegisterDemandAnalysis.cpp` L1139–1143 的 `exitRegisterHasOnlyVoidOrEntrySources` 要求**全部**路径都来自 void/entry，但合法的非 `void` 函数必须在**每一条**正常出口路径上定义返回值；只要**任意一条**正常出口路径的低 8 位明确只来自已知 `void`/`noreturn` 外部调用的 `call_out(@RAX)`（不含未知外部、不含间接调用、不含真实计算值），即可判定该根函数为 `void`，不应注入 `LiveOut[RAX]`。

3. **根因 R3（根函数 `bool`/8 位返回被强行注入 64 位 `LiveOut[RAX]`，引发 ~32 条级联残留读）**：
   - **铁证**（由 `--register-read-trace` 沿调用链验证）：
     - 4 个直接根 `bool` 回调：`FUN_28e570`、`FUN_28e590`、`FUN_28e5b0`、`FUN_28e5d0`（`seta al; setne dl; and eax, edx; ret`：`RAX[0:8]` `MayBeEntry=0` 已定值，`RAX[8:32]` `MayBeEntry=1` 为未写入口垃圾位）；
     - 4 个直接根 `bool` 函数：`FUN_159290`（`R12`）、`FUN_159470`（`RBP`）、`FUN_3239b0`（`RBX`）、`FUN_87210`（`RBX`），以及经尾调/透传的 `FUN_871e0 -> FUN_86a10 -> FUN_861b0`（`RBX`）：编译器执行 `setcc bl; ...; mov eax, ebx; ret`，仅写低 8 位，`RAX[8:32]` 携带已证保留 callee-saved 寄存器的入口高位垃圾；
     - 最大的跨函数级联源头：`FUN_87210`（根 `bool`）→ `FUN_84610` → `FUN_f23f0` → `FUN_f1bd0` → `FUN_f1ab0`（`mov eax, edx`）→ `FUN_f18e0` → `FUN_effc0` → `{FUN_ee530, FUN_edd30, FUN_e9dc0(8), FUN_dfd90(3), FUN_29ea90(2), FUN_29a670(1), FUN_e6240(1), FUN_2ada30(1), FUN_49280(1), FUN_e9910(1)}`——**单点根函数 64 位 `LiveOut[RAX]` 拉出了 18 条 `RDX` 读 + 多条 `RBX`/`R13` 读！**
   - **代码根因**：`initializeAbiReturnLive()`（L1098–1153）对每个非 `void` 根函数无条件注入 64 位全 1 掩码，未检查出口 `[8:32)` 是否暴露了未初始化入口位（`MayBeEntry[8:32] != 0` 且 `MayBeEntry[0:8] == 0`）或已证保留 callee-saved 寄存器的入口高位（`notdec.reg.entry(@CS_REG)` 经 `lshr`/`trunc`/`phi` 流向 `exit(@RAX)[8:32)`）。

## 2. 修复方案（全部在 `NativeRegisterDemandAnalysis.cpp`）

1. **有界反向 CFG 到达写收集（替代 `observeFrameLoad` 中的支配写查找，L724–791）**：
   - 新增 `collectReachingFrameStores(llvm::Instruction &before, llvm::AllocaInst *base, int64_t offset, uint64_t size, llvm::SmallVectorImpl<llvm::StoreInst *> &out)`：
     - 将 `FrameStores[base]` 按所属 `BasicBlock*` 分组（按指令顺序排序），加速块内反向扫描；
     - 从 `before` 所在块开始做反向 CFG 工作表遍历（维护 `visitedBlocks` 防止环路死循环，设合理步数上限如 256 块，超限时退回收集该帧所有重叠 `FrameStore` 保证 soundness）；
     - 在每个块内从 `before`（起始块）或块尾（前驱块）逆序扫描同帧重叠 `FrameStore`：
       - 每遇到一个与 `[offset, offset+size)` 重叠的 `store`，将其加入 `out`；
       - 仅当该 `store` **完全覆盖** `[offset, offset+size)`（`cand.Offset <= offset && cand.Offset + cand.Size >= offset + size`）时，说明该路径上更早的写被完全杀死（kill），停止沿此块的前驱继续回溯；否则继续把前驱块压入工作表；
   - `observeFrameLoad()` 对 `collectReachingFrameStores(...)` 返回的**每一条**到达 `store` 都执行 `enqueue(store->getValueOperand(), fullMaskFor(store->getValueOperand()))`；
   - `initializeOutgoingStackArguments()` 同样改用 `collectReachingFrameStores(...)` 保证分支内写入的传出栈实参也被完整纳入使用闭包。

2. **根函数任意路径 known-void clobber 门控（L1139–1144 & L1196–1300）**：
   - 新增辅助 `exitValueHasAnyKnownVoidClobber(llvm::Value *value, llvm::Function &function, llvm::GlobalVariable *global, ...)` 与 `exitRegisterHasAnyKnownVoidClobberPath(llvm::Function &function, llvm::GlobalVariable *global, ...)`：
     - 只检查覆盖低字节 `[0:8)` 的 `exit(@RAX)` 节点；
     - 沿 `PHINode`（任意一个 incoming 满足即返回 `true`）、`SelectInst`（任意一侧满足即返回 `true`）、`CastInst`、`Or`/`And`（仅当另一操作数为不覆盖低 8 位的掩码或高位拼装 `shl >= 8` 时穿透低 8 位源）向下追溯；
     - 命中 `CallOut`（`owner->getCalledFunction()` 为非空）：
       - 若为外部声明：仅当 `Prototypes != nullptr` 且 `lookupNativeExternalPrototype` 找到原型且 `prototype->MaxReturnRegisters == 0 || prototype->NoReturn` 时返回 `true`（未知外部与间接调用一律返回 `false`）；
       - 若为内部函数：若其 `MayBeDefined[global]` 低 8 位为 0 或递归满足 `exitRegisterHasOnlyVoidOrEntrySources`（所有路径都是 void/entry），返回 `true`；
     - 命中 `ConstantInt`、算术/比较/内存 load、未知外部/间接调用、或 `Entry` 时返回 `false`（注：纯 `Entry` 已由 L1130–1135 的 `MayBeEntry` 门控处理，避免误伤把参数/旧值原样返回的罕见路径）。
   - 在 `initializeAbiReturnLive()` 中（`!Options.Sound && Abi.Inputs.count(slot.UnitName) == 0 && !isNativeVarArgFunction(function)`），若 `exitRegisterHasAnyKnownVoidClobberPath(...)` 为 `true`，跳过注入 `LiveOut`。

3. **根函数 `bool`/8 位返回高位垃圾收窄（L1145–1153）**：
   - 当 `initializeAbiReturnLive()` 决定为根函数注入 `LiveOut[RAX]`（且 `!Options.Sound && Abi.Inputs.count(slot.UnitName) == 0 && !isNativeVarArgFunction(function) && width >= 32`）时，检查该根函数是否仅定义了低 8 位而 `[8:32)` 含有未初始化垃圾来源：
     - **判据 A（结构效应高位未定值）**：`fact != nullptr` 且 `rawUse.isZero()`，`mayEntry` 的 `[0:8)` 全 0，而 `[8:32)` 非 0（如 `FUN_28e570` 的 `seta al; and eax, edx`）→ 将注入掩码收窄为 `APInt::getLowBitsSet(width, 8)`；
     - **判据 B（出口 `[8:32)` 含保留 callee-saved 入口高位）**：扫描覆盖 `[8:32)` 的 `exit(@RAX)` 节点（含 `BitOffset == 8 && BitWidth == 24`、`BitOffset == 0 && BitWidth >= 16` 经 `or(shl(hi, 8), lo)` 拼装等），判断其 `[8:32)` 来源的任意路径（沿 `PHINode` / `SelectInst` / `TruncInst` / `ZExtInst` / `LShr` / `And` / `Or` 穿透，或有界递归最多 6 层进入内部 callee 的 `call_out(@RAX)`）是否直接到达某 `notdec.reg.entry(@CS_REG)`，其中 `CS_REG ∈ Abi.Unaffected` 且本函数对该 `CS_REG` 的 `MayBeDefinedMask` 为 0（已证保留 callee-saved 寄存器，未作为参数使用）→ 将注入掩码收窄为 `APInt::getLowBitsSet(width, 8)`！
     - 安全边界：若 `[0:8)` 本身未定值或来自 `entry(@CS_REG)` 则不触发（只针对低 8 位已定值、高位 `[8:32)` 暴露保留寄存器入口垃圾的典型 `setcc r8; mov eax, r32` 模式）。

## 3. 分解实施步骤（交由 `dsh` 在主 worktree 执行）

- **范围**：仅允许修改 `lib/passes/register/NativeRegisterDemandAnalysis.cpp`、`tests/native_register_demand_test.cpp`；禁止修改 `logs/`、禁止 `git commit`/`git push`、禁止重链 `notdec-native-llvm`、禁止跑全量 `ctest`。
- **步骤**：
  1. 阅读 `lib/passes/register/NativeRegisterDemandAnalysis.cpp` L700–885 与 L1095–1330；
  2. 实现 `collectReachingFrameStores` 并接入 `observeFrameLoad` 与 `initializeOutgoingStackArguments`；
  3. 实现 `exitRegisterHasAnyKnownVoidClobberPath` 与根函数 `bool`/8 位返回高位垃圾收窄（判据 A + 判据 B）并接入 `initializeAbiReturnLive`；
  4. 在 `tests/native_register_demand_test.cpp` 新增 4 项回归单测并接入 `main()`：
     - `testNonDominatingFrameStoreReachesLoadAndObservesIndirectReturn`（分支内间接调用 `call %fp()` 将 `%RAX.call_out` 存入未逃逸帧槽、合并块 `load` 并使用 → `ExternalReturn[RAX]` 必须非 0，且前置被覆盖块中的死写不被错误保留）；
     - `testRootFunctionWithAnyKnownVoidClobberExitPathSkipsAbiReturnLive`（根函数两条路径：一路径调 `_ZdlPvm` 后直接 `ret`、另一路径调未知外部后 `ret` → 跳过 `LiveOut[RAX]`；对照一条真实返回常量、一条调未知外部的根函数仍保留 `LiveOut[RAX]`）；
     - `testRootBoolReturnWithUnwrittenUpperRaxBitsNarrowsToI8`（根函数 `MayBeEntry[RAX]` 低 8 位为 0、bits 8..31 为 1 且 `RawMayUseEntry=0` → `LiveOut[RAX]` 收窄为 `0xFF`）；
     - `testRootBoolReturnWithPreservedCalleeSavedUpperBitsNarrowsToI8`（根函数 `exit.i8(@RAX, 0, %bool)` + `exit.i24(@RAX, 8, phi(trunc(lshr(%RBX.entry, 8)), 0))`，且 `RBX` 为 `Unaffected`、`MayBeDefined=0` → `LiveOut[RAX]` 收窄为 `0xFF`，不拉出 `EntryDemanded[RBX]`）。
  5. 编译并运行：`ninja -C build native_register_demand_test && build/bin/native_register_demand_test`（必须退出 0）。

## 4. 实测与验收记录

### 4.1 实施提交
- **`83cf3e7`**：
  - `lib/passes/register/NativeRegisterDemandAnalysis.cpp`：实现 `collectReachingFrameStores`（含循环回边安全的有界反向 CFG 到达写收集）并接入 `observeFrameLoad` 与 `initializeOutgoingStackArguments`；在 `initializeAbiReturnLive` 增加任意路径 known-void clobber 门控（`exitRegisterHasAnyKnownVoidClobberPath`，对 `MayBeDefined[0:8]==0` 的保留型内部 callee 穿透至 `pre` 值）与根函数 `bool`/8 位返回高位垃圾收窄（判据 A + 判据 B，严格按目标返回寄存器过滤 `ExitNodes`/`CallOut`）；
  - `tests/native_register_demand_test.cpp`：新增 7 项正/负向回归单测（含循环携带 store、非返回寄存器退出节点防误收窄、保留型内部 void helper 防误判）。
- **`61fd64a`**（里程碑验证热修）：修复 `valueLowByteDefinitelyZero` 在 `PHINode`/`SelectInst`/`Or` 递归分支中新建空 `visited` 导致循环 PHI 栈溢出的缺陷（改为沿递归路径共享 `visited` + RAII 退出擦除 + 32 层深度上限），并补循环 PHI 回归单测 `testLoopPhiThroughOrExitDoesNotRecurseForever`。

### 4.2 验收结果（合流 `e1f7dfa`）
- **单测**：`native_register_demand_test` 全部通过（退出 0）。
- **`fortune` 双架构**（LLVM 22 `llvm-as` + `opt -passes=verify` 通过）：
  - `fortune x86_64`：`0.72s`，`reads=0`；
  - `fortune i386`：`0.87s`，`reads=19 → 14`（-5）。
- **`hexx64` 纯静态里程碑对比**（`16e749c` `/tmp/w3-hexx.bc` → `e1f7dfa` `/tmp/w5-hexx-static.bc`，无外部原型/语义提示，LLVM 22 `llvm-as` + `opt -passes=verify` 通过，`unknowns=0`、`poison=0`）：
  - 总残留寄存器读：**`177 → 86`（-91，-51.4%）**；
  - `RAX`：**`24 → 5`（-19，-79.2%）**，`abi_return` sink **`46 → 10`（-36）**；
  - 根因 R1（`FUN_56eb0` × 4、`FUN_2c6590` × 1 间接调用返回值丢失）：**全部消除（0 reads）**，真实 IR 复核确认间接调用均恢复 `call i64 %fp(...)` 返回值；
  - 根因 R2（`FUN_286430`/`FUN_2869f0`/`FUN_286fb0`/`FUN_555a0`/`FUN_16c680`/`FUN_647b0`）：**全部恢复 `void` 且 0 reads**；
  - 根因 R3（`FUN_87210 -> FUN_f1ab0 -> FUN_effc0 -> FUN_e9dc0/FUN_dfd90/FUN_29a670/...` 的 18 条 `RDX` 级联与 `FUN_159290`/`FUN_159470`/`FUN_3239b0`/`FUN_861b0`）：**全部消除（0 reads）**；`FUN_87210`、`FUN_f1ab0` 正确收窄为 `i8` 返回。
- **已知遗留小项**：`FUN_28e570..28e5d0`（4 条 `RAX.entry.gap_read`）可通过 `--semantic-hints` 的 `functions[].signature` 直接收窄为 `i8` 并清零（见 Plan 08 实测）。
