# 双轨路线 Round 7 规划与执行日志：Sound `preserves` 语义提示、Prologue Pad / 栈帧局部化根因修复、栈形参前缀修复与严格 Soundness 增量精化

## 原始 Prompt

> 继续按静态确定分析与 Agent 语义交互协同的定位，以及当前静态/Agent 硬分工，推进架构重构与 AGENT 交互式 lifting 两条线。当前 main 8c6c738：bench2-large 纯静态 591→550，全部 18 件纯静态与 Agent 闭环两侧 FS_OFFSET 均 100% 清零；18 件 Agent 闭环在严格 soundness 门禁下总读 591→265（-55.2%），18/18 verify、13/13 unmatched=0、soundness_warnings=0；全量 clang22 428 通过且与已验基线 428/428 字节一致，0 EQ→NEQ。上一轮留出的切口：① 为 --semantic-hints（callsites[]/functions[]）设计 sound 的 preserves 字段并在 Phase 1/2 按直通位（throughBits、MayBeDefined=0）消费，预计解锁 ffmpeg-libswscale 18 读 + libavcodec FUN_9ec* 10+ 读 + libavutil 3 读共 30+ 手写 SIMD 保留寄存器读；② 线 A 排查 libavcodec 栈形参前缀缺口（FUN_48d250/FUN_48f630/FUN_48fc20）与 vim 残余 4 处 @RSP 读，并继续把零散 pointerIsRegisterGlobal/isRegisterGlobal/registerGlobalFromPointer 委托 NativeFrameUtils。
>
> 重要原则（本轮及后续每轮都要强调并遵循）：能交给 Agent 理解语义而合法消除的寄存器，交由 Agent 语义交互（--semantic-hints 的 callsites/functions/prototypes 等）处理；不要为了压读数在静态分析里堆叠脆弱启发式，或强行用静态分析解决本应由语义判断的寄存器。静态侧只做确定性、可证明的机械模式与全程序传播，并保持 --strict-soundness 与反伪造红线。
>
> 下一轮请继续（顺序可自行调整）：
> - 线 A/B 协同：评估并推进 semantic-hints 的 sound preserves 表达力（先确认其 sound 边界、消费点与验证方式，避免任何不 sound 的乐观假设）；
> - 线 A：上述栈形参前缀缺口、vim 残余 @RSP 读与共享工具收口；
> - 线 B：继续提升 Agent 闭环质量与可复用性，坚持 --strict-soundness 硬门禁。
>
> 要求：先读清现状与最新日志；改动走独立 worktree、独立复审、线性合流；Reviewer 只规划/复审/验收，具体执行交 dsh；构建默认 -j2、显式最多 -j4、同时最多 2 个 build，重任务用 /sn640/run-heavy.sh；需要语义护栏时单独跑全量 clang22 428 sem-equiv；文档只用现行架构口径，不用“第几代”编号，不提及已放弃设计。不要中途停下问是否继续，完成或被真正阻塞时汇总。

---

## 1. 现状核查与精确根因定位

基线提交：`8c6c738`（`bench2-large` 18 件纯静态 `591 → 550`；18 件 100% Sound Agent 闭环总读 `591 → 265`、`18/18 verify OK`、`unmatched=0`、`soundness_warnings=0`、`FS_OFFSET=0`；全量 `clang22` 428 `sem-equiv` 0 回归）。

### 1.1 线 A — 精确根因定位（均不增减 `Arch2.md` 分析阶段）

1. **严重误编译根因：`vim` 残余 2 处 `@RSP` 读（`FUN_3305e0`、`FUN_2e6f10`）源于 `NativeStackPadSlot::identifyProloguePad()` 误删真实传出栈实参**：
   - 微快照抽取与 stripped 反汇编交叉证实：
     - `vim::FUN_338540`（`0x338560`–`0x33857c`）：callee-saved 保存后执行 `sub $0x8, %rsp`（`delta == -8`），随后为内部调用 `FUN_3305e0` 压入两个真实栈实参 `push $0x0; push %r8`；`identifyProloguePad()`（`lib/passes/stack/NativeStackPadSlot.cpp:2262-2308`）因 `sub $0x8, %rsp` 的 `delta == -8` 未触发 `delta != -8` 截断，且对非寄存器 push（`push $0x0`）执行了 `continue` 而非 `return`，将传出实参 **`push %r8` 误判为 `PROLOGUE_PAD`（`off=-72 reg=R8`）并静默删除**；
     - `vim::FUN_e8360`（`0xe8384`–`0xe8392`）：callee-saved 保存并进入函数体后为内部调用 `FUN_2e6f10` 压入四个真实栈实参 `push $0x0; push $0x1; push %rsi; push $0x0`；`identifyProloguePad()` 同样跳过 `push $0x0; push $0x1`，将第 8 实参 **`push %rsi` 误判为 `PROLOGUE_PAD`（`off=-48 reg=RSI`）并静默删除**（调用后用 `add $0x20, %rsp` 回收，`LoadsBySlot` 为空导致 `applyPairFixpoint` 零拦阻直接删掉真实栈实参）；
     - 真实栈实参写栈被静默删除后，Phase 3 `refineInternalStackParams()` 在调用点读不到被删槽位，被迫裁剪 `FUN_3305e0` 的 `stack+8/16` 与 `FUN_2e6f10` 的 `stack+16/24/32` 栈形参，直接暴露出两处 `@RSP` 读。
   - **Sound 修复（Cut A1）**：
     - 收紧 `identifyProloguePad()`：在入口块遇到以下任一指令立即结束序言扫描（`return`）：非 lifter helper 调用、`AtomicRMW`/`AtomicCmpXchg`/`Fence`、非寄存器 push（`PushRecord.Register.empty()`）、非 `PushRecordByStore` 的非寄存器内存写，以及**不配对 `PushRecordByStore` 的 `@RSP` 写**（精确拦断 `sub $0x8, %rsp`）；
     - `applyPairFixpoint()` 纵深防御：若 `ProloguePadPush` 所在槽位落入任意调用的 `OutgoingRegionKeys`，或被任一非 helper 调用的调用点 SP/已知内部 `CalleeInfo.Bytes`（或未知 callee 的 `[rsp+0]`）覆盖，必须从 `PadPushSet` 撤销，绝不删除传出实参。

2. **栈缓冲别名误编译根因：`vim::FUN_2eafa0` 残余 1 处 `@RSP` 读源于 `NativeStackFrame.cpp` 整指令级跳过 `valueFeedsStackPointerStore` 负偏移栈指针**：
   - stripped 反汇编（`0x2eaff4`–`0x2eb054`）与微快照证实：`lea -0x50(%rbp), %r13` 已局部化到 `notdec_stack.native + 16`（`alloca [104 x i8]` 对应 `[EntrySP-104, EntrySP)`），但 GCC 把写字符串结尾 `'\0'` 的偏移 `-0x50` 拆成 `lea -0x30(%r12), %rcx; lea (%rcx,%rbp), %r12; movb $0, -0x20(%rax,%r12)`；
   - `NativeStackFrame.cpp:2560-2580` 中 `%RSP2`（`EntrySP - 8`，原 `RBP`）同时流向尾声 `lea -0x28(%rbp), %rsp`（`store @RSP`）与局部缓冲地址计算 `%unique_4a00_8 = add %unique_4e00_861, %RSP2`；因 `valueFeedsStackPointerStore(%RSP2)` 为真，整个 `%RSP2` 被跳过局部化，导致写 `'\0'` 落到原始 `%RSP.entry - 88 + idx` 而与 `notdec_stack.native` 失配；
   - **Sound 修复（Cut A2）**：对负偏移 `EntryStackPointer` 整型指令（`offset < 0` 且处于本地帧 `[frameLow, 0)`），若仅因部分用户流向 `@RSP` 写或入口栈实参读取而不能整指令 RAUW，则按 **Use 粒度**把不流向 `@RSP` 写且不流向入口栈实参读取的非 SP 用户（如 `%unique_4a00_8`）替换为 `stackIntegerForOffset(offset, type)`，同时保留 `@RSP` 跟踪与入口栈实参读用户不变，既修复栈缓冲别名又消除 `FUN_2eafa0` 的 `@RSP` 读。

3. **`ffmpeg-libavcodec` 栈形参前缀缺口（`FUN_48d250`/`FUN_48f630`/`FUN_48fc20`）与 `vim::FUN_b2270` 精确归因**：
   - 微快照证实 4 个函数同源：入口块读 `i32 [RSP.entry + 8]`（以及 `+24/+32`），后续尾调用块覆写更宽的 `i64 [RSP.entry + 8]` 传出栈实参，且在 `store` 与 `tail call` 之间存在非帧 RAM 读（`FUN_48d250` 读虚表函数指针、`FUN_b2270` 读 `[RDI.arg + 68]`）。
   - **Sound 边界判定**：
     - 跨任意 `inttoptr` RAM 读删除尾调用 `store [RSP.entry + 8]` 不 sound（无 no-alias 证明，可能与 RAM 读别名），因此尾调用 `store` 对应的 `@RSP` 读属于诚实保守保留，禁止用启发式硬删；
     - 但在 `RegisterInterfaceBodyRewrite.cpp::rewriteStackParamLoads` 中，当某栈形参槽因后续块的宽写触发 `unsafe = true` 时，**入口块中位于一切可能写内存指令（任何 `StoreInst`/`CallBase`/原子指令）之前的同槽 `load`**（LLVM IR 保证 `entry` 块无前驱）必然严格读取未修改的入口栈形参值；允许对此类入口块前置只读 `load` 做 100% sound 替换，可彻底消除 `FUN_48d250`/`FUN_48f630`/`FUN_48fc20` 的栈形参前缀缺口（防止 DAE 误删 `stack+8`/`stack+24`/`stack+32` 形参）。

4. **共享底座收口（Cut A3）**：
   - 将零散的 `RegisterEliminationModel.cpp::pointerIsRegisterGlobal`、`NativeVarArgRewrite.cpp::isRegisterGlobal`、`NativeStackCanaryCleanup.cpp::{registerGlobalFromPointer, registerName}` 统一委托至 `NativeFrameUtils::{nativeRegisterGlobalFromPointer, nativeRegisterName}`。

### 1.2 线 A/B 协同 — `--semantic-hints` 的 Sound `preserves` 设计（Cut S1 + Cut B1）

实测三件 FFmpeg 库中全部 30+ 目标残留读（`libswscale` `FUN_5e690`/`FUN_5e810` 18 读、`libavcodec` `FUN_9ec* -> notdec_native_9ec*` 10+ 读、`libavutil` `bb_c953f`/`bb_c98cf`/`bb_c9bd6` 3 读）**100% 为不透明调用点**（间接调用或对声明 `isDeclaration()` 的直接调用），无需覆盖任何已定义内部函数的静态分析结论。

#### Sound 契约与边界（硬红线）
1. **Schema 扩展**：
   - `callsites[].preserves`：可选寄存器槽数组（同 `params`/`returns`，支持 `"R10"` 或 `{"register": "R10", "width": 32}`），仅作用于**间接调用**或**对声明（`isDeclaration()`）的直接调用**；若指向已定义内部函数则显式告警并忽略，绝不覆盖内部函数 IR 静态求得的 `MayBeDefined`。
   - `functions[].preserves`：可选寄存器槽数组（位于 `NativeFunctionConfig`，可单独构成有效声明），仅允许匹配**声明（`isDeclaration()`）**；若匹配到已定义内部函数则在 `applyFunctionClaims` 直接报错拒绝（fail-closed）。
2. **冲突与非法寄存器拦截（fail-closed）**：
   - 同一调用点或函数上 `preserves` 与 `returns` 存在重叠寄存器时解析/校验直接报错（同一寄存器位不可既“调用前后保持不变”又“由被调函数新定义返回”）；运行时另加 `preservedMask &= ~explicitReturnMask` 防御护栏；
   - 禁止在 `preserves` 中声明栈指针（`RSP`/`ESP`/`SP`）、标志寄存器（`CF`/`OF`/`SF`/`ZF`/`PF`/`DF`）与 TLS 寄存器（`FS_OFFSET`/`GS_OFFSET`）；
   - `warnUnmatchedCallsiteHints` 将 `hint.Preserves.has_value()` 纳入相关谓词，防止静默失配。
3. **三阶段一致消费与快照持久化**：
   - **Phase 1（`NativeLocalRegisterSSA` + `NativeLocalSsaEffectSummary`）**：在不透明调用上固化临时 `!notdec.callsite_preserves_hint`（供 `--start-stage register-interface-rewrite` 快照复现，Phase 3 清理）；`SummarySolver` 的 `accumulateCallOut`、`MayUseEntry` 的 `CallOut` `boundaryPrestep` 以及 `populateLocalSsaExitOriginFacts` 均以 `effectiveThrough = Abi.Unaffected | preservedMask` 统一按直通位（`MayBeDefined = 0`，回流 `pre` 值）求解，使外层内部包装函数（如 `FUN_9ec330`/`FUN_9ec420`）经静态数据流自动证明自身保留对应寄存器；
   - **Phase 2（`RegisterDemandPropagation`）**：`processCallOut` 的外部/间接分支先按 `throughBits = wanted & preservedMask` 将被观察位回流至 `info.Value`（`pre`），剩余位再路由到 `outputMask` 与 `BoundaryRead`；
   - **Phase 3（`RegisterInterfaceCallRewrite` + `RegisterInterfaceCleanup`）**：`rewriteCallOuts` 对外部/间接调用按 `defined = allOnes & ~preservedMask` 复用既有 `throughMask` 直通拼接 `pre` 值，并在收尾清除 `!notdec.callsite_preserves_hint`。
4. **Bench 反伪造门禁（Cut B1）**：
   - `verify_agent_hints.py` 校验 `preserves` schema，并新增 3 条静态 soundness 规则：`preserves_conflicts_with_returns`、`preserves_forbidden_register`、`preserves_standard_libc_callsite`（禁止对已知标准 C 库/预加载普通 C 库函数声明 `preserves`）；
   - `run_agent_override.py` 提示词明确指导仅对经 stripped 反汇编确证的手写 SIMD/JIT 间接调用或未提升 `notdec_native_*` 汇编片段使用 `preserves`。

---

## 2. 执行波次规划

- **波次 1（并行，零文件交集，最多 2 路构建 `-j2`）**：
  - Cut A1（`fix-prologue-pad-outgoing-arg`）：`NativeStackPadSlot.cpp` + `tests/native_stack_pad_slot_test.cpp`；
  - Cut A2（`fix-stack-frame-per-use-negative-sp`）：`NativeStackFrame.cpp` + `tests/native_register_stack_test.cpp`；
  - 独立只读 `dsh` 复审收口至 `0 Blocker / 0 Major`，`MERGE-LOCK` 线性快进合流。
- **波次 2（并行，零文件交集，最多 2 路构建 `-j2`）**：
  - Cut S1（`feat-semantic-hints-preserves`）：`NativeExternalPrototype.h`、`NativePipelineSpec.{h,cpp}`、`NativePipeline.{h,cpp}`、Phase 1/2/3 寄存器 pass（除 `RegisterEliminationModel.cpp`、`RegisterInterfaceBodyRewrite.cpp`）+ `tests/native_pipeline_config_test.cpp`、`tests/native_register_demand_test.cpp`；
  - Cut A3（`refactor-reg-global-utils-and-entry-stack-param`）：`RegisterEliminationModel.cpp`、`NativeVarArgRewrite.cpp`、`NativeStackCanaryCleanup.cpp`、`RegisterInterfaceBodyRewrite.cpp` + `tests/native_register_interface_test.cpp`；
  - 独立只读 `dsh` 复审收口至 `0 Blocker / 0 Major`，`MERGE-LOCK` 线性快进合流。
- **波次 3（主仓重编 + 全量 `clang22` 428 `sem-equiv` 语义护栏 + 静态基线验证）**：
  - `/sn640/run-heavy.sh ninja -C build -j4 notdec-native-llvm`；
  - 全量 `clang22` 428 `sem-equiv` 复测与 SHA-256 对比（若有变更 case 立即跑 Alive2 验证 0 回归）；
  - 重验 `vim` 纯静态（验证 `@RSP: 4 → 1`）与 `ffmpeg-libavcodec` 纯静态（验证 `FUN_48d250`/`FUN_48f630`/`FUN_48fc20` 栈形参前缀恢复）。
- **波次 4（线 B 工具升级 + `--strict-soundness --refine` + 汇总与文档收尾）**：
  - Cut B1：委派 `dsh` 更新 `/sn640/NotDec-bin2llvm-Bench/scripts/{verify_agent_hints.py, run_agent_override.py}` 并二次审计验证；
  - 在新静态底座 + `preserves` + `--strict-soundness` 门禁下对 `ffmpeg-libswscale`、`ffmpeg-libavutil`、`ffmpeg-libavcodec` 执行干净 `--refine`（逐条对照 stripped 反汇编二次审计），并刷新 `vim` Agent 独立验证；
  - 刷新 `agent_closure_summary.{md,tsv}`、更新 `Arch2.md`、`docs/skills/notdec-semantic-override/SKILL.md` 及本日志并提交。
