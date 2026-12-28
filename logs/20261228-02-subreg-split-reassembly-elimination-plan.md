# 20261228-02 寄存器子区间拆拼根因分析与 bin2llvm 侧消除规划

## 用户原始 Prompt

> 先接力分析一个 NotDec 类型恢复侧发现的 bin2llvm IR 问题，看看从 bin2llvm 侧应该怎么处理。
>
> 现象：bin2llvm 会把完整的 64 位 RAX / call 返回拆成子区间，之后又在返回或使用时无损拼回；IR 语义没错，但 TR 会把中间的 lshr/trunc 当作真实整数数据流，给指针/struct 加上 uint:64 等虚假约束。
>
> 实例（现有 chown 的 bin2llvm 产物 `/sn640/NotDec-typerec-bench/inputs/coreutils/chown/input.ll`）：
> - FUN_37a4：签名 `define internal i64`，malloc 后 `RAX.ret_part.shr = lshr i64 %2, 8`，trunc 到 i56/i8，return 前由 zext+shl+or 拼回 i64（约 L1294–1367）。
> - FUN_5fe5：签名也是 i64，calloc 后拆成 i8+i8+i16+i32，return 前拼回（约 L4956–5300）。
> - 20 个用例的只读盘点共找到 311 个这类 primary64 候选，Stage 12 的 10 个用例里 34.9% 的源值有 `uint:64 & ptr/struct/nominal` 污染；详情见 `/tmp/s12-2a-survey/{summary.md,stats.json,scan_subreg_reassembly.py}`。
>
> 当前 NotDec 侧的处理（只是兜底）：
> - v2 `954438b9` 已在 Pre-TR 加 `FoldSubregReassemblyPass`，默认 Phase 1，折叠完整覆盖 [0,64) 的 `lshr/trunc → zext/shl/or` 子寄存器拆拼，并删除残留 lshr；Phase 2 是 opt-in A/B（`NOTDEC_FOLD_SUBREG_ALLOW_DIFF_PREDS`）。
> - 这能消掉部分 chown/chmod/df/tail 的虚假 uint:64，但根因仍在 bin2llvm；希望从 IR 产生侧解决，NotDec 侧折叠保留作保险。
>
> bin2llvm 侧已有线索（来自旧日志，请在当前 main `d72bfa2` 复核）：
> - `logs/20261215-04-register-phi-coalescing-plan.md`：`FunctionBuilderRanges` 对整个函数收集子寄存器边界（AL/AH/AX/EAX → 8/16/32），合流点按原子区间建 `range_summary_ssa` PHI，导致 i8+i56、i8+i8+i16+i32 等切片；后来加了 `NativeRegisterPhiCoalescing`，fortune 的 i56 已降到 0，但 call-return 形态仍有残留。
> - 这些 `RAX.ret_part` 是 `RegisterInterfaceCallRewrite.cpp::rewriteCallOuts()` 按 `shape.Returns` 逐段 `extractBits` 生成的；`RegisterInterfaceBodyRewrite.cpp::rewriteReturns`/`assembleRange` 负责拼回。请核对当前代码是否仍是这条路径，以及为何 call-return/return-interface 未被完整合并。
> - `logs/20261218-02-fortune-c2-five-items-plan.md` 也记录过减少 i24/i56 切片和 `part_insert` 位拼接的历史工作。
> - NotDec 侧分析记录见 `/sn640/NotDec/logs/20261227-01-parametric-struct-polymorphism-plan.md` 阶段十三/十四。
>
> 复现：直接用现有 chown input.ll 搜 `RAX.ret_part` 即可看到上述两个函数；如需从机器快照重跑，gcc13/O1 chown 的 input stage 在 `/sn640/NotDec-bin2llvm-Bench/snapshots/coreutils/gcc13/O1/chown/stages/000-instcombine-after.bc`，按 `default-pipeline.json` 走 native pipeline（从 stack-frame-rewrite 开始），配置在 `/sn640/NotDec-bin2llvm-Bench/configs/default-pipeline.json`。现有 input.ll 是 20261216 旧 run 产物，请先确认当前 main 仍可复现。
>
> 请从 bin2llvm 侧分析根因并思考处理方式：是修边界策略、合流点整宽合并，还是扩展 coalescing / 返回接口路径；给出方案后按现有流程实施、验证并收尾。不要修改 NotDec 侧代码。

---

## 一、在当前 `main`（`d72bfa2`）上的复现核查

1. **旧产物与当前 `main` 的差异**：
   - `/sn640/NotDec-typerec-bench/inputs/coreutils/chown/input.ll` 生成于 `2026-12-16`，早于 commit `53bedaf`（`2026-12-18`，`feat(register): coalesce sub-register slice PHIs/selects and fold bit-slice assemblies`）。
   - 在当前 `main`（`d72bfa2`）上用 `default-pipeline.json` 重跑同样的 20 个样本（Stage 12 的 10 个：`chown, chmod, df, tail, stat, wc, pr, ptx, dircolors, fortune` + 10 个 coreutils：`cp, sort, ls, cut, dd, expr, mv, install, date, seq`）：
     - `chown::FUN_37a4`（`malloc`）与 `chown::FUN_5fe5`（`calloc`）均已完全消除拆拼（`RAX.ret_part=0`、`lshr i64=0`，直接由单个 `i64` PHI 返回）；
     - 20 用例整体大幅下降：`candidates 636 -> 81`（-87.3%）、`primary64 311 -> 66`（-78.8%）、`primary64 foldable 34 -> 1`（-97.1%）、`lshr64 1656 -> 325`（-80.4%）、`paired_low_trunc_unconsumed 205 -> 65`（-68.3%）、`related_non_lshr 1617 -> 236`（-85.4%）。
2. **当前 `main`（`d72bfa2`）上仍残留的 66 个 `primary64` 候选、325 处 `lshr64` 与 236 处 `related_non_lshr` 归因**：
   - **根因 1（上游 `FunctionBuilderRanges.cpp::planRegisterRanges`）**：标量寄存器（`<= 64` 位 GPR）上的 `notdec.partial_read` 无条件插入子区间边界，最典型的是 x86-64 `sub/add rsp` 为死标志 `PF`（`llvm.ctpop.i8`）生成的 `partial_read(@RSP, 0, i8)`（`df` 中 274/274 全是死 `PF`），把 `@RSP` 切为 `i8 + i56` 导致 stack-clash probe 循环残留 25/66 个 `RSP.full_range.part_insert`（占残余 `primary64` 38%）；同时 `df`/`cp` 中 41%–50% 的 64 位 GPR 子区间边界仅由 `partial_read` 引入而非真 `partial_write`。`MayUseEntryMask` 在 `addSummaryLiveOutRangeBoundaries` 中同样对纯读入口子寄存器引入不必要的全函数切分。
   - **根因 2（下游 pass 顺序 `NativeRegisterPostRewritePeephole.cpp`）**：`foldBitSliceAssemblies` 跑在 `coalesceRegisterSlicePhis` 之后，导致 `df::main bb_12454`（唯一残余的 `fold=True` 候选 `%RDI.arg.or4177`）的入边 bit-slice assembly 尚未折成 `trunc i64` 时就被 `coalesceRegisterSlicePhis` 跳过。
   - **根因 3（下游 `NativeRegisterPhiCoalescing.cpp` 分组与源匹配盲区）**：
     - Stage 4 `instcombine` 拆分部分切片 PHI 后丢弃 metadata，而未拆分的兄弟切片保留 `!notdec.register.summary_ssa.phi`；现有代码把有/无 metadata 的 PHI 分在互不相交的两个池里，导致 `i8@0 + i24@8`（无 metadata）与 `i32@32`（有 metadata）永不合组（命中 `df::FUN_eb6b`、`stat::FUN_5c09`、`ls::FUN_12ea2`、`pr::FUN_4118`、`cp::FUN_8127`、`cp::FUN_142cf` 的 `realloc`、`sort::FUN_b94c` 等）；
     - EarlyCSE 跨寄存器合并切片 PHI 后（如 `fortune::FUN_3470` 的 `RSI@0:i32 + RAX@32:i32`，`tail::main` 的 `RAX@0 + R12@8 + RAX@32`），按 `RegName` 严格分桶导致无法合组；
     - `matchSliceSource` / `inferExtractSliceOffset` 未穿透嵌套 `trunc`（`trunc (lshr (trunc i64 %x to i32), 8) to i24`），且未支持 `BaseOffset == 0` 的 16/32 位组匹配 64 位同源低段（`cut::FUN_2eee` / `FUN_3fe3`）及宽 `i64` `or` 消费根。
   - **根因 4（下游 `NativeRegisterPhiCoalescing.cpp::buildWideIncoming` 混合边退化导致 Stage 10 `instcombine` 二次拆散）**：当混合边仅修改低 8 位、高 56 位全部原样来自同一个宽值（如 `cp::FUN_c3e4` `bb_11a3d` 的 `%RBX.coalesced_ssa15256`）时，`buildWideIncoming` 对每个未改切片分别发出 `lshr + trunc` 再 `zext + shl + or`，导致宽 PHI 只剩窄切片用户，进而在 Stage 10 `instcombine` 中再次触发 demanded-bit PHI splitting，把已合并的 `i64` PHI 重新拆回 4 片 `.off0/.off8/.off16/.off32` 并生成 63 处 `%extract*` `lshr i64`（及大量 `coalesced_edge` 拼接）。

---

## 二、修复规划与精确规格

不增减 `Arch2.md` 分析阶段，只在既有 Phase 1（`local-register-ssa`）与 `post-rewrite-peephole` 内做两层协同修复：

### 1. Phase 1 标量寄存器边界收紧（`FunctionBuilderRanges.cpp`、`FunctionBuilderSsa.cpp`、`RegisterEliminationInternal.h`）
- `planRegisterRanges()`：对标量寄存器（`fullWidth <= 64`），`notdec.partial_read` 不再调用 `addRangeBoundary`（`> 64` 位向量寄存器维持既有行为，避免放大 512 位 ZMM PHI）；`addSummaryLiveOutRangeBoundaries()` 对 `fullWidth <= 64` 的 `MayUseEntryMask` 同样不插入子区间边界（`NativeLocalSsaEffectSummary` 与 `NativeRegisterDemandAnalysis` 均已沿 `trunc`/`lshr` 位级精确分析）。
- 新增 `plannedRangesOverlapping(global, offset, width)`：返回覆盖 `[offset, offset + width)` 的最小连续已规划分段序列；当 `plannedRangesCovering` 返回空时（已规划分段比读访问更粗），`tryCurrentCoveredAccess`、`readAccessRangeIfDominating`（拼接覆盖区间后在读点按需 `extractBitsFromIntegerValue` 提取）以及 `insertPartialRanges` / `hasLivePartialRange` 统一走 `plannedRangesOverlapping`。

### 2. `post-rewrite-peephole` 顺序与 `NativeRegisterPhiCoalescing` 扩展
- **`NativeRegisterPostRewritePeephole.cpp`**：在 `coalesceRegisterSlicePhis` **之前**先执行一次 `foldBitSliceAssemblies`（使入边 bit-slice assembly 先化简为 `trunc`/`lshr+trunc`），`coalesceBitSliceSelects` 之后保留原 `foldBitSliceAssemblies`。
- **`NativeRegisterPhiCoalescing.cpp`**：
  1. **统一剩余已标注 PHI 与未标注 PHI**：先按 `(block, RegName)` 走既有已标注合组快速路径；未成组的已标注 PHI（已有精确 `knownOffsets`）与 `unannotatedPhis` 一起进入结构化 `(block, sameIncomingPreds)` 合组池，在搜索候选链时优先选择共享 concat root / 共享 `RegName` / 共享宽源的切片组合；仍沿用既有严格盈利性判据（必须具备 concat root、或同宽源边、或与盈利组对齐连通）。
  2. **嵌套 `trunc` 与低段宽源匹配**：
     - `matchSliceSource` 与 `inferExtractSliceOffset` 穿透中间 `trunc`（`trunc (lshr (trunc iW %Src to iMid), relOff) to iSlice`，满足 `relOff + sliceW <= midW < W`）；
     - 对 `BaseOffset == 0` 的 16/32 位组，允许 `matchSliceSource` 匹配更宽整数源（如 `i64`，`buildWideIncoming` 落单条 `trunc`，零 `lshr`）；
     - `findConcatRoots` 同时识别将 `16`/`32` 位组全部切片零扩展并移位拼成更宽（`i64`）整数的 `or` 树（替换时落 `zext i<TotalWidth> %WidePhi to i<WideResultWidth>`）。
  3. **混合边主基值掩码插入（防止 Stage 10 `instcombine` 二次拆散）**：
     - 在 `buildWideIncoming` 处理混合边时，统计来自同一个支配宽值 `Base`（另一个盈利组的 `WidePhi` 或 `matchSliceSource` 命中的 `i<TotalWidth>` 源）的未改动切片；若存在覆盖至少 1 个高偏移切片或 `>= 2` 个切片的主基值 `Base`，以 `and Base, preserveMask` 一次保留所有未改位，仅对剩余修改切片执行 `zext + shl + or`。

### 3. 单测与回归验证
- 新增单测：`tests/native_register_localssa_test.cpp`（标量 `partial_read` / 死 `PF` 不拆分 `RSP`/`RAX` 循环 PHI，且窄读从整宽 `[0, 64)` 正确提取）；`tests/native_register_peephole_test.cpp`（已标注+未标注混合合组、跨寄存器 `RSI@0+RAX@32` 合组、嵌套 `trunc(lshr(trunc))` 源匹配、`i8+i24 -> i32` 宽源 + `i64` concat root、`foldBitSliceAssemblies` 前置、混合边主基值掩码插入）。
- 回归检查：全量寄存器单测、`fortune`（x86_64 & i386）以及 20 个 coreutils 样本（LLVM 22 `llvm-as` + `opt -passes=verify`、`--register-read-audit` 零回归、`scan_subreg_reassembly.py` 指标对比）。

---

## 三、实施、调优与验收记录（2026-12-28）

### 1. 实施改动清单
1. **Phase 1 标量边界收紧与低 32 位零扩展对折叠**（`FunctionBuilderRanges.cpp`、`FunctionBuilderSsa.cpp`、`FunctionBuilderCore.cpp`、`RegisterEliminationInternal.h`）：
   - 新增 `FunctionBuilder::foldLow32ZeroExtendPartialWrites()`（位于 `FunctionBuilder::run()` 中 `collectAccesses()` 之前）：在单基本块内将无中间同寄存器访存/调用的成对 `partial_write.i64.i32(@REG, %v, 0)` + `partial_write.i64.i32(@REG, 0, 32)` 直接折叠为单条整宽 `store i64 (zext i32 %v to i64), ptr @REG`（实测 `ptx` 399 对、`df` 1,087 对、`cp` 2,195 对，彻底消除 lifter 高 32 位清零写对 `isX64Low32GprWrite` 的回灌破坏）。
   - `planRegisterRanges()` 对标量寄存器（`fullWidth <= 64`）跳过 `notdec.partial_read` 的边界插入（保留 `> 64` 位向量寄存器既有策略），`addSummaryLiveOutRangeBoundaries()` 对标量寄存器跳过 `MayUseEntryMask` 边界插入。
   - 新增 `plannedRangesOverlapping()`，并在 `tryCurrentCoveredAccess`、`readAccessRangeIfDominating`、`insertPartialRanges`、`hasLivePartialRange` 中回退支持从更粗的已规划分段按需提取子区间。
2. **Peephole 顺序与 `NativeRegisterPhiCoalescing` 扩展**（`NativeRegisterPostRewritePeephole.cpp`、`NativeRegisterPhiCoalescing.cpp`）：
   - `runNativeRegisterPostRewritePeephole()` 改为最多 3 轮有界不动点交替执行 `foldBitSliceAssemblies` 与 `coalesceRegisterSlicePhis`（无进展立即退出），解决入边 bit-slice assembly 先折叠再合组（`df::main bb_12454`）以及异粒度切片级联合组（19 个 coreutils 共有的 gnulib `%R15.coalesced_edge`）。
   - 统一未成组已标注 PHI 与未标注 PHI 进入结构化 `(block, sameIncomingPreds)` 合组池；改用全局按 `(score, totalWidth, chainSize)` 贪心选链（防止零分跨寄存器伪组合抢占有效切片）；仅统计极大 `or` 树作为 concat 根，且 `decomposeConcat` 穿透 `zext (or iSub ...)`；`scoreChain` 区分精确宽度同源（+50）与宽源低段（+30），防止 32 位前缀截断 64 位完整链。
   - `matchSliceSource` 穿透嵌套 `trunc`（`trunc (lshr (trunc i64 %x to i32), 8) to i24`），并支持 `BaseOffset == 0` 的 16/32 位组匹配更宽整数源（`trunc` 入边，零 `lshr`）与宽 `i64` concat 根（`zext` 替换）。
   - `buildWideIncoming` 混合边新增主基值掩码保留（`and Base, preserveMask` + 仅拼装修改切片），消除混合边对 `WidePhi` 的逐切片 `lshr+trunc`，防止 Stage 10 `instcombine` 二次拆散已合并的 `i64` PHI。
3. **新增单元测试**：
   - `tests/native_register_localssa_test.cpp`：`testScalarPartialReadDoesNotSplitLoopPhi`、`testPairedLow32AndHigh32ZeroPartialWriteFoldsToFullStore`（并放宽 `testLocalCallInEvidence` 既有测试对 `RDX[0:32)` 的检查以兼容整宽 64 位 `call_in`）。
   - `tests/native_register_peephole_test.cpp`：更新 `testPhiCoalescingMixedEdge` 断言更优的掩码保留形态（零 `lshr`/零 `i56`），并新增 `testPhiCoalescingMixedAnnotatedAndUnannotatedNestedTrunc`、`testPhiCoalescingCrossRegisterSiblings`、`testPhiCoalescingWiderSourceAndWiderConcatRoot`、`testFoldBitSliceAssemblyBeforePhiCoalescing`。

### 2. 验收结果
- **单测全绿（9/9 寄存器测试套件）**：
  `native_register_localssa_test`、`native_register_peephole_test`、`native_register_demand_test`、`native_register_interface_test`、`native_register_core_test`、`native_register_stack_test`、`native_register_vararg_test`、`native_register_boundary_test`、`native_register_audit_test` 全部 PASS。
- **21 个真实二进制端到端验证（19 coreutils `gcc13/O1` + `fortune` x86_64 + `fortune` i386，`default-pipeline.json`）**：
  - LLVM 22 `llvm-as` + `opt -passes=verify`：**21/21 PASS**。
  - `--register-read-audit`（20 个 x86_64 样本合计）：残留寄存器读 **`9 -> 3`**（`cp`/`install`/`mv` 均由 `3 -> 1`），`unobserved = 0`，`notdec.unknown = 0`；`fortune` x86_64 保持 `0 reads`；`fortune` i386 保持 `26 reads / 0 unobs / 0 unk`。
  - `/tmp/s12-2a-survey/scan_subreg_reassembly.py` 跨 20 用例（1,478 函数）指标对比：

| 指标（20 用例合计） | 2026-12-16 旧产物 | 2026-12-28 `d72bfa2` | **本次修复后** | 相对旧产物 | 相对 `d72bfa2` |
|---|---:|---:|---:|---:|---:|
| **`primary64` 候选** | 311 | 66 | **0** | **-100.0%** | **-100.0%** |
| **`primary64` foldable** | 34 | 1 | **0** | **-100.0%** | **-100.0%** |
| 全部拆拼候选（P1+P2+P3） | 636 | 81 | **27** | **-95.8%** | **-66.7%** |
| `lshr64` 站点（含真算术右移） | 1,656 | 325 | **156** | **-90.6%** | **-52.0%** |
| `paired_low_trunc_unconsumed` | 205 | 65 | **13** | **-93.7%** | **-80.0%** |
| `related_non_lshr` | 1,617 | 236 | **156** | **-90.4%** | **-33.9%** |

- 关键用例手工核查：
  - `chown::FUN_37a4`：`lshr i64 = 0`、`RAX.ret_part = 0`、`part_insert = 0`，直接 `ret i64 %RBX.range_summary_ssa170`（Phase 1 起即未拆散）；
  - `chown::FUN_5fe5`：`lshr i64 = 0`、`RAX.ret_part = 0`，直接 `ret i64 %R12.range_summary_ssa966.coalesced_ssa`；
  - `ptx::FUN_4513`：`lshr i64 = 0`、`RAX.ret_part = 0`，完整还原为 `llvm.umax.i64`。
