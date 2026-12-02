# 多跳 callee-saved 死保存、栈对齐误判、孤儿 canary 与标准库原型修复规划（2026-12-02）

## 0. 用户原始 prompt

> 阅读Arch2.md，充分理解代码。当前架构已经改进成了新的三阶段模式，旧的链路已经清理掉了。
> 当前在hexx64.so上还剩下一点寄存器访问没有消除掉，继续找问题分析，然后看看怎么修复合适。之前修复的都是代码自身的问题，如果还存在这种问题的话，就继续找到原因修复。对于这最后一点寄存器访问，还可能是有一些语义信息从外界之中恢复不出来。
> 我们的项目本身就是希望它能够和 AI 交互，其实也就是提供一些命令行的人工接口，去输入一些代码自身的语义信息。比如说函数、外部函数的参数数量、调用约定，以及变参函数的每个调用点的具体参数量等。从这个角度可以去分析一下hexx64里面的二进制语义，然后针对这种分析不出来的情况，可以输入一些信息进去。
> 找hexx64.so上残留的根源问题再分析思考怎么解决。因为一个问题可以会导致对某个寄存器的需求透传出去，导致大量其他的寄存器读。所以不能随便找到一个寄存器读就开始分析，大概率分析不到根因，注意要使用AGENTS.md里面介绍的RegisterReadProvenance的--register-read-audit --register-read-trace功能。其次，当前时间比较紧迫，因此需要加快迭代的速度，参考AGENTS.md里面的分级验收和多worktree并行。
> logs/20261201-01-local-ssa-deferred-interface-plan.md 里面很多的修复都挤在一起，不要这样，这次开始每次修复都创建新的单独的log文件。
> 只需要分析问题并规划怎么修复，不要实际去做，而是将规划的修复步骤分解，写个独立的规划文件到log/下，再交由dsh去执行。阅读DSH-AGENT.md了解dsh的用法。

## 1. 根因定位与语义影响

在当前 `hexx64` 三阶段产物（`16e749c`，`/tmp/w3-hexx.bc`，总计 **177** 条残留读）中，除 Plan 5（Phase 2）与 Plan 7（栈参数）外，存在四项彼此正交的编译器模式/分析/清理缺口（合计覆盖约 **45** 条残留读，并修复 1 项 P0 参数丢失漏洞）：

1. **根因 R4（39 条 callee-saved 死保存残留读，覆盖 12 个函数）**：
   - **铁证**：`FUN_2655b0`（3）、`FUN_268730`（3）、`FUN_26de30`（3）、`FUN_2792f0`（3）、`FUN_27c6d0`（3）、`FUN_27fab0`（3）、`FUN_2766b0`（6）、`FUN_1f95f0`（6）、`FUN_282830`（4）、`FUN_103a20`（2）、`FUN_319210`（2）、`FUN_296b70`（1）。
   - **代码根因**（`lib/passes/register/NativeRegisterInterfaceRewrite.cpp` L172–460 `eraseDeadNativeFrameSaves`）：
     - GCC shrink-wrapping / 冷块重排会在函数内先 `push rbx/rbp/r12` 到槽 `A`，在冷分支 `pop` 出来后再 `push` 到不同偏移的槽 `B`（如 `FUN_319210` L95–98、`FUN_103a20` L131–134、`FUN_2655b0` L149–190 + L38 经 PHI 存到另一偏移）。当前 `isPurePreservedCalleeSavedSaveValue()`（L191–192）硬性要求 `loadOffset == slotOffset`，导致跨槽位的 2 跳保存链无法识别，槽 `B` 删不掉 → 槽 `A` 的 `load` 存活 → 序言 `store %CS.entry` 全部残留；
     - 在 `FUN_1f95f0`、`FUN_282830` 中，低偏移局部缓冲区参与 `sub`/`phi` 指针运算或循环索引读，触发 `hasUnknownEscape`/`hasUnknownLoad` 后整帧直接 `continue`（L420），即使高位序言槽只存了已证保留 callee-saved 寄存器（`MayUseEntry=0 && MayBeDefined=0`）且槽区间未被任何 `ptrtoint` 直接取址也一并放过。

2. **根因 R5（P0 语义：`FUN_298950` 丢失第 2 个实参 `RSI`）**：
   - **铁证**：`FUN_298950` 序言执行 `sub rsp, 24; mov [rsp+8], rsi; lea rdx, [rsp+8]; call %callui; mov rax, [rsp+8]; add rsp, 24; ret`。`RSI` 是真实入参，却在 `NativeRegisterSummary` 中被标为 `may_use_entry=false`，导致产物丢失 `RSI.arg` 并残留 `%RSI.entry.gap_read`。
   - **代码根因**（`lib/passes/register/RegisterSummaryLiveness.cpp` L249–347 `collectStackAdjustmentSlots`）：
     - `store (load @RSI), ptr [frame+8]`（`stackTop == false`）被放入栈对齐候选集合；
     - 尾声 `load [frame+8] -> store @RAX -> ret` 满足 `dstReg(@RAX) != srcReg(@RSI)`，且 `registerValueDiesAfter(store @RAX, @RAX)` 把 `ret` 误判为“寄存器值死亡”，且从未检查该帧槽是否经 `ptrtoint` 逃逸！结果把逃逸局部变量误判为栈对齐 padding push，直接吞掉了 `RSI` 的 `MayUseEntry`。

3. **根因 R6（全部 3 条剩余 `FS_OFFSET` 读：`FUN_2ab820`、`FUN_2e83c0`、`FUN_32f150`）**：
   - **铁证**：3 个函数体中残留的 `FS_OFFSET` 读全部是 `store i64 (load *(FS_OFFSET + 40)), ptr %notdec_stack.native.ptr` 的孤儿序言 canary 保存（`FUN_2e83c0` 因 `abort()` 被 `noreturn` 截断消掉了尾声检查；`FUN_2ab820` 调 `verror`；`FUN_32f150` 存在两条序言分支写入 canary 槽），且这些目标栈槽均无任何活跃读、也未被 `ptrtoint` 直接取址。
   - **代码根因**：`NativeStackCanaryCleanup.cpp` 仅在找到 `__stack_chk_fail` 尾声检查块时才连带删除序言保存 `store`，未在清理循环之后回收已无任何读者的孤儿序言 TLS canary 保存。

4. **根因 R7（标准 `libstdc++` 原型补全 + 内部变参 `appendVarArgTails` 非形参入口读过滤，覆盖 `FUN_2ce490` 2 条读与 `FUN_555a0`）**：
   - `lib/abi/NativeExternalPrototype.cpp` 缺少标准 `libstdc++` 符号：`_ZSt29_Rb_tree_insert_and_rebalancebPSt18_Rb_tree_node_baseS0_RS_`（4 参 `void`）、`_ZNSt9exceptionD2Ev`（1 参 `void`）、`_ZdlPvRKSt9nothrow_t`（2 参 `void`）、`_ZnwmRKSt9nothrow_t`（2 参 ptr）、`_ZSt28_Rb_tree_rebalance_for_erasePSt18_Rb_tree_node_baseRS_`（2 参 ptr）、`_ZSt18_Rb_tree_{increment,decrement}*`（1 参 ptr）。
   - `lib/passes/register/NativeRegisterInterfaceRewrite.cpp` L2032–2037 `appendVarArgTails`：对外部变参会跳过非局部定义的 `entry(@REG)`，但对内部变参（如 `FUN_2ce490(i64 %RDI.arg)` 调用内部变参 `FUN_4f650(i64 3514776, ...)`）完全不检查调用者自身是否真的以该寄存器作为形参，导致给非变参、仅 1 参的调用者平白塞入 `%RSI.entry.gap_read` 与 `%RDX.entry.gap_read`。

## 2. 修复方案

1. **升级 `eraseDeadNativeFrameSaves`（`lib/passes/register/NativeRegisterInterfaceRewrite.cpp` L172–460）**：
   - 将 `isPurePreservedCalleeSavedSaveValue` 扩展为同时接收整帧的 `stores` 列表与 `escapedPtrOffsets`：
     - 支持 `LoadInst`、`PHINode`、`SelectInst`；
     - 若 `LoadInst` 从同帧任意常量偏移 `loadOffset` 读取（不再要求 `loadOffset == slotOffset`），只要 `[loadOffset, loadOffset+loadSize)` 不被 `escapedPtrOffsets` 覆盖，且 `stores` 中**至少存在一条**与 `[loadOffset, loadOffset+loadSize)` 重叠的写且**每一条**重叠写的 value 都递归满足 `isPurePreservedCalleeSavedSaveValue`（通过 `visiting` 防环），即判定为纯保留 callee-saved 保存链；
   - 对逃逸帧（`escaped == true`）：
     - 仍保持普通 `store` 一律不删；
     - 对于 `preserved != nullptr`、未被任何活跃 `loadRanges` 重叠、未被 `escapedPtrOffsets` 直接取址的常量偏移 `store`：即使帧内另一处局部缓冲区触发了 `hasUnknownEscape` 或 `hasUnknownLoad`，只要该 `store` 的值满足 `isPurePreservedCalleeSavedSaveValue`（来自已证保留 `Abi.Unaffected` 寄存器的保存链，且 `store` 位于非局部数组区域——即 `storeRangeContainsEscapedPointer` 为 false），即可安全删除该死保存并级联清理死指令！（说明：`NativeRegisterSummary` 已证明该函数既不读取该 callee-saved 入口值、也不在出口修改它，该序言保存槽在语义上不可能被任何合法 C/C++ 局部缓冲指针读取。）

2. **修复 `collectStackAdjustmentSlots`（`lib/passes/register/RegisterSummaryLiveness.cpp` L249–347）**：
   - 在判定 `candidate` 为栈对齐 padding 槽之前增加两条必要安全条件：
     1. 必须确认 `candidate.Slot` 所在区间没有被函数内任何 `PtrToIntInst`（或非 load/store 的地址逃逸指令）取址逃逸；
     2. 在检查 `load -> store @dstReg` 时（L318–325）：若 `!candidate.StackTop || !stackTopLoad`（非成对栈顶 `push`/`pop`），则绝不允许把写入 ABI 输出寄存器（`Abi.Outputs.count(access.Unit->Name) != 0`）后到达 `ret` 的写判定为“寄存器值死亡”；即检查 `registerValueDiesAfter` 或在该分支显式拒绝 `Abi.Outputs.count(access.Unit->Name) != 0`（除非 `dstReg` 在 `ret` 前被覆盖写）！

3. **清理孤儿序言 TLS Canary 保存（`lib/passes/stack/NativeStackCanaryCleanup.cpp` L1710–1796）**：
   - 在 `eraseStackCanaryChecks` 之后新增 `eraseOrphanPrologueCanaryStores(llvm::Function &function, NativeStackCanaryCleanupSummary &summary)`：
     - 识别 `store i64 %tlsLoad, ptr %dst`（其中 `%tlsLoad` 满足 `isTlsCanaryLoad(*tlsLoad)`，即 `FS_OFFSET + 40` 或 `GS_OFFSET + 20`，且 `%dst` 是 `notdec_stack.native` `AllocaInst` 的常量偏移 `offset`，宽度为 4/8 字节）；
     - 扫描该 `alloca` 的所有非死使用：若不存在任何与 `[offset, offset+size)` 重叠的非死 `LoadInst`、不存在未知偏移 `LoadInst`、且不存在偏移落在 `[offset, offset+size)` 内的 `PtrToIntInst`（或直接指向该偏移逃逸的指针），则安全删除该孤儿 canary `store` 并调用 `eraseDeadLoadAndPointer(*tlsLoad)`！
     - 注意负向保护：若该栈槽仍有非死 `LoadInst`（说明尾声检查还在），或该精确槽位偏移经 `ptrtoint` 逃逸，绝不删除。

4. **标准 `libstdc++` 原型 + `appendVarArgTails` 内部变参过滤**：
   - `lib/abi/NativeExternalPrototype.cpp`（L340–390）：在 `defaultNativeExternalPrototypes()` 中补充标准 `libstdc++` 原型：
     - `_ZSt29_Rb_tree_insert_and_rebalancebPSt18_Rb_tree_node_baseS0_RS_`（4 参 `void`，`MaxReturnRegisters = 0`）
     - `_ZNSt9exceptionD2Ev`（1 参 `void`，`MaxReturnRegisters = 0`）
     - `_ZdlPvRKSt9nothrow_t`（2 参 `void`，`MaxReturnRegisters = 0`）
     - `_ZnwmRKSt9nothrow_t`（2 参 ptr 返回）
     - `_ZSt28_Rb_tree_rebalance_for_erasePSt18_Rb_tree_node_baseRS_`（2 参 ptr 返回）
     - `_ZSt18_Rb_tree_incrementPSt18_Rb_tree_node_base`、`_ZSt18_Rb_tree_incrementPKSt18_Rb_tree_node_base`、`_ZSt18_Rb_tree_decrementPSt18_Rb_tree_node_base`、`_ZSt18_Rb_tree_decrementPKSt18_Rb_tree_node_base`（均为 1 参 ptr 返回）
   - `lib/passes/register/NativeRegisterInterfaceRewrite.cpp`（L2013–2055 `appendVarArgTails`）：
     - 当 `!externalCallee`（内部变参调用）时，若 `info->Value` 是未触碰的入口值（`!valueIsLocalDefinition(info->Value)`），仅当调用者自身是变参函数（`isNativeVarArgFunction(*caller)`）**或**该寄存器确实属于调用者自己的形参槽（`callerShape` 的 `Params` 包含 `info->Global`）时才透传；否则跳过，避免为非变参、非透传调用者凭空拉出 `%RSI.entry.gap_read`/`%RDX.entry.gap_read`。

## 3. 分解实施步骤（交由 `dsh` 在副 worktree `/sn640/NotDec-bin2llvm2` 执行）

- **范围**：仅允许修改 `lib/passes/register/NativeRegisterInterfaceRewrite.cpp`、`lib/passes/register/RegisterSummaryLiveness.cpp`、`lib/passes/stack/NativeStackCanaryCleanup.cpp`、`lib/abi/NativeExternalPrototype.cpp`、`tests/native_register_interface_test.cpp`、`tests/native_register_stack_test.cpp`、`tests/native_register_summary_test.cpp`；禁止修改 `logs/`、禁止 `git commit`/`git push`、禁止重链 `notdec-native-llvm`、禁止跑全量 `ctest`。
- **步骤**：
  1. 阅读上述四处精确行号段：`NativeRegisterInterfaceRewrite.cpp` L169–465 与 L2005–2075、`RegisterSummaryLiveness.cpp` L245–347、`NativeStackCanaryCleanup.cpp` L1700–1796、`NativeExternalPrototype.cpp` L340–390；
  2. 实现全部 4 处改动；
  3. 补充针对性回归单测并接入对应 `main()`：
     - `tests/native_register_interface_test.cpp`：
       - `testEraseMultiHopAndColdBlockPreservedCalleeSavedSaves`（2 跳跨槽 re-save：`entry -> slotA -> load -> phi -> slotB` 以及同帧低偏移有循环索引读的逃逸缓冲区时，高位已证保留 callee-saved 保存链被完全消除且逃逸低偏移普通 `store` 保留）；
       - `testInternalVarArgCallSkipsNonParamCallerEntryRegisters`（仅 1 参非变参调用者调用内部变参 `f(i64, ...)`，不把未触碰的 `RSI.entry`/`RDX.entry` 当变参尾巴；对照变参 wrapper 仍正常透传）；
       - `testStdlibRbTreeInsertAndRebalanceIsVoid`（`_ZSt29_Rb_tree_insert_and_rebalancebPSt18_Rb_tree_node_baseS0_RS_` 保持 `void`）；
     - `tests/native_register_summary_test.cpp`：
       - `testEscapedStackSlotReturnedInRaxIsNotStackAdjustment`（复刻 `FUN_298950`：`store @RSI -> [frame+8]; ptrtoint(frame+8) -> @RDX; call %fp; load [frame+8] -> @RAX; ret`，断言 `RSI` 的 `MayUseEntry == true`）；
     - `tests/native_register_stack_test.cpp`：
       - `testOrphanPrologueCanaryStoreIsErasedWithoutEpilogueCheck`（仅有序言 `store *(FS_OFFSET+40), ptr %frame+24`、无 `__stack_chk_fail`、无读者 → 清理后 0 条 `FS_OFFSET` load；对照该槽仍有读者时不误删）。
  4. 编译并运行轻量单测：
     `ninja -C build native_register_interface_test native_register_stack_test native_register_summary_test && build/bin/native_register_interface_test && build/bin/native_register_stack_test && build/bin/native_register_summary_test`（全部退出 0）。

## 4. 实测与验收记录

### 4.1 实施提交
- **`4656798`**（副 worktree `fbf86ca` 线性合流）：
  - `lib/passes/register/NativeRegisterInterfaceRewrite.cpp`：`isPurePreservedCalleeSavedSaveValue` 扩展为跨槽位多跳保存链（支持 `LoadInst`/`PHINode`/`SelectInst` 与递归栈语义防 DAG 误成环），允许逃逸帧中低偏移局部缓冲区触发 `hasUnknownEscape`/`hasUnknownLoad` 时继续安全删除高位未读、未取址的已证保留 callee-saved 死保存；`appendVarArgTails` 过滤非变参调用者中非形参的未触碰 `entry(@REG)`；
  - `lib/passes/register/RegisterSummaryLiveness.cpp`：`collectStackAdjustmentSlots` 增加栈槽逃逸检测，并禁止非成对栈顶 `push/pop` 将写入 ABI 输出寄存器后直达 `ret` 的局部槽误判为栈对齐 padding；
  - `lib/passes/stack/NativeStackCanaryCleanup.cpp`：新增 `eraseOrphanPrologueCanaryStores` 清理无活跃读者且未逃逸的孤儿序言 TLS canary 保存；
  - `lib/abi/NativeExternalPrototype.cpp`：补充标准 `libstdc++` `_Rb_tree`、`std::exception::~exception`、`nothrow` `new/delete` 内置原型；
  - 新增 5 项回归单测至 `native_register_{interface,stack,summary}_test.cpp`。
- **`61fd64a`**（性能热修）：将 `collectStackAdjustmentSlots` 的逃逸检查提升为函数级单遍预扫描（`escapedSlotOffsets` + `lower_bound` 区间查询），消除 6 万行 `FUN_2b3900` 上的 O(N²) 退化。
- **`e1f7dfa`**（验收暴露的 P0 修复）：补充 `_ZSt29_Rb_tree_insert_and_rebalancebPSt18_Rb_tree_node_baseS0_RS_`（4 参）后暴露出 `FunctionBuilderSsa.cpp` L1475/L1596 对外部声明固定输入槽未豁免 `isCallClobberDerived`（导致前一次 `_M_get_insert_unique_pos` 返回的 `RDX` 在 78 处调用点丢失 `call_in` 并落成 `%RDX.arg.gap_read`）；新增 `isExternalFixedArgumentChannel` 并在两处同步豁免，补回归单测 `testExternalFixedArgumentFromPriorCallRdx`。

### 4.2 验收结果（合流 `e1f7dfa`）
- **单测**：`native_register_interface_test`、`native_register_stack_test`、`native_register_summary_test`、`native_register_localssa_test` 全部通过（退出 0）。
- **`hexx64` 纯静态里程碑对比**（`16e749c` → `e1f7dfa`，LLVM 22 `llvm-as` + `opt -passes=verify` 通过）：
  - callee-saved 残留读（`RBX`/`RBP`/`R12..R15`）：**`51 → 17`（-34，-66.7%）**，`R14=0`、`RBP=1`（仅剩 `FUN_2b3900` 调 `FUN_28aba0`，接入 `interr` 后进一步归 0）；`FUN_1f95f0`（6）、`FUN_2766b0`（6）、`FUN_282830`（4）、`FUN_268730`（3）、`FUN_103a20`（2）、`FUN_319210`（2）全部清零；
  - `FUN_298950` 恢复正确 2 参签名 `i64 @FUN_298950(i64 %RDI.arg, i64 %RSI.arg)` 且 **0 reads**；
  - `FS_OFFSET`：**`3 → 1`**（`FUN_2ab820`、`FUN_2e83c0` 清零，仅剩 `FUN_32f150`）；
  - `FUN_2ce490` 内部变参调用 `FUN_4f650` 的 `RSI`/`RDX` 读全部消除（**0 reads**）；
  - `FUN_555a0` 正确以 `%ret.RDX` 作为第 3 实参调用 `void @_ZSt29_Rb_tree_insert_and_rebalance...` 且 **0 reads**。
