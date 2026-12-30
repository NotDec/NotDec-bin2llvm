# 双轨路线 Round 2 规划与执行日志：底座收敛、活跃 Pop 补位与库级原型复用

## 原始 Prompt

> 继续按项目定位和当前已明确的静态/Agent 硬分工推进两条线：架构重构、AGENT 交互式 lifting。项目定位仍是静态确定分析与 Agent 语义交互协同，而不是把残留寄存器读一味压到 0；该给 Agent 的不再堆静态启发式。
>
> 当前 main f025f6e（含 3030aa4 的 .cold 修复、650e64c 的 hint 锚定/prototype 聚合、23f5fd5 的 alive2 cache 修复）。请从以下下一轮切口继续（可自行调整顺序）：
> - 线 A：排查 ffmpeg-libavformat::FUN_100090 在 Agent 已注入精确 stack_arg_bytes=8 后 NativeStackPadSlot 仍残留 17 条 R10 读的活跃 pop 对齐补位识别问题；随后统一 stack/ 与 register/ 重复的帧偏移/逃逸/无损位重组公共底座；基于当前 main 重刷 bench2-large 18 件快照基线。
> - 线 B：在当前基线上对 vim（48 reads）、ffmpeg-libavfilter、tmux 推进端到端 Agent 交互闭环标定；支持跨二进制复用的库级第三方原型文件（如 FFmpeg 公共原型集）。
>
> 要求：先读清现状和上一轮日志再动手；改动走独立 worktree、独立复审、线性合流，Reviewer 只规划/复审/验收，具体执行交 dsh；改动与验证尽量并行，需要语义护栏时单独跑全量 clang22 428 sem-equiv；构建默认 -j2、显式最多 -j4、同时最多 2 个 build，重任务用 /sn640/run-heavy.sh。文档只用现行架构口径，不用“第几代”编号，不提及已放弃设计。不要中途停下问是否继续，完成或被真正阻塞时汇总。

---

## 1. 现状核对与切口排程

接续 [20261230-01-dual-track-arch-and-agent-lifting-plan.md](20261230-01-dual-track-arch-and-agent-lifting-plan.md)（基线 `f025f6e`），本轮将两条线拆为 **3 个正交代码/基础设施切口 + 1 轮全量验证与基线刷新 + 3 件端到端 Agent 交互闭环**：

1. **并行波次 1（文件零交集，双 worktree 并行，满足同时最多 2 个 build 约束）**：
   - **Cut A1（线 A）**：`NativeStackPadSlot` 活跃 callee-saved `pop` 对齐补位识别修复（分支 `fix-stack-pad-slot-callee-saved-pop-reclaim`）；
   - **Cut B1（线 B）**：跨二进制可复用库级第三方原型文件支持（分支 `feat-reusable-library-prototypes`）。
2. **波次 2（Cut A1/B1 审后线性合流后）**：
   - **Cut A2（线 A）**：统一 `stack/` 与 `register/` 重复的帧偏移、帧逃逸、无损位重组公共底座（分支 `refactor-shared-frame-bit-utils`），保持纯只读分析等价、不增减 `Arch2.md` 分析阶段。
3. **波次 3（主仓库重编 `notdec-native-llvm` + 语义护栏与基线刷新）**：
   - 在最新 `main` 上构建 `notdec-native-llvm`（`-j4`）；
   - 验证 `ffmpeg-libavformat` 在既有 Agent hints 下 `FUN_100090` 17 条 `R10` 读清零；
   - 单独跑全量 `clang22` 428 `sem-equiv` 护栏（验证 `0 EQ→NEQ` 回归）；
   - 基于最新 `main`（含 `3030aa4` `.cold` 修复 + Cut A1/A2/B1）全量重刷 `bench2-large` 18 件快照基线并更新 `runs/latest-bench2large`。
4. **波次 4（线 B — 库级原型包 + Bench 脚本升级 + 3 件端到端 Agent 闭环）**：
   - 建立跨二进制复用的 FFmpeg 公共原型集 `/sn640/NotDec-bin2llvm-Bench/prototypes/ffmpeg.json` 并升级 Bench 脚本（`verify_agent_hints.py` / `run_agent_override.py`）支持数组/库级 `--external-prototypes`；
   - 在刷新后的 `bench2-large` 基线上推进 `vim`、`ffmpeg-libavfilter`（复用 `ffmpeg.json`）与 `tmux` 端到端 Agent 交互闭环标定。

---

## 2. 精确根因分析与修改规格

### Cut A1（线 A）：`NativeStackPadSlot` 活跃 callee-saved `pop` 对齐补位识别（`fix-stack-pad-slot-callee-saved-pop-reclaim`）

- **实证根因**（`ffmpeg-libavformat::FUN_100090` `bb_1031df`，`objdump 0x1031df..0x103201` + `000-instcombine-after.bc` 抽取实测）：
  ```asm
  1031df: push   %r10          ; 对齐补位槽 [rsp-8]
  1031ea: push   %rbp          ; 真实栈实参 [rsp-16]（Agent 已注 stack_arg_bytes=8）
  1031f9: call   av_log@plt
  1031fe: pop    %r11          ; 回收 [rsp]（已被 collectClobberedPopsForCall 识别删除）
  103200: pop    %rbx          ; 回收 [rsp+8] 补位槽至 callee-saved %rbx（GCC 用 1B pop 代替 add $8,%rsp）
  103201: jmp    100a7e        ; -> bb_100a83 canary check -> bb_100a9a (epilogue pop %rbx; ret)
                               ;                          -> bb_103206 (call __stack_chk_fail; br common.ret)
  ```
  两处耦合缺陷导致即使已注 `stack_arg_bytes=8`，`push %r10` 与 `pop %rbx` 仍未被消除：
  1. **`isRegisterDeadAfter`（`lib/passes/stack/NativeStackPadSlot.cpp:3975`）**：对 callee-saved 目标启用 `RequireLocalOverwriteOnly=true` 时，遇到任何非 helper `CallBase` 一律返回 `false`——包括 `__stack_chk_fail`、`abort`、`_exit`、`exit` 等**直接终止进程、绝不栈展开且绝不读取 callee-saved 寄存器**的标准 `noreturn` 外部调用。导致 `bb_100a83 -> bb_103206 (__stack_chk_fail)` 支路误判 `@RBX` 活跃。
  2. **`collectClobberedPopsForCall` & `identifyClobberedCallsitePads`（`lib/passes/stack/NativeStackPadSlot.cpp:5096, 5120-5280`）**：`collectClobberedPopsForCall` 仅收录 `isClobberEligibleRegister`（caller-saved），直接丢弃 callee-saved `pop`；且 `identifyClobberedCallsitePads` 仅对 `isStandardExternalClobber` 收集 `candPops`，不动点也未按 `CalleeSaved` 传入 `RequireLocalOverwriteOnly`。若仅修第 1 点放行 `isDeadPadReclaim`，`push %r10` 会被删但 `pop %rbx` 留在 IR 中读取未初始化栈槽。
- **修改规格**：
  1. 新增 `isTerminatingNoReturnExternalCall(const llvm::CallBase &call) const`：要求 `isKnownNoReturnExternalCall(call)` 且非 `isNonStandardAbiStubName`，严格白名单仅接受进程终止类非展开 C/POSIX `noreturn`（`__stack_chk_fail`、`__stack_chk_fail_local`、`abort`、`_exit`、`_Exit`、`exit`、`quick_exit`、`__assert_fail`、`__assert_perror_fail`、`__assert`、`err`、`errx`、`verr`、`verrx` 及已证非零常量 `status` 的 `error`/`error_at_line`），**严禁放行** `_Unwind_Resume*`、`__cxa_*`、`_ZSt*`、`*longjmp*`、`pthread_exit` 等可能栈展开或跨帧跳转的调用。
  2. `isRegisterDeadAfter` 在 `RequireLocalOverwriteOnly=true` 时，若遇 `isTerminatingNoReturnExternalCall(*call)` 且 `CalleeSaved.count(registerName) != 0 && gpArgIndex(registerName) < 0`（标准 ABI 下绝不作为实参读），安全截断该支路（`terminatedPath = true; break;`）；仍保守拒绝 `ReturnInst`、`UnreachableInst` 与一切其它调用。
  3. `collectClobberedPopsForCall` 放行 `isClobberEligibleRegister(pop.Register) || CalleeSaved.count(pop.Register) != 0`（仍保留 `badOffsets` 与 `PrologueSaveSlots` 护栏）；`identifyClobberedCallsitePads` 同步为 `hintedCallsiteStackBytes(*call, Options).has_value()` 的非 helper 调用收集 `candPops`；共归纳不动点对 `CalleeSaved` 寄存器传入 `RequireLocalOverwriteOnly = true`，确保只有经严格证明“所有前向路径先本地全宽覆写或终止进程”的 callee-saved `pop` 才进入 `activePops` 与 `PendingClobberedReclaims`，与对应 `push` 成对清理（保留 `@RSP += 8`）。
  4. `tests/native_stack_pad_slot_test.cpp` 补充正例（`__stack_chk_fail` / `abort` 分支 + 本地覆写）与 4 类负例（`_Unwind_Resume` / `longjmp`、无覆写直达 `ret`、覆写前被读、同槽 `push %rbx; ...; pop %rbx`）。
- **允许修改白名单**：`lib/passes/stack/NativeStackPadSlot.cpp`、`tests/native_stack_pad_slot_test.cpp`。

---

### Cut B1（线 B）：跨二进制可复用库级第三方原型文件支持（`feat-reusable-library-prototypes`）

- **现状缺口**：
  1. `semantic-hints.json` 的 `"external_prototypes"` 目前仅支持单个内联对象或单个路径字符串，无法声明“先加载共享库级原型包（如 `ffmpeg.json`），再叠加本二进制专有内联覆盖”。
  2. CLI `--external-prototypes` 仅单值且只写入 3 个 register stage 的 `ExternalPrototypesJsonPath`（`stack-frame-rewrite` / `NativeStackPadSlot` 完全看不到），`--semantic-hints` 亦不可重复传入。
- **修改规格**：
  1. `include/notdec-bin2llvm/core/NativePipelineSpec.h` & `lib/core/NativePipelineSpec.cpp`：
     - 统一 `external_prototypes` 加载器支持三种形式：内联 JSON 对象、单文件路径字符串、或**有序 JSON 数组**（元素为路径字符串或内联对象，按从左到右顺序合并，后者按符号覆盖前者，相对路径相对所在配置文件目录解析；拒绝空/非法元素类型并带索引报错）。同时适用于 `semantic-hints.json` 与 `pipeline.json` 顶层 `external_prototypes`。
     - 新增 `loadNativeExternalPrototypesFileIntoConfig(StringRef Path, NativeConfig &Config, std::string &Error)` 将单个原型 JSON 文件按符号合并进 `Config.InlineExternalPrototypes`（并记录到 `NativeConfig` 外部原型文件列表以保留 manifest 追踪，不破坏既有 manifest schema）。
  2. `tools/notdec-native-llvm.cpp`：
     - `--external-prototypes` 与 `--semantic-hints` 均支持**多次重复传入**（按 CLI 顺序叠加）。
     - 执行顺序：`--external-prototypes` 列表依次加载合并进 `Config.InlineExternalPrototypes`（同时单文件场景保持既有 stage 字段兼容）→ 再依次加载 `--semantic-hints` 列表，使每二进制 hints 自然覆盖库级原型，且 `stack-frame-rewrite` 与寄存器三阶段全部共享同一份合并后的原型表。
  3. `tests/native_pipeline_config_test.cpp`：补充数组形式（多库文件 + 内联覆盖、后者覆盖前者、相对路径解析、非法数组元素报错）、`loadNativeExternalPrototypesFileIntoConfig` 分层叠加、以及既有单文件/manifest 兼容性测试。
- **允许修改白名单**：`include/notdec-bin2llvm/core/NativePipelineSpec.h`、`lib/core/NativePipelineSpec.cpp`、`tools/notdec-native-llvm.cpp`、`tests/native_pipeline_config_test.cpp`。

---

### Cut A2（线 A，波次 2）：统一 `stack/` 与 `register/` 帧偏移 / 逃逸 / 无损位重组公共底座（`refactor-shared-frame-bit-utils`）

- **现状重复点**：
  1. `peelLosslessBitReassembly` 存在两份实现：`lib/passes/register/NativeQuickPreScanAndEvidence.cpp:41`（通用多路 `or` 树 + `APInt` 覆盖，2..512 bit）与 `lib/passes/stack/NativeStackCanaryCleanup.cpp:2517`（旧版 2 路 `or`）。
  2. `isNativeStackAlloca` 命名判据散落在 7+ 处（`NativeStackAddress.cpp`、`NativeStackFrame.cpp`、`NativeStackCanaryCleanup.cpp`、`NativeSpillReloadForward.cpp`、`NativeLocalSsaEffectSummary.cpp`、`RegisterDemandFrame.cpp`）。
  3. 常量帧偏移解析在 `NativeStackCanaryCleanup.cpp:2430-2745`（`nativeFrameConstantOffset`/`nativeFrameIntegerConstantOffset`）与 `RegisterInterfaceCleanup.cpp:14-106`（`constantAllocaOffset`/`integerFrameOffset`）重复实现。
  4. 未逃逸本地帧 worklist 判定在 `NativeSpillReloadForward.cpp:45` 与 `RegisterDemandFrame.cpp:13` 完全重复实现（前者甚至注释“与 `nativeFrameEscapes()` 保持一致”），安全低区逃逸信息 `computeFrameEscapeInfo` 与 `collectDerivedFrameAllocas` 位于 `RegisterDemandFrame.cpp`。
- **目标架构**：新增共享只读基础模块 `include/notdec-bin2llvm/passes/stack/NativeFrameUtils.h` 与 `lib/passes/stack/NativeFrameUtils.cpp`（不增减任何 pipeline stage，不改变分析算法语义），由 `stack/` 与 `register/` 共同复用，删除上述重复实现并补齐底座单元测试。

---

## 3. 执行与验收记录（2026-12-30）

全部代码改动均遵循“独立 worktree → `dsh` 执行 → Reviewer 二次审计与独立复测 → 独立只读 `dsh` 复审（收口至 `0 Blocker / 0 Major`）→ `worktrees/MERGE-LOCK` 线性快进合流 → 释放 worktree”闭环，主工作区保持干净。

### 3.1 线 B — 跨二进制可复用库级第三方原型文件支持

1. **工具侧实现（`837bbac`，`feat(prototypes): support composable library external_prototypes arrays and repeatable CLI flags`）**：
   - 文件：`include/notdec-bin2llvm/abi/NativeExternalPrototype.h`、`lib/abi/NativeExternalPrototype.cpp`、`include/notdec-bin2llvm/core/NativePipelineSpec.h`、`lib/core/NativePipelineSpec.cpp`、`tools/notdec-native-llvm.cpp`、`tests/native_pipeline_config_test.cpp`（6 文件 `+1113/-127`）。
   - 核心能力：
     - 新增 `loadNativeExternalPrototypesFileJson`（仅加载文件显式声明条目，不预填内置默认表），支持 `semantic-hints.json` 与 `pipeline.json` 顶层 `external_prototypes` 为对象、单路径字符串、或**有序数组**（元素为路径字符串或内联对象，从左到右按符号覆盖，后加载文件可显式将前序覆盖的内置符号改回默认值）；
     - CLI `--external-prototypes` 与 `--semantic-hints` 均支持多次重复传入，按 `--external-prototypes`（左到右）→ `--semantic-hints`（左到右）顺序合并进 `Config.InlineExternalPrototypes`（使 `stack-frame-rewrite` 与寄存器三阶段共享同一份原型表），并在传入任意 `--external-prototypes` 时清空寄存器 stage 旧原型路径；
     - `loadNativeSemanticHintsIntoConfig` 与 `loadNativeExternalPrototypesFileIntoConfig` 全程原子提交，任何错误路径均保持原 `Config` 不变；`parseNativeConfig` 顶层路径统一按 `Config.RootPath` 解析。
   - 复审与验收：首轮只读复审捕获 4 项可修 Major（默认表 diff 吞掉显式复位、多 `--external-prototypes` 漏清 stage 旧路径、失败原子性、`RootPath` 一致性），聚焦工单收口后二轮只读复审结论 **`0 Blocker / 0 Major`**；`native_pipeline_config_test` 与 `notdec-native-llvm.cpp.o` 编译全过。

2. **Bench 侧库级原型包与脚本升级（非 git 目录 `/sn640/NotDec-bin2llvm-Bench/`）**：
   - 新建跨二进制可复用的 FFmpeg 6.x 公开 C API 原型包 `/sn640/NotDec-bin2llvm-Bench/prototypes/ffmpeg.json`（初始 45 个符号，结合 `ffmpeg-libavfilter` 闭环实测验证后扩充至 **56 个公开 `av_*` 符号**，经 `notdec-native-llvm --print-config --external-prototypes prototypes/ffmpeg.json` 校验通过）。
   - 升级 `/sn640/NotDec-bin2llvm-Bench/scripts/verify_agent_hints.py`（+42 行）与 `/sn640/NotDec-bin2llvm-Bench/scripts/run_agent_override.py`（+105 行）：支持 `external_prototypes` 数组 schema 校验与可重复 `--external-prototypes`，自动透传至 Agent 提示词（含预加载符号列表，避免 Agent 重复声明）、一键验证器与独立终验；`py_compile` 与边界验证全过。

### 3.2 线 A — `NativeStackPadSlot` 活跃 `pop` 对齐补位识别与大函数前向可达性修复

1. **Cut A1（`b93591e`，`fix(stack): recognize callee-saved alignment pad pop reclaims terminating in aborting noreturn calls`）**：
   - 文件：`lib/passes/stack/NativeStackPadSlot.cpp`、`tests/native_stack_pad_slot_test.cpp`（2 文件 `+801/-25`）。
   - 核心改动：
     - 新增 `isTerminatingNoReturnExternalCall` 严格白名单（仅 6 个无用户 `atexit`/析构回调、无栈展开且默认表带 `NoReturn=true` 的中止/立即退出函数：`__stack_chk_fail`、`abort`、`_exit`、`__assert_fail`、`__assert_perror_fail`、`__assert`）；
     - 修复 `isKnownNoReturnExternalCall` 对 `error`/`error_at_line` 的 `@RDI` 按低 32 位 `int status` 判定；
     - 放行 callee-saved `pop` 进入 `collectClobberedPopsForCall` 及共归纳不动点（启用 `requireLocalOverwriteOnly=true`），同步支持 `hintedCallsiteStackBytes` 调用点；新增 `RejectedReclaimLoads` 在 `isDeadPadReclaim` 顶部阻断所有被 `badOffsets`/`PrologueSaveSlots` 过滤的 caller-saved 与 callee-saved `pop` 回退放行；已证 `ExactUpperBound` 的内部 callee 不被冲突 hint 静默覆写。
   - 复审：首轮只读复审提出 1 Blocker / 3 Major（收窄白名单剔除 `exit`/`err*`/`error*` 与无默认原型死条目、32 位 status 截断、caller-saved `RejectedReclaimLoads` 阻断），收口后二轮复审 **`0 Blocker / 0 Major`**，`native_stack_pad_slot_test` 通过。

2. **Cut A1b（`df7d58c`，`fix(stack): prefer forward bounded reachability in pad slot overwrite check`）**：
   - 实测 `ffmpeg-libavformat::FUN_100090`（652 基本块）时发现：Cut A1 已消除 `bb_1031df` 的 `pop %rbx`，但 `push %r10` 仍被中部 `bb_100c72` 的同槽 `load`（`pop %rcx`）卡住——原因是 `canStoreReachLoadWithoutOverwrite` 仅做从 `load` 出发的反向有界搜索（`MaxBlocks=256`），在 652 块函数中超预算保守返回 `true`，而 `bb_1031df` 前向仅 6 块即达 `ret`/`__stack_chk_fail`、根本不可达 `bb_100c72`。
   - 改动：`lib/passes/stack/NativeStackPadSlot.cpp`、`tests/native_stack_pad_slot_test.cpp`（2 文件 `+287/-43`），改为**前向有界精确搜索优先**（初始块不预先入 `visited` 以正确处理同块循环回边），仅超预算时回退既有反向有界搜索；独立只读复审 **`0 Blocker / 0 Major`**，`native_stack_pad_slot_test` 通过。
   - **实测验证**：
     - 抽取单函数 `FUN_100090`（`--external-prototypes prototypes/ffmpeg.json` + 仅 1 条 `stack_arg_bytes=8` callsite hint）：**`reads: 19 → 0`**、`verify=OK`，真实栈实参 `store ptr %notdec_stack.native` 完整保留、`push %r10` 与 `pop %rbx` 精准成对消除；
     - 全量 `ffmpeg-libavformat` 复验：**`reads: 89 → 43（Round 1）→ 26（Round 2，-70.8%）`**，**`R10: 17 → 0`**（所有 caller-saved 读归零，`FUN_100090` store 精确 `232 → 231`）、`verify=OK`、`unmatched_hints=0`、`unobserved=0`。

### 3.3 线 A — 统一 `stack/` 与 `register/` 公共底座（Cut A2）

- **提交**：**`d73039c`** (`refactor(stack,register): unify frame alloca, offset, escape, and lossless bit-reassembly utilities`)
- **文件**：新建 `include/notdec-bin2llvm/passes/stack/NativeFrameUtils.h`（83 行）与 `lib/passes/stack/NativeFrameUtils.cpp`（1202 行），更新 `lib/CMakeLists.txt` 及 `stack/`、`register/` 10 个文件与单测 `tests/native_spill_reload_forward_test.cpp`（11 个修改文件净删 620 行重复实现：`+647/-1267`）。
- **消除的重复实现**：统一 `isNativeStackAlloca`/`isNativeStackAllocaName`（覆盖 8 处调用点、精确保持各自 `includeAligned`/`includeShadow` 开关）、统一 `peelLosslessBitReassembly`（通用多路 `or` 树 + `APInt` 覆盖，移除 `NativeQuickPreScanAndEvidence.cpp` 与 `NativeStackCanaryCleanup.cpp` 重复实现）、统一常量帧偏移解析（`NativeStackCanaryCleanup.cpp` 与 `RegisterInterfaceCleanup.cpp`）、统一 `nativeFrameEscapes`/`computeNativeFrameEscapeInfo`/`collectDerivedNativeFrameAllocas`（移除 `NativeSpillReloadForward.cpp` 与 `RegisterDemandFrame.cpp` 重复实现）。
- **复审与验收**：独立只读复审 **`0 Blocker / 0 Major`**；`native_stack_pad_slot_test`、`native_register_localssa_test`、`native_register_demand_test`、`native_register_interface_test` 4/4 通过，新增 4 组 `NativeFrameUtils` 底座单测全过。

### 3.4 全量 `clang22` 428 语义护栏与 `bench2-large` 18 件快照基线刷新

1. **全量 `clang22` 428 语义护栏（`20261230-df7d58c-clang22-all428-lift`）**：
   - 在 `df7d58c` 上跑完全量 428/428 `clang22` coreutils lift + LLVM 22 verify + audit（耗时 4m26s）：**`428/428 verify_ok`**、**`unknown=0`**、**`audit_reads=291`**。
   - 逐 case 对全部 428 份 `out.ll` 与已过全量 Alive2 验证的 `20261229-8ac1e98-clang22-all428-sem-equiv` 做 SHA-256 比对：**`changed=0 / 428`（字节完全一致）**，数学等价锁定全部 28,226 函数 `EQ=10,745`、`0` 例 `EQ→NEQ` 回归。

2. **`bench2-large` 18 件快照与基线全量刷新（`20261230-df7d58c-bench2large-all18`，已更新 `runs/latest-bench2large`）**：
   - 全部 18 件二进制在 `df7d58c`（含 `3030aa4` `.cold` 修复与本轮 Cut A1/A1b/A2/B1）完成全量重 lift 刷新 `000-instcombine-after.bc` 快照，随后串行 `--start-stage stack-frame-rewrite` 产出完整基线：
     - **`18/18` `verify_ok = true`**、**`unknown = 3`**（仅 `python`）、**`unobserved = 4`**；
     - **总残留读：`652 → 591`（`-61` / `-9.4%`）**；
     - `.cold` 伪 stub（`declare @notdec_native_*`）：`vim` **`515 → 0`**、`php-ffi` **`42 → 0`**、`ffmpeg-libavfilter` **`15 → 0`**、`ffmpeg-libavcodec` **`47 → 35`**；
     - 关键单项变化：`vim` **`109 → 48`**（`-56.0%`）、`ffmpeg-libavcodec` `191 → 190`、`ffmpeg-libavfilter` `138`、`ffmpeg-libavformat` `89`、`tmux` `17`；0-read 保持 5/18（`fortune`/`php-calendar`/`php-sockets`/`vsftpd`/`wrk`）。

### 3.5 线 B — `bench2-large` 端到端 Agent 交互闭环标定（全套 4 件汇总）

全部基于刷新后的 `20261230-df7d58c-bench2large-all18` 快照实跑，产物全部经 LLVM 22 `llvm-as` + `opt -passes=verify` + `metrics.json` 验证通过，**0 unmatched hints**：

| 二进制 | 静态基线 reads | Agent 闭环 reads | 降幅 | verify / unmatched | 共享库级原型复用 | 关键标定摘要 |
|---|---:|---:|---:|---|---|---|
| `ffmpeg-libavformat` | `89` | **`26`** | **`-63` (-70.8%)** | OK / `0` | `--external-prototypes prototypes/ffmpeg.json` | Cut A1+A1b 打通 `FUN_100090` `R10: 17→0`（`43→26`），全部 caller-saved 读归零，仅余 `FS_OFFSET=8` 与 callee-saved 边界读 |
| `ffmpeg-libavfilter` | `138` | **`53`** | **`-85` (-61.6%)** | OK / `0` | `--external-prototypes prototypes/ffmpeg.json` | 复用 45 个 FFmpeg 原型 + 增量补充 11 个 `av_*`（已反哺入 `ffmpeg.json` 至 56 个）+ 24 callsites + 24 functions；`external: 19→0`、`indirect: 54→14`（含 `FUN_768850` 6 条 `RSI` 读清零）、`RCX: 11→0`、`RSI: 33→3` |
| `vim` | `48`（`.cold` 前 `109`） | **`27`** | **`-21` (-43.8%)**（累计 `-75.2%`） | OK / `0` | — | 3 个外部原型（`PyErr_Format`/`dcngettext`/`tputs`）+ 1 处变参 `stack_arg_bytes=0` + 86 个 `void` 函数签名钉死；`RAX: 19→0`、`unobserved: 1→0` |
| `tmux` | `17` | **`8`** | **`-9` (-52.9%)** | OK / `0` | — | 1 处内部变参 `FUN_55110->FUN_69630`（`"%s: wp=%%%u"`, `D=0`）+ 2 个 RB-tree 辅助函数 `FUN_c2fb0`/`FUN_c2500` 签名（经反汇编核对）；`vararg consumers` 与 `semantic override hints` 全部清零 |
| **4 件合计** | **`292`** | **`114`** | **`-178` (-61.0%)** | **4/4 OK / 0** | — | 充分验证“静态确定分析 + 库级可复用原型 + 少点 Agent 语义注入”协同路线 |

