# 20261215-04 寄存器切片 PHI 合并与 x86-64 低 32 位写假边界消除规划

## 用户原始 Prompt

> 在 external/NotDec-bin2llvm/lib/passes/register/FunctionBuilderRanges.cpp:10-25 中，每个物理寄存器的切片边界 RangeBoundaries[global] 是按整个函数收集并集的：
>
> • 只要函数内任意一处读写了 AL/AH/AX/EAX（例如最常见的 xor r14d, r14d 32 位清零），对应寄存器的边界就会插入 8/16/32。
> • 随后 external/NotDec-bin2llvm/lib/passes/register/FunctionBuilderSsa.cpp:773 在每个合流点为每个子区间分别建一个 *.range_summary_ssa PHI。
> • 实测 /sn640/NotDec-typerec-bench/runs/latest/cases/bench2-large/fortune/auto/work/00-lifted.ll 中共有 256 个 range_summary_ssa PHI，按 (Function, BasicBlock, Register) 分组只有 154 组，其中 83 组被拆成多个切片 PHI（共 185 个，平均 2.23 片/组）：
>     • 48 组 i32 + i32（例如 R14/R8/RBX 64 位指针被拆成高/低 32 位）
>     • 11 组 i8 + i56（产生 char[7] + *(unsigned _BitInt(56) *)）
>     • 10 组 i8 + i24 + i32（产生 char[3] + *(unsigned _BitInt(24) *)）
>     • 3 组 i8 + i8 + i16 + i32（例如 /sn640/NotDec-typerec-bench/runs/latest/cases/bench2-large/fortune/auto/out.c:720-741 里 __ctype_toupper_loc() 返回的 64 位指针，每次赋值移位拆成 4 份，使用时再 << + | 拼回 64 位指针）
> external/NotDec-bin2llvm/lib/passes/register/NativeRegisterPostRewritePeephole.cpp:1580-1650 目前只做了局部 insert -> extract 消去和 ptrtoint 链恢复，没有做跨 PHI 的整寄存器合并（whole-register PHI coalescing），导致这些拆散的切片原封不动流入后续整个链路。
>
> 思考一下，针对这个问题怎么处理比较好。深入理解代码架构。思考具体是算法什么部分的处理导致了这个问题。
>
> （讨论确认后）对 isX64Low32GprWrite 的 partial_write，按整宽 [0, 64) 处理而不插入 bit 32 边界。这一点做一下好像也没有坏处。那就按照推荐的方式来吧，参考workflow/Reviewer.md，只需要规划，具体执行交给dsh

---

## 一、归属判定与根因分析

- **归属**：静态分析与 IR 规整问题（不涉及 `Arch2.md` 分析阶段的增减——在既有 `post-rewrite-peephole` 阶段内调用独立实现的 PHI 合并模块，并修正 `local-register-ssa` 的 `planRegisterRanges()` 低 32 位写边界）。
- **精确根因**：
  1. **上游假边界**：`FunctionBuilder::planRegisterRanges()`（`lib/passes/register/FunctionBuilderRanges.cpp:190-195`）对所有 `notdec.partial_write` 无条件插入 `[BitOffset, BitOffset + WriteWidth)` 边界，未像 `FunctionBuilderSsa.cpp:561-575` 那样识别 `isX64Low32GprWrite`（x86-64 下写 `EAX`/`R14D` 等低 32 位在语义上是清零高 32 位的 64 位整写），导致单个 `xor r14d, r14d` 污染全函数的 `RangeBoundaries[@R14]`，产生大量 `i32 + i32` 切片 PHI。
  2. **跨块合流按原子子区间建 PHI 且无跨 PHI 合并**：块内虽有 `writeCoveredValue` / `tryCurrentCoveredAccess` 避免拆拼，但合流点 `assembleRangeReadIfDominating`（`FunctionBuilderRanges.cpp:465-523`）和 `readRangeEntry` / `ensureRangePhi`（`FunctionBuilderSsa.cpp:702-827`）逐原子区间独立建 PHI，把完整 64 位值在入边用 `lshr + trunc` 切碎、在合流块用 `zext + shl + or` 拼回。遇到循环回边（如 `fortune` 的 `bb_2c0d` ↔ `bb_2c1b`）或跨多块透传，后续 `InstCombine` 与局部 `simplifyInsertedValueExtract` 无法消除，也阻碍 `recoverPtrToIntChains` 将其恢复为指针 PHI。

---

## 二、修复规划与精确规格

### 修改文件白名单
1. `lib/passes/register/FunctionBuilderRanges.cpp`（约 L180-200）
2. `lib/passes/register/FunctionBuilderSsa.cpp`（约 L760-780）
3. `lib/passes/register/NativeRegisterPhiCoalescing.cpp`（新建独立文件）
4. `lib/passes/register/NativeRegisterPostRewritePeephole.cpp`（约 L1540-1664）
5. `include/notdec-bin2llvm/passes/register/NativeRegisterPostRewritePeephole.h`（全文件 32 行）
6. `lib/CMakeLists.txt`（登记 `passes/register/NativeRegisterPhiCoalescing.cpp`）
7. `tests/native_register_peephole_test.cpp`（新增 PHI 合并正/负例单测）
8. `tests/native_register_localssa_test.cpp`（新增 `isX64Low32GprWrite` 不插 bit 32 边界单测）

### 规格详情

#### 1. `planRegisterRanges()` 跳过 `isX64Low32GprWrite` 的 bit 32 假边界
- 在 `FunctionBuilderRanges.cpp:190-195` 处理 `parseNativeRegisterPartialWrite(*call)` 时：
  - 查找 `auto unitIt = Units.find(partial->Global);`
  - 若 `unitIt != Units.end() && isX64Low32GprWrite(*partial, unitIt->second)`，则调用 `addRangeBoundary(partial->Global, 0, registerBitWidth(unitIt->second))`，不再插入 bit 32 边界。
  - 否则维持 `addRangeBoundary(partial->Global, partial->BitOffset, partial->WriteWidth)`。

#### 2. `ensureRangePhi()` 在 `!notdec.register.summary_ssa.phi` 中记录 `BitOffset`
- 在 `FunctionBuilderSsa.cpp:774` 为 PHI 设置 `!notdec.register.summary_ssa.phi` 时，改为 2 操作数 `MDNode`：
  - operand 0：`MDString("name=" + unit->Name)`（保持向后兼容）
  - operand 1：`ConstantAsMetadata(ConstantInt::get(i64, range.BitOffset))`
- `NativeRegisterFinalCleanup.cpp:54` 已有 `"notdec.register.summary_ssa.phi"` 清理条目，终态 IR 不会残留。

#### 3. 独立实现 `NativeRegisterPhiCoalescing.cpp` 并接入 `runNativeRegisterPostRewritePeephole`
- 在 `NativeRegisterPostRewritePeepholeSummary` 新增 `uint64_t PhiGroupsCoalesced = 0;`，并更新 `printNativeRegisterPostRewritePeepholeSummary`。
- 在 `runNativeRegisterPostRewritePeephole()` 中，在 `notdec.reg.extract` lowering（L1550-1588）与 `simplifyInsertedValueExtract`（L1615-1643）之后、**`recoverPtrToIntChains`（L1644-1649）之前**，逐函数调用 `coalesceRegisterSlicePhis(function, summary)`。
- 算法与 Soundness 护栏：
  1. **收集与连续段划分**：
     - 收集带有 `!notdec.register.summary_ssa.phi` 且能解析出 `(RegName, BitOffset)`、类型为 `IntegerType` 的 `PHINode`。
     - 按 `(BasicBlock *, RegName)` 分组，按 `BitOffset` 升序排序；若存在同偏移重复或区间重叠，保守跳过冲突部分。
     - 划分为极大连续段（`prev.BitOffset + prev.BitWidth == cur.BitOffset`），仅保留满足：切片数 `>= 2`、总位宽 `TotalWidth` 为合法标量宽度（`16` / `32` / `64`，严格 `<= 64`，跳过 `>64` 位向量）的候选组。
     - 校验组内所有切片 PHI 具有完全一致的前驱集合（含重复前驱边数量）。
  2. **同源拆分识别与整宽拼接消费识别**：
     - 切片源提取：对 `i<sliceW>` 值 `v` 在组内相对偏移 `relOff` 处，识别 `trunc iW %Src to i<sliceW>`（`relOff == 0`）或 `trunc (lshr iW %Src, relOff) to i<sliceW>`（`relOff > 0`），要求 `%Src` 位宽 `== TotalWidth` 且支配该前驱的 terminator；也识别全常量边（合并为单个 `APInt` 常量）。
     - 整宽拼接消费识别：扫描使用组内切片的 `zext` → `shl`（可选）→ `or` 二元树（任意结合顺序），若一棵 `or` 树（结果类型为 `i<TotalWidth>`）的叶子恰好不重不漏覆盖本组全部切片且各自移位量等于 `slice.BitOffset - group.BaseOffset`，将其记录为该组的整宽拼接根。
  3. **盈利性与 SCC 传播**：
     - 候选组初始标记为 Profitable 当且仅当满足以下任一：
       - 存在至少 1 个整宽拼接消费根；
       - 存在至少 1 条非纯常量前驱边，其全部切片来自同一个非切片 PHI 的 `i<TotalWidth>` 源值 `Src`。
     - 建立组间对齐依赖边（若组 `G1` 某条前驱边的全部切片恰好依次对应组 `G2` 同 `BaseOffset`、同 `TotalWidth` 的各切片 PHI），通过无向/双向 worklist 把与任一 Profitable 组连通的对齐组一起标记为 Profitable（完整覆盖循环 SCC 如 `bb_2c1b` ↔ `bb_2c0d` 与多跳透传链）。
     - 无整宽拼接消费且无同源整宽入边的独立窄切片组不标记 Profitable，保持原样。
  4. **两阶段改写与清理**：
     - 阶段 1：为所有 Profitable 组在 `block->getFirstNonPHIIt()` 创建 `i<TotalWidth>` 的 `PHINode`（命名 `<RegName>.coalesced_ssa`，保留 `!notdec.register.summary_ssa.phi` metadata 记录 `(RegName, BaseOffset)`）。
     - 阶段 2：按组内首个切片 PHI 的 incoming slot 顺序填充宽 PHI（对同一 `pred` 缓存生成的值，保证重复前驱边值严格相同以通过 LLVM verifier）：
       - 若全部切片对齐来自另一 Profitable 组 `G_src` → 直接填 `G_src.WidePhi`；
       - 若全部切片来自同一 `i<TotalWidth>` 源 `Src` → 直接填 `Src`；
       - 若全部切片是 `ConstantInt` → 填折叠后的 `ConstantInt`；
       - 混合边（如某分支确为真部分写）→ 在 `pred->getTerminator()` 前用 `zext + shl + or` 拼装；若混合边中某切片本身是某个 Profitable 组的旧切片 PHI，改用该组宽 PHI 对应的提取值，绝不悬空引用即将删除的旧 PHI。
     - 阶段 3：
       - 将记录的整宽拼接根 `or` 指令直接 `replaceAllUsesWith(G.WidePhi)`；
       - 为仍有剩余使用的旧切片 PHI 在 `G.Block->getFirstInsertionPt()` 处生成按需提取（`trunc` 或 `trunc(lshr)`）并 `replaceAllUsesWith`；
       - 先对所有待删旧切片 PHI `replaceAllUsesWith(PoisonValue::get(...))` 破除旧环，再 `eraseFromParent()`，随后递归清理变为 dead 的原拆分 `lshr`/`trunc` 与原拼接 `zext`/`shl`/`or`。
       - 递增 `summary.PhiGroupsCoalesced`。

### 单元测试规格
1. `tests/native_register_peephole_test.cpp`：
   - **正例 1（菱形 4 片 `i8+i8+i16+i32` 合并）**：两条入边各来自不同 `i64` 值（模拟 `__ctype_toupper_loc` / `__ctype_tolower_loc`）的 4 路切片，合流后 `zext+shl+or` 拼回 `i64` 并 `inttoptr` 解引用；验证合并为 1 个 `i64` PHI、旧 4 片 PHI 消失、`PhiGroupsCoalesced == 1`，且 `recoverPtrToIntChains` 可接续工作。
   - **正例 2（双块循环 SCC `i8+i56` 合并）**：模拟 `fortune` 的 `bb_2c1b` ↔ `bb_2c0d` 互指循环 PHI（入口 `i64` 拆成 `i8+i56`，循环体内拼回 `i64` 做 `add i64 %p, 4` 再拆回 `i8+i56`）；验证两组同时合并为 `i64` PHI，循环内无 `i56` 和移位拼接。
   - **正例 3（混合边：一条边完整 `i64`，另一条边仅改低 8 位保留高 56 位）**：合流后整宽消费；验证合并成功且混合边正确在对应前驱拼装，通过 LLVM verify。
   - **负例 1（独立窄切片不合并）**：同块同寄存器的 `i8@0` 与 `i8@8` 各自独立计算与消费，无整宽源也无整宽拼接；验证 `PhiGroupsCoalesced == 0`，原切片 PHI 保持不变。
   - **负例 2（`>64` 位宽向量不合并）**：`i64@0` + `i64@64`（总宽 128 位）；验证 `PhiGroupsCoalesced == 0`。
2. `tests/native_register_localssa_test.cpp`：
   - **正例（`isX64Low32GprWrite` 不产生 bit 32 边界）**：函数内既有 64 位 `@R14` 跨块循环读写，另一处又有 `notdec.partial_write.i64.i32(@R14, 0, 0)`；验证 `local-register-ssa` 不产生 `i32 + i32` 的 `@R14` 切片 PHI，而是单个 `i64` PHI。

### 工单拆分
- **单工单 `T1`**（范围聚焦、正交独立）：在独占 worktree `$WT`（branch `feat/register-phi-coalescing`）中完成全部 3 部分实现与单测，轻量验收编跑 `native_register_peephole_test`、`native_register_localssa_test`、`native_register_interface_test`，并用 `fortune` x86_64 实测验证 `llvm-as` + `opt -passes=verify` + `--register-read-audit` + 切片 PHI 数量显著下降。

---

## 三、工单执行、审计与验收记录（2026-12-15）

### 1. 执行概况
- **Worktree**：`worktrees/NotDec-bin2llvm2`（分支 `feat/register-phi-coalescing`，基线 `1de5532`）
- **执行者**：`dsh`（`0.2.3-alpha.4`，`/tmp/dsh-phi-coalescing-t1.jsonl`，`exit=0`，`final.reason.kind == "completed"`）
- **改动文件**（全部在白名单内）：
  - `lib/passes/register/FunctionBuilderRanges.cpp`：`planRegisterRanges()` 识别 `isX64Low32GprWrite` 按 `[0, fullWidth)` 处理，不再插入 bit 32 假边界；
  - `lib/passes/register/FunctionBuilderSsa.cpp`：`ensureRangePhi()` 在 `!notdec.register.summary_ssa.phi` 中附带 `BitOffset`（operand 1 为 `i64 ConstantAsMetadata`）；
  - `lib/passes/register/NativeRegisterPhiCoalescing.cpp`（新建，795 行）：实现 `coalesceRegisterSlicePhis()`，支持连续标量位段（16/32/64 位，跳过 `>64` 位向量）、整宽拼接消费识别与同源拆分识别、盈利性 + 对齐组循环 SCC 传播、两阶段改写（重复前驱边缓存、混合边提取防悬空引用）与死指令清理；
  - `lib/passes/register/NativeRegisterPostRewritePeephole.cpp` & `include/notdec-bin2llvm/passes/register/NativeRegisterPostRewritePeephole.h` & `lib/CMakeLists.txt`：接入 `coalesceRegisterSlicePhis()`（位于 `simplifyInsertedValueExtract` 之后、`recoverPtrToIntChains` 之前），新增 `PhiGroupsCoalesced` 统计字段；
  - `tests/native_register_peephole_test.cpp`：新增 5 个单测（3 正例：4 片菱形、双块循环 SCC `i8+i56`、混合边；2 负例：独立窄切片不合并、`>64` 位宽向量不合并），并同步调整 3 个旧窄区间测试改用高 32 位真部分写（offset 32）；
  - `tests/native_register_localssa_test.cpp`：新增 1 个单测（`testLow32PartialWriteDoesNotSplitLoopPhi`）。

### 2. Reviewer 独立复测与审计结论
- **Diff 审计**：全量审阅核心文件 diff 与新建 `NativeRegisterPhiCoalescing.cpp`，白名单外零改动；重复前驱边、循环 SCC、混合边防悬空引用、整宽拼接 `or`/`or disjoint` 树匹配及死指令清理均 sound。
- **目标单测**（独立复跑）：
  - `native_register_peephole_test`：PASS（50/50，exit 0）
  - `native_register_localssa_test`：PASS（27/27，exit 0）
  - `native_register_interface_test`：PASS（74/74，exit 0）
- **真实二进制验证（`fortune` x86_64 & i386）**：
  - `fortune` x86_64：LLVM 22 `llvm-as` + `opt -passes=verify` 退出 0；`--register-read-audit` 为 `reads=0 entry=0 range_entry=0 post_call=0 placeholders=0 unobserved=0`，`notdec.unknown` 计数 `0`；
  - `fortune` x86_64 PHI 对比：`range_summary_ssa` PHI 由 237 降至 88（另新增 67 个合并后的整宽 `coalesced_ssa` PHI），`i56` PHI 降至 `0`；`__ctype_toupper_loc()` 汇合点（`bb_2bfb`）4 片合并为单个 `i64` PHI，循环指针 `RBX`（`bb_2c1b` ↔ `bb_2c0d`）与 `R14` 均还原为干净的单个 `i64` PHI；
  - `fortune` i386：LLVM 22 `llvm-as` + `opt -passes=verify` 退出 0。
- **遗留观察**：`fortune` 中另有 7 组无 `!notdec.register.summary_ssa.phi` metadata 的 `.off*` 切片 PHI（如 `main bb_2c5e` 的 `R13`），不在本次基于 metadata 的合并范围内，后续如需覆盖可另行评估。
