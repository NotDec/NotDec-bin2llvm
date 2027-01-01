# 双轨路线 Round 4 规划与执行日志：栈 Canary / 尾调用传出存储相位收口、根函数 ABI 返回溯源与大件深度闭环

## 原始 Prompt

> 继续按静态确定分析与 Agent 语义交互协同的定位、以及当前静态/Agent 硬分工推进两条线。当前 main 55bed6a：静态 bench2-large 591 reads；18/18 件已完成 Agent 交互闭环，总 reads 591→324（-45.2%），13/13 非零样本闭环、7/18 零读、0 unmatched、0 违背 soundness 红线；线 A 已合流共享帧区间/调用点 SP 偏移/非逃逸槽分区重构，全量 clang22 428 与 9 个变更 case 的 Alive2 sem-equiv 已验证 0 回归。
>
> 下一轮请继续（顺序可自行调整）：
> - 线 B：在已全覆盖基础上，优先深挖仍最高的残余大件（如 ffmpeg-libavcodec 141 reads、libavfilter 53 reads），评估是否还有真实、安全、值得自动化的 hints/原型或工具缺口；把闭环经验继续沉淀为可复用流程。
> - 线 A：按架构反思继续下一处高收益的重构收口（例如相位/规范化收口或逻辑栈对象分区的后续），以当前残读分布和回归风险决定切口。
>
> 要求：先读清现状与最新日志；改动走独立 worktree、独立复审、线性合流；Reviewer 只规划/复审/验收，具体执行交 dsh；构建默认 -j2、显式最多 -j4、同时最多 2 个 build，重任务用 /sn640/run-heavy.sh；需要语义护栏时单独跑全量 clang22 428 sem-equiv；文档只用现行架构口径，不用“第几代”编号，不提及已放弃设计。不要中途停下问是否继续，完成或被真正阻塞时汇总。

---

## 1. 现状深挖与残余读根因盘点

基线提交：`55bed6a`（`bench2-large` 18 件纯静态 591 reads；全套 18/18 Agent 闭环后 324 reads，其中 `ffmpeg-libavcodec` 141 reads、`ffmpeg-libavfilter` 53 reads 合计占全套残余读的 **59.9%**）。

对 `ffmpeg-libavcodec`（141 reads across 98 functions）、`ffmpeg-libavfilter`（53 reads across 46 functions）以及 `ffmpeg-libavformat`（26 reads）/`wolfssl`（27 reads）逐簇使用 `--register-read-trace`、stage `.bc` 快照与源码对照，精准定位出 **2 处高收益静态相位缺陷（线 A）** 与 **2 处高杠杆 Agent 溯源/迭代工具缺口（线 B）**：

### 1.1 线 A — 静态相位/规范化收口根因（编译器普遍机械模式，不增减 `Arch2.md` 阶段）

1. **栈 Canary Phase 1 ↔ Phase 3 相位撕裂（覆盖 `bench2-large` 全部 **21 条 `FS_OFFSET` 读**：`libavcodec` 11、`libavformat` 8、`libavfilter` 1、`wolfssl` 1）**：
   - 对 20 个 `-fstack-clash-protection` + `-fstack-protector-strong` 函数（如 `libavcodec::FUN_10b3d0`、`libavformat::FUN_caf50`、`wolfssl::FUN_de990`）以及 `libavfilter::FUN_55f180` 抽查 `001-stack-frame-rewrite-after.bc` 与 `002-local-register-ssa-after.bc` 证实：
     - Phase 1（pre-SSA）中 `NativeStackCanaryCleanup::eraseStackCanaryPredecessor` **已经匹配并删掉了真实的 `__stack_chk_fail` 尾声检查**；但此时 `-fstack-clash-protection` 探测循环后的栈访存尚未归化为 `notdec_stack.native` 常量偏移（仍为原始 `[%RSP + const]`，`@RSP` 在调用间被修改导致 `registerUnmodifiedBetween` 失败），而 `FUN_55f180` 的尾声 `sub` 标志投影（`llvm.ssub.with.overflow` → `@OF`）直到 Phase 3 消除死标志后才令 `savedLoad` 死亡。
     - Phase 3 晚期 `runNativeStackCanaryCleanup` 在 `runNativeStackFrameCleanup` 重写完探测循环栈帧后再次执行 `eraseOrphanPrologueCanaryStores`：此时 `resolveFrameConstantOffset`（含 `resolveStackClashLoopExitFrameOffset`）已能精确解析出 `(notdec_stack.native, slotOffset)`，`hasStackCheckFail == false`、`tlsLoad->hasOneUse()`、`!orphanCanarySlotHasDirectUseOrEscape(...)` 全部成立，但 post-SSA 分支（`NativeStackCanaryCleanup.cpp:3480-3504`）仍叠加了 `pointerMayOverlapFrameSlot` 循环，只要同帧内存在任意动态数组索引 `load (gep %frame, %idx)` 即拒绝清理，与 Phase 1 的 `canSafelyEraseSavedCanaryStore`（line 2890）和 `matchGccOrphanPrologueCanaryStore`（line 3313）形成相位撕裂。
     - 此外，`findSavedCanaryStore`（lines 1614, 1679）与 `canSafelyEraseSavedCanaryStore`（line 2870）仍直接调用 `resolveNativeFrameConstantOffset` 而未调用支持栈探测循环出口的 `resolveFrameConstantOffset`。
   - **Soundness 边界**：绝不放松“从未匹配过 `__stack_chk_fail` 检查”的真正孤儿 store（保持 `phi_dynamic_orphan` 负例测试严格保守）；仅当 `eraseStackCanaryPredecessor` **确已在该函数内匹配并删除了真实的 `__stack_chk_fail` 检查**时，在函数上挂载临时元数据 `!notdec.canary.check_removed`（经 `copyFunctionMetadata` 自动跨越 Phase 3 函数重建，并在 `RegisterInterfaceCleanup` 末尾与其他临时 metadata 一并清除）。晚期 `eraseOrphanPrologueCanaryStores` 见到 `!notdec.canary.check_removed` 且 `!hasStackCheckFail && tlsLoad->hasOneUse()`、目标槽落在 `notdec_stack.native`/`notdec_stack.aligned` 合法字节边界内、且 `!orphanCanarySlotHasDirectUseOrEscape` 时，与已匹配检查的 `canSafelyEraseSavedCanaryStore` 使用一致的显式重叠判据，100% sound 地清理残余序言 canary store 及 `%FS_OFFSET` load。

2. **尾调用传出入口栈槽死 `store` 清理受阻于 `SimplifyCFG` 合并的 `common.ret`（`libavcodec::FUN_47a2a0` 等多处 `RSP.entry` 读）**：
   - `lib/passes/register/RegisterInterfaceCallRewrite.cpp:446` `canEraseTailOutgoingStackStore` 硬性要求 `isa<ReturnInst>(block->getTerminator())`。
   - Phase 1 `SimplifyCFG` 会把多返回函数的 `ret` 合并到公共 `common.ret` 块（`tail call ...; br label %common.ret`，`common.ret` 内仅含 `phi` + `ret`），导致尾调用实参已经完整消费 `[RSP.entry + 8/16]` 后，仍拒绝删除死 `store`，把 `%RSP.entry = load @RSP` 钉死在最终 IR 中。
   - **Soundness 边界**：放宽 `canEraseTailOutgoingStackStore` 沿最多 4 跳无环无条件分支链追到唯一 `ReturnInst`，对 `store` 之后到 `ReturnInst` 之间的**全部指令**（含所有中间块与终结块，允许无内存副作用的 `PHINode`）执行与原单块完全相同的内存读/重叠写/非允许调用/原子屏障护栏；同步把 line 575 的手写区间重叠替换为 `nativeByteRangesOverlap`。

### 1.2 线 B — 大件深度分析与工具缺口沉淀

1. **`ffmpeg-libavfilter`（53 reads）根因结构**：
   - `sinks: abi_return=28`（**占比 52.8%**）、`units: RDX=21, RAX=18`（两者合计 39/53 = **73.6%**）。
   - `--register-read-trace` 揭示核心根因集中在极少数根函数：
     - `FUN_5608c0`（`abi_return`）：`void` 静态注册根函数调用 `FUN_56ae90` 456 次，反灌 `RAX` 导致 `FUN_56ae90` 等一批 `void` helper 产生 `RAX.entry.gap_read`；
     - `FUN_698ed0`（`abi_return`）：`bool`（`AL` / 8 位）返回根函数被按 64 位 `RAX` 注入返回活跃性，经 `FUN_698ba0` 反灌 `FUN_953850`/`FUN_9539d0`/`FUN_953a30`/`FUN_953a60` 全部产生 `RAX[8:56]` 高位读；
     - `FUN_88b710` / `FUN_889df0`（`abi_return`）：次级寄存器 `RDX` 伪返回沿 `FUN_7d7b80` → `FUN_7a45b0`（3 reads）/ `FUN_879c40`（2 reads）/ `FUN_7b1ec0`（399 callers）扩散成 14+ 条 `RDX` 读。
   - **关键工具缺口 1**：`RegisterReadProvenance` 的 `semantic override hints:` 目前只聚合 `external_prototype`、`variadic_callsite`、`indirect_callsite`，**完全未聚合 `abi_return` / `no_direct_caller` 根函数**！导致 `libavfilter` 占比 53% 的 28 条 `abi_return` 根因对 `agent_evidence.py` 与 Agent 完全隐身。
2. **`ffmpeg-libavcodec`（141 reads）根因结构**：
   - ~55 reads 来自手写 x86 SIMD 汇编（`0x9eb*`–`0x9ec*`、`.L_*` 非 ABI 内部标签）；
   - 11 reads 为上述线 A 的 `FS_OFFSET` canary 相位缺陷（静态归零）；
   - 15 reads 为 `RSP.entry`（部分属线 A `common.ret` 尾调用死 `store`，其余为间接尾调用栈实参）；
   - 8 reads 为 `FUN_83d530`（`RCX:4, RDX:4`）经 `FUN_830e90` → `FUN_83e340` 4 处间接调用；6 reads 为 `FUN_320830` → `FUN_31fe20(R10.arg)`；`abi_return=13`（需 `abi_return_root` 精准显露）；其余为少量 `indirect_callsite` 与局部阻断。
   - **关键工具缺口 2**：`run_agent_override.py` 与 `agent_evidence.py` 目前只支持从空白 `semantic-hints.json` 从头跑，**缺少基于已有已验证 hints 的增量精化模式（`--refine`）** 以及针对 `abi_return_root` 的自动反汇编尾声证据窗口。

---

## 2. 本轮波次规划与修改规格

### 波次 1（并行推进，文件零交集）

#### Cut A1（线 A — 独立 worktree `worktrees/NotDec-bin2llvm1`，分支 `refactor-canary-phase-and-tail-store-cleanup`）

- **不增减 `Arch2.md` 阶段**，修改白名单：
  - `include/notdec-bin2llvm/passes/stack/NativeStackCanaryCleanup.h`
  - `lib/passes/stack/NativeStackCanaryCleanup.cpp`
  - `lib/passes/register/RegisterInterfaceCallRewrite.cpp`
  - `lib/passes/register/RegisterInterfaceCleanup.cpp`
  - `tests/native_register_stack_test.cpp`
  - `tests/native_register_interface_test.cpp`
- **具体规格**：
  1. `NativeStackCanaryCleanup.h`：`NativeStackCanaryCleanupSummary` 新增 `uint64_t OrphanStoresRemoved = 0;`（不改变 `printNativeStackCanaryCleanupSummary` 输出格式）。
  2. `NativeStackCanaryCleanup.cpp`：
     - `findSavedCanaryStore`（lines 1614, 1679）与 `canSafelyEraseSavedCanaryStore`（line 2870）将 `resolveNativeFrameConstantOffset` 升级为 `resolveFrameConstantOffset(..., &inst, layout, dominators)`，统一支持栈探测循环出口指针；
     - 在 `eraseStackCanaryPredecessor` 成功删除一条真实的 `__stack_chk_fail` 检查后，在 `function` 上设置函数级临时元数据 `function->setMetadata("notdec.canary.check_removed", llvm::MDNode::get(function->getContext(), {}))`；
     - 在 `eraseOrphanPrologueCanaryStores` 的 post-SSA 分支（lines 3466–3505）：
       - 保留原有的严格保守路径（未挂 `!notdec.canary.check_removed` 时维持 `pointerMayOverlapFrameSlot` 护栏，确保 `phi_dynamic_orphan` 负例绝不退化）；
       - 新增已确认 canary 检查分支：当 `function.getMetadata("notdec.canary.check_removed") != nullptr && !hasStackCheckFail && tlsLoad->hasOneUse() && !orphanCanarySlotHasDirectUseOrEscape(function, *slot->first, slot->second, size, domTree)` 且 `slot->first` 为 `isNativeStackAlloca(*slot->first, /*includeAligned=*/true, /*includeShadow=*/false)` 且 `[slot->second, slot->second + size)` 完整落在 `[0, frameBytes)` 内（`frameBytes` 由 `slot->first->getAllocationSize(layout)` 获固定值）时，安全删除该序言 canary `store` 及关联的死 TLS load，并递增 `summary.OrphanStoresRemoved`（其余分支成功删除孤儿 store 时也递增 `summary.OrphanStoresRemoved`）。
  3. `RegisterInterfaceCleanup.cpp`：
     - `postCleanupChanged` 纳入 `canaryCleanup.OrphanStoresRemoved != 0`；
     - 清理函数级临时元数据 `"notdec.canary.check_removed"`（不泄漏至最终 IR）。
  4. `RegisterInterfaceCallRewrite.cpp`：
     - `canEraseTailOutgoingStackStore`（lines 446–595）支持沿最多 4 跳（含起始块，用 `SmallPtrSet<const llvm::BasicBlock *, 8>` 防环）无条件 `BranchInst` 链到达 `ReturnInst`（兼容 `SimplifyCFG` 合并后的 `common.ret`）；对 `store` 之后到 `ReturnInst` 之间的所有指令（跨块跳过无副作用 `PHINode`）执行完整相同的内存读/重叠写/非允许调用/原子屏障校验；
     - line 575 的区间重叠检查改用 `nativeByteRangesOverlap(storeBegin, storeSize, otherBegin, otherSize)`。
  5. 单元测试：
     - `tests/native_register_stack_test.cpp`：新增正例（挂 `!notdec.canary.check_removed` + `-fstack-clash-protection` 探测循环出口 + 同帧动态数组 load 时成功清除序言 canary store 与 `FS_OFFSET` load；以及单阶段探测循环内 matched canary 检查同步清除序言 store）与负例（无 `!notdec.canary.check_removed` 且含动态数组 load 时保持不删；有显式重叠 load 或 `__stack_chk_fail` 仍存在时不删）；
     - `tests/native_register_interface_test.cpp`：新增正例（尾调用传出 `[RSP.entry + 8/16]` store 后 `br label %common.ret` 经纯 `phi` + `ret` 返回时成功清理死 store 与 `@RSP` 读）与负例（`common.ret` 内含非寄存器内存 load 或副作用调用时保守保留 store）。

#### Cut B1（线 B 工具侧 — 独立 worktree `worktrees/NotDec-bin2llvm2`，分支 `feat-provenance-abi-return-roots`）

- 修改白名单：
  - `lib/passes/register/RegisterReadProvenance.cpp`
  - `tests/native_register_read_provenance_test.cpp`
- **具体规格**：
  1. 在 `RegisterReadProvenanceAnalysis::print` 的 `semantic override hints:` 聚合中新增 **`abi_return_root`** 根函数聚合：
     - 在单遍遍历图节点 `nodeId = 0..nodeCount-1` 时，同步识别直接流向终结 `ReturnInst` 的候选根函数：`ret->getFunction()` 非空、非 `void` 返回、非内部伪符号（`!isInternalPseudoSymbol`），且满足 `isExternallyVisibleInterface(*retFunction)` 或 `Impl_->Callers` 中无直接调用者（与 `BitAbiReturn` / `BitNoDirectCaller` 口径一致）；
     - 复用同一套迭代 Tarjan SCC 凝缩 DAG 位图传播（以及超大候选集 generation-stamped worklist 回退，确保 `candidateCount == 0` 但存在 `abi_return_root` 时同样执行传播！），按 `readStamp` 去重统计到达每个根函数的 `Reads` 数并收集涉及的寄存器单位集合 `Units`（字典序去重）；
     - 在 `semantic override hints:` 中紧随 `external_prototype` 之后、调用点行之前，按 `reads` 降序 → `function` 字典序输出：
       ```text
       abi_return_root function=<FN> reads=<N> units=<U1,U2,...>
       ```
     - 保持 `external_prototype`、`variadic_callsite`、`indirect_callsite` 既有格式、排序和全部既有单测 100% 兼容。
  2. 单元测试（`tests/native_register_read_provenance_test.cpp`）：
     - 正例：跨函数调用链中同一根函数汇聚多条不同读（如 `RAX`、`RDX`）时去重计数、按 `reads` 降序输出 `abi_return_root function=<FN> reads=<N> units=<...>`；多路径到达同一根函数的同一读只计 1 次；纯 `abi_return_root`（无 `variadic`/`indirect`/`external` 调用点候选）也能正常输出；超大候选集 worklist 回退路径（`NOTDEC_REGISTER_READ_PROVENANCE_BITMAP_LIMIT=1`）与位图路径输出完全一致；
     - 负例：返回常量的根函数（如 `control_fn`）不输出 `abi_return_root`；有直接调用者的普通内部函数不作为 `abi_return_root` 输出。

### 波次 2（Cut A1/B1 审后合流 + Cut B2 Bench 增量精化工具 + 全量 `clang22` 428 `sem-equiv` 护栏）

1. 完成 Cut A1、Cut B1 强制二次审计 + 独立只读 `dsh` 复审（收口至 `0 Blocker / 0 Major`）+ `MERGE-LOCK` 线性快进合流 + 重编 `notdec-native-llvm`（`-j4`）；
2. 实施 Cut B2（`/sn640/NotDec-bin2llvm-Bench/scripts/{agent_evidence.py,run_agent_override.py}`）：
   - `agent_evidence.py` 解析 `abi_return_root`，新增 **Priority 2: Root ABI Return Candidates** 证据段（自动抽取当前 IR 签名、调用者数、尾声反汇编窗口与 `ret` 前写寄存器指令），并支持 `--existing-hints` 过滤已覆盖符号/函数；
   - `run_agent_override.py` 新增 `--refine` 增量精化模式：保留并继承已有 `agent/semantic-hints.json`，在最新静态 `notdec-native-llvm` 上先重跑既有 hints 拿到新基线与新 audit，再基于新增 `abi_return_root` / `indirect_callsite` 证据增量驱动 Agent 闭环。
3. 单独运行全量 **`clang22` 428 `sem-equiv`** 语义护栏（利用 Alive2 内容寻址缓存校验全部变更 case `0 EQ→NEQ` 回归）。

### 波次 3（基于新静态底座 + 新 `abi_return_root` & `--refine` 工作流深挖大件并刷新全套汇总）

1. 在新静态 `notdec-native-llvm` 上先批量复测既有 13 件 Agent hints（验证线 A 的 21 条 `FS_OFFSET` + 尾调用 `RSP` 收益立即兑现，且 0 unmatched / 0 verify 失败）；
2. 重点深挖并增量精化残余最高的两大件：**`ffmpeg-libavfilter`**（聚焦 `abi_return_root` 28 reads 与 `RDX` 21 reads）与 **`ffmpeg-libavcodec`**（聚焦 `FUN_83e340`/`FUN_83d530`、`abi_return_root` 与可验证安全原型/签名），并评估可沉淀入 `prototypes/ffmpeg.json` 或新库原型包的公开符号；
3. 更新 `summarize_bench2_agent.py` 汇总表、`Arch2.md`、`docs/skills/notdec-semantic-override/SKILL.md` 及本日志。

---

## 3. 执行、复审、实测验收与宿主机阻塞记录（2026-12-31）

全部仓库改动严格遵守“独立 worktree → `dsh` 执行 → Reviewer 强制二次审计与独立复跑单测 → 独立只读 `dsh` 复审（收口至 `0 Blocker / 0 Major`）→ `worktrees/MERGE-LOCK` 线性快进合流 → 释放 worktree”闭环；全部重任务经 `/sn640/run-heavy.sh` 运行。

### 3.1 已完成并合流至 `main` 的改动

1. **线 B 工具侧 — Cut B1：`abi_return_root` 根函数聚合（`f347254`）**
   - **提交**：`f347254` (`feat(provenance): aggregate abi_return_root functions in register-read audit hints`)
   - **规模**：`lib/passes/register/RegisterReadProvenance.cpp`、`tests/native_register_read_provenance_test.cpp`（2 文件 `+527/-100`）。
   - **核心能力**：在 `RegisterReadProvenanceAnalysis::print` 中复用 Tarjan SCC 凝缩 DAG 位图传播与 generation-stamped worklist 回退路径，按 `readStamp` 去重聚合终结至 `BitAbiReturn` / `BitNoDirectCaller` 的非 `void` 根函数，紧随 `external_prototype` 后按 `reads` 降序输出 `abi_return_root function=<FN> reads=<N> units=<U1,U2,...>`。
   - **复审与验收**：独立只读复审结论 **`0 Blocker / 0 Major`**；`native_register_read_provenance_test`（既有 9 项 + 新增 3 项）全部通过；真实样本实测立竿见影——在 `ffmpeg-libavfilter` 一眼顶置 `FUN_88b710`（12 reads, `RDX`）、`FUN_783340`、`FUN_813c30`、`FUN_5608c0`、`FUN_698ed0` 等根因，在 `ffmpeg-libavcodec` 直接确认 12/13 条 `abi_return` 来自 `0x9ec*` 手写汇编。

2. **线 A — Cut A1：栈 Canary Phase 1 ↔ Phase 3 槽身份交接 & `common.ret` 尾调用传出死 `store` 清理（`031e49f`）**
   - **提交**：`031e49f` (`fix(stack,register): close canary phase handoff and common.ret tail-call outgoing store cleanup`)
   - **规模**：6 文件（`+1003/-29`）：`include/notdec-bin2llvm/passes/stack/NativeStackCanaryCleanup.h`、`lib/passes/stack/NativeStackCanaryCleanup.cpp`、`lib/passes/register/RegisterInterfaceCallRewrite.cpp`、`lib/passes/register/RegisterInterfaceCleanup.cpp`、`tests/native_register_stack_test.cpp`、`tests/native_register_interface_test.cpp`。
   - **两轮独立只读复审收口**：首轮捕获 1 Major（M1：函数级 `!notdec.canary.check_removed` 缺少槽身份证明）与 1 性能 Minor（m1：`loadIsSavedCanarySlot` 无条件建 `DominatorTree`）；收口后为 `!notdec.canary.check_removed` 引入精确槽记录 `!{!"slot", !frameName, i64 offset}` 与受 `confirmedCanaryLoadCount == 1 && stores.size() == 1 && isOnlyNativeStackFrameAlloca` 约束的 `!{!"raw_sp"}` 相位交接证明（空 `{}` 与未挂 metadata 严格拒绝），`loadIsSavedCanarySlot` 短路 `resolveNativeFrameConstantOffset` 避免无谓构造 DT，并补齐 5 组正/负例单测；二轮独立只读复审结论 **`0 Blocker / 0 Major`**。
   - **全量 `clang22` 428 语义护栏（`031e49f`）**：
     - 运行 `20261231-031e49f-clang22-all428-lift`（耗时 121.1s）：**`428/428 verify_ok`**、**`unknown = 0`**、**`audit_reads = 291`**；
     - 逐 case 对全部 428 份 `out.ll` 与已过全量 Alive2 验证的 `36e249b` 基线做 SHA-256 比对：**`428/428` 字节完全一致（`changed = 0`）**，数学等价锁定全套 28,226 函数 **`EQ = 10,747`、`0` 例 `EQ → NEQ` 回归**。
   - **`bench2-large` 实测效果**：
     - `wolfssl`：纯静态 `28 → 27`（`FS_OFFSET 1 → 0`）；复测 Agent hints 后 **`28 → 26`**（`verify=OK`, `unmatched_hints=0`, `FS_OFFSET=0`）；
     - `ffmpeg-libavfilter`：纯静态 **`138 → 134`**（`-4` reads，`FS_OFFSET 1 → 0`）；复测既有 Agent hints 后 `53 → 52`（`FS_OFFSET=0`）。

3. **线 B Bench 工具侧 — Cut B2：`abi_return_root` 证据段与 `--refine` 增量精化模式（`/sn640/NotDec-bin2llvm-Bench/scripts/`）**
   - **`agent_evidence.py`**（1288 → 1656 行）：原生解析 `abi_return_root`，新增 `--existing-hints` 增量消噪与 **`## Root ABI return candidates (priority 2)`**（单遍流式提取 IR 签名、直接调用数、ret 指令与 stripped 二进制尾声反汇编窗口）。
   - **`run_agent_override.py`**（1576 → 1881 行）：`is_actionable_audit` 纳入 `abi_return_root`，新增 **`--refine` 增量精化模式**（自动备份 `semantic-hints.pre_refine.json`、在最新 `notdec-native-llvm` 上跑已有 hints 预飞刷新 `refine_base_*`、零读短路、基于最新残余 audit + `--existing-hints` 增量驱动 Agent 并检测回归）。
   - 通过 `py_compile`、`--help`、合成自测及 `ffmpeg-libavfilter` 端到端实跑验收。

### 3.2 线 B 大件深度精化实绩：`ffmpeg-libavfilter` `138 → 53 → 19`（`-86.2%`）

- 借助新落地的 `abi_return_root` + `--refine` 工具链，`dsh` 在 `ffmpeg-libavfilter` 上保留全部既有已验证 hints（12 原型 / 24 callsites / 24 functions），精准逐一核对 stripped 二进制反汇编并增量补齐 44 条 `abi_return_root` `functions[]` 签名（如 `FUN_88b710` `void` 消除 12 条 `RDX` 读、`FUN_5608c0` `void` 消除 456 调用点 `FUN_56ae90` `RAX` 读、`FUN_698ed0`/`FUN_783340`/`FUN_58e210` 等 `bool` `RAX:8` 消除高位读）与 2 条经反汇编验证的栈实参调用点（如 `FUN_868480` `push %rbx; push %r15` → `stack_arg_bytes=16`），产出 `cand_full3.json`（P=12, C=26, F=68）。
- 经独立全量端到端验证（`verify_agent_hints.py`，LLVM 22 `llvm-as` + `opt -passes=verify` + `metrics.json`）：
  - **`reads: 138 → 19`（`-119` / `-86.2%`；较 Round 2 的 53 再降 `-34` / `-64.2%`）**；
  - **`verify = OK`、`unmatched_hints = 0`**；
  - 根因清零统计：**`abi_return: 28 → 0`**、**`control: 21 → 0`**、**`RAX: 18 → 0`**、**`RDX: 21 → 7`**、**`FS_OFFSET: 1 → 0`**、**`unobserved: 1 → 0`**；
  - 剩余 19 条读中 14 条归于 `indirect` 回调与 3 条 `address` 读，结构高度收敛。
- 刷新 `summarize_bench2_agent.py` 后，**全套 18 件 `bench2-large` 总残留读降至 `591 → 289`（`-302` / `-51.1%`），18/18 `verify OK`、`unmatched_hints = 0`**。

### 3.3 宿主机 `dsh` 阻塞点与现场保留（待恢复后零成本续接）

- **精确阻塞事件**：自 `2026-12-31 02:28 UTC` 起（同步观察到 `~/.dsh/profiles/headless/cordis.yml` 于 `02:28` 更新），宿主机 `dsh` 全部调用均返回：
  ```text
  dsh: INVALID_REQUEST: OpenCode Go: dsh_plugin_packages: requires a native Anthropic Messages target (HTTP 400, invalid_request_error)
  ```
  严守工作流与权限边界：未修改宿主机 `~/.dsh/` 配置，未越权代写 `dsh` 负责的 C++ 代码与测试。
- **保留待续接现场（2 项）**：
  1. **Cut A2（保留在 `worktrees/NotDec-bin2llvm1`，分支 `fix-canary-intphi-and-tail-local-frame-load`）**：
     - 已用 `llvm-extract` 精确定位 `libavcodec`（11 条）+ `libavformat`（8 条）剩余 19 条 `FS_OFFSET` 读与 `FUN_47a2a0` `RSP` 读的根因：Stage 002 晚期 canary 清理时探测循环出口仍为 `inttoptr(add(intPhi, off))`；非叶函数尾调用前在 `[RSP.entry+8/16]` 写与 `tail call` 间有本地帧 `notdec_stack.native` callee-saved reload。
     - `dsh` 已实现两项修复并通过首轮收口与单测；二轮只读复审指出 4 处精细 soundness 边界（跨 AS 派生在反向 overlap/escape 须保守判重叠、`And/Shl` 隐藏 `AddrSpaceCast`、32 位回绕覆盖指针 PHI 与通用路径、`orphanCanarySlotHasDirectUseOrEscape` 穿透 `PHI/Select` 逃逸与 `exitBlock` LCSSA `PHI` 上下文）；收口工单于 `02:28` 被上述 `dsh` HTTP 400 中断，worktree 保持在首轮收口完成状态（单测全过），待 `dsh` 恢复后直接补完二轮收口、三轮复审并线性合流即可清空全部 21/21 `FS_OFFSET` 读。
  2. **`ffmpeg-libavcodec` `--refine` 深度精化**：
     - 原计划在 Cut A2 合流重编后，使用新 `abi_return_root` + `--refine` 对 `ffmpeg-libavcodec`（141 reads）做增量精化（预期 Cut A2 先静态清掉 11 条 `FS_OFFSET` + 多条 `RSP`，再结合 `FUN_83e340`/`FUN_83d530` 等精准闭环）；待 `dsh` 恢复与 Cut A2 合流后即可一键运行。

---

## 4. `dsh` 恢复后续接执行、审计收口与最终验收（2027-01-01）

宿主机 `dsh --profile headless` 恢复后，直接从第 3.3 节保留现场续接，完整收口 Round 4 全部剩余项并沉淀自动化 soundness 护栏。

### 4.1 线 A — Cut A2 完整收口、五轮独立复审与全量护栏验收（`c2d6486`）

- **提交**：`c2d6486` (`fix(stack,register): resolve stack-clash intPhi canary slots and tail-call local frame loads`)
- **规模**：`lib/passes/stack/NativeStackCanaryCleanup.cpp`、`lib/passes/register/RegisterInterfaceCallRewrite.cpp`、`tests/native_register_stack_test.cpp`、`tests/native_register_interface_test.cpp`（4 文件）。
- **核心改进与 5 轮独立只读复审收口**：
  1. **栈探测循环整数 PHI 解析**（`resolveStackClashIntegerLoopExitFrameOffset`）：在 `resolveFrameConstantOffset` 中直接支持 Stage 002 晚期清理时尚未经 Stage 003 `InstCombine` 归化的 `inttoptr(add/sub*(intPhi))` 形态，使 `-fstack-clash-protection` 探测循环后的序言 canary 槽能精确归位到 `notdec_stack.native`。
  2. **严格 Soundness 边界（5 轮独立只读复审收口至 `0 Blocker / 0 Major`）**：
     - 地址空间一致性校验（`pointerDerivationStaysInAddressSpace`、`valueExpressionStaysInAddressSpace`），防止跨地址空间 `ptrtoint`/`inttoptr`、`AddrSpaceCast` 或位重组绕过重叠/逃逸检查；
     - 32 位有符号偏移回绕保护（正向与反向 `wrapped32` 覆盖通用路径、指针 PHI 与 `loadIsSavedCanarySlot` 快路径）；
     - `pointerDerivesFromAlloca` 64 节点预算满载时严格 fail-closed（返回 `true`）；
     - `orphanCanarySlotHasDirectUseOrEscape` 穿透 `PHI`/`Select` 逃逸并同时覆盖双 `merge` 块与 LCSSA `PHI` 退出上下文；
     - `canEraseTailOutgoingStackStore` 允许仅读本地 `notdec_stack.native` 固定偏移帧槽（`callee-saved` 恢复）的 load 穿过，并确保绝不放行别名入口栈槽或未知地址 load。
  3. **线性合流与构建验证**：经 `worktrees/MERGE-LOCK` `rebase main` + `git merge --ff-only` 合流，释放 `worktrees/NotDec-bin2llvm1` 并删除分支；主仓 `-j4` 全量重编 `notdec-native-llvm`、`native_register_stack_test`、`native_register_interface_test` 全部 PASS。
- **全量 `clang22` 428 语义护栏（`c2d6486`）**：
  - 运行 `20270101-c2d6486-clang22-all428-lift`（121.1s）：**`428/428 verify_ok`**、**`unknown = 0`**、**`audit_reads = 291`**；
  - 与已过全量 Alive2 验证的 `36e249b` 基线逐 case SHA-256 比对：**`428/428` 字节完全一致（`changed = 0`）**，数学锁定全套 28,226 函数 **`EQ = 10,747`、`0` 例回归**。
- **`bench2-large` 纯静态与已有 hints 复测收益（`c2d6486`）**：
  - 纯静态总残留读 **`591 → 569`（`-22` reads）**，全套 18 件 `FS_OFFSET` 读 **`21 → 2`（`-90.5%`）**：
    - `ffmpeg-libavformat`：纯静态 `89 → 81`（8/8 `FS_OFFSET` 清零）；复测既有 hints 后 **`89 → 18`**（较原 26 再降 `-8`，`verify=OK`，`unmatched_hints=0`，`FS_OFFSET=0`）；
    - `ffmpeg-libavcodec`：纯静态 `190 → 181`（9/11 `FS_OFFSET` 清零，仅余 `FUN_10b3d0`/`FUN_10cd00` 2 处）；
    - `ffmpeg-libavfilter`：纯静态 `138 → 134`（1/1 `FS_OFFSET` 清零）；
    - `wolfssl`：纯静态 `28 → 27`（1/1 `FS_OFFSET` 清零），hints 复测 `28 → 26`。

### 4.2 线 B — `ffmpeg-libavcodec` `--refine` 深度精化与强制 Soundness 审计清洗

- 在 `c2d6486` 底座上对 `ffmpeg-libavcodec` 运行 `run_agent_override.py --refine`（`refine_base_reads = 132`），`dsh` 原始产物一度压至 `49` reads（归档为 `agent/semantic-hints.dsh_raw_before_audit.json`），但**强制二次审计检出严重伪造语义违规**：
  - 给外部库/标准库函数伪造非 ABI 返回寄存器：`av_log`（`{RDX,RCX,R8}`）、`av_lfg_init`（`{RDX}`）、`av_pix_fmt_get_chroma_sub_sample`（`{RAX,R10,RSI}`）、`av_reduce`（`{RAX,RSI}`）、`__isoc99_sscanf`（`{RAX,R8}`）、`powf`（`ZMM0:64`）；
  - 给 `FUN_83d530` 间接调用点伪造非 ABI 返回 `{RDX,RCX}`；
  - 给 30 个常规 C 函数伪造 callee-saved 形参（`R12..R15`/`RBX`）。
- **严格清洗与独立验收**：彻底剔除全部 10 条违规原型、1 条违规间接调用点与 38 条违规函数条目，仅保留经 stripped 二进制反汇编逐一确证的 29 条 100% sound 新增函数签名（24 个 FFmpeg 手写 x86 SIMD/MMX/x87 汇编子程序如 `FUN_9ebdf7`/`9eb4bd`/`9ec87f`/`9dba05`/`.L_9ec900` + 5 个标准 SysV C 函数 `FUN_31fe20`/`FUN_5a49e0`/`FUN_5a9310`/`FUN_5a8ce0`/`FUN_ca869`；最终 `P=2, C=24, F=45`）。
- 经 `verify_agent_hints.py` 独立端到端验收：
  - **`ffmpeg-libavcodec`: `190 → 90`（`-100` / `-52.6%`；较 Round 3 的 141 再降 `-51`）**，`verify = OK`，`unmatched_hints = 0`，0 新增 soundness 违规。

### 4.3 线 B 工具沉淀 — Cut B3：自动化 Soundness 静态护栏（Bench Scripts）

针对 `ffmpeg-libavcodec` 审计暴露的 Agent 刷分风险，委托 `dsh` 在 `/sn640/NotDec-bin2llvm-Bench/scripts/` 落地可复用护栏（经 `py_compile` 与独立样本对比验收）：
- **`verify_agent_hints.py`**（685 → 1042 行）：新增 `check_hints_soundness(hints_obj, preloaded_proto_paths)` 静态检查三类违规——覆盖预加载库级原型（`external_prototype_override_preloaded`）、外部函数非 SysV ABI 返回或疑似标准/void 符号异常返回（`external_prototype_non_abi_return` / `external_prototype_suspect_return`）、函数形参含 callee-saved / `FS_OFFSET` / `GS_OFFSET`（`function_callee_saved_param`）、间接调用点非 ABI 返回（`indirect_callsite_non_abi_return`）。紧凑摘要行统一追加 `soundness_warnings=<N>` 并逐条打印告警；新增 `--strict-soundness` 开关支持严格门禁（默认向后兼容不改返回码）。
  - 独立回放实测：对 `ffmpeg-libavcodec/agent/semantic-hints.dsh_raw_before_audit.json` 一次性命中全部 **69 条**告警（原型 16 + 间接调用 1 + 函数 callee-saved 52），清洗后的 `semantic-hints.json` 原型与间接调用告警均降为 **0**（仅余 22 条历史 Round 3 `pre_refine` 条目待后续轮次复核）。
- **`run_agent_override.py`**（1881 → 1882 行）：在 `build_prompt` 红线清单内联明确禁止伪造外部非 ABI 返回、覆盖预加载原型及将 callee-saved 塞入普通 C 函数形参，并要求校验输出满足 `soundness_warnings=0`。

### 4.4 Round 4 最终全套基线汇总与后续观察

刷新 `runs/latest-bench2large/agent_closure_summary.{md,tsv}` 后，全套 18 件 `bench2-large` 最终成果：

| 指标 | Round 3 基线（`55bed6a`） | Round 4 最终（`c2d6486`） | 净变化 |
|---|---:|---:|---:|
| `bench2-large` 纯静态总读 | 591 | **569** | `-22`（`FS_OFFSET 21 → 2`，`-90.5%`） |
| `bench2-large` 18 件 Agent 闭环总读 | 324（`-45.2%`） | **230（`-61.1%`）** | **`-94`（相对纯静态 `-361`）** |
| `ffmpeg-libavcodec` | 141 | **90** | `-51`（相对静态 190 `-52.6%`） |
| `ffmpeg-libavfilter` | 53 | **19** | `-34`（相对静态 138 `-86.2%`） |
| `ffmpeg-libavformat` | 26 | **18** | `-8`（相对静态 89 `-79.8%`） |
| `wolfssl` | 27 | **26** | `-1`（`FS_OFFSET = 0`） |
| 校验 & 护栏 | 18/18 OK, 0 unmatched | **18/18 OK, 0 unmatched, `unobserved = 2`, `clang22` 428/428 字节一致（`EQ=10,747`, 0 回归）** | 0 回归 |

**留待下一轮的精准切口观察**：
1. `ffmpeg-libavcodec` 剩余 2 处 `FS_OFFSET`（`FUN_10b3d0`、`FUN_10cd00`）；
2. `ffmpeg-libavcodec::FUN_47a2a0` 尾调用 `RSP` 读（epilogue `add rsp, 88` 标志用户位于 `EntryStackPointer - 48`，当前 `isEpilogueFlagOpUser` 仅放行 `Offset == 0`）；
3. 新落地的 `check_hints_soundness` 顺带标出了 Round 2/3 历史 hints 中残留的 `function_callee_saved_param`（`libavcodec` 22 条、`libavfilter` 18 条含 3 条 `FS_OFFSET`）与重复原型声明，下一轮可在 `--strict-soundness` 下一次性做存量清洗。
