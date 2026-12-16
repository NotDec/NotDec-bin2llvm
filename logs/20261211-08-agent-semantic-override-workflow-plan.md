# 20261211-08 Agent 交互式语义覆盖工作流规划与实施

## 原始用户需求

> 当前那边 /sn640/NotDec-bin2llvm-Bench/README.md 最好加入一个agent阶段，或者直接融入agent阶段的交互。思想是这样的，因为总会有一些，语义是静态分析难以弄清楚的。比如变参函数的各个调用点到底传了多少参数。我们的项目也提供了一些语义override的命令行。这一部分要进一步拓展完善。比如，在docs/skills/下面写一个我们的工具的使用说明，以及具体的迭代式工作流：分析现有的问题（残留寄存器读，或者根因溯源信息），加入额外的语义override，重跑工具看效果。比如会产生哪些文件，我们的工具的输出会输出哪些有用的根因溯源信息，最好优先解决这些根因溯源信息。最终让那边/sn640/NotDec-bin2llvm-Bench/PROGRESS.md 里面每个格子列出两个部分，一部分是第一次直接跑剩下的寄存器数量（无agent），一个是结合了agent和语义override之后能跑出来的寄存器数量。
>
> 当前的目标是：
> 1. 阅读workflow/Dispatcher.md分类和分析coreutils上现有的问题，思考它是真实的当前代码的bug，还是静态分析就是不太好分析清楚的情况。bug的话就按照Dispatcher的流程启动修复，但是一次仅启动一个Reviewer修复问题。如果是后者（静态分析就是不太好分析清楚的情况），尝试用agent工作流的方式解决。
> 2. 找到这种适合agent才能解决的情况，规划并搭建出agent交互式工作流。注意不要直接去做，而是将规划的修复步骤分解，写个独立的规划文件到log/下，再交由dsh去执行。阅读DSH-AGENT.md了解dsh的用法。如果实在没有适合agent解决的情况就算了，后面再引入agent工作流。
> 3. 后续还会基于源码直接得到的LLVM IR，以及debug_info，搭建函数粒度的语义一致性判断框架。这一部分本次先不做，是后续的任务。
>
> 集成的具体的agent参考workflow/DSH-AGENT.md，使用dsh headless模式，用默认的 opencode-go / deepseek-v4.1-flash 模型。

---

## 1. 背景与适用场景定位（wave7 基准实证）

经过 4 轮串行 Reviewer 修复（`489510c`、`5c1c6d0`、`a7afb26`、`6fee5c4`），coreutils 428 case 在 `wave7`（`20261211-wave7-gcc13-all107-6fee5c4`）已达到：
- `428/428` `verify_ok`、`0` `unknown`、`0` `unobserved`、`395/428`（92.3%）0 残留读，剩余 **33 个 case 共 268 条残留读**。
- 其中占比 **~89%（约 240/268 读）** 的主力集群（`O2/[` 30、`O2/stat` 30、`O2/test` 30、`Os/ln` 25、`Os/numfmt` 23、`O2/mkdir` 18、`O3/[` 17、`O3/test` 17、`O3/stat` 15、`Os/od` 10、`Os/pr` 10、`O2/env` 6、`O2/O3/basenc` 3、`Os/du` 3）均属于**静态分析难以 sound 判定的变参调用点栈实参字节数 `D` 歧义**：
  - 在 `__snprintf_chk`、`__fprintf_chk`、`version_etc` 等变参调用点，GCC 会把 16 字节对齐补位 `push %rxx` 与真实栈实参一并压栈，调用后用 `add $N, %rsp` 回收。
  - 当多条控制流路径汇入该 `push %rxx` 且同时包含本地语义写与外部调用 clobber 时，静态分析在未知该变参调用点实际读取的栈实参字节数 `D` 的情况下，不能 sound 地断定 `push %rxx` 是对齐补位而非条件初始化的真实栈实参。
  - 而在 stripped 二进制层面，Agent 可以通过查看调用点传入的格式串（`.rodata`）或调用上下文直接推断出精确的栈实参字节数 `stack_arg_bytes`（或 `vararg_int_args`/`vararg_float_args`），写入 `--semantic-hints <hints.json>`，从 `stack-frame-rewrite` 重跑即可 sound 地消除这些残留读。

---

## 2. 总体架构与分步工单规划

全部实现拆分为 **3 个正交聚焦工单**，均交由 `dsh --profile headless`（默认 `opencode-go / deepseek-v4.1-flash` 模型）执行，主会话负责规划、审计与验收：

### 工单 1（`NotDec-bin2llvm` 独立 worktree）：完善 `--semantic-hints` 变参栈实参覆盖与 `--register-read-audit` 根因溯源输出

- **目标**：
  1. 扩展 `NativeCallsiteHint`（`callsites[]`）支持 `"stack_arg_bytes"`（8 字节对齐非负整数），并将 `Context.CallsiteHints` 与外部原型表接入 `stack-frame-rewrite`（`NativeStackFrameRewriteOptions` -> `NativeStackPadSlotOptions`）；
  2. 在 `NativeStackPadSlot.cpp` 中利用调用点提示的精确栈实参字节数 `D`（直接来自 `stack_arg_bytes`，或由 `vararg_int_args`/`vararg_float_args` + 外部原型固定参数按 SysV x86-64 ABI 推导），在 `validateForwardLayout` 与 `collectClobberedPushCandidates` 中 sound 地识别变参调用点上方 `[currentDelta + D, 0)` 处的对齐补位 `push %rxx`（无需依赖 `hasPureExternalClobber` 全路径 clobber）；
  3. 增强 `RegisterReadProvenanceAnalysis::print(...)`（`--register-read-audit`），在存在残留读时追加结构化的 `semantic override hints:` 节，直接汇总可操作的根因候选（如 `clobber_read` 所在基本块/函数关联的变参调用点 `caller=... block=... callee=... occurrence=...`，以及未知外部调用/间接调用点），同时保持原有首行、`sinks:`、`units:`、`vararg consumers:`、`unobserved` 格式 100% 向后兼容；
  4. 补充单元测试（正例 + 负例）并在真实 Bench 样本（`gcc13/Os/od`、`gcc13/O2/env`）上验证 `--semantic-hints` 生效且 LLVM 22 verify 通过。
- **允许修改的文件白名单**：
  - `include/notdec-bin2llvm/abi/NativeExternalPrototype.h`（L26-41）
  - `lib/core/NativePipelineSpec.cpp`（L348-403、L1370-1405）
  - `include/notdec-bin2llvm/passes/stack/NativeStackPadSlot.h`（L50-80）
  - `include/notdec-bin2llvm/passes/stack/NativeStackFrame.h`（L29-38）
  - `lib/core/NativePipeline.cpp`（L305-324）
  - `lib/passes/stack/NativeStackFrame.cpp`（向 `runNativeStackPadSlotPhase` 透传 `CallsiteHints` / `ExternalPrototypes`）
  - `lib/passes/stack/NativeStackPadSlot.cpp`（L2688-2725、L3475-3500、L4194-4207 及新增 `hintedCallsiteStackBytes` helper）
  - `lib/passes/register/RegisterReadProvenance.cpp`（L1016-1090）
  - `tests/native_stack_pad_slot_test.cpp`
- **Soundness 护栏**：
  - `stack_arg_bytes` 必须为 8 的倍数；若 `D` 不满足 `D % 16 == 8 && D == -currentDelta - 8`（即 `push` 槽不在 `[currentDelta, currentDelta + D)` 之上的 8 字节对齐补位处），必须保守拒绝，绝不误删真实栈实参；
  - 若同一 `push` 槽在调用前/后被其它非回收 load 观测，仍受 `validateForwardLayout` + `applyPairFixpoint` 保护。

### 工单 2（`NotDec-bin2llvm` 同一 worktree）：编写 `docs/skills/notdec-semantic-override/SKILL.md`

- **目标**：在 `docs/skills/notdec-semantic-override/SKILL.md` 编写面向 Agent（及人工）的工具使用说明与迭代式语义覆盖工作流：
  - `notdec-native-llvm` 工具路径、输入/输出产物说明（`out.ll`、`metrics.json`、`audit.txt`、`stages/000-instcombine-after.bc`）；
  - 如何解读 `--register-read-audit`（`sinks:`、`units:`、`vararg consumers:`、`semantic override hints:`）与 `--register-read-trace 'FN:%VAL'`，强调**优先处理根因溯源提示**；
  - 完整的 `--semantic-hints <hints.json>` JSON schema 与示例（`external_prototypes`、`functions`、`callsites` 含 `stack_arg_bytes` / `vararg_int_args` / `vararg_float_args` / `params` / `returns` / `noreturn`）；
  - 标准迭代闭环（读 `audit.txt` -> 查 `out.ll` / `000-instcombine-after.bc` / stripped 二进制 `objdump -d` 与 `.rodata` 格式串 -> **严禁读取 `debug-info/`** -> 写 `semantic-hints.json` -> 从 `stack-frame-rewrite` 重跑 + LLVM 22 `llvm-as` & `opt -passes=verify` + `--register-read-audit` -> 迭代直至 0 读或无进一步 sound 覆盖）。
- **允许修改的文件白名单**：
  - `docs/skills/notdec-semantic-override/SKILL.md`

### 工单 3（`/sn640/NotDec-bin2llvm-Bench`）：集成 `dsh` headless Agent 阶段、双值 `PROGRESS.md` 生成器与 `README.md` 更新

- **目标**：
  1. 新增 `scripts/run_agent_override.py`：
     - 针对指定 `--run-id` 下残留读 > 0 的 case（支持 `--cases` / `--opts` / `--all-nonzero` / `--jobs` / `--max-cases`），为每个 case 在 `runs/<run_id>/cases/<compiler>/<opt>/<name>/agent/` 下调用 `dsh --profile headless --permission-mode danger-full-access --approval-policy never --json`（显式携带 `workflow/DSH-AGENT.md` §6.2 的 HTTP 代理环境变量，使用默认 `opencode-go / deepseek-v4.1-flash` 模型）；
     - 提示词指向 `/sn640/NotDec/external/NotDec-bin2llvm/docs/skills/notdec-semantic-override/SKILL.md`，提供该 case 的 `audit.txt`、`out.ll`、`stages/000-instcombine-after.bc` 与 stripped 二进制路径（**严禁提供或访问 `debug-info/`**）；
     - Agent 产出 `agent/semantic-hints.json` 后，由 `run_agent_override.py` **独立重跑** `notdec-native-llvm --start-stage stack-frame-rewrite --semantic-hints agent/semantic-hints.json` + LLVM 22 `llvm-as` + `opt -passes=verify` + `--register-read-audit`，将可复现结果写入 `agent/out.ll`、`agent/metrics.json`、`agent/audit.txt`、`agent/status.json`（并保存 `agent/dsh.jsonl` / `agent/dsh.err`）；
  2. 新增 `scripts/update_progress.py`：
     - 读取 `runs/<run_id>/summary.tsv` 及各 case 下的 `agent/status.json` + `agent/audit.txt`，自动生成 `/sn640/NotDec-bin2llvm-Bench/PROGRESS.md`；
     - 每个格子清晰列出两部分：**无 Agent 首次直跑残留数 / 结合 Agent + 语义覆盖后的残留数**（如直跑已为 0 记 `✅ 0`；直跑为 `N` 且 Agent 跑出 `M` 记 `N → ✅ 0` 或 `N → M`；尚未跑 Agent 的非零 case 记 `N / -`），顶部 Summary 同步列出 `no-agent` 与 `with-agent` 两组总计；
  3. 更新 `/sn640/NotDec-bin2llvm-Bench/README.md`，补充 Agent 语义覆盖阶段的目录结构、命令说明、与 `PROGRESS.md` 双值口径；
  4. 端到端实测：在 `wave7` 的代表性变参 case（`gcc13/Os/od`、`gcc13/O2/env`）上实际运行 `run_agent_override.py` 与 `update_progress.py`，验证 `dsh` headless 自动生成 `semantic-hints.json` 并显著降低/归零残留读，且 `verify_ok=True`。
- **允许修改的文件白名单**：
  - `/sn640/NotDec-bin2llvm-Bench/scripts/run_agent_override.py`
  - `/sn640/NotDec-bin2llvm-Bench/scripts/update_progress.py`
  - `/sn640/NotDec-bin2llvm-Bench/README.md`
  - `/sn640/NotDec-bin2llvm-Bench/PROGRESS.md`

---

## 3. 实施与验收记录（2026-12-11）

### 工单 1（已合流 `main` `66fcdf0`）
- 扩展 `NativeCallsiteHint::StackArgBytes`（`callsites[].stack_arg_bytes`，8 字节对齐校验），透传 `CallsiteHints` / `ExternalPrototypes` 至 `stack-frame-rewrite` / `NativeStackPadSlot`，支持基于精确 `D`（显式 `stack_arg_bytes` 或 SysV `vararg_int_args`/`vararg_float_args` 推导）sound 消除变参调用点对齐补位 `push`；
- 增强 `--register-read-audit` 输出，在 `reads > 0` 时追加 `semantic override hints:`（`variadic_callsite` / `indirect_callsite`），保持原有前几行格式 100% 兼容；
- 单测复核：`native_stack_pad_slot_test`、`native_pipeline_config_test`、`native_register_read_provenance_test` 全部 PASS。

### 工单 2（已合流 `main` `ad2ad67`）
- 新增 `docs/skills/notdec-semantic-override/SKILL.md`（201 行）：完整覆盖工具与产物速查、根因溯源输出解读、`--semantic-hints` 完整 schema 与 `gcc13/Os/od` 实测样例、5 步迭代 SOP 与严禁访问 `debug-info/` 的红线纪律。

### 工单 3（`/sn640/NotDec-bin2llvm-Bench`，端到端实测通过）
- 新增 `scripts/run_agent_override.py`（集成 `dsh --profile headless` + 默认 `opencode-go / deepseek-v4.1-flash` 模型 + 独立 lifter 重跑与 LLVM 22 verify）；
- 新增 `scripts/update_progress.py` 并更新 `README.md` 与 `PROGRESS.md`（双值格子：`无 Agent 基线读数 / 结合 Agent + 语义覆盖后读数`，保留底部 `## bench2-large` 区块）；
- 真实 `dsh` headless 端到端实测（基于 `20261211-wave7-gcc13-all107-6fee5c4`，零访问 `debug-info/`）：
  - `gcc13/Os/od`：`10 → ✅ 0`（`verify_ok=True`，wall 77.6s）
  - `gcc13/O2/env`：`6 → ✅ 0`（`verify_ok=True`，wall 181.0s）
- `PROGRESS.md` 总览更新：`no-agent` `395/428` 0-read / `268` reads → `with-agent` `397/428` 0-read / `252` reads（已验证 2 个 Agent case）。
