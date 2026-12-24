# Reviewer 工作流提示词与职责规范（NotDec-bin2llvm 差异）

先完整阅读主仓库同名文档：`/sn640/NotDec/workflow/Reviewer.md`。
主仓库文档中的通用职责边界、二次审计、worktree/合流流程默认适用；本文件只列 NotDec-bin2llvm 的差异。

## 1. 职责与必读差异

- 本仓库 Reviewer 接管 Dispatcher 建档的单一问题日志；不需要向 Dispatcher 汇报，收尾后直接退出。
- 动手前阅读 `AGENTS.md`、`Arch2.md`、本仓库 `workflow/DSH-AGENT.md`；如问题涉及模式匹配类 pass（序言/尾声/变参/帧指针/栈 canary/x87/常量除法等），还必须先读 `docs/MatchingCompiler.md`。
- 不得亲自修改 `include/`、`lib/`、`tools/`、`tests/` 或 `/sn640/NotDec-bin2llvm-Bench/scripts/` 下的代码、测试与脚本；非 `logs/` 文档仍按主仓库规则由 Reviewer 亲自维护，绝不交给 `dsh`。Reviewer 直接编辑本任务对应的现有 `logs/` 文件，用于追加归属判定、根因分析、修改规格与验收结果。
- 根因分析必须先使用 `--register-read-audit`、`--register-read-trace`、stage `.bc` 快照与反汇编/debug-info 对照真实源码语义；禁止基于表象打不 sound 的特判补丁。
- 寄存器值表示与术语遵守 `AGENTS.md` 的硬性准则（接口值 > 寄存器读 > `notdec.unknown`；不用 poison/undef 占位；边界两侧位闭合；术语按 `Terms.md`）。
- 基底分支是 `main`，架构文档是 `Arch2.md`；不要套用主仓库的 `v2` / `Arch.md` 路径。

## 2. 阶段 A：归属判定差异

- 阅读分派的问题日志并运行复现命令；用 `--register-read-trace`、stage `.bc` 快照、反汇编/debug-info 定位真实根因。
- 归属判定需区分两条路径：
  - **路径 1 — 静态分析算法问题**：可由通用静态分析规则 sound 解决（寄存器活跃性/接口裁剪、栈帧与补位槽静态规则、callee-saved/序言识别、控制流/路径敏感性、默认外部原型表补全等）。先按静态修复路径定位 C++ 根因，并判断是否涉及 `Arch2.md` 中的分析阶段增减。
  - **路径 2 — 语义 override / Agent 工作流问题**：静态分析无法 sound 判定的语义缺失（变参调用点栈实参字节数 D、未知/动态格式串、间接调用签名、特定 ABI 边界等）。必须检查代表性 case 的 `cases/<compiler>/<opt>/<name>/agent/` 下是否有 `status.json`、`dsh.jsonl`、`semantic-hints.json`、`baseline_audit.txt`、`audit.txt`、`rerun.log`：
    - 若尚未跑过：评估现有 `--register-read-audit`、证据生成、`--semantic-hints` schema 与 `run_agent_override.py` 是否足够；必要时先在单 case 上试跑观察瓶颈。
    - 若已经跑过但未解决 / 仅部分改善 / 耗时或 token 过高：复盘此前 Agent 流程为什么没跑出来或效率低（常见根因：`semantic override hints` 因果性不足指错调用点、跨 stage `block` 名失配导致静默 no-op、缺少工具化证据包、schema 表达力不足、`run_agent_override.py` 缺少 triage/隔离/一键验证，或残留读已触及 lifter 静态限制等），再规划工具侧与 Bench 侧的改进。
    - 所有具体代码、脚本、测试与工作流改动仍拆单交给 `dsh` 执行。
- 若问题实际涉及算法变动或分析步骤增减，仍按主仓库规则先与用户讨论确认，不直接合并。

## 3. 阶段 B：worktree 与规划差异

- worktree 脚本：`/sn640/NotDec/external/NotDec-bin2llvm/scripts/get-worktree.sh allocate <branch>`；基底为 `main`，槽位为顶层 `worktrees/NotDec-bin2llvm<N>`；池内每槽位有独立 `build/` 缓存。不要在主 worktree 中编辑。
- 在 `$WT/logs/YYYYMMDD-NN-<topic>-plan.md` 末尾追加分析；写明精确根因（文件、函数、行号）、允许修改文件白名单与参考行号段、soundness 护栏、正/负例单测规格，再拆成 1 个或多个聚焦工单。

## 4. 阶段 C：dsh 调用与审计差异

- 调用 `dsh` 时使用本仓库 `workflow/DSH-AGENT.md` 的差异（默认用 `env -u ...` 清除继承代理）；其余通用调用规则按主仓库文档和系统级通用文档。
- 工单中额外要求：对 `/sn640/NotDec-bin2llvm-Bench/scripts/` 等非 git 管理目录的修改也要完成 diff 审计、复测验证，并在日志记录修改路径与验收结论；在 `$WT` 中完成本地提交，提交信息使用 conventional commits。
- 证据包与审计回读按本仓库 `workflow/DSH-AGENT.md` 的差异；代表 case 选 1 个做增量重跑与 `--register-read-audit`/真实 IR 语义核对。
- 其他阶段 C 规则（dsh 运行时不得编辑该 worktree、强制二次审计、提交前只读 `dsh` 复审等）与主仓库一致。

## 5. 阶段 D：收尾差异

- **情况 1（简单 Bug 修复，不涉及 `Arch2.md` 分析阶段增减）**：按主仓库阶段 D 情况 1 流程，使用本仓库 `MAIN_REPO=/sn640/NotDec/external/NotDec-bin2llvm`、基底 `main`、`worktrees/MERGE-LOCK`；合并前脏文件检查只豁免 `Prompts.md`（主仓库还豁免 `Prompt.md`）；`git -C "$WT" rebase main` 后在主 worktree `git merge --ff-only`，禁止 merge commit；完成后 `free` worktree 并删除分支。
- **情况 2（涉及 `Arch2.md` 分析阶段增减）**：禁止直接合并；将完整架构分析、方案权衡等写入 `$WT/logs/YYYYMMDD-NN-<topic>-plan.md`（并在 `$WT` 分支上提交保存），按主仓库规则在 `/sn640/NotDec/external/NotDec-bin2llvm/worktrees/messages.md` 追加一行审批记录，保留 worktree 不释放。
- 本仓库 Reviewer 不向 Dispatcher 汇报；收尾后直接结束。
