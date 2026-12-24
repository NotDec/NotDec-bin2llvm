# Dispatcher 工作流提示词与职责规范（NotDec-bin2llvm 差异）

先完整阅读主仓库同名文档：`/sn640/NotDec/workflow/Dispatcher.md`。
主仓库文档中的通用职责、派发/托管后台任务/并发（≤4）/不写包装脚本、不等待或汇总 Reviewer 汇报等规则默认适用；本文件只列 NotDec-bin2llvm 的差异。

## 1. 范围与输入差异

- 本仓库基准目录是 `/sn640/NotDec-bin2llvm-Bench`，仓库路径是 `/sn640/NotDec/external/NotDec-bin2llvm`；问题日志写到本仓库 `logs/`。
- Dispatcher 是当前编排会话，其模型不属于工作流选型范围；文档中的 `gemini-4-neon-medium` 指被启动的 Reviewer 模型。
- 主要输入产物：
  - `/sn640/NotDec-bin2llvm-Bench/PROGRESS.md`；
  - `.../runs/latest/summary.md`、`summary.tsv`、`triage.json`；
  - `.../runs/latest/cases/<compiler>/<opt>/<name>/audit.txt`；
  - `.../cases/<compiler>/<opt>/<name>/agent/status.json`（及 `agent/audit.txt`、`agent/baseline_audit.txt`）；
  - 本仓库已有的 `logs/` 问题日志。
- 必要时只对 1–2 个代表 case 做只读的 `notdec-native-llvm <out.ll> --register-read-audit` 或代表性 `load`/`partial_read` 查询来确认归类边界；不要展开源码级深入分析。

## 2. 分类原则差异

- 按表象、终结 sink、寄存器 unit、典型模式聚类（例如普遍存在的单条 `RSP` address 读、x87 `ST0/ST1` 读、`FS_OFFSET` 读、变参前对齐 `R8/R10/R11` 读等）；优先正交、高杠杆类别。
- 需要识别两类互补的消除路径，但只做简单归类、不做深度归属：
  - 静态分析算法修复（修改 lifter C++ pass）；
  - Agent 语义覆盖工作流（`/sn640/NotDec-bin2llvm-Bench/scripts/run_agent_override.py` + `--semantic-hints`，面向变参调用点栈实参、外部原型、间接调用等静态无法 sound 判定的语义）。
  - 对变参/外部原型/间接调用，或 `agent/status.json` 显示 Agent 工作流已经跑过但未归零、零收益、耗时异常的问题，在日志中记录 Agent 工作流现状（未运行 / 已运行及表象指标）即可，最终归属判定留给 Reviewer。
- 粒度适中：一类问题对应一个 `logs/` 文件、一个分支、一个 Reviewer；不要合并无关类别，也不要为同一根因的不同优化等级建多个重复日志。

## 3. 日志模板差异

- 使用主仓库 `Dispatcher.md` §4 的日志模板，并在本仓库 `logs/` 下新建文件。
- 在本仓库日志中额外记录：
  - 来源基准的 commit sha；
  - Agent 工作流现状（若适用）：未运行或 `baseline -> agent`、`improved=...`、`wall_sec=...`，并引用对应 `agent/status.json`。
  - 代表性 `audit.txt` 摘要（reads / entry / range_entry / unobserved / sinks / units）与受影响 case 列表（节选）。
- 只写清问题现象、来源与复现方式，不要预设后续章节标题，后续章节由 Reviewer 自行追加。
- 本仓库复现方式模板：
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

## 4. 启动 Reviewer 差异

- 新建问题日志提交到本仓库的 `main`（而不是主仓库的 `v2`）。
- 按本仓库 `workflow/AGY-AGENT.md` 的路径/模板差异执行；通用预检、托管后台任务、并发 ≤4、任一任务退出后补位等仍按主仓库 `AGY-AGENT.md`。
- 每个 Reviewer 的提示词需使用本仓库差异：阅读本仓库 `workflow/Reviewer.md`、`AGENTS.md`、`Arch2.md`、`workflow/DSH-AGENT.md`，并明确要求它：
  - 先按本仓库 `workflow/Reviewer.md` 阶段 A 判定问题属于静态分析算法还是语义 override / Agent 工作流（若 Agent 工作流已跑过，先复盘未收敛/低效原因）；
  - 使用本仓库 `scripts/get-worktree.sh allocate <branch>` 获取独立 worktree；
  - 按本仓库 `workflow/Reviewer.md` 阶段 D 收尾：纯 bug 修复持 `worktrees/MERGE-LOCK` 后 `rebase main` + fast-forward，并释放 worktree；涉及 `Arch2.md` 分析阶段增减时禁止合并，写入 `worktrees/messages.md` 并保留 worktree；
  - 无需向 Dispatcher 汇报。
- 启动 Reviewer 时使用 `--add-dir /sn640/NotDec-bin2llvm-Bench`，输出到各自独立的 `/tmp/agy-reviewer-<topic>.jsonl` 与 `.err`。
- 主仓库 `Dispatcher.md` §6 的 `coreutils` → `NotDec-typerec-bench` 渐进导入流程不适用于本仓库。
