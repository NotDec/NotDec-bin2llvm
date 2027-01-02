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


---

## 3. 执行结果、独立复审与全量验收记录

### 3.1 代码合流与独立复审（主仓 `8c6c738 → 7e9e788`，严格线性快进）

| 切口 | 提交 | 核心改动 | 独立只读 `dsh` 复审与验收 |
|---|---|---|---|
| **Plan** | `8e4e36e` | 记录 Round 7 精确根因与规划 | — |
| **Cut A1** | `9b38a70` | `lib/passes/stack/NativeStackPadSlot.cpp` + `tests/native_stack_pad_slot_test.cpp`：收紧 `identifyProloguePad()`（遇非 push `@RSP` 写、非寄存器 push、普通内存写、`MemIntrinsic`、`partial_write(@RSP)`、volatile/atomic、非 helper 调用立即截断），并在 `decideReclaims()` 前增加 `__int128` 溢出安全的 `unmarkUnsafeProloguePadPush()` 撤销落入传出实参区的补位判定 | 2 轮独立复审收口（补齐 `unmarkUnsafeProloguePadPush` 执行序、内部 `Known && Bytes` 非精确上界、`__int128` 防溢出、`OutgoingRegionKeys` `D%16==8` 边界、volatile/atomic 写截断），`native_stack_pad_slot_test` 通过 |
| **Cut A2** | *主动废弃* | 原拟对 `vim::FUN_2eafa0` 做 `EntryStackPointer` 负偏移按 Use 局部化 | 独立复审正确指出 2 处 soundness Blocker（运行期来自 callee 返回的 `%r12`/`%rax` 动态偏移无法静态证明落在 `[frameLow, 0)` 内，且跨 `call 2f2790` 写 `@R12` 无法在 `stack-frame-rewrite` 内证明死值）；坚持 soundness 红线干净废弃并释放 worktree，诚实保留 `FUN_2eafa0` 1 处 `@RSP` 读 |
| **Cut A3** | `a37e82d` | `RegisterEliminationModel.cpp`、`NativeVarArgRewrite.cpp`、`NativeStackCanaryCleanup.cpp` 寄存器全局辅助函数全部委托 `NativeFrameUtils`；`RegisterInterfaceBodyRewrite.cpp::rewriteStackParamLoads()` 对因后续块宽尾调用 `store` 标为 `unsafe` 的栈形参槽，在无前驱入口块内对严格早于 `firstBarrier`（含 `mayWriteToMemory()`、`notdec_stack.shadow*`、全边界/AS/scalable 守卫）的前置只读 `load` 做 sound 替换 + `tests/native_register_interface_test.cpp` | 独立复审收口至 **`0 Blocker / 0 Major`**（补齐排除 `notdec_stack.shadow*`、alloca 边界/AS 校验、收窄纯 helper 白名单排除 `notdec.register.userop.*`、`mayWriteToMemory()` 兜底与真实负向单测），`native_register_interface_test` + `native_register_stack_test` 通过 |
| **Cut S1** | `7e9e788` | 跨 20 文件实现 `--semantic-hints` 的 sound `preserves`（`callsites[].preserves` 仅不透明调用，已定义内部 callee 告警并忽略；`functions[].preserves` 仅声明，已定义内部函数 fail-closed 报错；与 `returns`/`PinnedSignatures`/内置+stage+inline 外部原型冲突 fail-closed 报错含 AArch64 128-bit `LongDouble`；统一 `isForbiddenPreservesRegisterName` 拦截 SP/flags/TLS；Phase 1 持久化 `!notdec.callsite_preserves_hint` 并在 Phase 1/2/3 一致按 `throughBits`/`MayBeDefined=0` 消费，覆盖 0 参空形状声明调用与部分位宽直通拼接，Phase 3 清理临时元数据）+ 同步更新 3 套单测 | 2 轮独立复审收口（修复 `native_register_localssa_test.cpp` 镜像结构体 ODR/ABI 对齐、`TypedReturn`/内置与 stage 原型冲突、AArch64 `LongDouble` 回退、0 参声明调用跳过 `rewriteCallOuts`、`call.eraseFromParent()` 后悬空指针、空 hints 清理旧元数据、`std::stoul` 异常防护），3/3 单测全过 |
| **Cut B1** | Bench scripts | `/sn640/NotDec-bin2llvm-Bench/scripts/{verify_agent_hints.py, run_agent_override.py}`：加入 `preserves` schema 校验与 4 条静态 soundness 规则（`preserves_forbidden_register`、`preserves_conflicts_with_returns`、`preserves_standard_c_library`、`function_preserves_internal_defined_suspect`），并在提示词明确 `preserves` 仅用于反汇编确证的手写 SIMD/JIT 不透明调用或 `notdec_native_*` 声明 | `py_compile` + 正/负向规则单测 + 13/13 既有 `bench2-large` hints 全绿（0 告警） |

### 3.2 主仓全量验证与语义护栏（`7e9e788`）

1. **主仓编译与核心单测**：`/sn640/run-heavy.sh ninja -C build -j4` 构建 `notdec-native-llvm` 与 6 套核心单测（`native_stack_pad_slot_test`、`native_register_stack_test`、`native_register_interface_test`、`native_pipeline_config_test`、`native_register_demand_test`、`native_register_localssa_test`），**6/6 全通过**。
2. **全量 `clang22` 428 `sem-equiv` 护栏**：
   - 运行 `20270102-7e9e788-clang22-all428-lift`（150.1s）：**428/428 `verify_ok`**、`unknown = 0`、`audit_reads = 291`、`unobserved = 2`；
   - 与已过全量 Alive2 验证（`EQ = 10,747`）的 `20270102-3748546-clang22-all428-lift` 逐函数做严格 alpha 等价校验：**428/428 严格 alpha 等价（`non_alpha_eq = 0`，57 件差异仅为 SSA/元数据编号变化）**，数学上严格保证 **`0` 例 `EQ→NEQ` 回归**。
3. **纯静态 `bench2-large` 复核（`7e9e788`）**：
   - `vim` 纯静态：`40 → 38`（**`-2` 读**，`@RSP: 4 → 2`，`FS_OFFSET = 0`，`verify = OK`）；`FUN_3305e0`（`stack+8/16`）与 `FUN_2e6f10`（`stack+8..32`）传出栈实参完整恢复；
   - `ffmpeg-libavcodec` 纯静态：`170` 读（`verify = OK`、`unobserved = 0`、`FS_OFFSET = 0`）；`FUN_48d250`（`stack+8..56`）、`FUN_48f630`（`stack+8..32`）、`FUN_48fc20`（`stack+8..40`）连续栈形参前缀全部恢复；
   - `bench2-large` 全套 18 件纯静态总读：**`591 → 548`（`-43` 读，较 Round 6 `550` 再降 `-2`）**。

### 3.3 线 B `--strict-soundness --refine` 与 stripped 反汇编二次审计（全套 18 件）

在 `7e9e788` + `--strict-soundness` 硬门禁下完成 `vim` 刷新与 3 件 FFmpeg 库增量精化，**逐条对照 stripped 二进制 `objdump -d` / `.rodata` 二次审计确认 100% Sound，0 例伪造、0 条告警**：

| Case | 基线 | Round 6 | Round 7 | 本轮变化 | 二次反汇编审计核证摘要 |
|---|---:|---:|---:|---:|---|
| `ffmpeg-libavcodec` | 190 | 100 | **78** | **-22** | 4 个未提升 VP9/H264 汇编片段声明（`notdec_native_9ec063`/`9ec1c3`/`9ecb56`/`9ecc76`）递归反汇编全路径验证（含 `0x9ec47d` 入口/出口成对 `neg %rdx` 对合还原）确认严格保留 `[RDX,R10,R11]`；移除 `FUN_9ecb40`/`FUN_9ecc60`/`.L_9ecb10`/`.L_9ecc30` 旧版多余 `ZMM11` 形参；补全 `avpriv_float_dsp_alloc(i32)->ptr` 与 3 处 `.rodata` 格式串实证变参调用点（`e1983` 0 参、`bc9b5`/`bca04` 各 1 整型变参，`stack_arg_bytes=0`） |
| `ffmpeg-libswscale` | 34 | 30 | **12** | **-18** | 16 处 `FUN_5e690`/`FUN_5e810` JIT 缩放间接调用经反汇编验证保留 `[RDI,RCX,RDX,R8,R9,R10,R11]` + 2 处 `FUN_706c::bb_8779` `av_log`（`stack_arg_bytes=24`） |
| `ffmpeg-libavutil` | 18 | 14 | **11** | **-3** | 3 处 AVX FFT 间接调用经反汇编验证保留寄存器（`.L_c9380::bb_c953f` `preserves:[RSI]`、`.L_c9600::bb_c98cf` `preserves:[R8]`、`FUN_c9950::bb_c9bd6` `preserves:[R8]`） |
| `vim` | 48 | 21 | **19** | **-2** | 复用既有 hints 在 `7e9e788` 独立重验，直接兑现 Cut A1 修复带来的 `-2` 读（`@RSP: 4 → 2`） |
| **全套 18 件总计** | **591** | **265** | **220** | **-45** | **18/18 `verify=OK`、13/13 `unmatched=0`、13/13 `soundness_warnings=0`、18/18 `FS_OFFSET=0`**，总降幅 **`-371`（`-62.8%`）** |

### 3.4 Round 8 推荐切口

1. **线 A（确定性静态与共享底座）**：
   - 排查 `ffmpeg-libavcodec` 残余中归属静态分析的机械模式（如 `FUN_83e340` 等高扇出函数中的 callee-saved / 寄存器位切片与 `ZMM0` 高 32 位 lane 提取，以及残余 `@RSP` 读的尾调用/对齐帧边界核查）；
   - 继续清理跨 pass 零散的栈偏移与寄存器辅助重复代码，沉淀至 `NativeFrameUtils`。
2. **线 B（Agent 闭环质量与可复用性）**：
   - 将 `avpriv_float_dsp_alloc` 等高复用 FFmpeg 内部库原型沉淀回 `/sn640/NotDec-bin2llvm-Bench/prototypes/ffmpeg.json`，并评估对 `ffmpeg-libavfilter`（32 读）与 `wolfssl`（26 读，含手写汇编密码原语）在 `--strict-soundness` 下应用 `preserves` + `--refine` 增量精化。
