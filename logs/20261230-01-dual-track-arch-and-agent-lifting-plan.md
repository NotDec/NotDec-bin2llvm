# 双轨路线规划：架构重构与 Agent 交互式 Lifting

## 原始 Prompt

> 先回到项目最初的动机：不是单纯把残留寄存器读压到 0，而是让静态确定分析与 Agent 语义交互协同，生成语义正确的 LLVM IR——静态负责确定性机械模式与全程序传播，机器码里已丢失的语义契约由 Agent 通过 --semantic-hints / --external-prototypes 等输入。遇到反复出现的问题，要敢于跳出既有技术路线，反思继续修 bug 是否足够、是否需要更深的架构重构，并明确哪些该交给 Agent 交互、哪些该由静态分析与架构解决；该给 Agent 的不再硬塞进静态启发式。
>
> 请先基于这个动机，简短反思当前静态分析与 Agent 交互的分工边界，以及“架构重构”和“AGENT 交互式 lifting”两条线的划分、依赖和优先级。当前工作区里刚整理的分工边界修改还未提交，先收口（只提交相关文件，避免带入无关的既有改动），并按新分工重新归类 worktrees/messages.md 里现有的待决策项：归属 Agent 的走 Agent 交互闭环，归属静态的并入架构重构，暂缓的继续暂缓。
>
> 然后不要停留在分析：按这个路线继续推进这两条线，选最有价值的小切口开始，按独立 worktree、独立复审、线性合流；改动与验证尽量并行，需要语义护栏时单独跑全量 clang22 428 sem-equiv。构建默认 -j2、显式最多 -j4、同时最多 2 个 build；重任务用 /sn640/run-heavy.sh。Reviewer 只规划/复审/验收，具体执行交 dsh。文档只用现行架构口径，不用“第几代”编号，不提及已放弃设计。不要中途停下问是否继续，完成或被真正阻塞时汇总。

---

## 1. 分工反思与双轨划分、依赖与优先级

### 1.1 静态分析与 Agent 交互边界反思

- **继续靠静态启发式压残留读已经进入边际递减且有语义回退风险的区间**：`bench2-large` 剩余 652 条读里，有很大一部分是机器码本身已丢失的契约（`av_log` / `vim` 内部变参的精确栈实参字节数 `D`、`av_tx_init` / `av_expr_parse` / `av_malloc` 等第三方库原型、歧义间接回调签名、导出根函数 `void` vs 标量返回、手写 SIMD 汇编非 ABI 契约）。继续在静态 pass 中堆叠黑名单或对齐 `push` 启发式，不仅收益受限于特判覆盖面，还可能静默删掉真实实参或破坏 `sem-equiv`。
- **反过来，真正的静态结构性缺陷绝不能甩给 Agent**：例如本轮通过 `vim::FUN_2954b0` 深入追查发现，`EhFrameFdeTailSplitAnalyzer` 误将 `.text.unlikely` 冷块 `FUN_4db66`（拥有 15 块、20 条出边，且与 `FUN_2954b0` 双向互跳）锁成独立 `gtirb-ehframe-tail-split` 函数，造成 `vim` 515 处 / `libavcodec` 47 处 / `php-ffi` 42 处 / `libavfilter` 15 处本属同一函数的跳转退化为伪外部调用 `@notdec_native_*`。这类缺陷直接破坏函数语义，必须通过静态架构/边界恢复治本。
- **底座去重同时服务两条线**：例如 `findCallsiteHint` 在 `NativeStackPadSlot` / `NativeLocalRegisterSSA` / `NativeRegisterDemandAnalysis` / `RegisterInterfaceCleanup` 被四重复制、`warnUnmatchedCallsiteHints` 三重复制，且全都不支持 `func_occurrence` 锚定；`peelLosslessBitReassembly` 与帧偏移/逃逸分析在 `stack/` 与 `register/` 多处重复实现，既增加维护漂移，也阻碍 Agent hints 跨 stage 稳定命中。

### 1.2 两条线的划分、依赖与优先级

1. **线 A — 架构重构（静态确定性底座与编译器机械模式）**
   - **职责**：函数边界完整恢复（`.cold` 分离块折叠）、底层共享分析底座去重（统一 callsite hint 匹配、帧偏移/逃逸/重叠/无损位重组）、跨函数确定性数据流传播与不确定性局部阻断。
   - **优先级**：P0 先修破坏语义正确性与引发跨函数雪崩的结构性缺陷（**Cut 1A：`.cold` 分离块边界恢复**），再分步收敛底层分析底座重复实现。
2. **线 B — Agent 交互式 Lifting（根因分诊、稳定锚定、Bench 闭环）**
   - **职责**：把 `RegisterReadProvenance` 从“平铺调用点列表”升级为“面向 Agent 的根因簇分诊”（符号级 `external_prototype` 聚合 + 按 `reads` 降序排序），补齐跨 stage 免疫块名漂移的 `func_occurrence` 稳定锚定，扩展 Bench 侧 `run_agent_override.py` / `agent_evidence.py` / `verify_agent_hints.py` 支持 `bench2-large` 并在真实样本上验证端到端协同闭环。
   - **优先级与依赖关系**：
     - 线 B 的工具侧基础设施（**Cut 2A**）与线 A 的 `.cold` 边界恢复（**Cut 1A**）**文件零交集、完全正交**，并行推进；
     - 线 B 的端到端 Bench 闭环（**Cut 2B**）依赖 Cut 2A（`func_occurrence` + `external_prototype` 聚合）落地，并在实跑大二进制时受益于线 A 的确定性传播与 `.cold` 边界恢复（避免 Agent 去给伪 `@notdec_native_*` 冷块 stub 写无效 hints）。

---

## 2. `worktrees/messages.md` 既有待决策项重新归类

| 原提案 | 归属判定 | 处理动作 |
|---|---|---|
| 提案 1：未知 `D` 变参调用点（`av_log`、`vim::FUN_53561`/`FUN_53698`）顶槽 clobber 对齐 `push` | **归属 Agent 交互闭环** | 否决方案 B 静态启发式；走 `--semantic-hints` + `func_occurrence` 稳定锚定 + `bench2-large` Agent 闭环 |
| 提案 2：`void` 函数 `RAX` 透传级联与死 ABI 单标量返回口径 | **根函数契约归 Agent；静态软拦截继续暂缓** | 维持 DRFE 不裁单标量 ABI 返回；导出根函数 `void` 契约走 `functions[]` hints；Phase 2 `RAX` 软拦截暂缓观测 |
| 提案 3：手写 SIMD 汇编非 ABI 向量返回契约（`libavcodec::FUN_9ebdf7` `ZMM2..5`） | **归属 Agent 交互闭环** | 走 `functions[]` hints，暂不扩展静态 Tier 2 向量返回启发式 |
| 提案 4a：`.cold` 分离块函数边界恢复（`vim::FUN_2954b0` / `FUN_4db66` 等 515+ 处伪 stub） | **归属静态分析与架构重构** | 并入线 A **Cut 1A** 立即推进 |
| 提案 4b：整数版跨间隙局部帧溢出阻断（`libavfilter::FUN_768850`） | **归属 Agent 交互闭环** | 不再向证据推断叠加新的非实参黑名单规则；有歧义间接调用走 `callsites[].params/returns` |
| 提案 4c：非 libc 第三方库固定外部原型（`av_tx_init`、`av_expr_parse`、`av_malloc` 等） | **归属 Agent 交互闭环** | 配合 Cut 2A 符号级 `external_prototype` 聚合走 `--external-prototypes` / `--semantic-hints` |

---

## 3. 本轮并行切口规划

### Cut 1A（线 A — 架构重构）：`.cold` 分离块函数边界恢复（分支 `fix-cold-fde-boundary-recovery`）

- **实证根因**：
  1. `vim` 中 `0x2954b0..0x29617d`（`FUN_2954b0`）与 `0x4db66..0x4dc3b`（`FUN_4db66`）在 `.eh_frame` 中为紧邻的两个 FDE（热体 + `.text.unlikely` 冷块）。
  2. `FUN_2954b0` 通过 9 条无条件跳转块指向 `0x4db66` 入口，同时通过条件分支直接跳入 `FUN_4db66` 的非入口内部块（`0x4db9e`、`0x4dbd8`、`0x4dbfd`）；`FUN_4db66` 内部块又通过无条件跳转直接跳回 `FUN_2954b0` 的非入口内部块（`0x295dbd`、`0x295dc9`）。
  3. `lib/discovery/NativeGtirbFacts.cpp` 的 `splitGtirbFunctionsAtEhFrameFdes`（Phase 2，行 296–404；及 Phase 1 合并剥离，行 155–275）仅检查进入 `T.Entry` 的入边（来自单一 owner 的无局部后继块），未检查 `O` 与 `T` 之间是否存在**反向跳回 owner 非入口内部地址**或**owner 跳入 target 非入口内部地址**的 `Flow` xref，导致 `FUN_4db66` 被误标为 `gtirb-ehframe-tail-split`。
  4. `lib/discovery/NativeX86Facts.cpp` 的 `foldEhFrameOnlyBranchTargets`（行 331–468）因 `Source != "gtirb-ddisasm"` 放弃折叠，且只按 `state.functionAt(target)` 查精确入口、未处理 `owner` 仅跳入或同时跳入冷块内部地址的情形。
- **修改规格**：
  1. `lib/discovery/NativeGtirbFacts.cpp`：
     - Phase 2（independent confirmation）：在确认 `originalTarget` 为 `kEhFrameTailSplitSource` 前，扫描 `state.xrefs()`（或按 `originalOwner` / `originalTarget` 地址范围检查）拒绝任何存在以下任一情形的候选：
       - `originalTarget` 内部任意块存在 `Flow` xref 指向 `originalOwner` 的**非入口**内部地址（`xref.To != originalOwner.Entry && state.functionContaining(xref.To) == originalOwner`）；
       - `originalOwner` 内部任意块存在 `Flow` xref 指向 `originalTarget` 的**非入口**内部地址（`xref.To != originalTarget.Entry && state.functionContaining(xref.To) == originalTarget`）；
       - 任何进入 `originalTarget` **非入口**地址的 `Flow` xref 存在（冷块被外部以非入口方式跳入，必为同一函数的冷分片而非独立函数）。
     - Phase 1（merged peel）：在剥离候选 FDE 区间 `I` 前增加对称护栏——若待剥离块集合与 `remainingBlocks` 之间存在任何跳向对方非入口块（`block.Start != entry`）的块后继或 `Flow` xref，则该候选区间属于同一函数的冷分片，不剥离。
     - 严格保持 `O2/dir`（`filemodestring`）与 `Os/cat`（`quotearg_style`）这类仅在入口处单向无条件尾跳、无任何双向/非入口内部流边的独立跨 FDE 尾调用函数被正确确认。
  2. `lib/discovery/NativeX86Facts.cpp`：
     - 在 `foldEhFrameOnlyBranchTargets` 中：
       - 对 `DirectFlowTargets`/`TailFlowTargets` 和 `state.xrefs()` 的 `Flow` 边，除检查 `target` 精确入口外，若 `const NativeFunction *targetFn = state.functionContaining(target)` 存在且 `targetFn->Entry != ownerEntry` 且 `target != targetFn->Entry`，同样以 `targetFn->Entry` 调用可折叠判定；
       - 在 `isFoldableEhFrameBranchTarget(state, ownerEntry, targetEntry)` 中，检查指向 `targetFunction` **任意块地址**（不仅 `targetEntry`）的 `Call` xref（有任意 `Call` 则拒绝）和 `Flow` xref（所有非自环外部 `Flow` xref 必须来自同一 `ownerEntry`）；对于 `targetFunction->Source == "gtirb-ddisasm"` 且含 `eh-frame` seed、无 `Call` xref、且存在与 `ownerEntry` 双向跳回非入口块或从 `ownerEntry` 跳入 `targetFunction` 非入口块的情形，明确允许折叠；
       - 在 `restoreFoldedEhFrameFlowTargets` 中，补齐指向 `foldedFunction` 所有已折叠块（不仅 `foldedEntry`）的 `Flow` xref 后继恢复，确保热块→冷块内部与冷块→热块内部的所有 `TailFlowTargets` 均还原为 `DirectFlowTargets` 与 CFG 后继边。
  3. `tests/native_analysis_facts_test.cpp`：新增正/负例单测覆盖上述 4 类场景（冷块双向跳回 owner 内部、owner 条件/无条件跳入冷块非入口内部、合并块冷分片不误剥离、真跨 FDE 单向尾调用函数仍保持独立）。
- **允许修改白名单**：`lib/discovery/NativeGtirbFacts.cpp`、`lib/discovery/NativeX86Facts.cpp`、`tests/native_analysis_facts_test.cpp`。

### Cut 2A（线 B — Agent 交互式 Lifting）：统一 Callsite Hint 稳定锚定（`func_occurrence`）与 `RegisterReadProvenance` 根因聚合（分支 `feat-agent-hint-anchoring-and-provenance`）

- **实证根因**：
  1. `findCallsiteHint` 在 `NativeStackPadSlot.cpp` / `NativeLocalRegisterSSA.cpp` / `NativeRegisterDemandAnalysis.cpp` / `RegisterInterfaceCleanup.cpp` 存在四份重复实现，`warnUnmatchedCallsiteHints` 存在三份重复实现，且 `NativeCallsiteHint` 不支持 `func_occurrence` 字段——跨 stage 基本块重命名/合并时，凡 caller 含 >=2 个同 callee 调用点（如 `libavformat::FUN_100090` 35 处 `av_log`）即触发 `warning: unmatched callsite semantic hint`。
  2. `RegisterReadProvenance.cpp` 将所有未知非 libc 外部符号（`av_malloc`、`av_tx_init`、`av_expr_parse` 等）一律误标为 `variadic_callsite` 并按字母序平铺输出，缺少符号级 `external_prototype` 聚合与按 `reads` 降序的根因优先级排序。
- **修改规格**：
  1. `include/notdec-bin2llvm/abi/NativeExternalPrototype.h`：`NativeCallsiteHint` 增加 `std::optional<unsigned> FuncOccurrence;`。
  2. `include/notdec-bin2llvm/core/NativePipelineSpec.h` & `lib/core/NativePipelineSpec.cpp`：
     - `parseCallsiteHint` 与 `callsiteHintToJson` 完整支持可选 `"func_occurrence"`（非负整数）；
     - 新增共享匹配与未匹配告警接口：
       - `const NativeCallsiteHint *findNativeCallsiteHint(const llvm::CallBase &call, llvm::ArrayRef<NativeCallsiteHint> hints);`
       - `void warnUnmatchedNativeCallsiteHints(llvm::Module &module, llvm::ArrayRef<NativeCallsiteHint> hints, llvm::function_ref<bool(const NativeCallsiteHint &)> isRelevant);`
     - 匹配优先级（严格确定性）：
       1. `hint.Block` 非空且块存在：按 `(caller, block, callee/indirect, block_occurrence == hint.Occurrence)` 精确匹配；
       2. 否则若 `hint.FuncOccurrence.has_value()`：按全函数同 `(caller, callee/indirect)` 身份的 0-based 出现序号（与 `RegisterReadProvenance` 计算口径严格一致：按函数块序+指令序计同 `callee` 或同非 inline-asm 间接调用）精确匹配；
       3. 否则若 `hint.Block.empty()`：沿用既有以 `hint.Occurrence` 作为全函数 0-based 序号匹配；
       4. 否则（`hint.Block` 非空但块不存在、未填 `func_occurrence`、`hint.Occurrence == 0`）：沿用既有 caller 内唯一同身份调用点回退。
     - 告警文本保持既有前缀 `warning: unmatched callsite semantic hint: caller=... callee=... block=... occurrence=...`（若存在 `FuncOccurrence`，在行尾追加 ` func_occurrence=<k>`，保持 `verify_agent_hints.py` / `run_agent_override.py` 完全兼容）。
  3. 替换 `lib/passes/stack/NativeStackPadSlot.cpp`、`lib/passes/register/NativeLocalRegisterSSA.cpp`、`lib/passes/register/NativeRegisterDemandAnalysis.cpp`、`lib/passes/register/RegisterInterfaceCleanup.cpp` 四处重复实现为调用统一接口（零功能回退）。
  4. `lib/passes/register/RegisterReadProvenance.cpp`：
     - 在 `semantic override hints:` 中：
       - 首先输出**未知外部符号聚合行**（仅针对声明态外部符号、`!name.starts_with("notdec.") && !name.starts_with("llvm.")`、且不在 `defaultNativeExternalPrototypes()` 中的符号）：
         `    external_prototype callee=<sym> callsites=<K> reads=<N> causal=<arg_flow|store_before_call>`
         其中 `reads` 为该符号关联的**去重残留读数**（同一条读到达同一符号的两个调用点只计 1 次！），按 `reads` 降序、`callsites` 降序、`callee` 字典序排列；
       - 随后输出既有 `variadic_callsite` / `indirect_callsite` 调用点行（按 `reads` 降序，同 `reads` 按原 `HintKey` 字典序稳定排列，保持既有单测与脚本解析 100% 兼容）。
  5. `tests/native_pipeline_config_test.cpp`、`tests/native_register_read_provenance_test.cpp`、`tests/native_stack_pad_slot_test.cpp`：新增 `func_occurrence` 解析/打印往返、跨块名漂移多调用点精确匹配正/负例、`external_prototype` 符号去重聚合与 `reads` 降序排序单测。
- **允许修改白名单**：`include/notdec-bin2llvm/abi/NativeExternalPrototype.h`、`include/notdec-bin2llvm/core/NativePipelineSpec.h`、`lib/core/NativePipelineSpec.cpp`、`lib/passes/stack/NativeStackPadSlot.cpp`、`lib/passes/register/NativeLocalRegisterSSA.cpp`、`lib/passes/register/NativeRegisterDemandAnalysis.cpp`、`lib/passes/register/RegisterInterfaceCleanup.cpp`、`lib/passes/register/RegisterReadProvenance.cpp`、`tests/native_pipeline_config_test.cpp`、`tests/native_register_read_provenance_test.cpp`、`tests/native_stack_pad_slot_test.cpp`。

### Cut 2B（线 B — Bench 侧 Agent 工作流升级与 `bench2-large` 实测闭环，紧随 Cut 2A）

- 升级 `/sn640/NotDec-bin2llvm-Bench/scripts/{run_agent_override.py,agent_evidence.py,verify_agent_hints.py}` 支持 `--suite bench2-large`、`external_prototype` 符号级证据生成与 `func_occurrence` 自动填入，并在 `bench2-large` 代表样本（如 `ffmpeg-libavformat` / `ffmpeg-libavfilter` / `tmux`）上实跑端到端 Agent 交互式 lifting 验证。

---

## 4. 执行与验收记录（2026-12-30）

全部改动均遵循“独立 worktree → `dsh` 执行 → Reviewer 二次审计与独立复测 → 独立只读 `dsh` 复审（收口至 0 Blocker / 0 Major）→ `worktrees/MERGE-LOCK` 线性快进合流 → 释放 worktree”闭环，主工作区保持干净（仅留既有未提交的 `Prompts.md` 与 `oom`）。

### 4.1 边界收口与待决策项重分类

- **`db0bdf7`** (`docs: formalize static analysis vs agent semantic override boundary`)：单独提交 `AGENTS.md` 中的静态分析与 Agent 语义交互硬性分工边界。
- **`55d9c3a`** (`docs(logs): plan dual-track architecture refactoring and agent interactive lifting`)：建档双轨路线规划，并将 `worktrees/messages.md` 原 4 项提案按新分工重分类归档（提案 1/3/4b/4c 归属 Agent 交互闭环，提案 4a 并入线 A 架构重构 Cut 1A，提案 2 静态软拦截继续暂缓）。

### 4.2 线 B（Agent 交互式 Lifting）— Cut 2A + Cut 2B + 端到端实测闭环

1. **工具侧基础设施（`650e64c` + `3f209e8`）**：
   - 文件：`include/notdec-bin2llvm/abi/NativeExternalPrototype.h`、`include/notdec-bin2llvm/core/NativePipelineSpec.h`、`lib/core/NativePipelineSpec.cpp`、`lib/passes/stack/NativeStackPadSlot.cpp`、`lib/passes/register/{NativeLocalRegisterSSA,NativeRegisterDemandAnalysis,RegisterInterfaceCleanup,RegisterReadProvenance}.cpp`、`lib/passes/register/{RegisterDemandInternal,RegisterInterfaceRewriteInternal}.h`、3 个单测文件与 `docs/skills/notdec-semantic-override/SKILL.md`（13 个代码/测试文件 `+843/-604`，净消除 4 处 `findCallsiteHint` / 3 处 `warnUnmatchedCallsiteHints` 重复实现）。
   - 核心能力：`NativeCallsiteHint` 新增 `func_occurrence` 跨 stage 稳定锚定（`readUnsigned`/`readOptionalUnsigned` 校验 `<= UINT_MAX`；当 `block` 与 `func_occurrence` 冲突时优先 `func_occurrence` 防止同名块复用错配）；`RegisterReadProvenance` 新增符号级去重 `external_prototype` 根因聚合与按 `reads` 降序排序，并经独立只读复审收口 Major #1——统一排除 lifter 内部伪声明 `notdec.`/`llvm.`/`notdec_native_`/`notdec_pcode_`。
   - 验收：6 个受影响单测二进制（`native_pipeline_config_test`、`native_register_read_provenance_test`、`native_stack_pad_slot_test`、`native_register_localssa_test`、`native_register_demand_test`、`native_register_interface_test`）6/6 独立复跑通过。

2. **Bench 侧脚本升级（非 git 目录 `/sn640/NotDec-bin2llvm-Bench/scripts/`）**：
   - 修改文件：`run_agent_override.py`（1008 → 1145 行）、`agent_evidence.py`（900 → 1152 行）、`verify_agent_hints.py`（274 → 288 行）；经 `py_compile` 与实测抽检通过。
   - 核心能力：新增 `--suite {auto,coreutils,bench2-large}` 与 `--reuse-snapshot`；`agent_evidence.py` 解析并优先展示 `external_prototype` 根因簇、提示 `func_occurrence` 稳定锚定，对大二进制（>2 MiB）改用 `llvm-extract` 按需抽取 hinted callers + `readelf -S` 直接读取 ELF `.rodata` + 窗口化 `objdump`（`tmux` 约 1.0s、`ffmpeg-libavformat` 约 1.7s 完成证据包生成）；`verify_agent_hints.py` 改为流式扫描大 IR。

3. **`bench2-large/ffmpeg-libavformat` 端到端 Agent 交互式 lifting 实跑验收**：
   - 命令：`HEAVY_MEMORY_MAX=10G HEAVY_MEMORY_HIGH=8G /sn640/run-heavy.sh python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_agent_override.py --run-id latest-bench2large --suite bench2-large --cases ffmpeg-libavformat --reuse-snapshot --jobs 1`
   - 产物：`/sn640/NotDec-bin2llvm-Bench/runs/latest-bench2large/cases/bench2-large/ffmpeg-libavformat/agent/{semantic-hints.json,status.json,audit.txt,out.ll,rerun.log}`
   - 实测结果：**`baseline_reads = 89 → agent_reads = 43`（`-46` / `-51.7%`）**、**`verify_ok = true`**（LLVM 22 `llvm-as` + `opt -passes=verify` + `metrics.json` 全过）、**`unmatched_hints = 0`**、`dsh_reason = completed`（11 条 `external_prototypes` + 5 条含 `func_occurrence` 的 `callsites[]` + 2 条 `functions[]`；`R8`/`R9`/`RAX`/`RCX`/`RDX`/`RSI`/`indirect`/`av_malloc`/`amqp_*` 全部清零）。
   - **反向暴露的高价值静态线索（供下轮线 A 推进）**：即使 Agent 已在 `FUN_100090` `bb_1031df`（`func_occurrence=34`）准确给出 `av_log` 的 `stack_arg_bytes=8`，其 17 条 `R10` 读仍未消除，原因在于调用后对齐补位槽被 `pop` 到后续再被覆盖/消费链未识别为可安全清理的补位（`NativeStackPadSlot` 活跃 `pop` 补位处理限制）。

### 4.3 线 A（架构重构）— Cut 1A（`.cold` 分离块函数边界恢复）

- **提交**：**`3030aa4`** (`fix(discovery): keep cold FDE fragments with cross-block/return flow folded in owner`)
- **文件**：`lib/discovery/NativeGtirbFacts.cpp`、`lib/discovery/NativeX86Facts.cpp`、`tests/native_analysis_facts_test.cpp`（3 文件 `+1718/-95`）。
- **两轮独立只读复审收口**：首轮复审精准捕获 1 个 Blocker（`importGtirb` 原先在 `importCfgEdges` 之前先调用第一次 split，导致 Phase 1 守卫在真实 GTIRB 导入时序空跑）与 4 个 Major（`A<B<C` 链式折叠顺序依赖、重叠块 `regionContaining` 漏判、条件跳入入口/冷块跳回 owner 入口未守卫、fallback `TailFlowTargets` 绕过校验）及值拷贝替代原始 `const NativeXref *` 指针；全部收口后二轮只读复审结论 **0 Blocker / 0 Major**。
- **验收结果**：
  1. `native_analysis_facts_test` 100% 通过；`O2/dir`（`0xf600`/`0xf780`）真跨 FDE 尾调用保持独立。
  2. **`vim` 全量端到端重 lift（`/tmp/notdec-native-llvm-3030aa4`）**：
     - **`declare @notdec_native_*`：`515 → 0`**（100% 清零，175 个误切 `.cold` 分片全部准确折回所属热函数，`FUN_2954b0` 完整吸收 `0x4db66..0x4dc3b` 全部 15 块及双向边）；
     - **残留寄存器读：`109 → 48`（`-61` / `-56.0%`）**，其中 **`RDX`：`62 → 0`**、`control`：`51 → 2`、`external`：`50 → 1`、`unknown = 0`、LLVM 22 `llvm-as` + `opt -passes=verify` 通过。
  3. **`php-ffi` 全量端到端重 lift**：**`declare @notdec_native_*`：`42 → 0`**（100% 清零）、`reads = 3`、Verify OK。

### 4.4 全量 `clang22` 428 语义护栏与 `alive2_cache` 性能缺陷修复

1. **全量 `clang22` 428 验收（`20261230-3030aa4-clang22-all428-lift`）**：
   - 使用 `/tmp/notdec-native-llvm-3030aa4` 跑完全部 428/428 `clang22` coreutils 完整 lift + LLVM 22 verify + audit（耗时 3m42s）：**`428/428 Verify OK`**、**`unknown = 0`**、**`audit_reads = 291`**。
   - 逐 case 对全部 428 份 `out.ll` 与已过全量 Alive2 验证的 `20261229-8ac1e98-clang22-all428-sem-equiv` 基线做 SHA-256 比对：**`changed_cases = 0 / 428`（428/428 字节完全一致）**，数学等价锁定全部 28,226 函数 **`EQ = 10,745`、`0` 例 `EQ → NEQ` 回归**。
2. **`alive2_cache` 缓存命中率 0% 缺陷根因修复（`23f5fd5`）**：
   - 排查发现 `lifted_canonical.ll` / `gt_canonical.ll` 首行含随机临时路径 `; ModuleID = '/tmp/tmp<rand>_*.ll'`，导致 `verify_alive2.py::pair_cache_key` 跨运行 0% 命中。
   - `23f5fd5`（经独立只读复审收口 1 个 Major：仅剥离文件首行 `; ModuleID = ` 头而不扫全文，避免误删跨行字符串/内联汇编中的语义字节；同步升级 `schema_version = 2` 并显式校验；`sem_equiv_verify_alive2_test.py` 22/22 通过）彻底修复该问题，为后续全量 `clang22` 428 增量 `sem-equiv` 提供真正的内容寻址缓存加速。

### 4.5 后续推进建议（下轮高价值切口）

- **线 A（架构重构）下轮切口**：
  1. 排查 `ffmpeg-libavformat::FUN_100090` 在已给精确 `stack_arg_bytes=8` 情况下 `NativeStackPadSlot` 仍保留 17 条 `R10` 读的根因（补齐精确 `D` 已知场景下的补位 `pop` 识别，消除 Agent 标定后静态传播断层）；
  2. 抽取 `lib/passes/stack/` 与 `lib/passes/register/` 共享的无损位重组 / 帧偏移与逃逸分析公共底座，收敛重复实现；
  3. 结合 `3030aa4` 重刷 `bench2-large` 18 件快照基线（消除 `vim` 515、`libavcodec` 47、`php-ffi` 42、`libavfilter` 15 处冷块伪 stub）。
- **线 B（Agent 交互式 Lifting）下轮切口**：
  1. 在 `3030aa4` 新基线上对 `ffmpeg-libavfilter`、`vim`（仅剩 48 读，主要为内部变参 `FUN_53698`/`FUN_53561` 与导出 `RAX`）、`tmux` 跑端到端 Agent 闭环；
  2. 补齐 `semantic-hints` 静态冲突检测与多文件/库级可复用第三方原型包（如 `ffmpeg-prototypes.json`），让跨二进制（`libavcodec`/`libavformat`/`libavfilter`）共享一次 Agent 标定成果。

