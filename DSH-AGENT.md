# dsh 命令行委派任务使用说明

适用版本：DSH 0.2.3-alpha.2（执行前用 `dsh --version` 核对）
默认权限：完全访问（danger-full-access）+ 无人值守（approval: never）

## 1. 这是什么

`dsh --profile headless` 在独立进程里运行一个 DSH agent 任务：它自己读文件、
跑命令、改代码，结束后打印结果并退出。没有 GUI、没有服务器、没有审批通道。
适合把一次性、边界清晰的任务外包给另一个 agent。

不适合：需要人边看边确认的任务、需要多轮追问的对话、需要 Web UI 的任务。

## 2. 默认权限与责任边界

本说明所有命令默认带：

    --permission-mode danger-full-access

该预设把沙箱设为 `danger-full-access`、审批策略设为 `never`（随附 profile 的定义）。
含义：

- agent 可以读写当前进程用户能访问的任何路径，执行任意命令，不会停下来询问。
- 没有文件沙箱兜底，任务文本里的范围约束就是唯一的护栏。
- 只在用户明确同意“完全权限”时使用。不确定时把上面那个参数换成
  `--permission-mode workspace-write`，其余命令不变。

## 3. 环境前提

1. `command -v dsh` 能找到可执行文件；找不到就停止并报告，不要自行安装。
2. `dsh --version` 记录版本。
3. 模型凭据：`DEEPSEEK_API_KEY` 必须在环境变量里，或在运行目录的 `.env`、
   或 `$DSH_HOME/.env`。headless 不读取 GUI 里保存的 key。
4. 在目标任务所在目录运行命令；该目录会成为会话的工作目录。
5. 首次使用 headless profile 会自动初始化，第一次启动会慢一些。

## 4. 最小可用调用

    cd /path/to/project

    dsh --profile headless \
      --permission-mode danger-full-access \
      --json - <<'TASK' > run.jsonl 2> run.err
    目标：把 src/parser.ts 里的 TODO 实现掉，并补单元测试。
    范围：只改 src/ 和 test/；不要动 CI 配置；不要 git push。
    验收：npm test 必须退出 0。
    汇报：改了哪些文件、跑了哪些命令、各自退出码、未完成项。
    TASK

    code=$?
    echo "exit=$code"

- `--json`：stdout 是逐行 JSON 事件，stderr 是 `dsh:` 诊断。
- 去掉 `--json`：stdout 只输出最终答案。
- `-` 表示任务从 stdin 读；省略任务参数且 stdin 不是终端时也从 stdin 读。
- 任务也可以直接当位置参数：`dsh --profile headless --permission-mode danger-full-access "任务文本"`。
  位置参数会原样作为任务，此时 stdin 不会被读取。
- `dsh headless ...` 是 `dsh --profile headless ...` 的等价简写。

## 5. 参数速查

| 参数 | 作用 | 备注 |
|---|---|---|
| `--permission-mode danger-full-access` | 选权限预设（沙箱 + 审批捆绑） | 完全权限；每次运行都要传 |
| `--approval-policy never` | 显式设审批策略 | danger-full-access 已含 never；防预设表被改过 |
| `--json` | stdout 输出事件流 | 需要进度/结构化结果时用 |
| `-` | 任务来自 stdin | 与位置参数二选一 |
| `--session-id <id>` | 续跑已有会话 | 见第 8 节 |
| `--add-dir <abs-dir>` | 额外可写目录 | 完全权限下不需要 |
| `--help` | 打印该命令帮助并退出 | 不运行任何东西 |

## 6. 任务文本模板

调用方写任务时按这五段写，能显著减少跑偏：

    目标：一句话说明要达成的结果。
    范围：允许修改的目录/文件；明确禁止的动作（git push、改 CI、删数据）。
    做法：先读什么、再改什么、最后跑什么。
    验收：必须通过的检查命令，以及判定标准（退出码 0 / 输出包含某字段）。
    汇报：工作目录、改动文件、检查命令与退出码、受阻或未运行项。

任务越像“工单”，一次跑完的概率越高。不要写“帮我看看这个仓库”这种开放式任务。

## 7. 判读结果

### 7.1 事件流

`--json` 模式下 stdout 依次可能出现：

    session       首行，携带 sessionId
    status        运行状态
    text          已提交的助手文本
    thinking      已提交的推理
    tool_call     工具调用
    tool_result   工具返回
    final         末行，最终答案 + 本轮终止原因
    error         runner 自身失败，通常没有 final

`text` / `thinking` 只在步骤提交时出现，不是逐 token 实时输出。

### 7.2 成功判据

同时满足才算成功：

1. 进程退出码为 0；
2. `final.reason.kind == "completed"`。

其他 kind（`aborted`、`blocked`、`error`、`max-tokens`、`interrupted`、`forked`）
都按“未完成/失败”报告，并说明是哪一种。

### 7.3 常见误读

- `error` 事件且没有 `final`：runner 没跑起来（参数、凭据、配置问题），不是任务失败。
- `tool_result` 里的 `completed` 只表示“工具返回了”，其中 shell 命令仍可能是非零退出。
- 事件里的长字段会被截断（单键 8 KiB、单行 32 KiB）；需要完整内容去会话日志里读。
- 退出码 1 且 stderr 是 `dsh: <code>: <message>`：配置或凭据错误，先修环境再重跑。

### 7.4 快速提取

    jq -c 'select(.type=="session" or .type=="final" or .type=="error")' run.jsonl

没有 `jq` 就取第一行和最后一行解析，或按行 `grep`。

## 8. 续跑同一个会话

    dsh --profile headless \
      --session-id "$SESSION_ID" \
      --permission-mode danger-full-access \
      --json - < followup.md > followup.jsonl 2> followup.err

前提：

- 上一次进程必须已经退出（包括被 kill 后，等它真正结束）。
- 会话必须不是 subagent 会话、有记录的工作目录、且当前 profile 组合了同一个 preset。
- 权限选项不会被保存，续跑时要重新传 `--permission-mode danger-full-access`。

不要在同一个会话上并行发两次；第二个调用会失败。

## 9. 超时与取消

- 建议外层加超时，例如 `timeout 1800 dsh ...`；没有 `timeout` 命令的平台用调用方的
  子进程超时能力。
- 超时/中断后：先确认进程退出，再决定是否续跑；被中断的轮次是 `aborted`，不算成功。
- 不要对失败、超时、被取消的运行自动重试；先读 `final.reason` / `error` 再判断。

## 10. 并发

- 一个会话同一时刻只允许一个写者。同一 `session-id` 并行调用会报
  “already owned by an active write handle”。
- 需要并行：不要传 `--session-id`，每路各跑一个新会话，各自记录 sessionId。
- 并行任务不要写同一个目录，否则 agent 之间会互相覆盖。

## 11. 常见现象与处理

| 现象 | 原因 | 处理 |
|---|---|---|
| `command not found: dsh` | PATH 问题 | 停止，报告，不要自行安装 |
| `dsh: <code>: <message>`，退出 1 | 凭据/配置/参数错误 | 按 code 修环境；不是任务失败 |
| 输出空行，退出 1 | 没有产生任何 assistant 消息 | 检查任务是否为空、模型是否可用 |
| 退出 0 但 `final.reason.kind != completed` | 轮次没正常闭合 | 按失败报告，不要重试 |
| `session ... already owned` | 同会话有别的进程在写 | 等它退出，或换新会话 |
| 事件里出现 `truncated` | 单条事件超限 | 去会话日志读完整内容 |
| 首次运行很慢 | headless profile 首次初始化 | 正常，不要中断 |
