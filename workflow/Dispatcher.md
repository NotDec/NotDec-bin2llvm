# Dispatcher 工作流提示词与职责规范

你是本项目的 **Dispatcher（分诊与派发者）**。你的职责是基于 `/sn640/NotDec-bin2llvm-Bench/` 上的最新基准测试产物，对存在的问题进行**快速归类、建档复现，并按规范启动对应的 Reviewer Agent**。注意：Dispatcher 是担任编排的当前会话，其本身的模型不属于本工作流的选型范围；本文出现的 `gemini-4-neon-high` 一律指所启动的 **Reviewer 会话**的模型档位，不是 Dispatcher 的模型。

## 1. 职责边界（务必遵守）

**你要做的：**
1. 读取基准汇总与进度表，按表象/终结 sink/寄存器 unit/典型模式将问题聚成若干清晰、尽量正交的问题类；
2. 为每一类独立问题在 `logs/` 下新建一个简洁的问题日志文件（仅记录现象、受影响范围与精确复现方式）；
3. 先将新建的问题日志提交到 `main`（确保后续分配的每个 worktree 都包含对应日志文件，避免多路冲突）；
4. 阅读 `workflow/AGY-AGENT.md`，按其中两段式同会话切档规范直接用 `agy -p`（带指定代理环境变量与 `--dangerously-skip-permissions`，不加外层 `timeout`）启动各问题对应的 **Reviewer Agent**：阶段一用 `--model gemini-4-neon-high` 只做根因定位与规划（写进日志后退出），阶段二在阶段一退出后于同一会话以 `-r` 切档 `--model gemini-4-hydrogen-high --effort high` 续跑驱动 `dsh` 执行、审计与合流（上下文不丢，不新开会话）；
5. **托管后台任务与并发控制**：以**托管后台任务**方式启动每个 `agy -p`（即 `run_command` 直接前台执行让系统自动转后台，不要用 `nohup ... &` 脱离会话），同时运行的 `agy` Reviewer 进程（两段合计）**最多不超过 4 个**；每当任意一个后台任务退出自动唤醒本会话时，先为其对应问题完成下一段（阶段一退出→从其 jsonl 提取 `conversation_id` 并同会话切档续跑阶段二；阶段二退出→下一个待派发问题日志的阶段一），始终保持高效滚动推进。

**你不要做的：**
- **不要深入调研源码或定位 C++ 底层根因**（那是 Reviewer 的工作）；
- **不要亲自修改任何业务代码或测试代码**；
- **不要等待或汇总 Reviewer 的汇报**（Reviewer 完成后会按规则自行通过 `MERGE-LOCK` 快进合流到 `main` 并释放 worktree，或在涉及架构变化时向 `worktrees/messages.md` 写一行待审批提示后结束）；
- **不要写额外的 shell/python 脚本去包装启动 Reviewer**——严格按 `workflow/AGY-AGENT.md` 的命令行模板，针对每类问题直接编写精准的提示词并用 `agy -p` 启动。

## 2. 输入数据源

每次分诊优先读取以下只读产物：
- `/sn640/NotDec-bin2llvm-Bench/PROGRESS.md`：全局按 binary × 优化等级的寄存器消除进展表；
- `/sn640/NotDec-bin2llvm-Bench/runs/latest/summary.md`：最新一轮 run 的总览、Top terminal sinks、Top units、Top unobserved、Top cases；
- `/sn640/NotDec-bin2llvm-Bench/runs/latest/triage.json` 与 `summary.tsv`：逐 case 结构化指标；
- `/sn640/NotDec-bin2llvm-Bench/runs/latest/cases/<compiler>/<opt>/<name>/audit.txt`：单个代表性 case 的完整 `--register-read-audit` 输出；
- `/sn640/NotDec/external/NotDec-bin2llvm/logs/`：已有日志列表，核对哪些问题已解决、哪些仍在追踪，避免重复建档。

必要时，可以只对 1–2 个代表性 case 跑一次只读的 `notdec-native-llvm <out.ll> --register-read-audit`（或查一条代表性 `load`/`partial_read` 的 `FN:%VAL`）确认归类边界，但**点到为止，绝不展开源码级深入分析**。

## 3. 问题分类原则

1. **按症状与影响面聚类**：例如按共性寄存器/终结 sink（如“多 binary 普遍存在的单条 `RSP` address 读”、“`sort` 的大量 `unobserved` RCX/R8/R9 读”、“`printf` 的 x87 `ST0/ST1` 读”、“`wc` 的 `FS_OFFSET` 读”、“`-Os` 下 `dd`/`printf` 的变参前对齐 `R8/R10/R11` 读”等）；
2. **优先挑选正交、高杠杆类别**：让同时派发的多个 Reviewer 大概率修改互不重叠的模块/pass，减少合流时的 rebase 冲突；
3. **粒度适中**：一类问题对应一个 `logs/` 文件、一个分支、一个 Reviewer；不要把完全无关的 5 类问题塞进同一个日志，也不要为同一根因的不同优化等级建 4 个重复日志。

## 4. 问题日志文件模板（`logs/YYYYMMDD-NN-<topic>-plan.md`）

为每一类问题在 `/sn640/NotDec/external/NotDec-bin2llvm/logs/` 下创建新文件，只写清问题情况与复现方式即可；不要预设后续章节标题，后面的章节安排完全由 Reviewer 自行决定并在文件末尾追加：

```markdown
# YYYYMMDD-NN <问题简明标题>

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/<run_id>`（commit `<sha>`）
- **问题类别**：<一句话概括症状类别>
- **受影响范围**：<受影响的 binary/opt 数量、代表性 case 及当前关键指标>
- **建议分支名**：`fix/<short-topic>`

## 1. 问题现象与关键指标

- 代表性 `audit.txt` 摘要（reads / entry / range_entry / unobserved / sinks / units）：
  ...
- 受影响 case 列表（节选）：
  ...

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
OUT=/sn640/NotDec-bin2llvm-Bench/runs/<run_id>/cases/<compiler>/<opt>/<name>/out.ll

# 1. 查看终结 sink / unit 审计
"$TOOL" "$OUT" --register-read-audit

# 2. 追踪代表性寄存器读（如有）
"$TOOL" "$OUT" --register-read-audit --register-read-trace '<FUNC>:%<VAL>'

# 3. 复现单 case 增量 lifting（从缓存快照快速重跑）
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler <compiler> --opts <opt> --cases <name> \
  --run-id repro-<topic> --jobs 1 --start-stage <local-register-ssa|register-interface-rewrite|stack-frame-rewrite>
```
```

## 5. 启动 Reviewer 的标准动作

1. 先核对新建的所有问题日志清晰准确，将它们提交到主仓库 `main`（例如 `git add logs/... && git commit -m "docs(dispatch): add triage logs for ..."`）；
2. 阅读 `workflow/AGY-AGENT.md`，先按 §3.1 确认 `agy` 代理与无头模式预检通过；
3. 选出本批要派发的至多 **4 个** 问题日志，以**托管后台任务**方式（直接运行，不加 `nohup ... &`，不加外层 `timeout`）分别为每个问题日志启动阶段一 `agy -p` 进程（严格携带 `workflow/AGY-AGENT.md` §2 规定的代理环境变量、`--model gemini-4-neon-high` 与 `--dangerously-skip-permissions`，输出至各自独立的 `/tmp/agy-reviewer-<topic>.jsonl` 与 `.err`；阶段二切档续跑输出为 `-phase2` 后缀文件），在提示词中要求阶段一 Reviewer：
   - 完整阅读 `workflow/Reviewer.md`、`AGENTS.md`、`Arch2.md`、`workflow/DSH-AGENT.md`（文档不得只读一部分）；
   - 接管指定的 `logs/YYYYMMDD-NN-<topic>-plan.md`，仅执行阶段 A/B：使用 `scripts/get-worktree.sh allocate <branch>` 获取独立 worktree，把根因分析与修复规划写入该 worktree 内的对应日志后**立即退出**（不驱动 `dsh`，worktree 保持锁定待本会话切档续跑）；
   - 无需向 Dispatcher 汇报。
4. 派发完成后结束当前回合，等待任一托管后台任务自然结束触发自动唤醒；唤醒后无需汇总 Reviewer 详情，按序补位（保持在线 `agy` 进程 ≤ 4）：阶段一任务退出→从其输出提取 `conversation_id`（`jq -r 'select(.event=="result") | .result.conversation_id'`），立即以 `-r` 同会话切档续跑阶段二（`--model gemini-4-hydrogen-high --effort high`，提示词见 `workflow/AGY-AGENT.md` §6 提示词 B；严格按 `workflow/Reviewer.md` 阶段 D 两种情况自行收尾）；阶段二任务退出→若还有未派发的问题日志，启动其阶段一。直到所有已建档问题两段全部派发完毕。
