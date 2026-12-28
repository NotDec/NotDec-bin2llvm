# 2026-12-28 第 7 代收口、基线补齐、wt2 合流与架构去臃肿规划日志

## 原始 Prompt

> 上一轮“第 7 代寄存器静态分析两阶段重构”已合流 main（cc15ca1..7f67405，15 个提交，7f67405 为文档收尾）。这一轮先对上一轮做独立复盘审计，再继续推进；不要只沿用上一轮的总结。
>
> 按推荐方案继续，4 个问题答复如下：
> 1. 同意。立即派 dsh 修 AArch64 25→57、gcc13 unobserved 0→119 + NativeDeadInterfaceElimination 的 !notdec.register.returns 元数据 bug；同步实测 ffmpeg-libavcodec / ffmpeg-libavfilter / hexx64（并补齐 bench2-large 其余未跑大件、fortune i386）；修完跑当前 main 的全量 clang22 428 sem-equiv，确认 0 回归，并更新 runs/latest 与 PROGRESS.md（当前仍指 fa11fa5）。
> 2. 批准推进 §6.4 wt2（NativeStackPadSlot ExactStackReadSet）：rebase 到最新 main，严格单测 + 独立复审 + gcc13 与 clang22 sem-equiv 验证，确认 0 语义回归后合流。
> 3. 同意 §6.2/§6.3 先看 ffmpeg 实测再决定去留；§6.3 若仍需入口侧阻断，按你说的改在 Phase 2 做（只读 DemandAnalysis 阻止进入 EntryDemanded），不要用 Phase 1 把 entry 改回 partial_read 的方式。
> 4. 阶段 A 钉死全量语义基线后，优先做架构去臃肿（rich summary 对象化、删两套 300 行回溯器、拆 8,200 行大文件、退役 legacy 11k 行）；bench2-large / sem-equiv 的剩余问题不要停，继续在后台/后续轮推进。
>
> 另外：
> - 上一轮遗留的 python 剩余 RSI=832（PyObject_IsTrue/Size 等三层 type-slot 间接调用）和递归/组合爆炸路径的 timeout/收敛保护，一并纳入处理。
> - 架构改进得差不多了，最后更新 Arch2.md：按新架构重写，不再用“第几代”这种编号；旧的第几代里已放弃的架构设计直接删掉、不要提及。
> - 后续每轮在推进修复的同时都带上对架构设计的反思，不要只修表象。
> - 需要决策的项写 worktrees/messages.md 并给推荐方案；简单问题按流程修复合流。不要中途停下问是否继续，完成或被真正阻塞时给出收尾汇总。Reviewer 只规划/复审/验收，具体执行交 dsh；构建默认 -j2、显式最多 -j4、同时最多 2 个 build。

---

## 0. 总体计划

### 阶段 A：回归止血 + `wt2` 合流 + 真实基线补齐 + 全量 428 `sem-equiv`
1. **A1（AArch64 `25 → 57` 回归修复）**：定位 `O1/stty:FUN_3fb8`、`O1/sleep` 等 callee-saved 逃逸帧保存恢复在局部 SSA 效应摘要中的漏证根因并交 `dsh` 修复（兼顾反思：是否应该在单一架构层处理帧保存恢复）。
2. **A2（`gcc13` `unobserved 0 → 119` + DRFE `!notdec.register.returns` 元数据同步修复）**：定位 `O2/df:FUN_c250`（105 条 `RDX.clobber_read`）与 `dd` 的根因，修复 `NativeDeadInterfaceElimination.cpp` 裁剪 struct 返回字段时同步更新 `!notdec.register.returns` 及空 struct 裁 `void` 边界，并更正文档中的失实数字。
3. **A3（§6.4 `wt2` `NativeStackPadSlot ExactStackReadSet`）**：将 `wt2` rebase 到 `main`，独立只读审计 + 单测 + `gcc13` 与 `clang22 sem-equiv` 验证（0 回归）后线性快进合流，释放 `wt2`。
4. **A4（基线摸底：`bench2-large` 全量 18 件 + `hexx64` + `fortune i386`）**：拿到当前 `main`（及修复合流后）全部大件与 `ffmpeg-libavcodec` / `ffmpeg-libavfilter` / `python` 的真实读数与耗时，据此决策 §6.2 / §6.3（`wt3` / `wt4`）以及 `python` `RSI=832` 三层 type-slot 间接调用。
5. **A5（全量静态 + `clang22` 428 `sem-equiv` 钉死并刷新 `runs/latest` 与 `PROGRESS.md`）**：在阶段 A 全部修复合流后，跑全量 `gcc13` 428、`gcc13-aarch64` 106、`msvc2022-x64` 165、`clang22` 428 `sem-equiv`，确认 0 新增语义回归并刷新 `runs/latest`、`runs/latest-clang22` 与 `PROGRESS.md`。

### 阶段 B：架构去臃肿 + `python RSI=832` / 组合爆炸保护 + `Arch2.md` 重写
1. **B1（`python` 三层 type-slot 间接调用 & §6.2/§6.3 精确处理 + 递归/组合爆炸收敛保护）**：基于阶段 A 实测数据，在局部 SSA 边界节点上支持有界多级 type-slot/vtable 派发识别（`PyObject_IsTrue`/`Size` 等），如有需要则在 Phase 2 做只读入口阻断，并在反向求值/回溯路径补充确定性深度/访问预算与收敛保护。
2. **B2（Rich Summary 对象化 + 删除两套 300 行回溯器 + 双位格 `(soft, hard)` 清理）**：让局部 SSA 效应摘要产出精确的本地定值 / 浮点定值掩码（不再只靠粗糙 3-bit 文本 metadata 交接），整体删除 `DemandAnalysis` 里两套 300 行临时递归回溯器，并消除 `CurrentPropagationHard` 全局状态。
3. **B3（大文件拆分 & 重复代码清理 & 退役 legacy 11k 行）**：拆分 `NativeRegisterDemandAnalysis.cpp`（8,203 行）与 `NativeRegisterInterfaceRewrite.cpp`（6,401 行），去重 `NativeLocalRegisterSSA.cpp`，并评估/执行退役旧单体 `NativeRegisterElimination` / `RegisterSummary*` / `InterfacePruning`。
4. **B4（`Arch2.md` 按新架构彻底重写）**：去掉“第几代”历史编号与已放弃方案，简洁精确地记录现行架构与实测基线。

---

## 1. 根因溯源与实施记录

### 1.1 A1（AArch64 `25 → 57`）与 A2（`gcc13` `unobserved 0 → 119`）同源根因定位

对比 `NOTDEC_LEGACY_SUMMARY=1` 与默认 Gen-7 路径在 `gcc13-aarch64/O1/stty`（`FUN_3fb8`）、`O1/sleep`（`main`）及 `gcc13/O2/dd`（`FUN_6040`/`FUN_b4b0`）、`O2/df`（`FUN_c250`/`FUN_ee00`）上的 `002-local-register-ssa-after.ll`，证实两者竟是**同一个单点根因**：

- **精确根因**：旧路径在 `FunctionBuilder` 之前跑 `NativeRegisterSummary` 时，会提前给无可达 `ReturnInst` 的内部 `noreturn` 函数挂上 `llvm::Attribute::NoReturn`（`RegisterSummarySignature.cpp:389`），从而让后续建 SSA 与局部化简截断这些内部 `noreturn` 调用的后继为 `unreachable`。Gen-7 移除前置 `NativeRegisterSummary` 后，仅在 `NativeLocalRegisterSSA` 最开头跑了单遍 `truncateKnownNoReturnCalls`（只截断外部已知 `noreturn`），而 `NativeLocalSsaEffectSummary` 直到 Phase 1 **最末尾**（`NativeLocalSsaEffectSummary.cpp:2223`）才贴 `Attribute::NoReturn`，此时 `FunctionBuilder` 和 `SimplifyCFG` 早已跑完！
- **具体受害链**：
  1. `gcc13-aarch64/O1/stty:FUN_3fb8`：`bb_4770` 调用内部 `noreturn` 函数 `FUN_3564`（`usage(1) -> exit`）后未截断，反而 `br label %common.ret` 把未恢复的 `x23..x28 = 190896` 带入 `notdec.reg.exit`，使 `FUN_3fb8` 的 `preserves` 从 12 个归零，导致序言 6 条 callee-saved 保存无法豁免（全套 AArch64 `25 → 57` 退化的根源）；
  2. `gcc13/O2/dd`：调用内部 `noreturn` `FUN_c500` 后 `br label %common.ret`，死路径将 `FUN_6040` / `FUN_b4b0` 的 `RAX` 拖入出口，拉出假 `i64` 返回槽（`dd` 4 档共 13 条 `unobserved`）；
  3. `gcc13/O2/df`：调用内部 `noreturn` `FUN_7510` 后未截断，死路径拉出 `FUN_ee00`（内部 vararg）和 `FUN_c250` 的假 `RDX` 返回槽，引爆 `FUN_c250` 105 条 `RDX.clobber_read` + `FUN_ee00` 1 条 `unobserved`（共 106 条）。
- **架构反思**：内部 `noreturn` 传递截断本质是纯 CFG 结构规范化，绝不应依赖任何 summary pass 的附带属性副作用。应直接将“外部已知 `noreturn` + 内部无可达 `ReturnInst` 传递闭包”收敛为 `NativeLocalRegisterSSA` 开头的不动点规范化步骤（工单 `wt1: fix-internal-noreturn-trunc`）。

### 1.2 DRFE 元数据同步缺陷定位

检查 `lib/passes/register/NativeDeadInterfaceElimination.cpp:180-185` 发现：
- 裁剪多返回 `StructType` 为更少字段（3→2 或 2→1）时，未按 `keptReturnFields` 同步过滤重排 `!notdec.register.returns` 索引；
- 裁剪死形参时，未按 `keptParams` 同步过滤重排 `!notdec.register.params` 索引。
已派工单 `wt5: fix-drfe-metadata-sync` 统一按 `RegisterSignatureRewrite.cpp:62-108` 的 5-tuple 格式过滤重排两个元数据。

### 1.3 `fortune-i386` 基线摸底（`7f67405`）
- `fortune-i386`：LLVM 22 `llvm-as` + `opt -passes=verify` OK，`unknown=0`，`reads=26`（`EBX=21, EDI=1, ESP=4`，`unobserved=0`）。

### 1.4 `bench2-large` 16 件摸底（`7f67405`）与 `python` `RSI=775` 根因初探
- `20261228-v7-main-bench2large-16`：16/16 LLVM 22 verify OK，墙钟 7m27s，总 reads `2,673`（4 件 0-read：`fortune`/`php-calendar`/`php-sockets`/`wrk`；`wolfssl=262`、`vim=537`、`python=851`、`ffmpeg-libavformat=511`、`php-ffi=268`、`ffmpeg-libswscale=106`、`ffmpeg-libavutil=102`、`tmux=18`、`ffmpeg-libswresample=8`、`vsftpd=6`、`libuv=2`、`memcached=2`）。
- **`python` `RSI=775`（占总 reads 91.1%）根因定位**：抽检 `FUN_1a23d0`（三层 CPython type-slot 派发：`obj(+8)->ob_type -> (+80)->slot_table -> (+0)->fn` 载入 `RDX` 后 `call rdx`），发现最终生成 `%5 = call i64 %4(i64 %RDI.arg, i64 %RSI.arg, i64 %unique_df00_833)`——**装间接调用目标地址本身的 `RDX` 未被排除出实参证据，作为 `LocalDefinition` 架桥把未定义的透传 `RSI` 拉成了假第 2 参数**，进而通过 `PyObject_*` 等导出/内部函数扩散出 775 条 `RSI` 读。待 `ffmpeg-libavfilter` 摸底完成后，与 §6.2 一并在 Gen-7 局部 SSA 形态下统一解决。

### 1.5 `8afa9b7`（DRFE 元数据同步）与 `9e3ccea`（内部 `noreturn` 传递截断）合流及实测验收
- `8afa9b7`：`NativeDeadInterfaceElimination.cpp` 同步按 `keptReturnFields` / `keptParams` 重排 `!notdec.register.returns` 与 `!notdec.register.params`（`native_register_interface_test` 全绿），线性快进合流 `main`，释放 `wt5`。
- `9e3ccea`：`RegisterEliminationModel.cpp` 新增纯 CFG 不动点 `truncateKnownAndDerivedNoReturnCalls`（并顺手修复 `truncateKnownNoReturnCalls` 对 `isa<UnreachableInst>(next)` 空转 bug），在 `NativeLocalRegisterSSA` 开头完成外部+内部 `noreturn` 传递截断，`native_register_localssa_test` + `native_register_demand_test` 全绿，线性快进合流 `main`，释放 `wt1`。
- **全量回归验收（`9e3ccea`）**：
  - **`gcc13-aarch64` O1 106 全量**（`20261228-v7-9e3ccea-aarch64-o1`）：`106/106 verify OK`、`unknown=0`、`unobserved=0`，总 reads **`57 → 30`**（-47.4%，`stty 6→0`、`sleep 5→0`，相对 `p1=27` 仅余 `cp`/`mv` 3 条 `x25`/`x28`）。
  - **`gcc13` 428 全量**（`20261228-v7-9e3ccea-gcc13-all428`）：`428/428 verify OK`、`unknown=4`、`poison=0`，**`Audit unobserved` 从 `119 → 0`**（100% 清零：`O2/df` `207(106 unobs) → 101(0 unobs)`、`O2/dd` `4 → 0`），总 reads **`857 → 718`**（再降 **-16.2%**，相对 `fa11fa5` `1,300` 降 **-44.8%**）。
- **`ffmpeg-libavcodec` 摸底（`7f67405`）**：`verify OK`、`unknown=0`（2→0）、`unobserved=0`，但 `reads=1,143`（`R10=618` 为最大单项，集中在 `FUN_222900` 413 / `FUN_22b0d0` 184 / `FUN_2225b0` 13），实证 §6.3 的非 ABI 条件路径入口阻断（移至 Phase 2 只读 `DemandAnalysis` 实现）确有大收益。

### 1.6 §6.4 `wt2`（`NativeStackPadSlot ExactStackReadSetChecker`）全量实测与放弃合流决策（架构反思）
- **两轮独立只读审计**：第一轮抓出 5 项 soundness 阻断（DAG `seen` 共享丢分支、CFG 循环回边丢增量、负偏移内存 store 逃逸、宽 load 跨 `StackShift` 边界、互递归深度绕过）；修复至 `a82093a` 后，第二轮审计仍指出负偏移跨 call/ret 逃逸与未解析宽 load 阈值边界。
- **全量 `gcc13` 428 实测**（`20261228-wt2-a82093a-gcc13-all428` vs `9e3ccea`）：`718 → 737 reads`（**0/428 改善**、5 例因宽 load `D` 收紧变差 +19 reads）。
- **架构反思与决策**：在 `stack-frame-rewrite` 阶段（尚未建局部 SSA、全是全局 `@REG` 访存的粗糙 IR 上）维护 1,026 行复杂逃逸/读集证明器去绕过 `d81b684` 安全护栏，在真实 C 代码（含调用、逃逸、尾调用）上收紧至 sound 后收益为 **0/428**，属于典型的“架构层次错配 + 高维护成本零收益”。决定**不合流** `ExactStackReadSetChecker`，保持 `d81b684` 保守护栏并释放 `wt2`（同时释放已被 Phase 2 只读阻断替代的 `wt4`）。

### 1.7 `msvc2022-x64`（`9e3ccea`）与 `hexx64.so`（`9e3ccea`）实测
- `msvc2022-x64` 165 全量（`20261228-v7-9e3ccea-msvc165`）：`165/165 verify OK`、`unknown=0`、`poison=0`、`unobserved=0`、`reads=6`（与基线完全对齐）。
- `hexx64.so` 全量（`/tmp/hexx64-9e3ccea.ll`）：7,487 函数，`LLVM 22 verify OK`、`unknown=0`、`poison=0`、`unobserved=0`、`reads=2,762`（其中 2,268 条为新 lift 出的 1,300 个无 caller `_Unwind_Resume` C++ EH landing pad 函数对父帧 `RBX/RBP/R12..R15` 的合法入口读）。

### 1.8 `320cced`（间接调用目标 `ConsumedLocal` + 2–4 层 type-slot/vcall）与 `977d906`（Phase 2 只读非 ABI 条件路径入口阻断）合流及实测验收
- **`320cced`**：`NativeQuickPreScanAndEvidence.cpp` 识别间接调用目标函数指针寄存器（`call.getCalledOperand()`）为 `ConsumedLocal`，消除 `call rdx` 隔着未写 `RSI` 架桥拉假参的问题；`RegisterExternalShapes.cpp` 将 `matchTwoLevelVcallReceiverLoad` 升级为 2–4 层 `matchBoundedVcallReceiverLoad`（兼容局部 SSA 边界节点与每层常量偏移，如 CPython `obj->ob_type(+8)`），单层回调 `loadDepth == 1` 严禁匹配。
- **`977d906`**：在 `NativeRegisterDemandAnalysis.cpp` 的 `processValue(Entry)` 实现纯只读 `shouldContainConditionalNonAbiEntry`（障碍块 + 障碍边 BFS，仅限默认模式、可改内部函数与非 ABI caller-saved 临时寄存器），阻断条件路径/PHI 诱导的非 ABI 入口读进入 `EntryDemanded` 并保留 `EntryObserved` 供 Phase 3 就地物化为局部寄存器读。
- **核心基准实测（`977d906`）**：
  - `gcc13` 428 全量（`20261228-977d906-gcc13-all428`，已刷新 `runs/latest` 与 `PROGRESS.md`）：`428/428 verify OK`、`reads=718`、`unknown=4`、`unobserved=0`、`poison=0`（0 回归）。
  - `bench2-large` 四大件增量快照验收（`20261228-977d906-bench2large-top4-incr`，`4/4 verify OK`）：
    - `python`：`851 → 591`（**-30.6%**，`indirect: 76 → 0`）；
    - `vim`：`537 → 466`（**-13.2%**，`RSI: 91 → 27`，相对 `fa11fa5` 58,977 降 **-99.21%**）；
    - `ffmpeg-libavcodec`：`1,143 → 574`（**-49.8%**，`R10: 618 → 49` / -92.1%，`unknown=0`，优于 `fa11fa5` 742）；
    - `ffmpeg-libavfilter`：`1,140 → 973`（**-14.6%**，`RSI: 911 → 744`，`unknown=0`，相对 `fa11fa5` 4,741 降 **-79.5%**）；
    - 四大件合计 `3,671 → 2,604`（**-29.1%**，相对 `fa11fa5` 69,310 降 **-96.24%**），全套 18 件全部破千、合计 `3,889`（相对 `fa11fa5` 71,430 降 **-94.6%**）。
- **B1（`d5b75b6`）**：已合流 `main`，为 `NativeLocalSsaEffectSummary`（`ReverseEvaluator`/`ForwardState`/SCC）与 `NativeRegisterDemandAnalysis`（主 worklist / `shouldContainConditionalNonAbiEntry`）补齐确定性步数上限与保守回退，并将 `NativeLocalRegisterSSA.cpp` 中两处重复的外部/间接调用形状组装去重抽取为 `finalizeExternalAndIndirectCallShapes`（净减 64 行）。

### 1.9 阶段 B 架构去臃肿（B2 / B3-A / B3-B）合流与验证
- **B2（`24c9157`，Rich Summary 对象化 + 删除两套 300 行回溯器 + 显式硬度传播）**：
  - 在 `SummaryRegisterFact`（`RegisterEliminationModel.h`）中新增 `HasExitOriginFacts`、`ExitOnlyNonAbiClobberOrEntry`、`ExitOnlyNonFloatClobberOrEntry`，并在 `NativeLocalSsaEffectSummary.cpp` 实现单调 SCC 求解 `populateLocalSsaExitOriginFacts`（写入 `!notdec.register.summary` 持久化，同时在 `DemandAnalyzer` 保留只读延迟兜底以兼容手写单测/旧 `.bc`）。
  - 物理删除 `NativeRegisterDemandAnalysis.cpp` 中两套总计 ~580 行的临时递归回溯器（`exitRegisterHasOnlyNonAbiClobberOrEntrySources`、`exitFloatRegisterHasOnlyNonFloatClobberOrEntrySources` 及其缓存与辅助函数），消除可变成员变量 `CurrentPropagationHard`，全链路改为显式 `bool hard` 传参（单文件净减 **474 行**）。
- **B3-A（`4fd6a27`，拆分 `NativeRegisterDemandAnalysis.cpp` 8,159 行巨无霸）**：
  - 零语义改动物理拆分为 5 个内聚文件：`RegisterDemandInternal.h`（596）、`RegisterDemandFrame.cpp`（1,991）、`RegisterDemandExitSources.cpp`（2,216）、`RegisterDemandPropagation.cpp`（3,144）与薄入口 `NativeRegisterDemandAnalysis.cpp`（544）。0 编译告警，115 个方法体逐字节等价验收通过。
- **B3-B（`5afeb72`，退役 legacy `InterfacePruning` 与 local SSA 旧摘要分支）**：
  - 物理删除 `InterfacePruning.cpp`（2,504 行）、`NativeInterfacePruning.h`、`interface-pruning` pipeline stage、两份旧单测（`native_interface_{closure,materialize}_test.cpp`）及 `NativeLocalRegisterSSA.cpp` 中 `NOTDEC_LEGACY_SUMMARY` / `NOTDEC_SSA_EFFECT_COMPARE` 死代码（净减 **3,821 行**）。默认三阶段链路与旧 `NativeRegisterSummary` 实现 100% 运行时解耦。
  - 重编主工作区 `notdec-native-llvm` 与 5 套寄存器单测全绿；复测 `fortune-x86_64`（`reads=0`）、`fortune-i386`（`reads=26`，`EBX=21, EDI=1, ESP=4`，`unknown=0, unobserved=0`）、`gcc13-aarch64/O1/stty`（`reads=0`）、`gcc13/O2/df`（`reads=101, unobserved=0`）、`gcc13/O2/dd`（`reads=0`）全部 LLVM 22 verify OK 且与 `977d906` 完全一致。
  - 其余约 6,900 行旧单体 `NativeRegisterElimination.cpp` + `RegisterSummary*.cpp` 因仍被 5 个旧单测直接调用约 230 次，已按规范在 `worktrees/messages.md` 登记待决策项并附推荐方案。
- **B3-C（`2cb048e`，拆分 `NativeRegisterInterfaceRewrite.cpp` 6,401 行巨无霸）**：
  - 零语义改动物理拆分为 5 个内聚文件：`RegisterInterfaceRewriteInternal.h`（444）、`RegisterInterfaceCallRewrite.cpp`（2,135）、`RegisterInterfaceBodyRewrite.cpp`（2,109）、`RegisterInterfaceCleanup.cpp`（1,303）与薄入口 `NativeRegisterInterfaceRewrite.cpp`（740）。
  - 82 个成员函数体与自由辅助函数 token 级等价、0 新增编译告警；合流 `main` 并释放 `wt1` 后，重编 `notdec-native-llvm` 与 5 套寄存器单测全绿，`fortune-x86_64`（`reads=0`）、`gcc13/O2/df`（`reads=101, unobserved=0`）均 LLVM 22 verify OK 且与 `977d906` 完全一致。
  - **全套去臃肿等价性大件复验（`20261228-2cb048e-bench2large-top4-incr`）**：在 `bench2-large` 四大件（`ffmpeg-libavcodec`、`ffmpeg-libavfilter`、`python`、`vim`，合计 **33,298 个函数**）上从 `local-register-ssa` 快照重跑 `2cb048e`，全部 `4/4 verify OK`，`reads_total`、`local/boundary`、`entry/range_entry`、`unobserved`、`unknown` 及全部 `sinks`/`units` 与 `977d906` **逐项 100% 完全一致**（`574 / 973 / 591 / 466`），证实 B1–B3-C 五个重构提交（`d5b75b6..2cb048e`）实现零行为漂移。
- **阶段 B 架构反思与后续靶点**：
  - 本轮通过 B1–B3-C 共净删约 4,360 行历史/冗余代码，将 8.2k 与 6.4k 两座巨无霸文件按职责切分为单文件 500–3,100 行的内聚单元，消除了 Phase 2 中两套 ~300 行临时递归回溯器及隐式全局状态 `CurrentPropagationHard`，并让默认三阶段链路在运行时 100% 摆脱了旧 `NativeRegisterSummary` 与 `InterfacePruning`。
  - 下一步架构清理与收益靶点：
    1. 待用户批复 `worktrees/messages.md` 后彻底退役剩余 ~6,900 行旧单体代码（含把 `AbiFacts`/`RegisterUnit` 等公共模型从 `RegisterSummaryInternal.h` 抽离到中立模块）；
    2. **已定位 `ffmpeg-libavfilter` 残余 `RSI=744`（最大剩余大件）单点根因**：在 `FUN_620250`（被 `FUN_644480` 等 10 个头部函数频繁调用，贡献约 495 条 `RSI.clobber_read`）中，C++ 推测去虚化生成 `mov (%rdi), %rdx; mov 0x58(%rdx), %rax; cmp %r15, %rax; jne slow; slow: call *%rax`，反汇编实证目标 `FUN_469af0` 仅 1 参（`%rdi`）；但装中间 vtable 指针的 `RDX`（位于 `RDI -> *(RDI) [RDX] -> *(RDX+88) [RAX] -> call RAX` 链中间）未被 `valueConsumedBeforeCall` 识别为 `ConsumedLocal`，从而隔着未写 `RSI` 架桥把 `FUN_620250` 误判为 2 参 `(RDI, RSI)`。待本轮 `clang22` 428 基线封板后，可在下一轮将“位于 `slot_0 -> load+ -> V -> load+ -> call.getCalledOperand()` 链中间的非首槽寄存器”标为 `ConsumedLocal` 一举消除。
    3. 持续观察 `clang22` 428 `sem-equiv` 中残余 `NEQ` 模式及 `python` 外部 `PyObject_*` 原型补齐。

### 1.10 全量 `clang22` 428 `sem-equiv` 验收、6/6 `EQ -> NEQ` 回归归零修复（`30673cc`）与文档封板
- **全量 `clang22` 428 `sem-equiv`（`20261228-977d906-clang22-all428-sem-equiv`，已刷新 `runs/latest-clang22`）**：
  - 为 `/sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py` 补齐无损 `--resume`（完整保留已完成用例与 `alive2_cache`），以 `--jobs 7 --sem-equiv-workers 4` 在 20:10 顺利跑完：`428/428 verify OK`、`unknown=0`、`reads=395`、`unobserved=4`（相对 `fa11fa5` `6→4`）、`matched=28,226`、`ready=20,539`、`EQ=10,770`、`NEQ=429`、`TIMEOUT=9,060`、`ERROR=280`。
  - 对 28,166 个共有函数逐一与 `fa11fa5` 对比：`NEQ` 总体波动主要来自 `locale_charset` 与 `argmatch_invalid` 在 15s SMT 超时边界上的 `TIMEOUT <-> NEQ` 抖动，**真实 `EQ -> NEQ` 回归仅有 2 个函数、共 6 例**（`O2/O3/Os stdbuf: areadlink` 与 `Os cp/mv/install: writable_destination`）。
- **6/6 `EQ -> NEQ` 同源根因修复（`30673cc`）**：
  - **根因**：x86_64 32 位零扩展显式恢复入口参数（`mov %r14d, %edi` 写 `RDI[0:32]=entry` + `RDI[32:32]=0`）导致 `flags.SawEntry && flags.SawLocal` 同为真、`projectOrigin` 返回 `Mixed`，而 `NativeQuickPreScanAndEvidence.cpp:1800` 仅对 `ForwardedEntry && allExplicitCopy` 做提升，遗漏了 `Mixed && fullyCovered && allExplicitCopy && !flags.SawCallOut && (!slot.Float || flags.SawFloatDef)`，导致 4 参外部/间接调用（`faccessat`、`careadlinkat` 回调）在 slot 0 被截断成 0 参。
  - **修复与复测**：在 `30673cc` 补齐带四重安全护栏的提升逻辑并新增 3 个单测；重编 5 套寄存器单测全绿；在 12 个 `clang22` 用例（`20261228-30673cc-clang22-6neq-recheck`）上重跑 `sem-equiv`，**全部 6/6 `EQ -> NEQ` 恢复为 `EQ`（相对 `fa11fa5` 0 例 `EQ -> NEQ` 回归）**；全量 `gcc13` 428 复验（`20261228-30673cc-gcc13-all428`）`428/428 verify OK`、`reads=718`、`0-read=378/428`、`unobserved=0`、`unknown=4`、`poison=0`，已刷新 `runs/latest` 与 `/sn640/NotDec-bin2llvm-Bench/PROGRESS.md`。
- **B4 文档封板**：按新架构彻底重写 `Arch2.md`（零“第几代”编号、不提历史废弃设计）、同步 `Terms.md` 标题并合流本日志。
