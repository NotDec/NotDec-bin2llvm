# dsh 命令行委派任务使用说明（NotDec-bin2llvm 差异）

先完整阅读主仓库同名文档：`/sn640/NotDec/workflow/DSH-AGENT.md`。
通用底层细则（预检、调用模板、结果判读、续跑、中断、常见错误）另见系统级文档：`/opt/toolchain/share/dsh/DSH-AGENT-COMMON.md`。
主仓库文档和系统级通用文档中的规则默认适用；本文件只列 NotDec-bin2llvm 的差异。

## 1. 调用环境差异

- 本仓库调用 `dsh` 时，默认清除从父进程继承的代理环境变量，避免不支持的 `socks5://` 代理：
  ```bash
  env -u HTTP_PROXY -u HTTPS_PROXY -u http_proxy -u https_proxy -u ALL_PROXY -u all_proxy \
    dsh --profile headless \
    --permission-mode danger-full-access \
    --approval-policy never \
    --json - <<'TASK' > /tmp/dsh-<topic>-<step>.jsonl 2> /tmp/dsh-<topic>-<step>.err
  ...
  TASK
  ```
- 模型和凭据仍按 `~/.dsh/profiles/headless` 配置（`opencode-go / deepseek-v4.1-flash`，不传 `--patch`）；本机当前 `reasoningEffort` 为 `max`，以 profile 文件为准。
- 其他通用规则（预检、结果判读、续跑、中断、常见错误）按主仓库文档与系统级通用文档执行。

## 2. 工单与验收差异

以下差异覆盖/补充主仓库 `DSH-AGENT.md` §6.1 和系统级通用文档：

- **轻量分级验收**：
  - 默认只编跑目标小单测，例如 `ninja -C build native_register_demand_test native_register_interface_test` 后直接运行 `build/bin/...`；不要改几行就重链约 559 MB 的 `notdec-native-llvm`，代码全部写完后再统一编译一次。
  - 工单内禁止自行加跑全量 `ctest`，也不要为了复现已知既有失败（如 `#12 notdec.register_elimination.core`）而回退 `HEAD` 重编。
  - 整包 `hexx64` + `llvm-as`/`verify`/`--register-read-audit` 由编排者在阶段性合流后统一跑；工单内如验证单个真实函数，可用 LLVM 22 `llvm-extract` 从快照抽取微型 `.bc` 秒级运行。
  - 指定精确快照：`hexx64` Phase 1 起跑用 `/tmp/phase0-base-snap/001-stack-frame-rewrite-after.bc` + `--start-stage local-register-ssa`（不要用 `000-instcombine-after.bc` 跳过 `stack-frame-rewrite`）；只改 Phase 2/3 时优先复用最新缓存的 `local-register-ssa-after.bc` + `--start-stage register-interface-rewrite`（约 30s）。
  - `fortune` 真实 fixture：`tests/fixtures/native/downloads/fortune-x86_64/usr/games/fortune`、`tests/fixtures/native/downloads/fortune-i386/usr/games/fortune`。
  - LLVM 22 校验工具用 `/sn640/NotDec/llvm-22.1.0.obj/bin/{llvm-as,opt}`；禁止系统 LLVM。
- **拆单前先溯源**：编排者先用 `--register-read-audit`、`--register-read-trace` 和真实 IR 抽查定位根因；单个工单单目标，不要把无关问题塞进同一个 `dsh` 会话。
- **证据包/审计差异**：`dsh` 汇报须附改动文件与行数统计、实际测试命令与 pass/fail、代表 case 审计前后关键行（reads/sinks/units 等）、LLVM verify 结果、真实 IR 抽检片段（每处 ≤30 行）；原始大日志给路径。编排者审计时先看 `git status -s`、`git diff --stat`，再按文件分段读 `git diff`；从 `.jsonl` 只取 `final`，独立跑最小单测和 1 个代表性 Bench case 的增量审计，不重复全量验证。
- 涉及 agent 语义覆盖/Agent 工作流的问题，按 `workflow/Reviewer.md` 判定和规划；`dsh` 只执行明确工单。

## 3. worktree 与合流差异

- 主 worktree：`/sn640/NotDec/external/NotDec-bin2llvm`，基底分支 `main`。
- 并发 worktree 池由 `/sn640/NotDec/external/NotDec-bin2llvm/scripts/get-worktree.sh allocate|free|status` 管理，槽位为顶层 `worktrees/NotDec-bin2llvm1...`（按需自动新建，无固定数量上限）；每槽位重置到 `main` 最新提交、保留独立 `build/` 缓存、创建分支并写 `LOCK`。
- 并行工单的改动文件集尽量零交集；避免多路同时重链大型 `notdec-native-llvm`，小单测可安全并行。
- 合流由编排者持 `worktrees/MERGE-LOCK` 串行执行：`git -C "$WT" rebase main` 后在主 worktree `git merge --ff-only <branch>`，禁止 merge commit；完成后 `free "$WT"` 并删除分支。
- 若涉及 `Arch2.md` 分析阶段增减，禁止直接合并；按 `workflow/Reviewer.md` 阶段 D 情况 2 在 `worktrees/messages.md` 追加待审批记录并保留 worktree。
