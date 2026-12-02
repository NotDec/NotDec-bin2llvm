# dsh 命令行委派任务使用说明

用户明确指定的时候，只需要规划，不要实际去做，而是将规划的步骤分解，交由dsh去执行。阅读本文档了解dsh的用法。当前还在完善这种工作模式，因此也可以改进DSH-AGENT.md的内容。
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
3. 模型凭据：`DEEPSEEK_API_KEY`（或自定义 provider 对应的 `apiKeyEnv`，如 `OPENCODE_GO_API_KEY`）必须在环境变量里，或在运行目录的 `.env`、
   或 `$DSH_HOME/.env`。
   - **原因**：`headless` profile 默认把 `@deepseek-ai/dsh-credentials-local` 设为 `disabled: true`（可用 `dsh --profile headless --dump-config` 确认），因此不会读取 Web/GUI 里保存的 key。
   - 若本机 Web profile 配置了自定义 provider（例如 `~/.dsh/profiles/web/cordis.patch.yml` 中的 `opencode-go`），可在调用时追加 `--patch ~/.dsh/profiles/web/cordis.patch.yml`，并同样通过环境变量 / `.env` / `$DSH_HOME/.env` 提供该 provider 声明的 `apiKeyEnv`。
4. 在目标任务所在目录运行命令；该目录会成为会话的工作目录。
5. 首次使用 headless profile 会自动初始化，第一次启动会慢一些。

### 3.1 预检（Preflight，派发正式工单前必跑）

在连续委派多个工单之前，先做一次只读预检，避免环境/凭据问题浪费规划与等待时间：

    command -v dsh && dsh --version
    timeout 60 dsh --profile headless \
      --permission-mode danger-full-access \
      --json "只回答 OK，不要调用任何工具，不要修改任何文件。" \
      > /tmp/dsh-ping.jsonl 2> /tmp/dsh-ping.err
    echo "exit=$?"
    tail -n 3 /tmp/dsh-ping.jsonl

只有 `exit=0` 且 `final.reason.kind == "completed"` 才继续派发正式工单；若返回 `dsh: MISSING_CREDENTIAL`（退出 1），先配置 `DEEPSEEK_API_KEY`（环境变量、工作目录 `.env` 或 `$DSH_HOME/.env`）再启动。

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

### 6.1 本仓库（NotDec-bin2llvm）工单附加规范与验收闭环

在本仓库通过 `dsh` 执行多步迭代时，主 agent（规划/编排者）与 `dsh`（执行者）应遵守以下协作约定：

1. **轻量分级验收与增量构建（提速关键）**：
   - **默认只编跑目标小单测**：工单内优先只编并运行目标单元测试二进制（如 `ninja -C build native_register_demand_test native_register_interface_test` + 直接运行 `build/bin/...`，秒级完成、无需重链 559 MB 的 `notdec-native-llvm`）；代码全部写完后再统一编译一次，避免改几行就重链；
   - **禁止工单内自行加跑全量检查**：明确告知 `dsh` 不要自行加跑全量 `ctest`、不要为了复现已知既有失败（如 `#12 notdec.register_elimination.core`）而回退 `HEAD` 重编；
   - **大二进制按里程碑或微型抽取验证**：整包 `hexx64` + `llvm-as`/`verify`/`--register-read-audit` 由编排者在阶段性合流后统一跑，不必在每个小工单内重复；若需在工单内验证单个真实函数，可用 LLVM 22 `llvm-extract` 从快照抽取微型 `.bc` 秒级运行；
   - **必须指定精确快照与真实 fixture 路径**：
     - 涉及 `hexx64` 增量跑时，Phase 1 起跑用 `/tmp/phase0-base-snap/001-stack-frame-rewrite-after.bc` + `--start-stage local-register-ssa`（切勿用 `000-instcombine-after.bc` 跳过 `stack-frame-rewrite`）；若仅修改 Phase 2/3，优先复用最新缓存的 `local-register-ssa-after.bc` + `--start-stage register-interface-rewrite`（~30s）；
     - `fortune` 测试二进制真实路径为 `tests/fixtures/native/downloads/fortune-x86_64/usr/games/fortune` 与 `tests/fixtures/native/downloads/fortune-i386/usr/games/fortune`；
   - **LLVM 22 校验**：只能用 `/sn640/NotDec/llvm-22.1.0.obj/bin/llvm-as` 与 `opt -passes=verify`，禁止使用系统 `llvm-as`/`opt`。
2. **工单必须写明精确行号、`git` 与文件修改边界**：
   - 在工单“做法”中标出待读文件的精确行号段，提示 `dsh` 不要通读几千行全文件，减少无效推理轮次；
   - 明确列出允许修改的文件/目录，明确禁止 `git commit`（由编排者审完后提交）与 `git push`；
   - **每单默认新开独立 session**（不复用 `--session-id`），避免上下文膨胀与旧假设污染。
3. **单工单单目标（先溯源再拆单）**：
   - 拆单前先由编排者用 `--register-read-audit`、`--register-read-trace` 和真实 IR 抽查定位根因；不要把无关问题塞进同一个 `dsh` 会话；
   - 若两个独立根因改动文件集零交集，可利用主/副双 worktree 并行派发（见 §10）。
4. **编排者强制二次审计（不盲信 `dsh` 自报结果）**：
   每轮 `dsh` 退出后，编排者必须依次核查：
   - 退出码为 `0` 且 `final.reason.kind == "completed"`；
   - 读实际 `git diff`（检查是否引入不 sound 的特判、是否触碰越界文件、是否遗漏边界条件）；
   - 独立复核关键单测/指标与抽查真实 IR 语义；
   - 通过后再提交并把结果记入对应 `logs/` 规划文件；未通过则开新聚焦工单精准纠偏。

### 6.2 本机已验证稳定调用模板

```bash
timeout 1800 env -u LD_PRELOAD dsh --profile headless \
  --patch /home/wjk/.dsh/profiles/web/cordis.patch.yml \
  --permission-mode danger-full-access \
  --approval-policy never \
  --json - <<'TASK' > /tmp/dsh-task.jsonl 2> /tmp/dsh-task.err
...
TASK
```

- 必须加 `env -u LD_PRELOAD`（避开宿主 `libproxychains.so.4` 引发的 Node TLS `ECONNRESET`）；
- 轻量单测工单用 `timeout 1200`–`1800` 即可，含 `hexx64` 整包验证的复杂工单用 `timeout 2400`。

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

- `error` 事件且没有 `final`，**或** `final.reason.kind == "error"` 且 `final.reason.error.code` 为 `MISSING_CREDENTIAL` 等配置错误码（DSH `0.2.2-rc.1` 实测在缺凭据时会同时输出 `status`、`final(reason.kind="error")` 与 stderr `dsh: MISSING_CREDENTIAL: ...`）：均属于 runner/环境未就绪，不是任务本身失败。
- `tool_result` 里的 `completed` 只表示“工具返回了”，其中 shell 命令仍可能是非零退出。
- 事件里的长字段会被截断（单键 8 KiB、单行 32 KiB）；需要完整内容去会话日志里读。
- 退出码 1 且 stderr 是 `dsh: <code>: <message>`：配置或凭据错误，先修环境再重跑。

### 7.4 快速提取

    jq -c 'select(.type=="session" or .type=="final" or .type=="error")' run.jsonl

脚本判定成功示例：

    jq -e 'select(.type=="final") | .reason.kind == "completed"' run.jsonl >/dev/null

没有 `jq` 就取第一行和最后一行解析，或按行 `grep`。

## 8. 续跑同一个会话

    dsh --profile headless \
      --session-id "$SESSION_ID" \
      --permission-mode danger-full-access \
      --approval-policy never \
      --json - < followup.md > followup.jsonl 2> followup.err

前提：

- 上一次进程必须已经退出（包括被 kill 后，等它真正结束）。
- 会话必须不是 subagent 会话、有记录的工作目录、且当前 profile 组合了同一个 preset。
- 权限选项不会被保存，续跑时要重新传 `--permission-mode danger-full-access --approval-policy never`。
- **实战经验（何时不要续跑）**：若原会话已跑超过 ~100 步或上下文超过 ~200k tokens（尤其经历过多轮编译/调试失败），用 `--session-id` 续跑既慢又容易沿用旧假设；不如由编排者总结现状与最小复现，直接起一个**全新的聚焦跟进工单**（例如 `T3b`），效率和准确度都高得多。

不要在同一个会话上并行发两次；第二个调用会失败。

## 9. 超时与取消

- 建议外层加超时：
  - 普通代码改动 + 增量单测：`timeout 1800`；
  - 含 C++ 重链接（`notdec-native-llvm` 单次链接 ~40s）+ 大型快照基准（如 `hexx64` 单次 ~100s）或跨 5+ 文件的复杂工单：`timeout 2400`；
  - 没有 `timeout` 命令的平台用调用方的子进程超时能力。
- **超时（`exit=124`）后的处理规范**：先确认进程退出，**不要盲目重跑或 `git checkout`**。实战中 `dsh` 常在最后一步验收/等待长命令时撞超时，实际上代码修改、构建与大部分测试已经完成。正确做法：
  1. 先查 `git status -s`、`git diff --stat` 和 `tail -n 20 run.jsonl` 判断已做到哪一步；
  2. 若核心改动和构建已就绪，由编排者独立补跑最后一步验证与 `git diff` 审计，通过即可直接验收提交；
  3. 若确有未完成项，再开聚焦跟进工单补齐。
- 观察后台运行中的 `dsh` 进度时，用单次快照命令查看即可（不要在循环里高频轮询）：
  `tail -n 8 run.jsonl | jq -c '{type, step, tool: (.name // .tool // null)}'`
- 不要对失败、超时、被取消的运行自动重试；先读 `final.reason` / `error` 再判断。

## 10. 并发与双 worktree 并行

- 一个会话同一时刻只允许一个写者。同一 `session-id` 并行调用会报
  “already owned by an active write handle”。
- 需要并行：不要传 `--session-id`，每路各跑一个新会话，各自记录 sessionId 与独立的 `/tmp/dsh-*.jsonl` / `.err` 路径。
- **双 worktree 并行开发规范**：
  - 主 worktree：`/sn640/NotDec/external/NotDec-bin2llvm`（`main`）；副 worktree：`/sn640/NotDec-bin2llvm2`（`dev`，拥有独立 `build/` 目录）；
  - 派发副 worktree 工单前，先让它追上 `main` 最新 commit（`git -C /sn640/NotDec-bin2llvm2 reset --hard main`），在任务里 `cd /sn640/NotDec-bin2llvm2` 执行；
  - 并行的两路工单改动文件集尽量零交集，且避免两路同时重链大型二进制 `notdec-native-llvm` 抢占内存（小单测可安全并行）；
  - 编排者在任一 worktree 有活跃 `dsh` 期间，不要编辑**该** worktree 里的任何文件（包括文档/日志），等其退出后再审计、更新日志并提交；
  - 合流方式：副 worktree 审完提交后，执行 `git -C /sn640/NotDec-bin2llvm2 rebase main`，再到主 worktree 执行 `git merge --ff-only dev` 线性合并，并在合流后统一跑阶段性增量验收。

## 11. 常见现象与处理

| 现象 | 原因 | 处理 |
|---|---|---|
| `command not found: dsh` | PATH 问题 | 停止，报告，不要自行安装 |
| `dsh: <code>: <message>`，退出 1 | 凭据/配置/参数错误 | 按 code 修环境；不是任务失败 |
| `dsh: TRANSPORT: ... ECONNRESET` | 宿主 shell 注入了 `LD_PRELOAD=libproxychains.so.4`，导致 Node.js 异步 TLS 建连失败 | 经用户确认允许直连时用 `env -u LD_PRELOAD dsh ...`，或改用 `HTTP_PROXY`/`HTTPS_PROXY` + `NODE_USE_ENV_PROXY=1` |
| 输出空行，退出 1 | 没有产生任何 assistant 消息 | 检查任务是否为空、模型是否可用 |
| 退出 0 但 `final.reason.kind != completed` | 轮次没正常闭合 | 按失败报告，不要重试 |
| 退出 124 且 stderr 出现 `flush on a closed handle` | 外层 `timeout` 触发 SIGTERM，日志句柄关闭时缓冲未刷完 | 正常超时现象；按 §9 检查 `git diff` 与 `tail run.jsonl` 评估是否已完成主要工作 |
| `session ... already owned` | 同会话有别的进程在写 | 等它退出，或换新会话 |
| 事件里出现 `truncated` | 单条事件超限 | 去会话日志读完整内容 |
| 首次运行很慢 | headless profile 首次初始化 | 正常，不要中断 |
