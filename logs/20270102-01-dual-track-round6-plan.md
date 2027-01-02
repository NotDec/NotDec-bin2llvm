# 双轨路线 Round 6 规划与执行日志：尾调用标志 PHI 清理、GCC 冷块 Canary 虚弹栈收口、共享底座统一与严格 Soundness 增量精化

## 原始 Prompt

> 继续按静态确定分析与 Agent 语义交互协同的定位，以及当前静态/Agent 硬分工，推进架构重构与 AGENT 交互式 lifting 两条线。当前 main c5a1f68：bench2-large 纯静态 591→559（全套 18 件 FS_OFFSET 21→0 清零）；18 件 Agent 闭环在严格 soundness 门禁下（6 件存量 hints 的 73 条 soundness 告警已清洗到 0、13/13 闭环 unmatched=0、18/18 verify OK）100% Sound 诚实总读 591→271（-54.1%），其中 libavcodec 190→102、libavfilter 138→32、libavformat 89→19、libavutil 18→14、libswscale 34→30、vim 48→25；全量 clang22 428 通过且 0 EQ→NEQ，6 个变更 case Alive2 复测维持既有 SKIP_COMPLEX_ABI。新增 --strict-soundness 硬门禁、--soundness-only 与汇总 soundness 列。
>
> 下一轮请继续（按上一轮留下的切口，顺序可自行调整）：
> - 线 A：处理 FUN_47a2a0 尾调用入参栈槽相位顺序（rewriteIncomingStackParamLoads 先于 rewriteInternalCalls 删除重叠尾调用 store，导致残余 1 条 load i32 [RSP.entry+16]）；定位并共性收口 vim 残余 4 处 FS_OFFSET；并继续下一处共享分析/相位/规范化收口；
> - 线 B：在 --strict-soundness 硬门禁下，对清洗后的 libavcodec/libavfilter/libswscale 跑一轮干净的 --refine，回收真实、可复现的降读；继续沉淀可复用流程与经验。
>
> 要求：先读清现状与最新日志；改动走独立 worktree、独立复审、线性合流；Reviewer 只规划/复审/验收，具体执行交 dsh；构建默认 -j2、显式最多 -j4、同时最多 2 个 build，重任务用 /sn640/run-heavy.sh；需要语义护栏时单独跑全量 clang22 428 sem-equiv；文档只用现行架构口径，不用“第几代”编号，不提及已放弃设计。不要中途停下问是否继续，完成或被真正阻塞时汇总。

---

## 1. 现状核查与精确根因定位

基线提交：`c5a1f68`（`bench2-large` 18 件纯静态 `591 → 559`；18 件 100% Sound Agent 闭环总读 `591 → 271`、`18/18 verify OK`、`unmatched=0`、`soundness_warnings=0`；全量 `clang22` 428 `sem-equiv` 0 回归）。

### 1.1 线 A — 精确根因定位（均不增减 `Arch2.md` 分析阶段）

1. **`ffmpeg-libavcodec::FUN_47a2a0` 残余 1 条 `load i32 [RSP.entry+16]`（精确纠正相位假设并定位真实阻断点）**：
   - 核查 `NativeRegisterInterfaceRewrite.cpp:46-48` 确认 `rewriteInternalCalls()` **已经**先于 `rewriteBodies()`（`rewriteStackParamLoads()`）执行；
   - 通过 `llvm-extract` 抽取 `FUN_47a2a0` + `FUN_479e10` 并以 `gdb` 跟踪 `canEraseTailOutgoingStackStore`（`lib/passes/register/RegisterInterfaceCallRewrite.cpp:449`）证实：两条尾调用传出 `store`（`store i64` 写 `[RSP.entry+16, +24)` 与 `store i32` 写 `[RSP.entry+8, +12)`）在 `rewriteInternalCalls()` 阶段**均返回 `false`**（均未删除！`+8` 槽只是后续在 `rewriteStackParamLoads()` 中因被 `%"stack+8.arg"` `[8, 16)` 包含而被改写到 `%"stack+8.local"` 再经 `InstCombine` 删掉，而 `+16` 的 8 字节 `store` 宽于 `%"stack+16.arg"` `[16, 20)` 触发 `unsafe = true` 阻断入参 `load i32 [RSP.entry+16]` 的替换）；
   - `gdb` 定位到精确失败行 `RegisterInterfaceCallRewrite.cpp:969`：`FUN_47a2a0` 的另一条非尾调用返回支路 `bb_47a4d5` 中，尾声 `add %RSP.range_summary_ssa60, 88`（`EntryStackPointer - 48`）计算出的 8 位 `SF`/`ZF`/`PF` 标志（`%82`/`%84`/`%86`）在 `common.ret` 经 **`i8` `PHINode`**（`%SF.range_summary_ssa73` / `%ZF.range_summary_ssa75` / `%PF.range_summary_ssa77`）汇合后送入 `notdec.reg.exit.i8(@SF/@ZF/@PF)`；而 `traceEpilogueFlagChain`（`RegisterInterfaceCallRewrite.cpp:872-890`）只允许 `ZExt`/`Trunc`/`ICmp`/`And`/`Or`/`Xor`，**漏掉了 `<= 8` 位标量整型 `PHINode`**！
   - 伴随发现的重复实现：`canEraseTailOutgoingStackStore` 内部 `pointerDerivationStaysInAddressSpace`（`RegisterInterfaceCallRewrite.cpp:560-598`）是 39 行带旧 64 节点上限的本地副本，未委托 `NativeFrameUtils::functionUsesOnlyAddressSpace` + `valueExpressionStaysInAddressSpace`。
   - **Sound 解决方案（Cut A1）**：
     - 在 `traceEpilogueFlagChain` 中放行 `isNarrowInteger(user)` 的 `llvm::PHINode`（沿既有 32 节点预算与 `visited` 防环集合继续追踪 `PHINode` 的全部使用者，任何分支、`select`、`ret`、`inttoptr`、`call_in` 或 `>8` 位 GPR 使用仍严格 fail-closed）；
     - 同步删除 `pointerDerivationStaysInAddressSpace`，委托 `NativeFrameUtils::functionUsesOnlyAddressSpace` + `valueExpressionStaysInAddressSpace`；
     - 两条尾调用传出 `store` 在 `rewriteInternalCalls()` 即被安全清理，紧随其后的 `rewriteBodies()` → `rewriteStackParamLoads()` 直接以 `%"stack+8.arg"` / `%"stack+16.arg"` 替换两条入口栈读（不再生成冗余 `%"stack+8.local"`，`FUN_47a2a0` `@RSP` 读 `1 → 0`）。

2. **`vim` 残余 4 处 `FS_OFFSET`（`FUN_1be9d0`、`FUN_1c21b0`、`FUN_1c3b40`、`FUN_288d50`）— 4/4 同源编译器模式**：
   - `llvm-extract` + stripped `vim` 反汇编（`0x4857b`、`0x487c5` 等）证实 4 个函数 100% 共享同一 GCC `-Os` / `.text.unlikely` 冷块尾声代码生成模式：
     - 序言将 `%fs:0x28` 写入 `notdec_stack.native + 8`；冷错误路径先执行 `mov -0x18(%rbp), %rax; sub %fs:0x28, %rax; jne __stack_chk_fail`；
     - 紧接 canary 检查通过后的唯一后继块（如 `bb_485a0`）中，GCC 为节省代码体积用两条 1 字节指令 `pop %rdx; pop %rcx` 代替 4 字节 `add $0x10, %rsp` 回收 16 字节局部栈帧，再 `pop %rbx; pop %r12; pop %rbp; jmp FUN_53561`（内部变参 `semsg`）；
     - 其中 `pop %rcx` 读取的正是刚刚校验通过的 canary 槽 `notdec_stack.native + 8`（`load i64` → `@RSP += 8/16` → `store i64 @RCX`）；由于 `NativeStackCanaryCleanup` 移除 `__stack_chk_fail` 检查后保留了这条 `pop %rcx` 读，导致：（a）序言 canary 写与 `@FS_OFFSET` 读因仍存在“读者”无法清理；（b）后续 `local-register-ssa` 把这条 canary `store @RCX` 误判为变参尾调用 `FUN_53561` 的局部第 4 实参（真实格式串 `"E993: Window %d is not a popup window"` 仅 2 参，将线程 canary 密文泄漏进 IR 实参）。
   - **Sound 解决方案（Cut A2）**：
     - 严格遵守 `docs/MatchingCompiler.md`，在 `lib/passes/stack/NativeStackCanaryCleanup.cpp` 的 `eraseStackCanaryPredecessor` 移除已确认 canary 检查并清理检查指令之后、回收序言 canary 写之前，新增受控辅助 `eraseEpilogueDummyCanaryPops`：
       - 前提条件（全满足才触发，否则保守跳过）：
         1. 已移除检查的槽位 `removedCheckSlot` 解析为固定大小的 native/aligned 帧槽 `(frame, slotOffset)`（`slotOffset >= 0`、`slotSize ∈ {4, 8}` 且 `[slotOffset, slotOffset + slotSize) ⊆ [0, frameBytes)`），且 `abi != nullptr`；
         2. 校验通过后继块 `success` 以 `checkBlock` 为唯一前驱（`success->getSinglePredecessor() == checkBlock`），数学保证进入 `success` 时 `[frame + slotOffset, +slotSize)` 必然严格等于 `%fs:0x28`；
         3. `success` 为纯尾声块：终结于 `ReturnInst` 或至多 2 跳无条件分支抵达纯 `ReturnInst` 块，块内至多含 1 条非辅助调用且须为位于末尾的 `tail call`；
         4. `success` 入口至候选 `popLoad` 之间无任何非寄存器 `StoreInst`、原子操作/栅栏或非辅助调用（确保 canary 槽未被覆写），且 `success` 内存在正向 `@RSP` 弹栈调整（`add @RSP, +k` 或 `sub @RSP, -k`, `k > 0`）；
         5. `popLoad` 为非 volatile/atomic、宽度恰为 `slotSize`、地址经 `resolveFrameConstantOffset` 精确解析到 `(frame, slotOffset)` 且 `hasOneUse()`；唯一使用者为 `success` 内其后的非 volatile/atomic `StoreInst *popRegStore`，全宽写入非 SP、非标志、非 callee-saved（`!Unaffected`）寄存器全局 `regGlobal`（无 `tail call` 直接 `ret` 时再排除未被覆写的 ABI 返回寄存器）；
         6. `popRegStore` 之后至末尾 `tail call` / 终结指令之间无任何读 `regGlobal` 的指令（且无非尾调用）。
       - 动作：仅删除 `popRegStore` 与 `popLoad`（**完整保留全部 `@RSP` 更新**），随后既有序言 canary 回收逻辑自动清除无剩余读者的序言 canary 写与 `@FS_OFFSET` 读，同时消除虚假的第 4 变参实参。

3. **下一处共享分析/规范化收口（Cut A3）**：
   - 全仓存在 6 处重复定义的寄存器全局识别/命名辅助（`NativeStackPadSlot.cpp`、`NativeStackCanaryCleanup.cpp`、`NativeRegisterFinalCleanup.cpp`、`RegisterReadProvenance.cpp`、`RegisterExternalShapes.cpp`、`NativeQuickPreScanAndEvidence.cpp`）及 1 处冗余重叠封装 `rangesOverlap`（`RegisterInterfaceCleanup.cpp` / `RegisterInterfaceRewriteInternal.h`）；
   - 将只读的 `isNativeRegisterGlobal`、`nativeRegisterGlobalFromPointer`（const/non-const）、`nativeRegisterName` 统一沉淀进共享底座 `NativeFrameUtils.{h,cpp}`，全仓各 pass 统一委托，消除 `rangesOverlap` 冗余封装并补齐 `NativeFrameUtils` 单元测试。

### 1.2 线 B — 清洗后大件 `--strict-soundness --refine` 切入点

基线 `runs/latest-bench2large`（均已 `soundness_warnings=0`）：
- `ffmpeg-libavcodec`：`102` 读（audit 提示含 `av_log` 14 读、`FUN_83e340` 4 处间接调用 8 读、`abi_return_root` 10 函数含 `FUN_6020e0`/`FUN_9ec*` 等、多处外部原型与变参调用点）；
- `ffmpeg-libavfilter`：`32` 读（audit 提示含 `av_tx_init` / `av_get_pix_fmt_name` / `av_log` / `__fprintf_chk` 及 `FUN_11f207`/`FUN_590880` 等多处间接调用点）；
- `ffmpeg-libswscale`：`30` 读（audit 提示含 `FUN_706c` `av_log` 2 读及 `FUN_5e690`/`FUN_5e810` `abi_return_root` + 间接调用点）。

在完成线 A 合流、主仓重编并通过全量 `clang22` 428 护栏后，对三件在最新底座与 `--strict-soundness --auto-prototypes --refine --reuse-snapshot` 硬门禁下跑一轮干净的增量精化，同时对 `vim` 在新静态底座上复验 `FS_OFFSET: 4 → 0` 并刷新全套汇总表。

---

## 2. 执行波次规划

- **波次 1（并行，零文件交集，最多 2 路构建 `-j2`）**：
  - Cut A1（`worktrees/NotDec-bin2llvm1`，分支 `fix-tail-epilogue-flag-phi`）：`RegisterInterfaceCallRewrite.cpp` + `tests/native_register_interface_test.cpp`；
  - Cut A2（`worktrees/NotDec-bin2llvm2`，分支 `fix-canary-epilogue-dummy-pop`）：`NativeStackCanaryCleanup.cpp` + `tests/native_register_stack_test.cpp`；
  - 双路均执行强制二次审计 + 独立只读 `dsh` 复审（收口至 `0 Blocker / 0 Major`）+ `MERGE-LOCK` 线性快进合流。
- **波次 2（Cut A3 + 主仓构建 + 全量 `clang22` 428 护栏 + 精准基准验证）**：
  - Cut A3（独立 worktree，分支 `refactor-unify-reg-global-and-overlap-utils`）：统一寄存器全局识别/命名辅助至 `NativeFrameUtils` 并清理 `rangesOverlap` 冗余封装，独立只读复审并线性合流；
  - 主仓 `/sn640/run-heavy.sh ninja -C build -j4 notdec-native-llvm`；
  - 跑全量 `clang22` 428 `sem-equiv` 语义护栏（SHA-256 比对 + 变更 case Alive2 复测 0 回归）；
  - 验证 `FUN_47a2a0` `@RSP=0`、`vim` 全量 `FS_OFFSET=0`（纯静态 + Agent）与 `ffmpeg-libavcodec` 纯静态收益。
- **波次 3（线 B `--strict-soundness --refine` + 汇总与文档收尾）**：
  - 在最新静态底座与 `--strict-soundness` 门禁下对 `ffmpeg-libswscale`、`ffmpeg-libavfilter`、`ffmpeg-libavcodec` 执行干净 `--refine`（先验每件 `soundness_warnings=0`、`unmatched=0`、`verify=OK`）；
  - 同步用最新静态底座刷新 `vim` 的 Agent 独立验证（回收 `FS_OFFSET 4 → 0`）；
  - 刷新 `agent_closure_summary.{md,tsv}`、更新 `Arch2.md`、`docs/skills/notdec-semantic-override/SKILL.md` 及本日志并提交。

---

## 3. 执行结果、独立复审与全量验收

### 3.1 线 A — 静态确定性分析与共享底座收口（3 个提交均线性快进合流 `main`，不增减 `Arch2.md` 阶段）

| 切口 | 提交（`main`） | 修改范围 | 核心实现与独立只读复审结论 |
|---|---|---|---|
| **Cut A1** | `2098138` | `RegisterInterfaceCallRewrite.cpp`、`tests/native_register_interface_test.cpp`（2 文件，`+667/-46`，其中实现净 `-30` 行） | 在 `canEraseTailOutgoingStackStore` → `traceEpilogueFlagChain` 放行 `<= 8` 位标量整型 `PHINode`（沿既有 32 节点预算与 `visited` 防环继续核查全部使用者，禁止流向分支/`select`/`ret`/`inttoptr`/`call_in`/>8 位 GPR），解决 `FUN_47a2a0` 尾调用 `common.ret` 标志汇合阻断传出栈 store 清理的根因；同步删除 39 行本地 `pointerDerivationStaysInAddressSpace` 副本，改委托 `NativeFrameUtils::functionUsesOnlyAddressSpace` + `valueExpressionStaysInAddressSpace`。独立只读 `dsh` 复审：**`0 Blocker / 0 Major`**。 |
| **Cut A3** | `5a8ec68` | `NativeFrameUtils.{h,cpp}`、`NativeStackAddress.cpp`、`NativeStackPadSlot.cpp`、`RegisterInterfaceRewriteInternal.h`、`RegisterInterfaceCleanup.cpp`、`NativeRegisterFinalCleanup.cpp`、`RegisterReadProvenance.cpp`、`NativeQuickPreScanAndEvidence.cpp`、`tests/native_register_interface_test.cpp`（10 文件，`+298/-61`） | 将 `isNativeRegisterGlobal` / `nativeRegisterGlobalFromPointer` / `nativeRegisterName` 沉淀为 `NativeFrameUtils` 单一权威来源并统一 5 个 pass 的重复实现；删除 `RegisterInterfaceCleanup` 中冗余的 `rangesOverlap` 封装改直调 `nativeByteRangesOverlap`；加固 `valueExpressionStaysInAddressSpace` 对 `GEPOperator` 遍历全部 `gep->indices()`（拦截下标隐藏的跨 AS `ptrtoint(addrspacecast ...)`）并补齐多 AS >64 层本地帧 reload 集成正例。独立只读 `dsh` 复审：**`0 Blocker / 0 Major`**。 |
| **Cut A2** | `3748546` | `NativeStackCanaryCleanup.{h,cpp}`、`tests/native_register_stack_test.cpp`（3 文件，`+2048/-1`） | 在 `eraseStackCanaryPredecessor` 新增严格 sound 的 `eraseEpilogueDummyCanaryPops`（配 `DummyCanaryPopsRemoved` 统计）：在 `checkBlock` 完整未掩码校验 `[frame+slotOffset] == %fs:0x28` 且校验后无改写、`WeakTrackingVH` 守护帧对象防悬空、`success` 单前驱且纯尾声 CFG（至多 2 跳至纯 `ret` / 末尾单 `tail call` + 严格 debug/pseudo 白名单）、满宽累计溢出安全正向 `@RSP` 弹栈回收、目标寄存器非 SP/标志/callee-saved（含 x86/x86_64 子寄存器归一化与 `RAX` vararg `AL`/i386 `join` 保护）且后续无读/`partial_write`/原子操作/调用操作数引用的前提下，仅删 `pop <scratch>` 的 canary 槽 `load` 与寄存器 `store`（完整保留 `@RSP` 调整）。经 3 轮独立只读 `dsh` 复审收口全部 Blocker/Major（含 low-32 掩码比较拦截、`WeakTrackingVH` 防 UAF、`valueReferencesGlobal` 防遍历全局初始化器与 256 节点预算、`mayWriteToMemory` 兜底）至 **`0 Blocker / 0 Major`**。 |

#### 线 A 全量验证结果（主仓 `3748546`）

1. **核心单测**：`native_register_stack_test`、`native_register_interface_test`、`native_register_demand_test`、`native_spill_reload_forward_test` 4/4 全绿；
2. **微快照定向验证**：
   - `FUN_47a2a0` + `FUN_479e10`：**`reads = 0`**（`@RSP` `1 → 0`，两条尾调用传出 `store` 与入参 `load i32 [RSP.entry+16]` 均清理，LLVM 22 verify 通过）；
   - `vim` 全部 4 个 `FS_OFFSET` 函数（`FUN_1be9d0`/`FUN_1c21b0`/`FUN_1c3b40`/`FUN_288d50`）：**`reads = 0`**（`FS_OFFSET` `4 → 0`，同步消除对 `FUN_53561` 虚假传入 canary 密文的第 4 实参，LLVM 22 verify 通过）；
3. **全量 `clang22` 428 `sem-equiv` 语义护栏**：
   - `20270102-3748546-clang22-all428-lift`：**`428/428 verify_ok`、`unknown = 0`、`audit_reads = 291`**（耗时 127.9s）；
   - 与已过全量 Alive2 复核的 `a6f73e5` 基线逐 case SHA-256 比对：**`428/428` 字节 100% 完全一致（`diff = 0`）**，数学锁定 **`EQ = 10,747`、`0` 例 `EQ→NEQ` 回归**；
4. **`bench2-large` 全量二进制纯静态与 `vim` 刷新收益（`3748546`）**：
   - `ffmpeg-libavcodec` 纯静态：`190`（`df7d58c`）→ `171`（`a6f73e5`）→ **`170`（`3748546`，`-1` 读，`FS_OFFSET = 0`，`unobserved = 0`，LLVM 22 verify OK）**；
   - `vim` 纯静态：`48`（`df7d58c`）→ **`40`（`3748546`，`-8` 读，`FS_OFFSET: 8 → 0` 100% 清零，LLVM 22 verify OK）**；
   - `vim` Agent 闭环（`3748546` `--strict-soundness` 独立刷新）：`48 → 25` → **`21`（`-4` 读，`FS_OFFSET: 4 → 0` 100% 清零，`verify=OK`、`unmatched_hints=0`、`soundness_warnings=0`）**；
   - 全套 18 件 `bench2-large` 纯静态总读：**`591 → 550`（`-41` 读）**，纯静态与 Agent 闭环两侧全部 18 件均实现 **`FS_OFFSET = 0`**。

---

### 3.2 线 B — `--strict-soundness --refine` 实测、二次审计与反伪造门禁加固

在最新 `3748546` 静态底座与 `--strict-soundness --auto-prototypes --refine --reuse-snapshot` 门禁下，对清洗后的 3 件 FFmpeg 库执行干净 `--refine` 并逐条对照 stripped 反汇编二次审计：

| 二进制 | 精化前 Sound 读 | 精化过程与 stripped 反汇编二次审计结论 | 精化后 100% Sound 读 | 门禁状态 |
|---|---:|---|---:|---|
| `ffmpeg-libswscale` | 30 | 105 步，`dsh` 严格遵守 `--strict-soundness` 零伪造，确认 30 为现行 schema 下底线：18 条源于 `FUN_5e690`/`FUN_5e810` 手写汇编间接调用**保留** `RDI`/`R8`/`R9`/`R10`（暴露 `callsites[]` 缺 `preserves` 表达力）、2 条为 `av_log` 共享对齐补位槽、10 条为 `RBX` 入口读 | **30** (`±0`) | `verify=OK, unmatched=0, soundness=0` |
| `ffmpeg-libavfilter` | 32 | 142 步，`dsh` 严格遵守 `--strict-soundness` 零伪造，确认 32 为当前静态分析 + 现行 schema 下的诚实 sound 收敛底线（剩余均为 callee-saved 入口读、间接调用保守 pop 活性与 ABI clobber 传播） | **32** (`±0`) | `verify=OK, unmatched=0, soundness=0` |
| `ffmpeg-libavcodec` | 102 (`3748546` 静态基线 101) | 271 步，原始输出 `101 → 91`（新增 9 条 hints）；**强制二次审计对照 stripped 反汇编发现**：`FUN_aff90` 确为 0 参 `void` 初始化函数（保留，100% sound），其余 8 条（`notdec_native_9ec1c3`/`9ec063` 外部伪符号与 `FUN_9ec330`/`9ec420`/`9ec470`/`9ecdb0`/`9ecf10`/`9ecfa0` 声明 `R10`/`R11`/`RAX`/`RDX` 返回）均属**手写汇编保留寄存器误标为 `returns`**（如 `0x9ec440` 调用 `9ec470` 后复用调用前 `%rax`/`%r10`），立即备份原始文件至 `semantic-hints.r6_raw_refine.json` 并剔除全部 8 条违规项后在 `3748546` 上重验 | **100** (`-2` vs Round 5 `102`) | `verify=OK, unmatched=0, soundness=0` |

#### Bench 工具侧反伪造护栏加固（`/sn640/NotDec-bin2llvm-Bench/scripts/`）

- `verify_agent_hints.py`（`check_hints_soundness`）：新增两条静态门禁规则——
  1. `external_prototype_internal_pseudo_symbol`：拦截 `external_prototypes` 中声明 `notdec_native_*` 内部地址伪符号；
  2. `function_suspect_preserved_return`：拦截 `functions[].signature.returns` 声明 `R10`/`R11` 常见保留 scratch 寄存器；
- `run_agent_override.py`：在 Agent checklist 红线处显式禁止把“保留（preserve）”寄存器写进 `returns` 或在 `external_prototypes` 声明 `notdec_native_*`；
- 验收：`py_compile` 通过；13/13 现行 `bench2-large` hints 运行 `--soundness-only --strict-soundness` 全部 `0` 告警；反测 `ffmpeg-libavcodec/agent/semantic-hints.r6_raw_refine.json` 非零退出并精准拦截全部 8 条违规（2 条 `external_prototype_internal_pseudo_symbol` + 6 条 `function_suspect_preserved_return`）。

#### 全套刷新汇总（`/sn640/NotDec-bin2llvm-Bench/runs/20261230-df7d58c-bench2large-all18/agent_closure_summary.{md,tsv}`）

- **18/18 `verify = OK`**、**13/13 已闭环二进制 `unmatched_hints = 0`**、**`soundness_warnings = 0`**、**18/18 `FS_OFFSET = 0`**；
- **100% Sound 诚实总读：`591 → 265`（`-326` / `-55.2%`）**（较 Round 5 `271` 净再降 `-6` 条 100% 合法读：`vim 25 → 21`、`libavcodec 102 → 100`）。

---

### 3.3 沉淀经验与下轮高收益切口

1. **线 A + 线 B 协同高收益切口 — `--semantic-hints` 新增 `preserves` 表达力**（需先与用户讨论确认是否扩展 schema 与 Phase 1/2 消费路径）：
   - Round 5/6 跨 `ffmpeg-libswscale`（18/30 读）、`ffmpeg-libavcodec`（`FUN_9ec*` / `notdec_native_9ec*` 10+ 读）与 `ffmpeg-libavutil`（`.L_c9380`/`.L_c9600`/`FUN_c9950` 3 读）反复证实：FFmpeg 手写 x86 SIMD 汇编子例程会**保留**调用前 caller-saved 寄存器（`RDI`/`R8`/`R9`/`R10`/`R11`/`RAX`/`RDX`）。
   - 当前 schema 仅能表达 `params`/`returns`，无法表达 `preserves`（直通位 `throughBits`，`MayBeDefined = 0`），导致 Agent 要么触及天花板、要么误把保留寄存器写进 `returns` 破坏数据流。为 `callsites[]` / `functions[]` 引入 `preserves` 并在 Phase 1/2 按直通位消费，预计可 100% sound 释放 **30+ 条**真实残留读。
2. **线 A 静态分析切口**：
   - 核查 `ffmpeg-libavcodec` 残余 `FUN_48d250`/`FUN_48f630`/`FUN_48fc20` 等带栈形参前缀缺口的 `@RSP` 读与 `vim` 残余 4 处 `@RSP` 读（`FUN_2e6f10`/`FUN_b2270`/`FUN_3305e0`/`FUN_2eafa0`）；
   - 继续推进共享底座规范化（如 `RegisterEliminationModel.cpp::pointerIsRegisterGlobal` 与 `NativeVarArgRewrite.cpp::isRegisterGlobal` 委托 `NativeFrameUtils::nativeRegisterGlobalFromPointer`，以及 `NativeStackCanaryCleanup.cpp` 中 `registerGlobalFromPointer` / `registerName` 委托 `NativeFrameUtils`）。
3. **线 B 流程沉淀**：
   - `--strict-soundness` 门禁在 `libswscale` / `libavfilter` 上已完全杜绝伪造行为；对大二进制的 `--refine` 仍须保留“新增条目逐条对照 stripped 反汇编二次审计 → 发现新伪造手法即沉淀进 `check_hints_soundness` 静态规则”的闭环，确保规则库随实测持续收紧。
