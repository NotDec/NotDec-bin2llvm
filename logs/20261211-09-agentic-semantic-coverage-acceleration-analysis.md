# 20261211-09 Agentic 语义覆盖流程加速与改进分析

> 状态：**仅讨论，未修改任何代码 / 配置 / 脚本**。
> 数据快照：2026-12-11 19:18 +08:00，wave7 run `20261211-wave7-gcc13-all107-6fee5c4`。
> 相关代码：`/sn640/NotDec-bin2llvm-Bench/scripts/run_agent_override.py`、
> `lib/passes/register/RegisterReadProvenance.cpp`、
> `docs/skills/notdec-semantic-override/SKILL.md`。

## 原始用户需求

> 看看当前 NotDec-bin2llvm-Bench 的 agentic 语义覆盖流程，思考有没有什么加速和改进的空间。
>
> 4 个成功案例（基线→0，status.json 中 verify_ok/improved=True）：
> - `/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave7-gcc13-all107-6fee5c4/cases/gcc13/O2/[`（30→0，约 295s）
> - `/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave7-gcc13-all107-6fee5c4/cases/gcc13/O2/basenc`（3→0，约 155s）
> - `/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave7-gcc13-all107-6fee5c4/cases/gcc13/O2/env`（6→0，约 181s）
> - `/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave7-gcc13-all107-6fee5c4/cases/gcc13/Os/od`（10→0，约 78s）
>
> 每个目录里看：agent/status.json、agent/dsh.jsonl、agent/dsh.err、agent/semantic-hints.json、agent/baseline_audit.txt、agent/audit.txt、agent/rerun.log、agent/metrics.json，并与基线 audit.txt、summary.tsv 对照。
>
> 仅讨论，先不要有任何改动。
>
> 把当前这些分析写到一个单独的 logs/ 文件里。

## 0. 摘要

1. **这个阶段的成本几乎全是模型生成，不是工具执行**：单 case 墙钟的 97–98% 是 LLM 延迟，工具执行合计通常 1–3 秒；实测墙钟 ≈ **9–11 ms × 输出 token 数**（`O2/[` 的 38 个 step 中，步延迟与 `outputTokens` 相关系数 0.96，与 `inputTokens` 相关系数 -0.03）。优化 objdump / lifter 重跑 / grep 的耗时没有意义，**要减少的是模型生成的 token 和步数**。
2. 四个成功案例：18–38 步、8.3k–38.2k 输出 token、76–295 秒；**60–83% 的输出 token 花在第一次写 `semantic-hints.json` 之前**，主要是在手工从反汇编和 IR 里重建「调用点 → 格式串 → 固定/变参 → 栈字节 D」。
3. 完整批次（33 个非零 case）最终结果：**17 个降到 0、4 个部分改善、12 个零收益**；12 个零收益 case 吃掉 **44% 的墙钟（4,883.7s / 11,107.7s）**，其中一个子集（8 个 1 读 case）单独吃掉 **25.5%**。根因是 audit 的 `semantic override hints:` 是「BFS 最近调用」启发式，不是因果链；另外 audit 的 `block=` 取自最终 `out.ll`，而 hints 在 `000-instcombine-after.bc` 上消费，O3 案例出现块名不一致导致静默 no-op。
4. 加速空间主要不在「跑得更快」，而在「让 agent 少做机械劳动、少在假根因上打转」：因果化 hint、stage 稳定的 block 身份、预生成证据包（含候选 D）、批处理 triage/幂等/预算。按实测 token 模型估算，**3–5× 是现实的**，四个案例 708s 可压到约 150–250s。

---

## 1. 数据来源、口径与重要说明

### 1.1 四目录已被新批次覆盖

分析开始时（18:06）四个 `agent/` 目录还是用户引用的旧 run 产物；**18:07:01 起一个批次开始运行**：

```bash
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_agent_override.py \
  --all-nonzero --update-progress --jobs 8
```

它按 `summary.tsv` 的**基线** `audit_reads>0` 选出 33 个 case，包含这四个；四个目录的 `baseline_audit.txt`、`dsh.jsonl`、`dsh.err`、`semantic-hints.json`、`out.ll`、`metrics.json`、`audit.txt`、`rerun.log`、`status.json` 被陆续覆盖（`Os/od` 在 18:25 左右被重跑）。因此：

- 本文旧数据（用户引用的 295/155/181/78 秒）来自 **18:06 之前抓取的 `agent/status.json`、`agent/semantic-hints.json`、`agent/audit.txt`、`agent/rerun.log`、`agent/metrics.json`**，以及 **DSH 持久化会话日志**；
- 旧 session 日志在
  `~/.dsh/sessions/--sn640-NotDec-bin2llvm-Bench--/session-<id>/session.v4.jsonl.zstd`，
  用 `zstd -d` 解压后可拿到逐 step 的 `step/start` / `assistant/message` / `tool/call` / `tool/result` / `turn/end` 时间戳；
- 四个旧 session id：
  - `Os/od`：`53a683b9-af35-4ead-abde-f46806378fda`
  - `O2/[`：`598798b0-0fc1-401c-8e51-a2aeedd18622`
  - `O2/basenc`：`80b96774-0509-47b7-8a9d-19c0ea4bcd12`
  - `O2/env`：`63095081-7a2c-41f6-b959-8caeb0bc092a`
- 新批次在 `18:32:54` 跑完 33 个 case；本文第 4 节使用**完整 33 case 的最终数据**（不是聊天里 18:23 时的 22 case 中间数）。

本次分析没有修改任何代码、配置、脚本或 Bench 文件；只在 `/tmp` 做了解压、复制和只读统计。`notdec-native-llvm <out.ll> --register-read-audit` 也仅读取 IR。

### 1.2 口径

- **墙钟**：`agent/status.json` 的 `wall_sec`，包含 `dsh` + 脚本独立重跑 + verify + audit；独立重跑通常 < 2s，所以约等于 `dsh` 时长。session 日志的 `turn/end - createdAt` 与它相差 < 2s（旧四例）。
- **步数**：`dsh.jsonl` 的 `status/step_end` 数，或 session 的 `step/start` 数。
- **输出 token**：`dsh.jsonl` 每个 `step_end` 的 `usage.outputTokens` 求和。
- **LLM 延迟**：session 中 `step/start` → 下一条 `assistant/message` 的墙钟差；工具延迟为 `tool/call` → `tool/result`。
- **消除读**：`baseline_reads - agent_reads`；`improved = verify_ok && agent_reads < baseline_reads`。

---

## 2. 流程拆解与成本模型

### 2.1 每个 case 的五步

`run_agent_override.py` 的 `process_case`：

1. 用最新工具对**基线** `cases/<compiler>/<opt>/<name>/out.ll` 重跑 `--register-read-audit`，落 `agent/baseline_audit.txt`（同时从 `summary.tsv` 兜底 `baseline_reads`）；
2. `dsh --profile headless --permission-mode danger-full-access --approval-policy never --json -`，prompt 由 `build_prompt` 生成，给出 baseline audit、基线 IR、`000-instcombine-after.bc`、stripped 二进制和 SKILL.md 路径；
3. agent 按 SKILL.md 的 SOP：读 audit 的 `semantic override hints:` / `vararg consumers:` → 对照 IR、快照、二进制（`objdump -d`、`objdump -s -j .rodata`、`strings`）→ 写 `agent/semantic-hints.json` → 从 `stack-frame-rewrite` 重跑 → `llvm-as` + `opt -passes=verify` + `--register-read-audit` → 迭代；
4. dsh 退出后脚本**不采信自报**：用 `000` 快照 + `--semantic-hints` 独立重跑 lifter，再 `llvm-as` + `opt -passes=verify`，再对新 `out.ll` 跑 `--register-read-audit`，落 `agent/out.ll` / `agent/metrics.json` / `agent/audit.txt` / `agent/rerun.log`；
5. 写 `agent/status.json`：`baseline_reads`、`agent_reads`、`verify_ok`、`dsh_exit_code`、`dsh_reason`、`hints_exists`、`wall_sec`、`improved`。

### 2.2 旧四例的实测成本

| case | 基线读 | 墙钟 | 步数 | 输出 token | LLM 占比 | todo 步 / 耗时 | 首次写 hints 前 token |
|---|---:|---:|---:|---:|---:|---:|---:|
| `Os/od` | 10 | 77.6s | 18 | 8,266 | 97% | 4 / 20.4s | 4,964（60%） |
| `O2/basenc` | 3 | 154.9s | 29 | 17,267 | 98% | 4 / 17.6s | 12,614（73%） |
| `O2/env` | 6 | 181.0s | 38 | 18,964 | 98% | 6 / 36.9s | 4,969（26%）* |
| `O2/[` | 30 | 294.7s | 38 | 38,150 | 98% | 5 / 32.0s | 31,573（83%） |

\* `O2/env` 先在 Step 13 写了一个**无效的** `__sprintf_chk` hint（单独重跑 reads 仍 6），随后才在 Step 28 写决定性的 `__fprintf_chk` hint；按最终有效 hint 算，写前 token 约 65%（12,280 / 18,964）。这个案例是「audit hint 指向 witness 链上游、真 sink 在调用者另一个调用点」的典型。

### 2.3 成本模型：墙钟 ≈ 9–11ms × 输出 token

把 `O2/[` 的 38 个 step 的延迟与 usage 对齐：

- 相关系数：延迟 vs `outputTokens` = **0.962**；延迟 vs `inputTokens` = **-0.030**；
- 总输出 38,150 token，LLM 288.4s → **7.56 ms/token**；
- 其余三例：`Os/od` 8.88、`O2/basenc` 8.71、`O2/env` 9.25 ms/token；
- 完整 33 case 批次：输出合计 1,133,539 token，串行墙钟合计 11,107.7s → 平均约 **9.8 ms/token**。

含义：

1. **上下文长度不是主要矛盾**：`O2/[` 的 prompt 最大约 48k token，但延迟主要由生成长度决定；把 1000 行 IR 喂给模型不会显著拖慢，真正的代价是模型因此「想得更多」。
2. **工具耗时可忽略**：`objdump`、`llvm-dis`、lifter 重跑、`llvm-as`/`opt` 合计通常 < 2s；`dsh` 启动 + session title 约 3–6s。
3. **目标函数应改为「输出 token 数 × 步数」**：少生成、少步数、每步生成更短，而不是优化工具链。

### 2.4 固定开销

| 开销 | 旧四例实测 | 说明 |
|---|---:|---|
| `todo_write` | 4–6 步，11–26% 墙钟 | 一次性任务没有收益；有的 todo 步生成 2.3k token（`O2/[` Step 27，13.6s） |
| 最终报告 | 1.3k–1.9k token，7.5–17.8s | prompt 要求「写清每个 hint 的证据、reads 前后对比、verify 结果」；脚本只读 `semantic-hints.json`，报告是给人看的 |
| SKILL.md | 201 行 / 5.8KB / 每 case 必读 | 可内联 15 行 checklist，SKILL 只作 schema 参考 |
| session title | 3.1–5.3s | headless 一次性任务不需要；是 turn 开始前的串行 LLM 调用 |
| `dsh.err` 插件告警 | 旧 `Os/od` 2KB `typert-loader`/`zod` 报错 | 与任务无关，但增加启动噪声；新批次 `dsh.err` 为空 |

### 2.5 token 花在哪：写 hints 之前的证据收集

- `Os/od`：11 步 / 4,964 token（60%）在写之前；
- `O2/basenc`：20 步 / 12,614 token（73%）；
- `O2/[`：27 步 / 31,573 token（83%）。

这些步骤的内容高度重复：`llvm-dis` 快照、在 IR 里找调用点、`objdump` 前后 50 条、数 push/sub、找格式串、数 GP/XMM、算 D。**这正是工具应该替 agent 做的部分。**

---

## 3. 四个成功案例复盘

### 3.1 `Os/od`（10→0，旧 77.6s / 18 步 / 8,266 token）

- audit 给 2 个 `__snprintf_chk` 调用点：`FUN_9563/bb_968b`（4 读）、`FUN_975d/bb_9867`（6 读）；agent 的 hints 与之一一对应，D=8，`vararg_int_args=2, vararg_float_args=1`。
- **SKILL.md §3 的「真实样例：gcc13/Os/od」就是本 case**：连 `"%*.*g"`、`push %rdx` 补位、`push %r13` 真栈实参、D=8 的推导都写在文档里。所以 77.6s 不代表真实推导成本，它代表**固定开销**：4 次 todo（20.4s）、读 SKILL/audit、`llvm-dis` 快照、2 段 objdump、4 段 IR 窗口、3 次验证、1.5k token 最终报告（7.5s）。
- 方法学问题：**样例即被测 case**。建议把 SKILL 样例换成不在 suite 里的函数，或把 `Os/od` 标成 known-answer sanity check，不纳入 agent 能力统计。

### 3.2 `O2/basenc`（3→0，旧 154.9s / 29 步 / 17,267 token）

- audit **没有** `semantic override hints:`（`reads=3, sinks: store=3, units: RDX=3`）。agent 靠 `--register-read-trace` 追出 `FUN_52c0:%3 -> main:%23 -> store`，再分析 `main/bb_28c4` 调用内部函数 `FUN_58a0` 的栈实参。
- 关键推理：`FUN_58a0` 是 `version_etc` 式变参函数，固定 GP=4，`gp_offset=0x20` 起读，R8/R9 之后进入溢出区，遇 `push $0` 的 NULL 终止符退出；先推的 `push %rdx` 位于终止符之上、永不被读，是对齐补位；真实栈实参只有终止符，D=8。
- 这是四个里**最需要真正语义推理**的一个：没有 hint、格式串不适用、要看被调方的 `va_arg` 循环。29 步里 20 步在证据/推导，12.6k token（73%）在写 hints 之前。
- 可加速点：把「被调方 va_arg 循环 + `gp_offset` 起读位置 + 溢出槽是否被读」做成证据包，而不是让 agent 从 `objdump` 里自己找。

### 3.3 `O2/env`（6→0，旧 181.0s / 38 步 / 18,964 token）

- audit 只指向 `FUN_45c0/bb_464e/__sprintf_chk`（6 读）。agent 用 trace 发现**根因不在 sprintf**，而在 `main/bb_355d/__fprintf_chk`：`FUN_45c0` 的第 2 返回值 RDX 被当栈实参 store，`push %rdx` 是补位、`push %rax` 才是真实 `%s₃`，D=8。
- 于是写了两条 hint：第一条（sprintf，D=0）单独重跑 reads 仍 6，是「真但非根因」；第二条（fprintf）才收敛。中间还做了「仅 Hint 1 / 仅 Hint 2 / 1+2」的消融，跑了约 5 次验证。
- 这是最能说明 **audit hint 因果性不足** 的案例：hint 指到了 witness 链上游调用，真正 sink 在调用者的另一个调用点。agent 靠 trace 纠正了，但代价是 38 步 / 19k token；6 次 todo（36.9s，21%）和最终报告（7.7s）是纯开销。

### 3.4 `O2/[`（30→0，旧 294.7s / 38 步 / 38,150 token）

- audit 给 6 个 `__snprintf_chk` 调用点（`FUN_5790` 内的 `bb_67b2/bb_6973/bb_6aa8/bb_6b1c/bb_6b94/bb_7668`），D 分别是 **24/16/16/0/24/40**。
- 这是最难的：`FUN_5790` 是**动态拼格式串**的单转换格式化器，格式串不在 `.rodata`；同一 IR 块有多条前驱路径，栈布局不同（`sub $8` 补位、`push %rcx` 补位、x87 `fstpt` 16 字节长双精度、`%n` 指针），agent 要对每条路径数栈槽并**取最大值**保证 sound。最后还抽查了「只删了 `bb_6b94` 的 RCX 补位 store，真实栈实参全部保留」。
- 38 步里 27 步在写 hints 前，31.6k token（83%）在证据/推导；有 5 个 step 的输出是 2.8k–6k token（22–29 秒），全是长 reasoning。这是**证据包最能帮上忙**的案例：如果工具直接给出「每个 callsite 每条前驱路径的 rsp delta / push 列表 / store 偏移 / 格式串指针来源」，agent 的推导量能降一个数量级。
- 跨 case 复用观察：**`O2/[`、`O2/test`、`O2/stat` 的 6 个 callsite 的 D 序列完全一样（24,16,16,0,24,40），调用顺序也一样**，只是函数名/块地址不同（`FUN_5790` / `FUN_4b80` / `FUN_8070`）。当前流程把同一个语义模式独立推了三遍，每遍约 260–330s。

### 3.5 四个案例的共同点

1. **成本主要是生成**：97–98% 是 LLM；工具执行 < 2%。
2. **大部分 token 花在写第一个 hint 之前**：60–83%。
3. **D 的推导是手工的**：固定 GP/XMM 数、`al`、push 顺序、补位与真实实参的区分、多路径取 max——工具已有这些中间结果，但没有按 callsite 汇总输出。
4. **audit 的 hint 质量决定 agent 的效率**：`env` 的 hint 指错（多花约 1 轮），`basenc` 没有 hint（多花约 20 步），`O2/[` 的 6 个 hint 准（27 步证据后一次写出 6 个调用点）。
5. **同一个语义模式在不同 case/opt 重复出现**：`[`/`test`/`stat` 的 6-D 序列；`__snprintf_chk` 的 `D%16==8` 补位形状；`version_etc` 的 NULL 终止符。

---

## 4. 完整批次量化（33 个非零 case，最终）

### 4.1 总览

| 类别 | case 数 | 基线读 | 消除读 | 墙钟合计 | 输出 token | 步数 |
|---|---:|---:|---:|---:|---:|---:|
| 降到 0 | 17 | 169 | 169 | 4,344.2s | 478,669 | 715 |
| 部分改善 | 4 | 82 | 76 | 1,879.8s | 192,846 | 300 |
| **零收益** | **12** | **17** | **0** | **4,883.7s** | **462,024** | **769** |
| 合计 | 33 | 268 | 245 | 11,107.7s | 1,133,539 | 1,784 |

- **12 个零收益 case 占 44% 墙钟、41% 输出 token、43% 步数，消除读为 0。**
- 17 个降到 0 的 case 平均 **255.5s/case、25.7s/读**；4 个部分改善平均 **470s/case、24.7s/读**；12 个零收益平均 **407s/case**（分母为 0）。
- 33 case 串行合计 11,107.7s；8 并发理论下界约 23 分钟；实测批次 `18:07:01 → 18:32:54`，约 **26 分钟**，接近完美打包。**说明 8 并发调度本身不是瓶颈，瓶颈是 11,107.7s 的模型时间总量。**

### 4.2 零收益的 12 个

| case | 基线→agent | 墙钟 | 步数 | 输出 token | 备注 |
|---|---|---:|---:|---:|---|
| `O3/install` | 2→2 | 569.6s | 86 | 53,737 | 动态 SP + 合并尾调用 callee-saved，lifter 限制 |
| `Os/du` | 3→3 | 556.1s | 82 | 55,600 | 3 读，无法 sound 覆盖 |
| `Os/cp` | 1→1 | 551.6s | 81 | 51,503 | 1 读，路径相关性假阳性 |
| `O3/cp` | 2→2 | 541.8s | 89 | 41,721 | control+external |
| `O2/dir` | 1→1 | 390.9s | 59 | 32,711 | 1 读，`R14.entry.gap_read` |
| `O3/mv` | 2→2 | 380.8s | 53 | 34,722 | control+external |
| `Os/truncate` | 1→1 | 366.6s | 69 | 32,480 | 1 读 |
| `O2/pr` | 1→1 | 363.0s | 57 | 38,299 | 1 读，`control=1` |
| `O2/ls` | 1→1 | 317.9s | 54 | 29,148 | 1 读，`R14` |
| `O3/factor` | 1→1 | 315.4s | 48 | 32,652 | 1 读，`address=1` |
| `O2/vdir` | 1→1 | 268.1s | 38 | 30,977 | 1 读，`R14` |
| `O3/truncate` | 1→1 | 261.8s | 53 | 28,474 | 1 读 |

其中 **8 个 1 读 case**（`Os/cp`、`O2/dir`、`Os/truncate`、`O2/pr`、`O2/ls`、`O3/factor`、`O2/vdir`、`O3/truncate`）合计 **2,835.3s（25.5% 墙钟）/ 276,244 token（24.4%）**，消除读为 0。它们几乎都是 audit hint 的「BFS 最近调用」误关联，或 lifter 的路径相关性丢失。

agent 的报告其实写得很清楚（没有硬凑）：

- `O2/pr`：「审计的 hint 是从入口块 BFS 找最近未知外部调用得到的启发式关联，并非 pad 槽根因」；
- `O2/ls` / `O2/dir` / `O2/vdir`：残留读是 `R14.entry.gap_read`，路径相关性丢失，hints schema 无法表达，停在 1；
- `O3/install`：动态 SP 跟踪 + 合并尾调用的 callee-saved 保存摘要，属 lifter 代码层限制，不是 `stack_arg_bytes` 能覆盖的。

### 4.3 部分改善的 4 个

| case | 基线→agent | 墙钟 | 步数 | 输出 token | 说明 |
|---|---|---:|---:|---:|---|
| `Os/ln` | 25→2 | 656.7s | 110 | 59,935 | 本批最贵；多组 hints 后残留 2 |
| `Os/numfmt` | 23→1 | 533.4s | 85 | 56,132 | 残留 1 |
| `O3/test` | 17→1 | 373.8s | 55 | 39,125 | 残留 1；audit block 与快照不一致 |
| `O3/[` | 17→1 | 315.9s | 50 | 37,654 | 残留 1；agent 先把 `bb_86a1` 改成 `bb_86c4` 才生效 |

这 4 个是「高价值 + 高成本」：消除 76 读，花了 1,879.8s（24.7s/读）。它们的残留 1–2 读很可能不是 `stack_arg_bytes` 能解决的（路径相关性 / 第二个调用点 / 动态 SP），需要单独定位。

### 4.4 四个用户案例：旧 run vs 新批次

| case | 旧 run（18:06 前） | 新 run（18:07 批次） | 读 |
|---|---|---|---|
| `O2/[` | 294.7s / 38 步 / 38,150 token | 329.5s / 45 步 / 41,401 token | 30→0 |
| `O2/basenc` | 154.9s / 29 步 / 17,267 token | 141.9s / 32 步 / 12,909 token | 3→0 |
| `O2/env` | 181.0s / 38 步 / 18,964 token | 100.2s / 23 步 / 12,450 token | 6→0 |
| `Os/od` | 77.6s / 18 步 / 8,266 token | 76.8s / 18 步 / 8,881 token | 10→0 |

- **新批次重跑了这四个已解 case**，因为 `--all-nonzero` 只看 `summary.tsv` 的基线读数，不看 `agent/status.json` 的 `improved`。四个合计新 648.4s；其中 `O2/[` 反而更慢（45 步 vs 38 步）。
- 差异来源是**旧 `agent/` 没清理**：`O2/env` 因旧 hints 在，23 步/100s 就完成（旧 181s）；`O2/[` 读到旧 hints 后先花时间「独立核验旧声明」，45 步/329s（旧 295s）。同一策略有时加速、有时减速，**说明结果依赖目录是否干净，benchmark 不可复现**。
- 这也解释了为什么「重跑已解 case」既浪费又不稳定：正确做法是默认清空 `agent/`，把 resume 做成显式开关。

### 4.5 步数/重跑次数的尾部

- `Os/ln` 110 步 / 656.7s；`O3/cp` 89 步 / 541.8s；`Os/ls` 88 步 / 546.3s；`O3/install` 86 步 / 569.6s；`Os/numfmt` 85 步 / 533.4s；`O2/mkdir` 81 步 / 444.3s。
- `O3/install` 的 86 步里：`bash` 60 次、`read` 22 次、`todo_write` 5 次、`write` 3 次；其中 **lifter 重跑 16 次、`llvm-as` 7 次、`objdump` 14 次、`grep` 27 次**。`O2/mkdir` 是 **13 次 lifter 重跑、10 次 write（10 轮 hints）**。
- 这些是「搜索/试错」成本，不是语义难度：工具如果直接给候选 D / 候选 ABI 形状，能把 10–16 轮压到 1–2 轮。

---

## 5. 问题清单（按影响排序）

### P0-1：audit hint 的因果性不足

**证据**：`lib/passes/register/RegisterReadProvenance.cpp` 的 `findNearestCall`（约 1160–1200 行）从读所在块做 BFS（距离 ≤3），找最近的 `isVarArg() || 未知外部` 调用，找不到再退到函数内第一个候选；hint 的 `(caller, block, callee, occurrence)` 直接来自这个调用（约 1202–1250 行）。它**不检查这条读是否真的流到该调用的实参**。

**后果**：

- 1–2 读的 case 大量误关联，agent 花 5–9 分钟证明「这条 hint 不是根因」；本批 12 个零收益里 8 个 1 读 case 属于这一类；
- `O2/env` 的 sprintf hint 是「真但非根因」；
- 这是**速度问题也是信号质量问题**：hint 指向的不是根因，agent 的覆盖率被候选质量而不是语义难度决定。

**方向**：用已有的 provenance/witness 链做因果过滤——只有读的值真正到达该调用的实参（或该调用是 terminal sink）才发 hint；对 1 读的 `store/control` 假阳性标 `no_semantic_override`，让批处理直接跳过。注意保留「trace 型 hint」（如 `mkdir` 的 ABI 返回通道问题），不能只按 sink 类型一刀切。

### P0-2：hint 的 block 身份跨 stage 不一致

**证据**：audit 跑在最终 `out.ll` 上，hints 却在 `000-instcombine-after.bc` 的 `stack-frame-rewrite` 上消费。`stack-frame-rewrite` 之后块会合并/改名，所以 `block=` 可能对不上。

- `O3/[`：audit 给 `block=bb_86a1`，起点快照实际是 `bb_86c4`；agent 先按 `bb_86a1` 试跑「无任何反应」，改成 `bb_86c4` 才生效。
- `O3/test` / `O3/stat` 也有同类现象；`O3/stat` 最终用了 `bb_bdc0` 才成功。

**后果**：**静默 no-op**——块名不匹配时 hint 被忽略，但脚本仍可能因为其他 hint 或基线本来就低而报 `verify_ok`，看起来像「试过了没用」。一个不够细心的 agent 会在这里得出「不可解」的错误结论。

**方向**：audit 输出 **`000` 快照的 block 名**（或同时给「快照 block」和「最终 block」两个字段）；匹配器在 block 不存在时回退到 `(caller, callee, occurrence)` 或「函数内第 k 个同身份调用」；不匹配时显式 warning，不要静默。

### P0-3：证据 / D 推导没有工具化

**证据**：agent 每 case 都在重复做同一件事：`llvm-dis` 快照 → 找调用点 → `objdump` 前后 50 条 → 解析 push/sub/`al` → 找格式串（`.rodata` 或栈上立即数）→ 数 GP/XMM → 算 D。`O2/[` 的 31.6k token、`O2/env` 的 12.6k、`O2/basenc` 的 12.6k 都花在这上面。

而工具其实已经掌握了大部分信息：`stack-frame-rewrite` 自己就在算 rsp delta、pad 槽、调用点栈实参；`--register-read-trace` 已经有 witness 链。**缺的是一个「按 callsite 汇总已有分析结果」的诊断**，而不是让 agent 从原始反汇编重推。

**方向**：新增一个只读诊断（或扩展 audit），对每个候选 callsite 输出：

- 身份：`caller`、`callee`、`block`（快照名）、`occurrence`、call 地址；
- 反汇编窗口：call 前 30–50 条，标出 `push` / `sub rsp` / `mov $imm, %arg` / `xor eax,eax` / `lea rip-relative`；
- 栈：`rsp` delta，push 列表（按地址从低到高），哪些是补位候选，`D` 的候选集合；
- 格式串：静态 `.rodata` 解析结果；栈上现拼的，给出 store 立即数序列和可重建的字节；
- 语义：`al`（XMM 变参数）、固定 GP/XMM 数、`vararg_int_args` / `vararg_float_args` 候选、置信度；
- trace：该读的 witness 链和 terminal sink（已有 `--register-read-trace`）。

**不要直接写 `semantic-hints.json`**：候选 D 必须标「候选」，让 agent 决定；否则 benchmark 变成「工具自测」。

### P1-1：批处理没有 triage / 幂等 / 预算

**证据**：

- `run_agent_override.py` 的 `select_cases`（约 109–178 行）在 `--all-nonzero` 下只看 `summary.tsv` 的基线 `audit_reads>0`，**不跳过 `agent/status.json` 里 `improved=true` 的 case**，也不区分「有可行动 hint」「lifter 限制」「路径相关性假阳性」；
- 每次重跑**不清理 `agent/`**：`O2/[` 新 run 的 Step 3 明确读到旧 `semantic-hints.json` 并说「已有旧 hints 声称 reads 30→0」；
- **没有 step/token 上限**：`Os/ln` 110 步、`O3/cp` 89 步、`Os/ls` 88 步、`O3/install` 86 步；12 个零收益 case 平均 64 步。

**方向**：

- `--actionable`：有 `semantic override hints:` 且 sink 含 `vararg/external/indirect` 才跑；其余标 `not_applicable` / `lifter_issue`；
- `--skip-improved`（默认开）：`agent/status.json` 的 `verify_ok && agent_reads==0` 直接跳过；`--force` 才重跑；
- 每次 attempt 用 `agent/attempt-<ts>/` 或先清空；resume 做成显式开关；
- 预算：`max_steps`（如 25–30）或 `max_output_tokens`（如 10k），外加「连续 N 轮 reads 不降即停」；按 reads 规模给预算（如 `10 + 2×reads`），避免误伤 `O2/mkdir` 这种 81 步才解出的 case。

### P1-2：固定 prompt 开销

**证据**：

- `todo_write`：4–6 步，11–26% 旧四例墙钟；`O2/[` Step 27 的 todo 生成 2,301 token（13.6s）。
- 最终报告：`build_prompt` 最后一行要求「写清每个 hint 的证据…」；旧四例 1.3k–1.9k token、7.5–17.8s。
- SKILL.md 201 行 / 5.8KB，每 case 必读；可内联 15 行 checklist（schema + 红线 + verify 命令），SKILL 只作参考。
- session title：3.1–5.3s/case，headless 一次性任务不需要；可在 headless profile 里关掉或改成 fallback。

**方向**：prompt 里明确「不要用 `todo_write`；最后只写一行结论（详细证据可选写到 `agent/report.md`）」；把 SKILL 的 SOP 压成 checklist 内联；关 title。

### P1-3：schema 表达力

**证据**：

- `stack_arg_bytes` 是 per-callsite 单值，但 `O2/[`/`O2/test`/`O2/stat` 的同一个 IR 块有多条前驱路径、栈布局不同，agent 只能取 max 保守值（这三例最终归零，但 D 是保守值，残留的补位 store 可能被保留）；`O3/[` 和 `O3/test` 的 17→1 残留是 1 条 `RSI` 读，更像路径相关性 / 第二个调用点问题，而不是 D 的单值表达问题，需要单独用 trace 定位。
- `O2/mkdir` 的真实根因不是 hint 指向的 `__ctype_get_mb_cur_max`，而是 `FUN_cab0`/`FUN_e280` 的**返回通道**被 lifter 建模成 `{RAX,RCX,R8,R9}`，需要 `abi: "external"`。这类「ABI 返回形状」问题应该由工具给出候选（例如「内部函数返回元组超过 ABI，调用方只读 RAX」），而不是让 agent 用 10 次 hint 迭代 + 13 次 lifter 重跑试出来。

**方向**：`stack_arg_bytes` 支持 `min/max` 或 per-predecessor 的 D；新增 ABI 返回形状 hint（或 audit 的候选）；hint 匹配支持「函数内第 k 个同身份调用」，减少对 block 名的依赖。

### P2：验收盲区

当前验收是 `verify_ok && agent_reads < baseline_reads`。`D` 写小了会把真实栈实参当补位删掉，**LLVM verify 仍然通过、reads 也会下降**。四个成功案例的 agent 都做了人工抽查（「只删了补位 store，真实实参保留」），但这是 prompt 纪律，不是 harness 的硬检查。

**方向**：

- 重跑后对比新旧 IR 的栈 store 集合，确认被删除的 store 只落在「callee 不读的补位槽」；
- 对同一 callsite 做 `D-8 / D / D+8` 三次重跑，要求 `D` 的 IR 只删补位、`D-8` 会删真实实参（作为反例对照）；
- 在 `agent/status.json` 里记录 `removed_stores` / `real_arg_risk`，不要只记 `reads`。

### P3：可观测性与模型

- **可观测性**：`agent/metrics.json` 是 lifter 指标，不是 agent 指标；现在只有 `wall_sec`。本次分析不得不去挖 `~/.dsh/sessions`。建议 `agent/run.json` 记录每步耗时、tool、usage、hint 迭代、no-op 次数。
- **模型**：headless profile 默认 `opencodefree / muse-ember-1.1-free`，`reasoningEffort: max`（`~/.dsh/profiles/headless/cordis.patch.yml`）。输出 token 是主成本，`max` 很可能是浪费；建议在四个已知 case 上 A/B `medium`/`low`，确认 soundness 不降再切。
- **并发**：本批 `--jobs 8`，8 并发可行；是否能把 `--jobs` 提到 12–16 取决于 provider 限流，需要实测每步延迟是否随并发上升。

---

## 6. 改进方案与预期收益

> 以下是讨论方案，不是已实施的改动。收益估算基于实测的 `wall ≈ 9–11ms × output tokens`。

| 优先级 | 改动 | 预期 | 风险 |
|---|---|---|---|
| **P0** | audit hint 因果化：只对 witness 链真正到达的 vararg/external/indirect sink 发 hint；1 读 `store/control` 假阳性标 `no_semantic_override` | 8 个 1 读零收益 case 直接不跑，省 ~2,835s（25.5%）；批次约 -25–30% | 因果链可能漏掉 `mkdir` 这种 ABI 返回通道问题，需要保留 trace 型 hint |
| **P0** | hint 身份 stage 稳定：输出 `000` 快照 block（或同时给两个），匹配器回退到 `(caller, callee, occurrence)` / 调用序号 | 消除 O3 类静默 no-op；省 1–3 步/case | 需要区分「快照块」和「最终块」两个字段，schema 要兼容 |
| **P0** | 证据包：每个 callsite 输出 call 地址、IR 窗口、反汇编窗口、静态格式串、push/sub 列表、`al`、候选 D、witness 链、置信度 | 已解 case 从 20–45k token 降到 5–10k，-50–70% | 动态格式串/多路径仍要 agent 判断；候选 D 必须标「候选」不能直接写 |
| **P1** | 批处理 triage + 幂等：`--actionable`、`--skip-improved`、每次清空/隔离 `agent/`、`--force` | 省 4 个已解 case 的重跑（~648s）和 8 个假阳性 case（~2,835s）；批次约 -30% | 「清空」会丢历史，需要保留 `agent/attempt-*/` 或 `--resume` 显式化 |
| **P1** | 一条命令的 verify wrapper：重跑 + `llvm-as` + `opt` + audit + 新旧 IR 栈 store diff，输出一行 `reads=N verify=OK removed_stores=...` | 省 2–4 步/case，避免命令漂移，附带 soundness 抽查 | 需要包装脚本，简单 |
| **P1** | prompt 瘦身：禁用 `todo_write`、最终只写一行结论（详细报告可选）、内联 checklist 替代整篇 SKILL、关 session title | 旧四例预计 -15–25% token / -20–40s；title -3–5s/case | 报告太短会影响人工审计；建议「一行结论 + 可选 `agent/report.md`」 |
| **P1** | 预算：max steps（25–30）或 max output tokens（10k），连续 N 轮 reads 不降即停 | 零收益 case 从 64 步均值压到 25 步，-40–50% 尾部成本 | `O2/mkdir` 需要 81 步才解出，硬上限会误伤；按 reads 规模给预算或「无进展」早停 |
| **P2** | schema 增强：`stack_arg_bytes` 支持 min/max 或 per-predecessor；ABI 返回形状 hint | 改善多路径 D 的表达；减少 `mkdir` 类试错；17→1 的残留需先 trace 定位再决定是否受益 | 需要 lifter 侧改动，验证成本高 |
| **P2** | 跨 case 指纹复用：`[`/`test`/`stat` 的 6-D 序列相同，按「callee 序列 + 调用序号 + D 序列」缓存，换 case 只做验证 | 3 个 case 从 ~900s 降到 ~150s | 只适用于同源多 opt 的 coreutils；要防止把错误 D 也缓存 |
| **P3** | `reasoningEffort` 从 max 试 medium/low；关 title；记录 agent 每步 usage | 生成 token 可能 -20–40% | 质量可能下降，先在四个已知 case 上做 A/B |
| **P3** | 可观测性：`agent/run.json` 记录每步耗时、tool、usage、hint 迭代、no-op | 以后不用再挖 `~/.dsh/sessions` | 纯增量 |

### 6.1 分阶段建议

- **阶段 A（只改 Bench 脚本 / prompt，1–2 天）**：`--skip-improved`、`--actionable`（先按「1 读 + 无 vararg/external sink」跳过）、清空/隔离 `agent/`、prompt 去 todo/短报告、verify wrapper、step 预算。预计批次 **11,108s → 8,000–9,000s（-20–28%）**，且结果可复现。
- **阶段 B（工具侧，最大杠杆）**：因果 hint、stage 稳定 block、证据包（含候选 D）。预计再 **-40–50%**，已解 case 的 token 降到 5–10k。阶段 A+B 后批次约 **4,000–5,500s**。
- **阶段 C（schema / 覆盖率）**：path-dependent D、ABI 返回形状 hint、跨 case 指纹。先定位 4 个部分改善（17→1、25→2、23→1）的残留读：能补 hint 的补，属 lifter 的标 issue；不要为了归零硬凑。
- **阶段 D（模型 / 基础设施）**：`reasoningEffort` A/B、关 title、`agent/run.json`、并发实验。

### 6.2 四个案例的预期

- `Os/od`：证据包 + 去 todo + 短报告，76.8s → **25–35s**（它本来就是 SKILL 样例，主要是固定开销）。
- `O2/env`：因果 hint 直接指到 `__fprintf_chk`，181s → **40–60s**（省掉 sprintf 的无效迭代和 6 次 todo）。
- `O2/basenc`：证据包给出 `FUN_58a0` 的 `gp_offset`/溢出槽读情况，155s → **50–70s**。
- `O2/[`：6 个 callsite 的多路径栈布局证据包，295s → **80–120s**；完全自动化风险高，建议保留 agent 判断。
- 四例合计 708s → **约 200–280s**（2.5–3.5×）；若只做阶段 A，约 450–550s（1.3–1.6×）。

---

## 7. 边界、风险与 benchmark 方法学

1. **「工具化」会不会让 benchmark 失去意义**：如果工具直接给出 D，agent 只剩「抄 JSON」，这个阶段就不再衡量语义推理能力。建议分两条轨道：
   - `auto`：工具高置信度直接生成 hints，只验证；
   - `agent`：只给证据包，D 由 agent 判断。
   当前四个案例里，`od`/`env` 接近 auto，`basenc`/`[` 必须 agent。这样既不浪费，也保留区分度。
2. **不要过度 triage**：`basenc` 是 3 读、audit 完全没 hint，但 agent 解出来了；`Os/df`/`Os/install`/`Os/mkdir` 是 2 读懂 0。按「读数 ≤2 就跳过」会误伤。更稳的是「跑一次 D=0 的廉价 probe（1 秒）→ reads 不降且 trace 显示路径相关性 → 标 lifter 限制，不跑 agent」。
3. **D 的 soundness 不能靠 reads 下降来验证**：这是当前最大的验收盲区。工具化候选 D 时，必须同时输出「这条 D 会删哪些 store、这些 store 是否在 callee 的栈实参读取范围内」，并保留 `D-8` 的反例对照。
4. **旧产物污染**：`agent/` 不清理时，新 agent 会读到旧 hints/out.ll/status，既可能加速（`env` 181→100s）也可能减速（`[` 295→330s）并破坏独立性。benchmark 场景下应该默认清空，把「resume」做成显式开关。
5. **`Os/od` 的 SKILL.md 样例就是被测 case**：这会让 od 的数字不可比。建议把样例换成不在 suite 里的函数，或把 od 标成 known-answer。
6. **`improved` 不是「覆盖成功」**：本批 4 个部分改善（25→2、23→1、17→1、17→1）都算 `improved=true`，但离 0 还有距离。PROGRESS 里应区分「0 读」和「下降但未归零」，否则会高估覆盖率。
7. **`Os/ln` / `Os/numfmt` 的 25→2 / 23→1**：这两个是本批消除读最多、也最贵的 case（656.7s / 533.4s）。它们的残留 1–2 读值得单独用 `--register-read-trace` 定位，可能是第二个调用点或路径相关性问题，不一定是 D。

---

## 8. 可复现的数据采集方法

### 8.1 全批次 audit 统计

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
R=/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave7-gcc13-all107-6fee5c4

# 对 33 个非零 case 逐个跑 audit，统计 reads / hints
python3 - <<'EOF'
import csv, subprocess, re
R = "/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave7-gcc13-all107-6fee5c4"
TOOL = "/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm"
rows = list(csv.DictReader(open(f"{R}/summary.tsv"), delimiter="\t"))
for r in rows:
    if int(r["audit_reads"] or 0) == 0:
        continue
    p = f"{R}/cases/{r['case_id']}/out.ll"
    out = subprocess.run([TOOL, p, "--register-read-audit"],
                         capture_output=True, text=True).stdout
    hints = len(re.findall(r"variadic_callsite |indirect_callsite ", out))
    print(r["case_id"], r["audit_reads"], "hints=", hints)
EOF
```

### 8.2 从 `dsh.jsonl` 取每 case 的步数/输出 token

```bash
python3 - <<'EOF'
import json, glob
R = "/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave7-gcc13-all107-6fee5c4"
for p in glob.glob(f"{R}/cases/gcc13/*/*/agent/dsh.jsonl"):
    steps = out = 0
    for line in open(p, errors="replace"):
        try:
            e = json.loads(line)
        except Exception:
            continue
        if e.get("type") == "status" and e.get("phase") == "step_end":
            steps += 1
            out += (e.get("usage") or {}).get("outputTokens") or 0
    print(p, steps, out)
EOF
```

### 8.3 从会话日志恢复逐步时间线

```bash
D=~/.dsh/sessions/--sn640-NotDec-bin2llvm-Bench--
zstd -d -c "$D/session-<id>/session.v4.jsonl.zstd" > /tmp/session.jsonl
# 然后用 python 对齐 step/start -> assistant/message 与 tool/call -> tool/result
```

### 8.4 批次命令（等价复现，显式指定 run-id）

```bash
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_agent_override.py \
  --run-id 20261211-wave7-gcc13-all107-6fee5c4 \
  --all-nonzero --jobs 8 --update-progress
```

---

## 9. 附：33 个非零 case 逐项数据（新批次）

| case | 基线→agent | 墙钟 | 步数 | 输出 token | 类别 |
|---|---|---:|---:|---:|---|
| `Os/ln` | 25→2 | 656.7s | 110 | 59,935 | 部分 |
| `O3/install` | 2→2 | 569.6s | 86 | 53,737 | 零收益 |
| `Os/du` | 3→3 | 556.1s | 82 | 55,600 | 零收益 |
| `Os/cp` | 1→1 | 551.6s | 81 | 51,503 | 零收益 |
| `Os/ls` | 2→0 | 546.3s | 88 | 53,527 | 0 |
| `O3/cp` | 2→2 | 541.8s | 89 | 41,721 | 零收益 |
| `Os/numfmt` | 23→1 | 533.4s | 85 | 56,132 | 部分 |
| `O2/mkdir` | 18→0 | 444.3s | 81 | 42,254 | 0 |
| `O2/dir` | 1→1 | 390.9s | 59 | 32,711 | 零收益 |
| `O3/mv` | 2→2 | 380.8s | 53 | 34,722 | 零收益 |
| `O3/test` | 17→1 | 373.8s | 55 | 39,125 | 部分 |
| `Os/truncate` | 1→1 | 366.6s | 69 | 32,480 | 零收益 |
| `Os/dir` | 2→0 | 364.3s | 50 | 37,180 | 0 |
| `O2/pr` | 1→1 | 363.0s | 57 | 38,299 | 零收益 |
| `Os/df` | 2→0 | 340.4s | 61 | 35,140 | 0 |
| `O2/[` | 30→0 | 329.5s | 45 | 41,401 | 0 |
| `O2/ls` | 1→1 | 317.9s | 54 | 29,148 | 零收益 |
| `O3/[` | 17→1 | 315.9s | 50 | 37,654 | 部分 |
| `O3/factor` | 1→1 | 315.4s | 48 | 32,652 | 零收益 |
| `O3/stat` | 15→0 | 297.4s | 49 | 29,351 | 0 |
| `O2/test` | 30→0 | 271.7s | 33 | 37,525 | 0 |
| `Os/mkdir` | 2→0 | 269.0s | 35 | 24,405 | 0 |
| `O2/vdir` | 1→1 | 268.1s | 38 | 30,977 | 零收益 |
| `O2/stat` | 30→0 | 262.9s | 37 | 37,609 | 0 |
| `O3/truncate` | 1→1 | 261.8s | 53 | 28,474 | 零收益 |
| `Os/install` | 2→0 | 246.9s | 38 | 29,943 | 0 |
| `Os/vdir` | 2→0 | 213.5s | 40 | 25,083 | 0 |
| `Os/basenc` | 2→0 | 152.6s | 33 | 18,275 | 0 |
| `O3/basenc` | 3→0 | 149.5s | 25 | 16,567 | 0 |
| `O2/basenc` | 3→0 | 141.9s | 32 | 12,909 | 0 |
| `Os/pr` | 10→0 | 136.9s | 27 | 16,169 | 0 |
| `O2/env` | 6→0 | 100.2s | 23 | 12,450 | 0 |
| `Os/od` | 10→0 | 76.8s | 18 | 8,881 | 0 |

> 注：表中是新批次（18:07 起）的结果；用户最初引用的旧 run 四个数字（294.7 / 154.9 / 181.0 / 77.6s）见 §4.4 的旧/新对照。

---

## 10. 待决问题

1. **benchmark 到底测什么**：是「agent 能从零推导语义」，还是「agent 能在工具候选上做 sound 判断」？如果是后者，证据包/候选 D 是合理的；如果是前者，工具化要克制。建议分 `auto` / `agent` 两条轨道，分别统计。
2. **audit hint 的召回 vs 精确**：因果过滤会提高精确率，但可能漏掉 `O2/env`（真根因在调用者另一个调用点）和 `O2/mkdir`（ABI 返回通道）。建议保留「trace 型 hint」作为第二类，不要只留「最近调用」。
3. **是否允许 `D=0` 的廉价 probe 自动排除不可解 case**：这能让批处理从 33 case 里快速筛掉 8 个 1 读 case，但 probe 本身也要跑一次 lifter（1s），且 probe 失败不等于「永远不可解」。需要定义规则。
4. **path-dependent D 的 schema**：是加 `stack_arg_bytes_min/max`，还是 per-predecessor 映射，还是「按函数内调用序号」？这影响多路径 case 的 D 表达；`O3/[`/`O3/test` 的 17→1 残留更像路径相关性，需先 trace 定位，不能默认归因于 D。
5. **四个部分改善（25→2、23→1、17→1、17→1）的残留读**：先用 `--register-read-trace` 定位，再决定是补 hint 还是标 lifter issue；不要为了归零硬凑。
6. **旧 run 的四个目录是否保留一份快照**：现在已被新批次覆盖；如果要做「有/无旧 hints」的 A/B，需要把旧 `agent/` 备份到 run 外的 `agent-snapshots/`。
