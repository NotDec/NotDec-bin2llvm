# agy 无头模式（Headless Mode）命令行委派使用说明

Dispatcher 启动并行 Reviewer（或其他独立规划/编排型 Agent）时，阅读本文档了解 `agy -p` 无头模式的规范用法，直接按模板构造提示词并调用，**不要再额外写脚本包装**。当前仍在持续完善该工作流，如发现新的 CLI 边界现象应及时补充回本文档。

默认权限：无人值守自动放行（`--dangerously-skip-permissions`）+ 指定代理环境变量。

## 1. 这是什么

`agy -p`（等价 `--print` / `--prompt`）在独立进程里非交互式地运行一次完整的 Antigravity Agent 会话：它自己读代码、查文档、跑命令、调子工具（例如在独立 worktree 中委派 `dsh`），结束后输出结果并退出，无需 TUI、无需人工点击确认。

适合：需要自主理解架构、深度排查根因、拆分计划并驱动 `dsh` 执行与审核的 **Reviewer Agent**，可同时并发启动任意多个实例。

不适合：需要人在交互界面实时逐轮拍板的开放式讨论（遇到架构级变更应由无头 Reviewer 汇报后交回 Dispatcher/用户决策）。

## 2. 必须携带的代理、模型与权限配置

本机运行 `agy` 无头模式**必须**按如下方式显式传入代理环境变量与 `--dangerously-skip-permissions`。模型按 Reviewer 两段式切档选用（2026-12-10 定，**同一会话内切档**，不是新开会话）：

- **阶段一（根因定位+规划）**：`--model gemini-4-neon-high` 启动会话，只做到规划写入日志后退出；
- **阶段二（驱动 `dsh` 执行+审计+合流收尾）**：在**同一 `conversation_id`** 上用 `-r` 续跑并切档 `--model gemini-4-hydrogen-high --effort high`，从规划处继续阶段 C/D。已实测（2026-12-10 探针）：`-r` + `--model gemini-4-hydrogen-high` 时 `init.model` 为 hydrogen、同会话上下文可回忆，SUCCESS。此前"新开会话接续"的做法因冷启动重读规范/规划/diff 成本过高已被回退（`6b98c28`），禁止再用新会话接续阶段二。

阶段一在同一会话内已完整阅读 `AGENTS.md`、`Arch2.md`、`workflow/Reviewer.md`、`workflow/DSH-AGENT.md`（文档不得只读一部分），阶段二在该会话上下文内继续，无需重读。

```bash
HTTP_PROXY=http://10.12.190.56:8010 \
HTTPS_PROXY=http://10.12.190.56:8010 \
NO_PROXY=127.0.0.1,localhost,::1 \
agy --model gemini-4-neon-high --dangerously-skip-permissions ...
```

含义与约束：

- `HTTP_PROXY` / `HTTPS_PROXY` / `NO_PROXY` 确保 `agy` 正常访问模型服务且不干扰本机回环流量；
- `--dangerously-skip-permissions` 将会话权限设为 `always-proceed`，所有工具调用自动放行，不阻塞等待确认；
- 无沙箱拦截，提示词中的职责边界与 worktree 隔离规范就是主要护栏；若只需纯只读排查，可改用 `--mode plan` 并去掉 `--dangerously-skip-permissions`。

## 3. 环境前提与预检（Preflight）

1. `command -v agy` 可找到可执行文件（当前路径 `/home/wjk/.local/bin/agy`）；找不到则停止并报告。
2. `agy --version` 记录版本（当前验证版本：`1.5.23`）。
3. 在目标仓库目录运行命令（该目录自动成为会话的 `cwd`）；若 Reviewer 需要同时读写基准目录（如 `/sn640/NotDec-bin2llvm-Bench`），通过 `--add-dir` 加入工作区。

### 3.1 预检（批量派发前必跑一次）

```bash
command -v agy && agy --version
timeout 90 env \
  HTTP_PROXY=http://10.12.190.56:8010 \
  HTTPS_PROXY=http://10.12.190.56:8010 \
  NO_PROXY=127.0.0.1,localhost,::1 \
  agy --model gemini-4-neon-high \
      --dangerously-skip-permissions \
      --disable-slash-commands \
      --output-format json \
      --print-timeout 60s \
      -p "只回答 OK，不要调用任何工具，不要修改任何文件。" \
      > /tmp/agy-ping.json 2> /tmp/agy-ping.err
echo "exit=$?"
cat /tmp/agy-ping.json
```

只有 `exit=0` 且 JSON 中 `.status == "SUCCESS"` 时，才继续批量启动正式 Reviewer。

## 4. 最小可用调用与多行提示词写法

> **重要语法陷阱**：`-p`（`--print`）是一个**带字符串参数的 flag**，会把紧跟在后面的 token 直接当成提示词。因此**严禁**把 `--output-format` 等其他选项写在 `-p` 后面（否则会报 `Error: -p took "--output-format" as its prompt` 并以退出码 `2` 失败）。请始终把所有选项写在前面，把 `-p "$PROMPT"` 放在最后。

推荐的稳定调用模板（`stream-json` 便于观测长任务进度）：

```bash
cd /sn640/NotDec/external/NotDec-bin2llvm

PROMPT=$(cat <<'TASK'
请先完整阅读 workflow/Reviewer.md、AGENTS.md、Arch2.md 与 workflow/DSH-AGENT.md，严格按 Reviewer 角色规范处理以下问题日志：
- 问题日志：logs/YYYYMMDD-NN-<topic>-plan.md
- 建议分支名：fix/<topic>

边界要求：
- 不要亲自修改 C++ 源码或测试代码，所有代码改动必须通过 scripts/get-worktree.sh allocate 分配独立 worktree 后交由 dsh 执行；
- 纯 bug 修复审完后按 workflow/Reviewer.md 阶段 D 情况 1 持 worktrees/MERGE-LOCK 执行 rebase + fast-forward 合并到 main 并释放 worktree；
- 若涉及 Arch2.md 分析阶段增减，按情况 2 将细节写入该日志、在 worktrees/messages.md 末尾追加一行待审批提示、保留 worktree 不释放。
TASK
)

env \
  HTTP_PROXY=http://10.12.190.56:8010 \
  HTTPS_PROXY=http://10.12.190.56:8010 \
  NO_PROXY=127.0.0.1,localhost,::1 \
  agy --model gemini-4-neon-high \
      --dangerously-skip-permissions \
      --disable-slash-commands \
      --add-dir /sn640/NotDec-bin2llvm-Bench \
      --output-format stream-json \
      -p "$PROMPT" \
      > /tmp/agy-reviewer-<topic>.jsonl 2> /tmp/agy-reviewer-<topic>.err
code=$?
echo "exit=$code"
```

- 仅需最终汇总、不关心过程事件时，可把 `--output-format stream-json` 换成 `--output-format json`。
- 空提示词 `-p ""` 会立即以退出码 `1` 失败（`Error: empty prompt`）。

## 5. 参数速查

| 参数 | 作用 | 备注 |
|---|---|---|
| `--dangerously-skip-permissions` | 自动放行全部工具权限 | 无人值守必传 |
| `-p <text>` / `--print <text>` | 无头模式执行单次提示词 | **必须放最后**，且直接跟提示词字符串 |
| `--output-format stream-json` | stdout 输出逐行 NDJSON 事件流 | 推荐用于长任务进度观测 |
| `--output-format json` | stdout 结束时输出单个 JSON 对象 | 适合短任务或结构化抓取 |
| `--output-format text` | stdout 只输出纯文本最终回答 | 默认值 |
| `--disable-slash-commands` | 禁用 print 模式下的斜杠命令/skill 展开 | 推荐始终携带，防止提示词中的 `/xxx` 被误解析 |
| `--add-dir <abs-dir>` | 额外加入工作区目录（可重复） | 例如 `--add-dir /sn640/NotDec-bin2llvm-Bench` |
| `--print-timeout <dur>` | 无头模式内部超时（如 `60s`、`45m`） | 默认 `0s`（不限时），建议略小于外层 `timeout` |
| `-r <id>` / `--resume <id>` | 续跑指定 `conversation_id` 的会话 | 见第 8 节 |
| `--model <id>` | 指定本次会话模型 | 可用 `agy models` 查询；不传则用默认配置 |
| `--effort <lvl>` | 指定推理强度 | `low\|medium\|high\|xhigh\|max` |
| `--mode <mode>` | 执行模式（`accept-edits\|auto\|plan`） | 与 `--dangerously-skip-permissions` 区分使用 |
| `--log-file <path>` | 覆盖 CLI 调试日志路径 | 排障用 |
| `--help` | 打印完整帮助 | 不启动会话 |

## 6. 任务提示词模板（Dispatcher -> Reviewer，两段同会话切档）

Dispatcher 按两段式启动 Reviewer：同一会话先以 neon 档做阶段一（提示词 A），阶段一退出后以 `-r` 同会话切 hydrogen 档续跑阶段二（提示词 B）。会话上下文（已完整读过的规范、根因分析脉络）全程保留，不新开会话、不重读文档。

**提示词 A（阶段一启动，neon-high）**：

```text
角色：先完整阅读 workflow/Reviewer.md、AGENTS.md、Arch2.md 与 workflow/DSH-AGENT.md，严格按 Reviewer 规范执行。
任务：接管问题日志 logs/YYYYMMDD-NN-<topic>-plan.md（分支建议名：fix/<topic>），仅执行阶段 A（根因定位）与阶段 B（申请独立 worktree 并把根因分析、修改规格、工单拆分写进该日志）。
交接：阶段 B 规划写完后立即结束并退出，不要驱动 dsh、不要改代码；后续将在同一会话切档续跑阶段 C/D。最终回复只需摘要根因结论与规划所在位置。
边界：
  - 仅聚焦本日志登记的这一类问题，不要顺手处理其他类别问题；
  - 不亲自改代码/测试；阶段 B 按规范用 scripts/get-worktree.sh allocate 分配独立 worktree 并在该 worktree 的日志中写入规划（worktree 保持锁定待续跑）；
  - 若判断涉及 Arch2.md 分析阶段增减，在规划中写明并同样在阶段 B 后退出（由切档续跑按情况 2 收尾）。
```

**提示词 B（阶段二切档续跑，hydrogen-high + --effort high，同会话 `-r`）**：Dispatcher 先从阶段一输出提取会话 id（`jq -r 'select(.event=="result") | .result.conversation_id' /tmp/agy-reviewer-<topic>.jsonl`，取不到则取 `init` 事件的），再以 §8 续跑命令形切档启动（`--model gemini-4-hydrogen-high --effort high ... -r "$CONVERSATION_ID" -p "$PROMPT_B"`，输出至 `/tmp/agy-reviewer-<topic>-phase2.jsonl`）：

```text
（同一会话切档续跑，无需重读已读规范）继续本日志的阶段二：通读 logs/YYYYMMDD-NN-<topic>-plan.md 中你刚写入的根因分析与规划，从阶段 C 起续完（驱动 dsh 执行、二次审计、阶段 D 收尾）。你已分配并锁定的 worktree 是 <WT 路径、分支 fix/<topic>>，直接在其中续工，禁止重新 allocate。
边界：
  - 仅聚焦本日志登记的这一类问题，不要顺手处理其他类别问题；
  - 不亲自改代码/测试，所有实现按 workflow/DSH-AGENT.md 委派 dsh 执行，dsh 任务期间不编辑该 worktree 任何文件；
  - 规划若经核对不可行，先在日志末尾追加差异说明再调整工单，不要另开新计划文件；
  - 严格按 workflow/Reviewer.md 阶段 D 收尾：
    1) 纯 bug 修复：审后持 worktrees/MERGE-LOCK 执行 rebase main + main fast-forward（禁止 merge commit），完成后释放锁与 worktree；
    2) 涉及 Arch2.md 分析阶段增减：禁止合并，把细节写进 logs/ 对应日志，在 worktrees/messages.md 末尾追加一行待审批记录，保留 worktree 不释放。
验收：通过相关单测 + 复现命令指标改善 + LLVM 22 verify 通过 + 真实 IR 语义抽检。无需向 Dispatcher 汇报。
```

## 7. 判读结果

### 7.1 `stream-json` 事件流

`--output-format stream-json` 下 stdout 逐行输出 NDJSON：

- `event == "init"`：首行，包含 `conversation_id`、`init.cwd`、`init.tools`、`init.permission_mode`；
- `event == "step_update"`：过程事件，包含 `step_update.step_index`、`state`（`ACTIVE` / `DONE`）、`step_type`（`user_input` / `agent_response` / `tool`）、`tool_name`、`tool_info`、`text_delta`、`usage`；
- `event == "result"`：末行，包含 `result.conversation_id`、`result.status`、`result.response`、`result.duration_seconds`、`result.num_turns`、`result.usage`（失败时含 `result.error` / `result.finished_reason`）。

### 7.2 成功判据

同时满足才算成功：

1. 进程退出码为 `0`；
2. 终结结果 `status == "SUCCESS"`：
   - `stream-json`：`jq -e 'select(.event=="result") | .result.status == "SUCCESS"' run.jsonl >/dev/null`
   - `json`：`jq -e '.status == "SUCCESS"' run.json >/dev/null`

### 7.3 快速提取与进度观测

提取会话 ID 与最终状态：

```bash
jq -c 'select(.event=="init" or .event=="result")' /tmp/agy-reviewer-<topic>.jsonl
```

提取最终回答文本：

```bash
jq -r 'select(.event=="result") | .result.response' /tmp/agy-reviewer-<topic>.jsonl
```

后台运行中做单次进度快照（不要在循环里高频轮询）：

```bash
tail -n 10 /tmp/agy-reviewer-<topic>.jsonl | jq -c '{event, step: .step_update.step_index, type: .step_update.step_type, state: .step_update.state, tool: .step_update.tool_name}'
```

## 8. 续跑同一个会话

当需要对某个 Reviewer 补充指令或追问时，用首次运行输出的 `conversation_id` 续跑：

```bash
env \
  HTTP_PROXY=http://10.12.190.56:8010 \
  HTTPS_PROXY=http://10.12.190.56:8010 \
  NO_PROXY=127.0.0.1,localhost,::1 \
  agy --model gemini-4-neon-high \
      --dangerously-skip-permissions \
      --disable-slash-commands \
      --output-format stream-json \
      -r "$CONVERSATION_ID" \
      -p "$FOLLOWUP_PROMPT" \
      > /tmp/agy-reviewer-<topic>-followup.jsonl 2> /tmp/agy-reviewer-<topic>-followup.err
```

注意：

- 必须等上一次进程完全退出后再续跑，严禁对同一个 `conversation_id` 并发发送请求；
- 续跑时需重新传入代理环境变量与 `--dangerously-skip-permissions`；
- 本节示例的 `--model gemini-4-neon-high` 与所续会话的原模型档位保持一致；**续跑切档已被实测可行**（2026-12-10 探针：neon 会话 1 轮后以 `-r` + `--model gemini-4-hydrogen-high --effort high` 续跑，`init.model` 为 hydrogen 且能回忆上一轮内容，`SUCCESS`）——Reviewer 两段式即用此法在阶段 B 后切档（见 §2/§6）。另注意：`agy` CLI 没有 fork/分支会话的功能（`agy conversations` 只有 `list`/`clean`/`compact`），同一会话只能串行 `-r` 续跑，不能从一个会话分叉出多个并行子会话。

## 9. 长任务运行与中断恢复

- **默认不加外层 `timeout` 与 `--print-timeout`**（`--print-timeout` 默认 `0s` 即等待回合自然完成），避免包含多轮 `dsh` 迭代与构建验收的 Reviewer 在收尾前被误杀；
- **Dispatcher 应以托管后台任务方式启动**（通过 `run_command` 直接前台运行上述命令并由工具自动转后台，不要用 `nohup ... &` 脱离进程），这样任一 Reviewer 结束时会自动唤醒 Dispatcher 补位派发下一个任务；
- 若因网络/API 报错或手动中断提前退出，**不要盲目重开丢弃已有进度**：
  1. 先查 `scripts/get-worktree.sh status` 确认该 Reviewer 分配的 worktree 与分支状态；
  2. 查看对应 `.jsonl` 末尾与 worktree 中的 `git status -s`、`git log -n 3` 以及问题日志，判断是否已完成大部分工作；
  3. 优先用 `-r "$CONVERSATION_ID"` 续跑接续原进度收尾，或在确认无需保留时清理/回收 worktree 另起新会话。

## 10. 并发规范

- 每次不传 `-r` 启动的 `agy -p` 都会创建全新的独立 `conversation_id`，可并发启动多个 Reviewer；
- **并发上限建议**：Dispatcher 同时启动的 `agy` Reviewer **最多不超过 4 个**，避免同时争夺过多 CPU/内存与构建资源；两段式同一会话串行接力（阶段二在阶段一退出后以 `-r` 切档续跑同一会话），并发计数按当前在跑的 `agy` 进程数合计 ≤4；
- **并发护栏**：
  1. 每个 Reviewer 使用独立的 `/tmp/agy-reviewer-<topic>.jsonl` 与 `.err` 文件；
  2. 每个 Reviewer 只负责一个独立的 `logs/` 问题文件，并通过 `scripts/get-worktree.sh allocate <branch>` 获取独占 worktree，绝不在主 worktree 中直接改代码；
  3. 对主仓库 `main` 的线性 fast-forward 合流由 Reviewer 持 `worktrees/MERGE-LOCK` 锁串行完成（见 `workflow/Reviewer.md`），避免并发推进 `main` 竞争；
  4. 避免多路同时重链大型二进制 `notdec-native-llvm` 争抢内存（分析与小单测可安全并行）。

## 11. 常见现象与处理

| 现象 | 原因 | 处理 |
|---|---|---|
| `Error: -p took "--output-format" as its prompt`（退出 2） | `-p` 写在了其他 flag 前面 | 把所有 flag 放到前面，最后写 `-p "$PROMPT"` |
| `Error: empty prompt`（退出 1） | `-p ""` 或未给 `-p` 传非空内容 | 检查变量 `$PROMPT` 是否非空 |
| 网络连接超时 / TLS 失败 | 缺少代理环境变量 | 确认按 §2 传入 `HTTP_PROXY`、`HTTPS_PROXY`、`NO_PROXY` |
| `FAILED_PRECONDITION (code 400): User location is not supported`（全部模型一致、0 token） | 代理出口区域不受模型 API 支持（2026-12-10 实测：旧 socks5 代理 `172.19.193.39:7891` 出口区域全灭，neon/hydrogen/carbon 无一例外；同一时刻 HTTP 代理 `10.12.190.56:8010` 出口正常） | 按 §2 改用 `http://10.12.190.56:8010`，并对 neon 与 hydrogen 各做一次 §3.1 ping 复核 |
| 提示词中的 `/xxx` 触发异常展开 | 未禁用 print 模式斜杠展开 | 始终携带 `--disable-slash-commands` |
| 退出 124（超时） | 外层 `timeout` 先触发 | 按 §9 查 `get-worktree.sh status` 与 `.jsonl` 末尾，勿盲目重跑 |
| 退出 0 但 `status != "SUCCESS"` | 回合异常结束或内部超时 | 读 `result.error` / `result.finished_reason` 再决定是否 `-r` 续跑 |
