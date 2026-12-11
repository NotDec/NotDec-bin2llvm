# 20261211-10 Agentic 语义覆盖流程加速与工具/Bench 协同改进规划

## 原始用户需求

> 当前那边 /sn640/NotDec-bin2llvm-Bench 已经引入了agent的工作模式。但是，目前速度还是慢，消耗太多token。思考这个流程是否有什么优化的地方，比如在我们的二进制中提供更多有用的功能，防止agent在非常简单的事情上浪费太多时间，或者进一步完善语义override的接口的支持。
>
> workflow/下面的工作流程看看是否应该改进，提及Agent的工作流。如果确实是应该有静态分析算法解决的问题，则还是按照原来的流程，由Dispatcher.md启动修复。如果是agent的流程，Dispatcher可能至少需要知道有这个agent工作流？然后分类还是简单分类，他不需要深入了解具体的问题。Reviewer.md则需要先判断这个问题是该有静态分析去做，还是由语义override去做，以及之前是否有跑过agent工作流，有的话之前的流程为什么没跑出来，优化并改进agent的工作流程。同样，具体的问题还是需要交由DSH执行，reviewer不需要直接去做。
>
> 当前的话:
> 1. 阅读logs/20261211-09-agentic-semantic-coverage-acceleration-analysis.md，并作为Reviewer.md思考一下怎么让agent流程更高效。不需要直接去做，而是将规划的修复步骤分解，写个独立的规划文件到log/下，用 workflow/DSH-AGENT.md 交由dsh去执行。
> 2. 然后改进workflow/下面的工作流程即可（这个要单独commit）

---

## 1. 背景与根因摘要（基于 `logs/20261211-09` 与源码核查）

基于 `logs/20261211-09-agentic-semantic-coverage-acceleration-analysis.md` 对 33 个非零 Bench case 的量化分析，Agent 语义覆盖阶段的墙钟 97–98% 来自 LLM 生成（`wall ≈ 9–11ms × outputTokens`），主要瓶颈集中在以下 5 个可工程化解决的根因：

1. **P0-1：audit `semantic override hints:` 缺乏因果性**
   - 位置：`lib/passes/register/RegisterReadProvenance.cpp:1087-1250`（`findNearestCall`）。
   - 根因：仅从读所在基本块做距离 ≤3 的 CFG BFS 找最近的 `isVariadicOrUnknownExternal` / `isIndirectCall` 调用，不检查该寄存器读的值是否真正流向该调用实参或该调用前的栈实参 `store`。
   - 后果：12 个零收益 case 吃掉 44% 墙钟（4,883.7s），其中 8 个 1 读 case 单独吃掉 25.5%（2,835s）；`O2/env` 误指上游 `__sprintf_chk` 而非真正根因 `__fprintf_chk`；`O2/basenc` 内部变参函数 `FUN_58a0` 无 hint。
2. **P0-2：callsite hint 的 `block` 身份跨 stage 不稳定且静默 no-op**
   - 位置：`lib/passes/stack/NativeStackPadSlot.cpp:173-245`、`lib/passes/register/NativeLocalRegisterSSA.cpp:59-132`、`lib/passes/register/NativeRegisterInterfaceRewrite.cpp:794-865`。
   - 根因：`--register-read-audit` 跑在最终 `out.ll` 上，而 `stack_arg_bytes` hints 在 `000-instcombine-after.bc` 上消费，O3 下基本块合并/重命名导致 `block` 失配（如 `O3/[` `bb_86a1` vs `bb_86c4`），且 `findCallsiteHint*` 失配时静默返回 `nullptr`，不报任何诊断。
3. **P0-3：60–83% 的输出 token 花在首次写 hints 前的机械证据收集**
   - 位置：`/sn640/NotDec-bin2llvm-Bench/scripts/run_agent_override.py` 与 agent 手工流程。
   - 根因：每个 case 都在重复 `llvm-dis` 快照 → 找调用点 → `objdump -d` 前后 50 条 → 查 `.rodata` 或栈上立即数格式串 → 数 push/sub/`al` → 算候选 D。工具和脚本可以在启动 `dsh` 前预生成精简证据包 `agent/evidence.md`（不触碰 `debug-info/`，候选 D 仅作参考，由 agent 做 sound 判定）。
4. **P1-1 / P1-2：Bench 批处理缺少幂等、隔离、triage、一键验证与 prompt 瘦身**
   - 位置：`/sn640/NotDec-bin2llvm-Bench/scripts/run_agent_override.py`、`docs/skills/notdec-semantic-override/SKILL.md`。
   - 根因：`--all-nonzero` 重跑已归零的 case 且不清理旧 `agent/` 导致产物污染；无 `--actionable` 过滤；每次迭代需要 4 个独立命令（重跑 + `llvm-as` + `opt` + audit）且无栈 store 删减对比；`todo_write` 与冗长最终报告占 15–25% 墙钟；`status.json` 缺少 `steps` / `output_tokens` / `unmatched_hints` 可观测指标。

> **架构影响判定**：本规划不增减 `Arch2.md` 中的任何分析阶段，仅改进只读诊断 `RegisterReadProvenance`、既有 callsite hint 匹配器与 Bench 侧脚本/SKILL，属于 `workflow/Reviewer.md` 阶段 D 情况 1（审后可线性快进合流 `main`）。

---

## 2. 分解工单规划

本规划拆分为 **2 个聚焦工单**，按依赖顺序交由 `dsh` 执行（Reviewer 不直接改代码）：

### 工单 T1：工具侧 P0 改进（因果 hint + stage 稳定匹配 + 未匹配告警）

- **工作目录**：`$WT`（`worktrees/NotDec-bin2llvm1`，分支 `feat/agent-override-accel`）
- **允许修改文件白名单**：
  - `lib/passes/register/RegisterReadProvenance.cpp`（行 1080–1260，必要时在 `Impl` 内新增只读辅助方法）
  - `lib/passes/stack/NativeStackPadSlot.cpp`（行 170–275 及调用点汇总处）
  - `lib/passes/register/NativeLocalRegisterSSA.cpp`（行 55–135 及调用点汇总处）
  - `lib/passes/register/NativeRegisterInterfaceRewrite.cpp`（行 790–870 及调用点汇总处）
  - `tests/native_register_read_provenance_test.cpp`
  - `tests/native_stack_pad_slot_test.cpp`
- **具体修改规格**：
  1. **因果 `semantic override hints:`（`RegisterReadProvenance.cpp`）**：
     - 保留原有输出格式兼容（`variadic_callsite caller=... block=... callee=... occurrence=... reads=...` 与 `indirect_callsite caller=... block=... occurrence=... reads=...`），并在行尾追加 `func_occurrence=<k>`（`caller` 内同身份调用的 0 起全函数序号）与 `causal=<arg_flow|store_before_call>`。
     - 取消盲目全函数回退 BFS：对每条残留读，沿已建好的 `Impl_->Nodes` 图前向遍历其可达终端节点：
       - 若直接到达 `BitVarArg` / `BitExternal`（且 `isVariadicOrUnknownExternal(*call)` 或内部 `callee->isVarArg()`）或 `BitIndirect` 调用点，直接将该调用点记为因果候选（`causal=arg_flow`）；
       - 若到达 `BitStore` 终端节点（典型如 `push %rdx` 补位槽写栈，包括跨函数返回后在 caller 中 `store` 如 `O2/env`、`O2/basenc`），从该 `StoreInst` 所在基本块向前搜索同块后续指令及最多 2 跳后继块，寻找最近的变参/未知外部/内部变参调用（`isVariadicOrUnknownExternal(*call) || (callee && callee->isVarArg())`）或间接调用，记为因果候选（`causal=store_before_call`）。
     - 若某条残留读的终端 sink 仅为 `control`/`address`/`abi_return`/`no_direct_caller`/`dead`/`cycle`（既不直接流向变参/外部/间接调用实参，也不到达调用前 `store`），则**不发射**伪造的 `variadic_callsite` 提示，从而消除 1 读假阳性。
     - 新增 `funcOccurrenceInFunction(call)` 辅助函数计算 `func_occurrence`。
  2. **Stage 稳定匹配 + 未匹配显式告警（`NativeStackPadSlot.cpp`、`NativeLocalRegisterSSA.cpp`、`NativeRegisterInterfaceRewrite.cpp`）**：
     - 在 `findCallsiteHint*` 中保持精确 `(caller, block, callee/indirect, occurrence)` 优先；
     - 当 `hint.Block` 非空但 `caller` 中**不存在名为 `hint.Block` 的基本块**，且 `hint.Occurrence == 0`，且 `caller` 内匹配 `(callee/indirect)` 的调用点**唯一（总数为 1）**时，允许安全回退匹配该唯一调用点（解决 O3 下块合并/重命名导致的静默 no-op；若同 callee 在函数内有多个调用点则绝不盲猜，保持保守）；
     - 在 `NativeStackPadSlot`（检查含 `StackArgBytes` / `VarArgIntArgs` / `VarArgFloatArgs` 的 hints）以及 `NativeLocalRegisterSSA` / `NativeRegisterInterfaceRewrite`（检查含 `Params`/`Returns`/`NoReturn` 的 hints）结束扫描后，对匹配次数为 0 的 hint 向 `llvm::errs()` 输出一行明确告警：
       `warning: unmatched callsite semantic hint: caller=<...> callee=<...> block=<...> occurrence=<...>`
       确保不再静默 no-op。
  3. **单元测试**：
     - `tests/native_register_read_provenance_test.cpp`：新增正/负例测试——(a) 读经跨函数返回再 `store` 到变参调用前，准确命中 caller 中的变参调用并输出 `causal=store_before_call` 与 `func_occurrence=`；(b) 仅流向 `control`/`address` 的读不发射伪造的 `variadic_callsite` hint（即使函数内存在无关变参调用）。
     - `tests/native_stack_pad_slot_test.cpp`：新增正/负例测试——(a) `hint.Block` 与当前 IR 块名不匹配但 `caller` 中同 `callee` 唯一时回退生效；(b) `caller` 中有 2 个同 `callee` 且 `hint.Block` 不存在时不误匹配（保守跳过）。
- **轻量验收**：
  - `ninja -C "$WT/build" native_register_read_provenance_test native_stack_pad_slot_test` 并运行两个单测全部 PASS；
  - 完成后统一编一次 `ninja -C "$WT/build" notdec-native-llvm`，并对 `O2/env`、`O2/basenc`、`O2/pr`、`O2/dir` 的基线 `out.ll` 跑 `--register-read-audit` 验证因果 hint 精准度（`O2/env` 指向 `main/.../__fprintf_chk`，`O2/pr`/`O2/dir` 不再出现误关联 hint）。

### 工单 T2：Bench 侧证据包、一键验证器、`run_agent_override.py` 与 `SKILL.md` 升级

- **工作目录**：`/sn640/NotDec-bin2llvm-Bench`（脚本）与 `$WT/docs/skills/notdec-semantic-override/SKILL.md`
- **允许修改文件白名单**：
  - `/sn640/NotDec-bin2llvm-Bench/scripts/agent_evidence.py`（新建）
  - `/sn640/NotDec-bin2llvm-Bench/scripts/verify_agent_hints.py`（新建）
  - `/sn640/NotDec-bin2llvm-Bench/scripts/run_agent_override.py`（修改）
  - `$WT/docs/skills/notdec-semantic-override/SKILL.md`（修改）
- **具体修改规格**：
  1. **预生成证据包 `scripts/agent_evidence.py`**：
     - CLI：`python3 scripts/agent_evidence.py --audit <baseline_audit.txt> --baseline-ir <out.ll> --snapshot <000-instcombine-after.bc> --binary <stripped_bin> --tool <notdec-native-llvm> -o <agent/evidence.md>`
     - **严禁读取 `debug-info/` 或 `.debug-carrier`**。
     - 自动提取：
       - `baseline_audit.txt` 关键摘要与全部 `semantic override hints:` / `vararg consumers:`；
       - 若存在残留读，自动从 `out.ll` 抽取最多 3 条代表性 `load @REG` / `notdec.partial_read` 并调用 `--register-read-trace`，附上精简 witness 链；
       - 对每个候选 callsite，调用 LLVM 22 `llvm-dis` 核对 `000-instcombine-after.bc` 中的真实 `block` 名与 `occurrence` / `func_occurrence`，给出调用前 ~25 行 IR 窗口；
       - 调用 `objdump -d` 抽取调用点前 ~35 条反汇编，标注 `push`/`sub $imm, %rsp`/`xor %eax,%eax`/`mov $imm, %al`/`lea ...(%rip)`；
       - 尝试从 `objdump -s -j .rodata` 解析静态格式串，或解码调用前写栈立即数（如 `movl $0x2a2e2a25` → `"%*.*g"`）；
       - 给出 `candidate_D`（明确标注 `CANDIDATE ONLY — must verify soundness`），绝不自动写 `semantic-hints.json`。
  2. **一键验证脚本 `scripts/verify_agent_hints.py`**：
     - CLI：`python3 scripts/verify_agent_hints.py --snapshot <000.bc> --hints <semantic-hints.json> --baseline-ir <baseline/out.ll> --agent-dir <agent/> --tool <notdec-native-llvm> [--config <pipeline.json>]`
     - 单条命令完成：JSON 合法性校验 → `notdec-native-llvm` 从 `stack-frame-rewrite` 重跑（捕获 stderr 检查 `warning: unmatched callsite semantic hint`）→ LLVM 22 `llvm-as` + `opt -passes=verify` → `--register-read-audit` → 对比基线与新 IR 中 hinted caller 的栈 store 数量变化。
     - 输出紧凑 3–6 行摘要（`reads=OLD->NEW verify=OK unmatched_hints=N stack_stores_delta=...`），大幅减少 agent 迭代步数与输出 token。
  3. **`scripts/run_agent_override.py` 升级**：
     - 新增 `--skip-improved`（`--all-nonzero` 下默认开启：若已有 `agent/status.json` 且 `verify_ok=True && agent_reads == 0` 则跳过）与 `--force`（强制重跑）；
     - 新增 `--actionable` 过滤：先刷新 `baseline_audit.txt`，若既无 `semantic override hints:` 又无 `vararg`/`external`/`indirect`/`store` sink，则直接写 `status.json`（`skipped_reason="not_actionable"`）跳过 `dsh`；
     - 隔离旧产物：每次新跑默认清空 `agent/` 下旧的 `semantic-hints.json`/`out.ll`/`audit.txt`/`dsh.jsonl`（避免旧 hints 污染），提供 `--resume` 显式保留；
     - 预生成 `agent/evidence.md` 并在精简后的 `build_prompt` 中直接引用：内联简洁 checklist（schema 约束 + 红线 + `verify_agent_hints.py` 一键命令），明确要求**不要使用 `todo_write`**、**最终只输出 1–3 行简洁结论**；
     - 可观测性增强：解析 `dsh.jsonl` 中的 `step_end` 事件，将 `steps`、`output_tokens`、`input_tokens`、`cache_read_tokens`、`unmatched_hints` 写入 `agent/status.json`。
  4. **更新 `docs/skills/notdec-semantic-override/SKILL.md`**：
     - 补充 `causal=`、`func_occurrence=`、未匹配 hint 告警、`agent/evidence.md` 与 `verify_agent_hints.py` 用法；
     - 在 §3 样例标题注明其为教学示意格式（`known-answer`），避免将其计入盲测能力统计。
- **轻量验收**：
  - `python3 -m py_compile` 校验全部 3 个脚本；
  - 对 `gcc13/Os/od`、`gcc13/O2/env`、`gcc13/O2/basenc` 实际运行 `agent_evidence.py`（输出到 `/tmp/test-evidence-*.md`），核对 `evidence.md` 准确给出快照块名、反汇编窗口、格式串/witness 链；
  - 对 `gcc13/Os/od` 用既有合法 hints 运行 `verify_agent_hints.py`（输出到 `/tmp/test-verify-od/`），确认输出 `reads=10->0 verify=OK unmatched_hints=0`。

---

## 3. 执行与二次审计验收记录（2026-12-11）

### 3.1 工单 T1（工具侧 P0：`NotDec-bin2llvm`）

- **改动文件**：
  - `lib/passes/register/RegisterReadProvenance.cpp`：取消无因果校验的盲目全函数 BFS 回退，改为沿已建好的 `Impl_->Nodes` 图前向追踪至 `arg_flow` / `store_before_call` 因果候选，追加 `func_occurrence=<k>` 与 `causal=<arg_flow|store_before_call>`；
  - `lib/passes/stack/NativeStackPadSlot.cpp`、`lib/passes/register/NativeLocalRegisterSSA.cpp`、`lib/passes/register/NativeRegisterInterfaceRewrite.cpp`：新增 stage 稳定唯一调用点回退（仅当 `hint.Block` 非空且在 `caller` 中不存在、`hint.Occurrence == 0` 且同 callee/indirect 调用点总数恰好为 1 时回退），并在扫描后对匹配 0 次的 hint 输出 `warning: unmatched callsite semantic hint: ...`；
  - `tests/native_register_read_provenance_test.cpp`、`tests/native_stack_pad_slot_test.cpp`：补充因果 hint 与 stage 稳定回退/未匹配告警正负例。
- **Reviewer 独立复测结果**：
  - `native_register_read_provenance_test`：PASS（exit 0）；
  - `native_stack_pad_slot_test`：PASS（exit 0，并确认负例输出 `warning: unmatched callsite semantic hint: caller=hinted_vararg_caller callee=__snprintf_chk block=missing_block occurrence=0`）；
  - 真实 Bench 基线 `out.ll` 审计验证（`20261211-wave7-gcc13-all107-6fee5c4`）：
    - `gcc13/O2/env`：从原先误指 `FUN_45c0/__sprintf_chk` 变为精准命中 `caller=main block=bb_3517 callee=__fprintf_chk occurrence=0 reads=6 func_occurrence=5 causal=store_before_call`；
    - `gcc13/O2/basenc`：从原先无 hint 变为精准命中 `caller=main block=bb_28c4 callee=FUN_58a0 occurrence=0 reads=3 func_occurrence=0 causal=store_before_call`；
    - `gcc13/O2/pr`、`gcc13/O2/dir`：不再发射误关联的 `variadic_callsite` hint；
    - `gcc13/Os/od`、`gcc13/O2/[`、`gcc13/O3/[`：全部保持精准因果命中（`O3/[` 同时定位出 `FUN_5c70/__snprintf_chk` 15 读与 `FUN_a050/FUN_89d0` 2 读）。

### 3.2 工单 T2（Bench 侧加速 + `SKILL.md`）

- **改动文件**：
  - `/sn640/NotDec-bin2llvm-Bench/scripts/agent_evidence.py`（新建，非 git 管理）：预生成 `agent/evidence.md`（只读、禁读 `debug-info/`、绝不自动写 hints），包含 audit 摘要、trace witness、快照 `block`/`func_occurrence` 核对（自动标出 `SNAPSHOT_BLOCK_DIFF`）、调用前 IR 与 `objdump` 窗口、`.rodata` 与栈立即数格式串解码、候选 D（标注 `CANDIDATE ONLY`）及内部变参 callee 入口反汇编；
  - `/sn640/NotDec-bin2llvm-Bench/scripts/verify_agent_hints.py`（新建，非 git 管理）：一键验证（JSON 校验 + `stack-frame-rewrite` 重跑 + 未匹配 hint 统计 + LLVM 22 `llvm-as`/`opt -passes=verify` + audit + caller 栈 store 变化对比）；
  - `/sn640/NotDec-bin2llvm-Bench/scripts/run_agent_override.py`（修改，非 git 管理）：新增 `--skip-improved`/`--no-skip-improved`、`--force`、`--actionable`、`--resume`（默认清理旧产物防污染）、自动预生成 `agent/evidence.md`、精简 prompt（禁用 `todo_write`、内联 checklist、1–3 行简洁结论）、并在 `agent/status.json` 记录 `steps`/`output_tokens`/`input_tokens`/`cache_read_tokens`/`unmatched_hints`；
  - `docs/skills/notdec-semantic-override/SKILL.md`（git 管理）：同步新字段、未匹配告警、`evidence.md` 与 `verify_agent_hints.py` 用法，并标注 `Os/od` 样例为教学示意。
- **Reviewer 独立复测结果**：
  - `python3 -m py_compile` 全部 3 个脚本退出 0；确认零 `debug-info/` 读取；
  - 烟测 `agent_evidence.py`：`Os/od` 自动解码内联栈格式串 `"%*.*g"`，`O2/env` 自动检出 `SNAPSHOT_BLOCK_DIFF: audit=bb_3517 snapshot=bb_355d`，`O2/basenc` 完整给出 witness 链与 `FUN_58a0` 反汇编；
  - 烟测 `verify_agent_hints.py`：正例 `Os/od` 输出 `reads=10->0 verify=OK unmatched_hints=0 caller_store_deltas=FUN_9563:21->20,FUN_975d:20->19`；负例准确检出 `unmatched_hints=2`。
