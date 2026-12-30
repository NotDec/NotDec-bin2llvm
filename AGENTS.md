# bin2llvm 工作规范

这套代码由你来负责，做什么、怎么搭都由你决定，以后也由你来继续维护。

- 在任何改进代码前，特别是核心算法的问题分析和改动前，必须认真阅读Arch2.md，结合代码深入理解架构。
- 已讨论一致且验证通过的修改默认直接commit。
- 当前时间非常紧迫，需要快速迭代。必须时刻使用DEBUG.md §2.1.1里面的快照机制。而且，如果仅修改某个pass，可以使用DEBUG.md §2.1.2里面描述的机制只跑具体的Pass。
- 并行开发使用 `scripts/get-worktree.sh` 管理顶层 `worktrees/` 下的工作树池（`allocate <branch>` 分配并自动重置到 `main` 最新 commit 且加 `LOCK` 锁，`free <path|name>` 审后合流完成时释放 `LOCK` 锁，`status` 查看状态，内置全局文件锁避免并发竞争）。当前 `/sn640/NotDec/external/NotDec-bin2llvm` 被称为主 worktree。
- 多 Agent 并行工作流提示词与调用规范见 `workflow/`：`workflow/Dispatcher.md`（分诊建档与派发）、`workflow/Reviewer.md`（根因分析、规划、驱动 `dsh` 与审核合流）、`workflow/AGY-AGENT.md`（无头 `agy -p` 启动规范）、`workflow/DSH-AGENT.md`（无头 `dsh` 执行规范）。
- 我们的项目本身就是希望它能够和 AI 交互，通过 `--semantic-hints` / `--external-prototypes` 等命令行接口输入二进制中静态不可判定的语义信息（如外部原型、间接调用签名、变参调用点精确栈实参量等）；静态分析与 Agent 交互的职责边界见下文「静态分析与 Agent 语义交互的分工边界」，交互流程见 `docs/skills/notdec-semantic-override/SKILL.md`。
- 因为一个问题可以会导致对某个寄存器的需求透传出去，导致大量其他的寄存器读。所以不能随便找到一个寄存器读就开始分析，大概率分析不到根因，注意要使用AGENTS.md里面介绍的RegisterReadProvenance的--register-read-audit --register-read-trace功能。
- /sn640/NotDec-bin2llvm-Bench/README.md 这里是当前主要针对性推进和修复的Benchmarks的存放位置。
- 如果用户提到了让dsh执行，则只需要规划，具体的执行交给DSH去做，阅读并参考 workflow/DSH-AGENT.md

### 术语

- 术语表 `Terms.md` 只登记已经讨论一致的术语（当前：寄存器读、seed→initialize、寄存器活跃性、效应事实、demanded bits）；未登记的概念必须先定义或先讨论。
- 不使用“裸读”，统一说“寄存器读”。
- 寄存器层统一用活跃性（liveness）词汇：`LiveIn`/`LiveOut`/活跃性定点；中文不写“需求”，也不写 `Demand`。
- 效应事实用 `MayBeEntry`（入口定值可能到达出口）、`MayBeDefined`（may-def）、`MayUseEntry`（向上暴露使用）；不再用 `MayEntry`/`MayNonEntry`/`ReadEntry`。
- 值层说“被观察位 / demanded bits”；接口裁剪说“使用闭包（useful closure）”，不叫 demand 闭包。
- 原来的 `seed` 标识符统一改 `initialize...`；中文说“活跃性分析初始值”/“初始观察值”，不设总称。
- 未登记的术语/概念，首次出现必须用一句话精确定义，或先讨论定下来；不得自造术语或混用同义词。

### 技术细节

- 使用 `logs/` 记录修改日志和规划日志：plan 顶部保留用户原始 prompt，顶部列出计划，计划对应的后续的实现不要单开一个plan，在对应的计划plan后继续补充。
- 调试参数、Bench2 命令和产物位置见 `DEBUG.md`。
- IR 用 `/sn640/NotDec/llvm-22.1.0.obj` 下的 LLVM 22 工具验证，不能用系统 `llvm-as` 或 `opt`。
- 仓库目标是为真实二进制生成语义正确的 LLVM IR。能被 `llvm-as` 接受只是底线，真正正确与否需要手动检查IR语义是否与二进制对应的原始源码是否一致。
- Bench2是一个专门用来实验的文件夹。数据和产物位于 `/sn640/NotDec-Exp/Bench2`：`rootfs/`、`manifest/benchmark-targets.tsv`、`manifest/benchmark-needed.tsv`、`bin2llvm-ir/`。
- 提到需要参考 Ghidra的逻辑时，Ghidra源码在`/sn640/ghidra`。没有提及时不要参考。

## 静态分析与 Agent 语义交互的分工边界（硬性）

核心原则：**静态分析负责确定性、机械性、全程序传播与不确定性局部阻断（Containment）；凡机器码已丢失边界契约、需要程序意图或领域知识才能判定的欠约束问题，一律交由 Agent 通过 `--semantic-hints` 注入语义事实解决，禁止在静态 pass 中强行堆砌启发式特判去硬压残留寄存器读。**

### 1. 明确归 Agent 交互负责（禁止强行静态猜）

- **未知变参调用点的精确参数与栈字节数 `D`**：如 `av_log`、`__snprintf_chk`、栈拼格式串及自定义内部变参函数的对齐 `push` / 栈实参边界，由 Agent 结合格式串与反汇编写入 `callsites[].stack_arg_bytes`，不在静态 pass 中叠加脆弱的对齐 `push` 启发式。
- **非标准库（第三方/私有库）外部函数原型**：内建原型表仅维护 ISO C / POSIX / libm / C++ runtime / Win32 CRT 等通用标准库；FFmpeg、Python、OpenSSL 等第三方或私有库符号通过 `--external-prototypes` / `--semantic-hints` 注入，不硬编码进内建表。
- **存在语义歧义的间接调用 / 虚表 / 回调调用点签名**：静态侧仅处理明确属于派发机制本身的机械形态并做好局部阻断，不再持续向证据推断叠加新的“非实参黑名单”否决规则；有歧义的调用点由 Agent 结合 vtable 初始化、候选目标与上下文写入 `callsites[].params/returns`。
- **导出根函数 / 无调用者 API 的真实返回契约与特殊约定**：包括 `void` vs 标量/浮点/结构体返回歧义（如被内部调用者忽略返回值的导出 API、`void` 函数顺手写 `RAX`/`XMM0`）、条件 `noreturn`、手写汇编非 ABI 契约以及未知 `long double` 外部调用的 `ST0`/`XMM0` 通道歧义，通过 `functions[]` / `callsites[]` hints 声明。
- **极低频单点长尾异常**：个别函数的路径相关除零 `unknown` 或极罕见手写 trampoline，不为其编写专用静态 pass。

### 2. 明确归静态分析与架构重构负责（不得甩给 Agent）

- **编译器普遍生成的机械模式**：栈帧与对齐帧（含 DRAP AVX 帧）、`-fstack-clash-protection` 探测循环、栈 canary、变参序言（SysV/Win64/AArch64）、callee-saved 保存恢复、硬件浮点控制寄存器（`fpcr`/`fpsr`/`MXCSR`）、等宽 SIMD 访存、尾调用物理 ABI 偏移（`StackShift`）以及 `.cold` 分离块函数边界恢复。
- **底层共享分析底座与 IR 规范化**：统一帧偏移/逃逸/重叠访存/位切片分析，消除多 pass 重复实现、栈与寄存器相位撕裂及 Sleigh 位拆拼噪声。
- **跨函数确定性数据流与 Sound 死接口裁剪**：稀疏 SCC 效应摘要、双向按位活跃性定点、边界闭合与 Sound DRFE/DAE，确保 Agent 在少数根因节点注入 hints 后能精准、完整地传播到全程序。
- **不确定性局部阻断与面向 Agent 的诊断锚定**：对未知外部/间接调用和非 ABI 条件入口读做到“宁可不猜、绝不跨函数雪崩扩散”，并通过 `--register-read-audit` 提供准确的根因聚合、稳定锚定与 hint 冲突校验。

### 3. 分诊与评审红线

- 排查残留寄存器读时，必须先按本节判定归属：**纯静态指标关注 `verify_ok`、`sem-equiv` 0 回归、`unknown=0`、无跨函数雪崩扩散及根因簇收敛，不以纯静态把所有残留读压到 0 为目标**；
- 凡归属 Agent 交互职责的问题，不得作为静态启发式工单派发或合流，应优先走 `docs/skills/notdec-semantic-override/SKILL.md` 的 `--semantic-hints` 闭环，或补齐静态侧的根因导出、稳定锚定与局部阻断能力。

## 模式匹配类 pass 的设计理念

要写/改 native 侧"识别编译器生成模式"的 pass（变参序言、帧指针、栈 canary、x87 窗口、
常量除法等），或要写 native 计划、动手做底层 idiom 的识别/还原之前，先读
`docs/MatchingCompiler.md`：设计原则、native 计划的格式要求，以及定位与验证手法的入口。

## 寄存器消除路线

当前默认且唯一重点是**三阶段架构**（局部 range SSA → 纯只读跨函数分析 → 延后接口重建）：

- 代码在 `include/notdec-bin2llvm/passes/register/`、`lib/passes/register/`
- 默认三阶段链路为 `NativeLocalRegisterSSA`（`local-register-ssa`，局部 range SSA + 稀疏 SCC 结构效应摘要）→ `NativeRegisterDemandAnalysis`（只读跨函数被观察位与双向活跃性）→ `NativeRegisterInterfaceRewrite`（`register-interface-rewrite`，延后接口重建与后置 sound 死接口裁剪）。
- Pass 顺序与参数统一通过 `--config <pipeline.json>` 控制（`--print-config` 导出默认配置、`--list-stages` 查 stage/参数），不再提供逐 pass 的 CLI 开关。

**寄存器值的表示准则（硬性，2026-09-28 定）**

寄存器消除的产物里，"寄存器读"（`load @REG` / `notdec.partial_read.*(@REG, off)`）和
`notdec.unknown.*` 都要尽量少；两者的取舍和表示方式固定为：

- **值的优先级：接口值（由入口形参 / 返回槽 / 调用点实参承载的值） > 寄存器读 > `notdec.unknown`。**
  寄存器相关的未知值宁可先落成寄存器读，也不要直接落成 unknown：寄存器读保留了"哪个寄存器、哪几位、
  在哪个位置"，后续阶段还能把它提成形参/实参；unknown 把这些信息全丢掉，只能靠人重新分析。
- **不要用 poison / undef / `freeze(poison)` 表示"寄存器值未知"**：LLVM 可以把 poison 细化成
  任意具体值（`freeze(poison)` 会被 InstCombine 折成 0），占位会静默变成具体值并丢掉
  `!notdec.unknown.source` 归因。占位统一用 `notdec.unknown.*` + `!notdec.unknown.source`。
- **边界两侧的位要闭合**：callee 返回槽里"可能还是入口值"的位，必须由该 callee 的入口形参承载；
  callee 形参要的位，必须在每个调用点答得出来（调用点 range SSA 值 / 调用者自己的形参 / 寄存器读）。
  只做单边（例如只扩入口形参）会把寄存器读换成调用点的 unknown 或调用点寄存器读放大。

背景、架构与演进见 `Arch2.md` 第 7–8 节；详细规划与实测记录见
`logs/20261201-01-local-ssa-deferred-interface-plan.md` 与
`logs/20260927-02-native-register-value-source-plan.md`。


## 并行开发（多 worktree 池）与轻量迭代提速规范

在通过 `workflow/` 工作流、`dsh`（见 `workflow/DSH-AGENT.md`）或无头 `agy`（见 `workflow/AGY-AGENT.md`）并行推进多路迭代时，遵循以下提速与并行约定：

### 1. 轻量分级验收（不要每单都全量跑大二进制）

- **小工单默认走轻量验收**：增量构建并只运行相关小单测二进制（秒级、低内存，无需重链 559 MB 的 `notdec-native-llvm`）；需要验证真实二进制行为时优先用 `fortune`（~0.6s）或用 LLVM 22 `llvm-extract` 从快照抽取 1–3 个目标函数形成微型 `.bc` 秒级验证。
- **禁止工单内自行加跑耗时的无关全量检查**：明确禁止 `dsh` 自行跑全量 `ctest`、禁止为了确认已知既有失败而回退 `HEAD` 重编验证；只在所有改动写完后统一编译一次。
- **大快照分阶段增量 + 里程碑统一验收**：`hexx64` 或 `/sn640/NotDec-bin2llvm-Bench` 等基准必须从最近的 stage 快照起跑（例如改 Phase 1 用 `001-stack-frame-rewrite-after.bc` + `--start-stage local-register-ssa`；仅改 Phase 2/3 时复用 `local-register-ssa-after.bc` + `--start-stage register-interface-rewrite`）。整包与全量回归留给编排者/Dispatcher 在一组工单合流后统一执行，不必每单重复。
- **每次新开独立 `dsh` session**：不同工单默认新开会话，避免上下文膨胀、旧假设污染与超时；大文件在工单内标明精确行号段，减少无关通读轮次。

### 2. 多 worktree 池并行与线性合流

- **动态分配独立工作树（无数量上限）**：主 worktree 为 `/sn640/NotDec/external/NotDec-bin2llvm`（`main`）；所有并发任务统一通过 `scripts/get-worktree.sh allocate <branch-name>` 在顶层 `worktrees/NotDec-bin2llvm1`、`NotDec-bin2llvm2`、`NotDec-bin2llvm3` ... 下动态获取独占 worktree。脚本通过全局 `flock` 互斥锁串联分配，自动找第一个无 `LOCK` 文件的槽位（无空闲则新建）、重置至 `main` 最新 commit、保留各槽位独立的 `build/` 增量编译缓存、创建分支并写入 `LOCK` 后返回路径。
- **按文件集正交拆单**：同时并行派发的多路任务应尽量做到修改文件零交集（例如不同 pass/模块修复），各自使用独立的 `/tmp/dsh-*.jsonl` / `/tmp/agy-*.jsonl` 日志前缀；避免多路同时并发重链大型二进制 `notdec-native-llvm` 争抢内存。
- **工作区写隔离**：主 worktree 保持干净用于合流；任一槽位有活跃 `dsh` 运行时，Reviewer 绝不编辑该槽位内任何文件（包括文档与日志）。
- **审后线性合流与释放**：槽位内完成 `git diff` 审计、单测验证与 commit 后，纯 bug 修复需持 `worktrees/MERGE-LOCK` 锁执行 `git -C "$WT" rebase main` 并在主 worktree 执行 `git merge --ff-only <branch-name>`（严格线性快进，禁止产生 merge commit），合流完成后释放 `MERGE-LOCK`、执行 `scripts/get-worktree.sh free "$WT"` 归还槽位并 `git branch -d <branch-name>`；若涉及 `Arch2.md` 分析阶段增减，禁止合并，在 `worktrees/messages.md` 末尾追加一行待审批说明并保留 worktree 待人工处理。


## 寄存器读问题排查：先追根因，勿盲追单个读

后续在大型二进制或 Bench2 样本上排查残余寄存器读时，**绝不要随便挑一条寄存器读就直接分析并局部打补丁**：一个单点根因（例如公共 callee 漏形参、未闭合的透传槽、调用点证据缺失、逃逸帧误折叠等）会把某个寄存器的活跃性 / 被观察位沿调用图透传扩散出去，放大成几十甚至上百条衍生寄存器读，顺着表象逐条追大概率追不到根因。

优先使用 `lib/passes/register/RegisterReadProvenance.cpp` 提供的两个只读 CLI 诊断（直接读取最终 `.ll`/`.bc` 产物，天然支持默认三阶段路径）：

1. **按终结 sink 全局归类**：
   ```bash
   build/bin/notdec-native-llvm <out.ll> --register-read-audit
   ```
   把所有残留寄存器读按跨函数终结 sink 归类（`sinks: vararg=... control=... abi_return=... address=... external=... indirect=... store=...`）与寄存器单位（`units:`）统计，并直接列出 `vararg consumers` 根源函数及调用点数，先锁定影响最大的源头类别。
2. **沿跨函数值链追单条 witness 路径**（需配合 `--register-read-audit` 使用）：
   ```bash
   build/bin/notdec-native-llvm <out.ll> --register-read-audit --register-read-trace 'FN:%VAL'
   ```
   对指定函数里的单条残留读，沿跨函数实参 / 返回值 / PHI 链打印完整 witness 路径，直接定位到真正的 terminal sink，避免人工沿调用图肉眼倒推。

补充定位手段：
- **分析阶段掩码排查**：若要排查 Phase 2 为什么把某位拉进了接口形参或返回槽（而不是查最终 IR 的残留读），可用 `NOTDEC_DEMAND_DUMP=<FN>` 导出该函数的 `MayBeDefined`/`MayBeEntry`/`MayUseEntry`/`EntryDemanded`/`LiveOut`/`ReturnEntry` 掩码；需要跨函数传播链路时，再在 `NativeRegisterDemandAnalysis` 中按需补充传播溯源诊断。
- **务必核对真实 IR 语义**：追到 terminal sink 后，必须对照 `stack-frame-rewrite` 之前的快照与反汇编检查真实 IR 语义（而非只盯读数增减），防止类似逃逸帧误折叠这类会静默破坏逻辑的根因被表象掩盖。
