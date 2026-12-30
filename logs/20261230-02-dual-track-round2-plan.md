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

## 3. 执行与验收记录（待追加）
