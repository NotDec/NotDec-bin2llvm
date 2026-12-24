# agy 无头模式（Headless Mode）命令行委派使用说明（NotDec-bin2llvm 差异）

先完整阅读主仓库同名文档：`/sn640/NotDec/workflow/AGY-AGENT.md`。
主仓库文档中的预检、权限/代理/模型约定、调用模板、成功判据、并发（≤4）和默认不加外层 timeout 等规则默认适用；本文件只列 NotDec-bin2llvm 的差异，以及主仓库文档未展开、但本仓库验证过的 CLI 细节。

## 1. 仓库与路径差异

- 工作目录：`/sn640/NotDec/external/NotDec-bin2llvm`，基底分支 `main`。
- Reviewer 必读 `Arch2.md` 而不是 `Arch.md`；问题日志在本仓库 `logs/`。
- 基准目录是 `/sn640/NotDec-bin2llvm-Bench`；启动 Reviewer 时使用 `--add-dir /sn640/NotDec-bin2llvm-Bench`。
- worktree 分配/回收脚本：`/sn640/NotDec/external/NotDec-bin2llvm/scripts/get-worktree.sh`；槽位为顶层 `worktrees/NotDec-bin2llvm1...`（按需自动新建，无固定数量上限）；基底 `main`，合并锁为 `worktrees/MERGE-LOCK`。
- 并发时避免多路同时重链大型 `notdec-native-llvm`；小单测可以安全并行。
- 不适合需要人在交互界面实时逐轮拍板的开放式讨论；架构级变更由无头 Reviewer 汇报后交回 Dispatcher/用户决策。
- 主仓库 `AGY-AGENT.md` §4 的 Reviewer 调用模板可以照用，只需替换以下内容：
  - `cd /sn640/NotDec` → `cd /sn640/NotDec/external/NotDec-bin2llvm`
  - `Arch.md` → `Arch2.md`
  - `v2` → `main`
  - `/sn640/NotDec-typerec-bench` → `/sn640/NotDec-bin2llvm-Bench`
  - 本仓库 `workflow/Reviewer.md` 与 `workflow/DSH-AGENT.md` 是差异说明，读取时先读主仓库同名文档、再读本仓库差异文件。
- 本仓库提示词还要求 Reviewer 先按本仓库 `workflow/Reviewer.md` 阶段 A 判断问题属于静态分析算法修复还是语义 override / Agent 工作流改进；若涉及 Agent 工作流且之前已跑过，先复盘未收敛或低效原因再规划改进。
- 本仓库提示词的验收要求：相关单测 + 复现命令指标改善 + LLVM 22 verify 通过 + 真实 IR 语义抽检。

## 2. 补充的通用 CLI 细节（主仓库文档未展开）

以下内容适用于本仓库；若主仓库文档已有相同规则，以主仓库为准。

- `--output-format`：`stream-json`（逐行 NDJSON，推荐长任务）、`json`（结束时单个 JSON 对象）、`text`（默认纯文本）。
- `stream-json` 事件：`init`（首行，含 `conversation_id`、`init.cwd`、`init.tools`、`init.permission_mode`）、`step_update`（过程，含 `step_index`、`state`、`step_type`、`tool_name`、`text_delta`、`usage`）、`result`（末行，含 `conversation_id`、`status`、`response`、`duration_seconds`、`num_turns`、`usage`，失败时含 `error`/`finished_reason`）。
- 成功判据为退出码 0 且 `status == "SUCCESS"`：`stream-json` 用 `jq -e 'select(.event=="result") | .result.status == "SUCCESS"' run.jsonl`，`json` 用 `jq -e '.status == "SUCCESS"' run.json`。
- 其他参数说明：
  - `--print-timeout <dur>` 默认 `0s`（不限时）；需要内部超时时应略小于外层 `timeout`。
  - `--mode plan` 可用于只读排查，此时可去掉 `--dangerously-skip-permissions`。
  - `--effort <lvl>` 只在需要临时调节推理强度时使用；不要把不同档位与模型 id 内的档位重复叠加。
  - `--log-file <path>` 用于排障；`--help` 只打印帮助，不启动会话。
- `-p` 的语法陷阱：所有其他 flag 必须写在 `-p` 前面，`-p "$PROMPT"` 放最后；空提示词（`-p ""`）会以退出码 1 失败。
- 续跑：等上一次进程完全退出后用 `-r "$CONVERSATION_ID"` 串行续跑，重新传代理和 `--dangerously-skip-permissions`；同一 `conversation_id` 不能并发请求；CLI 没有 fork/分支会话功能；续跑尽量保持原模型档位。
- 长任务/恢复：默认不加外层 `timeout` 与 `--print-timeout`，以托管后台任务方式启动；中断后先查 `scripts/get-worktree.sh status`、对应 `.jsonl` 末尾和 worktree 中的 `git status -s`、`git log -n 3` 与问题日志，再决定续跑或另起，不要盲目重开丢弃进度。
- 常见现象：
  - `Error: -p took "--output-format" as its prompt`（退出 2）：调整 flag 顺序。
  - `Error: empty prompt`（退出 1）：检查 `$PROMPT` 是否为空。
  - 网络连接超时 / TLS 失败：检查代理环境变量。
  - `FAILED_PRECONDITION (code 400): User location is not supported`：当前代理出口区域不受模型 API 支持，切换可用 HTTP 代理后重新预检。
  - 退出 124：外层超时触发，按中断处理。
  - 退出码 0 但 `status != "SUCCESS"`：读 `result.error` / `result.finished_reason` 再决定是否续跑。
