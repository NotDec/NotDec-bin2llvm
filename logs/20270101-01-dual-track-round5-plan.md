# 双轨路线 Round 5 规划与执行日志：Canary 跨 AS 假阳性 / 非叶尾调用标志收口、共享帧底座统一与存量 Hints 严格 Soundness 清洗

## 原始 Prompt

> 继续按静态确定分析与 Agent 语义交互协同的定位，以及当前静态/Agent 硬分工，推进架构重构与 AGENT 交互式 lifting 两条线。当前 main fcd3bd4：bench2-large 静态 591→569（FS_OFFSET 21→2）；18 件 Agent 闭环总读 324→230（-61.1% vs 静态 591）；libavcodec 190→90（较上轮 141 再降 51）、libavfilter 19、libavformat 18、wolfssl 26；18/18 verify、0 unmatched；全量 clang22 428/428 与基线字节一致，0 EQ→NEQ。libavcodec 原始 dsh hints 中伪造语义的条目已二次审计清除，保留 29 条 sound 签名，并新增 check_hints_soundness 静态护栏。
>
> 下一轮请继续（按上一轮留下的切口，顺序可自行调整）：
> - 线 A：处理 libavcodec 最后 2 处 FS_OFFSET（FUN_10b3d0/FUN_10cd00）和 FUN_47a2a0 尾调用 epilogue 标志用户（Offset != 0），并继续下一处共享分析/相位/规范化收口；
> - 线 B：用 check_hints_soundness --strict-soundness 对 Round 2/3 存量历史 hints 做集中复核清洗，固化反伪造约束；继续提升 Agent 闭环质量与可复用性。
>
> 要求：先读清现状与最新日志；改动走独立 worktree、独立复审、线性合流；Reviewer 只规划/复审/验收，具体执行交 dsh；构建默认 -j2、显式最多 -j4、同时最多 2 个 build，重任务用 /sn640/run-heavy.sh；需要语义护栏时单独跑全量 clang22 428 sem-equiv；文档只用现行架构口径，不用“第几代”编号，不提及已放弃设计。不要中途停下问是否继续，完成或被真正阻塞时汇总。

---

## 1. 现状深挖与精确根因定位

基线提交：`fcd3bd4`（`bench2-large` 18 件纯静态 569 reads，`FS_OFFSET=2`；18 件 Agent 闭环总读 230 reads，18/18 verify OK、`unmatched=0`；全量 `clang22` 428/428 字节一致、`EQ=10,747`、0 回归）。

### 1.1 线 A — 精确根因定位（均不增减 `Arch2.md` 分析阶段）

1. **`ffmpeg-libavcodec` 最后 2 处 `FS_OFFSET`（`FUN_10b3d0`、`FUN_10cd00`）**：
   - 使用 `llvm-extract` 抽取 `FUN_10b3d0`/`FUN_10cd00`（`001-stack-frame-rewrite-after.bc`）并在 `gdb` 下对 `eraseOrphanPrologueCanaryStores`（`lib/passes/stack/NativeStackCanaryCleanup.cpp:4750`）定点追踪证实：
     - `resolveFrameConstantOffset` 已精确解析出序言 canary 槽 `(%notdec_stack.native, 20464)`（位于 `[0, 20528)` 内），`!notdec.canary.check_removed = !{!{!"raw_sp"}}` 存在，`hasStackCheckFail == false`、`tlsLoad->hasOneUse() == true` 全部成立；
     - 唯一阻断来自 `orphanCanarySlotHasDirectUseOrEscape` → `pointerExplicitlyOverlapsFrameSlot`（line 3932）→ `valueDerivesFromFrameAcrossAddressSpace`（line 3777）→ **`valueExpressionsStayInAddressSpace`（line 211）的 64 层递归深度截断（`depth > 64` 返回 `false`）**！
     - 两个函数均为全 `addrspace(0)` 的 FFmpeg AAC/MDCT 编码函数，含展开后深度超过 64 层的整数算术表达式 DAG；`valueExpressionsStayInAddressSpace` 因深度截断返回 `false`，导致 `valueDerivesFromFrameAcrossAddressSpace` 把单地址空间深表达式误判为“跨地址空间派生”，从而 `orphanCanarySlotHasDirectUseOrEscape` 返回 `true` 钉死了已移除检查的序言 canary store。
   - **伴随发现的重复实现**：`NativeStackCanaryCleanup.cpp` 中 `pointerExplicitlyOverlapsFrameSlot`（lines 3915–3991）与 `pointerHasDirectOverlapWithFrameSlot`（lines 4196–4272）是完全逐行重复的 76 行副本（编译期甚至被 ICF 合并）。
   - **Sound 解决方案**：
     - 在公共底座 `NativeFrameUtils` 中新增只读函数级快检 `functionUsesOnlyAddressSpace(const llvm::Function &function, unsigned addressSpace)`（遍历函数内全部指令、类型、操作数及 `ConstantExpr`，仅当函数内绝无 `AddrSpaceCast` 且无 `AS != addressSpace` 指针类型时返回 `true`）与迭代式 `valueExpressionStaysInAddressSpace(const llvm::Value *value, unsigned addressSpace)`（用工作表 + `SmallPtrSet` + 4096 节点预算替代 64 层栈递归）；
     - `NativeStackCanaryCleanup.cpp` 委托 `NativeFrameUtils` 并在单函数入口缓存 `onlyFrameAddressSpace`，单地址空间函数绝不再因深算术链触发跨 AS 假阳性，多地址空间函数仍严格 fail-closed；同步合并 `pointerHasDirectOverlapWithFrameSlot` 与 `pointerExplicitlyOverlapsFrameSlot`。

2. **`ffmpeg-libavcodec::FUN_47a2a0` 尾调用 `epilogue` 标志用户（`Offset != 0`）**：
   - `llvm-extract` + stripped 反汇编（`0x47a3e3`、`0x47a4d5`）证实：`FUN_47a2a0` 为保存 6 个 callee-saved 寄存器的非叶函数（frame 136B = 48B 寄存器保存 + 88B 局部变量）；尾声与尾调用前的 `add $0x58, %rsp` 将 `RSP` 从 `EntryStackPointer - 136` 恢复至 **`EntryStackPointer - 48`（`Offset = -48 != 0`, `Base = nullptr`）**，随后生成 `lshr 63`（SF）、`icmp eq 0`（ZF）、`trunc i8 + llvm.ctpop.i8`（PF）标志计算，再 `pop rbx..r15` 并 `jmp FUN_479e10`。
   - `lib/passes/register/RegisterInterfaceCallRewrite.cpp:963` 仅在 `bareEntry`（`Offset == 0`）时放行 `isEpilogueFlagOpUser && traceEpilogueFlagChain`，误把 `Offset == -48` 的死标志计算判定为入口栈指针逃逸，阻止清理已消费的 `[RSP.entry + 8/16]` 尾调用传出 `store`。
   - **Sound 解决方案**：将 line 963 的前置条件放宽为 `valueAddress->Kind == NativeStackAddressKind::EntryStackPointer && valueAddress->Base == nullptr`（任意相对入口 SP 的常量偏移，仍完整保留 `isEpilogueFlagOpUser` + `traceEpilogueFlagChain` 护栏，保证只允许 `<= 8` 位标量标志算术并仅终止于死指令或 `<= 8` 位标志寄存器全局/边界，绝不放行分支、`select`、`ret`、`inttoptr`、`call_in` 或内存/GPR 逃逸）。

3. **下一处高收益共享分析底座/规范化收口（Cut A2）**：
   - 排查 `stack/`、`register/`、`vararg/` 发现：
     - `"notdec.register.native_frame.keep"` 裸字符串在 **9 个文件共 15 处**手写重复判断（含 `CallInst` vs `CallBase`、参数个数检查不一致隐患）；
     - `RegisterModel.cpp`、`NativeStackFrame.cpp`、`NativeVarArgRewrite.cpp` 等处仍残留原始 `starts_with("notdec_stack.native" / "notdec_stack.aligned" / "notdec_stack.shadow")` 判定，未统一委托 `NativeFrameUtils::isNativeStackAlloca` / `isNativeStackAllocaName`；
     - `NativeFrameUtils` 统一收口 `NativeFrameKeepIntrinsicName`、`isNativeFrameKeepIntrinsicName`、`isNativeFrameKeepCall`、`functionUsesOnlyAddressSpace`、`valueExpressionStaysInAddressSpace` 并在全部调用方替换，保持单一权威来源（Single Source of Truth）。

### 1.2 线 B — Round 2/3 存量历史 Hints 全量 `check_hints_soundness` 审计结果

对 `runs/latest-bench2large` 全部 13 份存量 `agent/semantic-hints.json` 运行 `check_hints_soundness` 检出 **73 条告警**（7 件已为 0 告警，6 件存在告警）；逐一对照 stripped 二进制反汇编（严禁访问 `debug-info/`）确认 **73/73 均为真实 soundness 违规或预加载原型重复**：

| 二进制 | 告警数 | 违规分类与 stripped 反汇编核查结论 |
|---|---:|---|
| `ffmpeg-libavcodec` | 22 | 16 个常规 GCC SysV C 函数（均以 `endbr64; push %r15..%rbx` 开头）在 Round 3 被塞入 callee-saved 形参（`RBX`/`RBP`/`R12`..`R15`） |
| `ffmpeg-libavfilter` | 29 | 11 条 `external_prototype_override_preloaded`（与 `prototypes/ffmpeg.json` 重复）+ 16 个常规 GCC SysV C 函数被塞入 callee-saved（15 条）或 **`FS_OFFSET`（3 条：`FUN_32e4d0`/`FUN_473400`/`FUN_4739f0`）** 形参 |
| `ffmpeg-libavformat` | 9 | 8 条 `external_prototype_override_preloaded` + 1 个常规 C 函数 `FUN_13b6e0` 塞入 `R13` 形参 |
| `ffmpeg-libavutil` | 3 | `.L_c9380`（`RSI`）、`.L_c9600`（`R8`）、`FUN_c9950`（`R8`）3 处间接调用点声明非 ABI 返回——反汇编证实为 AVX2 FFT 手写子例程**保留**调用前寄存器而非返回新值，写入 `returns` 会切断调用前后数据流，属语义错误 |
| `ffmpeg-libswscale` | 7 | `FUN_5e690`/`FUN_5e810` 15 处间接调用点声明 `returns: [RAX, RDI]` / `[RAX, R10, R9, R8]`——反汇编证实为 `swscale` 内联汇编循环调用**保留** `%rdi`/`%r8`..`%r10` 的手写片段，写入 `returns` 破坏数据流等价性 |
| `vim` | 3 | `FUN_195090`（`RBX`）、`FUN_313600`（`R12`/`R13`）均为标准 `push %rbp; mov %rsp,%rbp; push %r15..%rbx` 常规 C 函数（且重跑新静态二进制还将顺带清零 `vim` 旧产物中的 8 条 `FS_OFFSET` 读） |
| 其余 7 件（`libswresample`/`libuv`/`memcached`/`php-ffi`/`python`/`tmux`/`wolfssl`） | 0 | 全部 0 告警 |

---

## 2. 本轮波次规划与修改规格

### 波次 1（并行推进，仓库与 Bench 脚本零文件交集）

#### Cut A1（线 A — 独立 worktree `worktrees/NotDec-bin2llvm1`，分支 `fix-canary-as-and-tail-epilogue-flags`）

- **不增减 `Arch2.md` 阶段**，修改白名单：
  - `include/notdec-bin2llvm/passes/stack/NativeFrameUtils.h`
  - `lib/passes/stack/NativeFrameUtils.cpp`
  - `lib/passes/stack/NativeStackCanaryCleanup.cpp`
  - `lib/passes/register/RegisterInterfaceCallRewrite.cpp`
  - `tests/native_register_stack_test.cpp`
  - `tests/native_register_interface_test.cpp`
- **具体规格**：
  1. `NativeFrameUtils.{h,cpp}`：
     - 新增常量与只读工具：
       - `inline constexpr llvm::StringLiteral NativeFrameKeepIntrinsicName = "notdec.register.native_frame.keep";`
       - `bool isNativeFrameKeepIntrinsicName(llvm::StringRef name);`
       - `bool isNativeFrameKeepCall(const llvm::CallBase &call);`
       - `bool functionUsesOnlyAddressSpace(const llvm::Function &function, unsigned addressSpace);`（迭代遍历函数内全部指令、类型、操作数及 `ConstantExpr`；出现任何 `AddrSpaceCast` 或指针类型 `AS != addressSpace` 立即返回 `false`；节点预算 16384 满载时 fail-closed 返回 `false`）；
       - `bool valueExpressionStaysInAddressSpace(const llvm::Value *value, unsigned addressSpace);`（迭代工作表实现，预算 4096 节点，穿透 `PtrToInt`/`IntToPtr`/`BitCast`/`GEP` 与常规 `Operator` 操作数，出现 `AddrSpaceCast` 或非目标 AS 指针或超预算返回 `false`）。
  2. `NativeStackCanaryCleanup.cpp`：
     - 委托 `NativeFrameUtils::valueExpressionStaysInAddressSpace`、`functionUsesOnlyAddressSpace` 与 `isNativeFrameKeepCall`；
     - 在单函数内预计算/缓存 `bool onlyFrameAS = functionUsesOnlyAddressSpace(function, frame.getAddressSpace())`（或通过 `valueDerivesFromFrameAcrossAddressSpace` 先判定 `functionUsesOnlyAddressSpace` 短路），彻底消除单地址空间函数深表达式链的跨 AS 假阳性；
     - 删除完全重复的 `pointerHasDirectOverlapWithFrameSlot`，统一复用 `pointerExplicitlyOverlapsFrameSlot`。
  3. `RegisterInterfaceCallRewrite.cpp`：
     - `canEraseTailOutgoingStackStore`（line 963）：将 `bareEntry && isEpilogueFlagOpUser(user, use) && traceEpilogueFlagChain(user)` 放宽为 `valueAddress->Kind == NativeStackAddressKind::EntryStackPointer && valueAddress->Base == nullptr && isEpilogueFlagOpUser(user, use) && traceEpilogueFlagChain(user)`（移除仅限 `Offset == 0` 的 `bareEntry` 限制，完整保留 `isEpilogueFlagOpUser` + `traceEpilogueFlagChain` 护栏）；同时在 `RegisterInterfaceCallRewrite.cpp:1456` 改用 `isNativeFrameKeepCall`。
  4. 单元测试：
     - `tests/native_register_stack_test.cpp`：新增正例（单地址空间函数挂 `!notdec.canary.check_removed` (`raw_sp`) + 栈探测循环 + 深度 > 70 的 `addrspace(0)` 算术链驱动动态栈 load → 成功清除序言 canary store 与 `FS_OFFSET` load）与负例（多地址空间函数在深算术链中夹带 `addrspacecast` 到 `addrspace(1)` → 保守保留 canary store）；
     - `tests/native_register_interface_test.cpp`：新增正例（非叶尾调用函数 `EntryStackPointer - 48` 驱动 `lshr 63`/`icmp eq 0`/`trunc i8 + llvm.ctpop.i8` 标志链 → 清理传出栈 store 与 `@RSP` 读）与负例（`EntryStackPointer - 48` 的 `icmp eq 0` 驱动条件分支 `br i1` 或写入 64 位内存/调用 → 保守保留传出栈 store）。

#### Cut B1（线 B 工具侧 — `/sn640/NotDec-bin2llvm-Bench/scripts/`）

- 修改白名单：
  - `/sn640/NotDec-bin2llvm-Bench/scripts/verify_agent_hints.py`
  - `/sn640/NotDec-bin2llvm-Bench/scripts/summarize_bench2_agent.py`
  - `/sn640/NotDec-bin2llvm-Bench/scripts/run_agent_override.py`
- **具体规格**：
  1. `verify_agent_hints.py`：
     - `check_hints_soundness` 补齐三处反伪造死角（对现有已审计 29 条手写汇编返回零误报）：
       - `external_prototypes` 中 `KNOWN_VOID_SYMBOLS` 使用 `"return": "<non-void>"`（而不仅是 `returns` 数组）也报 `external_prototype_suspect_return`；
       - `functions[].signature.returns` 含 `FS_OFFSET`/`GS_OFFSET` 报 `function_tls_return`；
       - `callsites[]` 检查非间接调用点的非 SysV 返回（`direct_callsite_non_abi_return`）以及任意调用点 `params`/`returns` 中的 callee-saved/`FS_OFFSET`/`GS_OFFSET`（`callsite_callee_saved_slot`）；
     - 新增 `--soundness-only` 静态快检模式（无需 snapshot/tool，毫秒级校验 JSON schema + `check_hints_soundness`，配合 `--strict-soundness` 供批量门禁与 CI 使用）。
  2. `summarize_bench2_agent.py`：
     - 集成 `verify_agent_hints.check_hints_soundness` 与 `prototypes/registry.json` 自动原型匹配，在 Markdown/TSV 表新增 `soundness` 列（告警数，0 表示洁净）及底部汇总合计，令后续每轮汇总天然可视化监控 soundness 门禁。
  3. `run_agent_override.py`：
     - 独立验证阶段自动调用 `verify_agent_hints.check_hints_soundness`，将 `soundness_warnings_count` 与 `soundness_warnings` 写入 `agent/status.json`；
     - 新增 `--strict-soundness` 开关（开启后若 `soundness_warnings_count > 0`，独立验证强制判定 `verify_ok = False` 并在日志明确打印违规条目），默认保持兼容同时打印告警。

### 波次 2（Cut A1 审后合流 + Cut A2 共享帧底座统一 + 全量 `clang22` 428 护栏）

1. 完成 Cut A1 强制二次审计 + 独立只读 `dsh` 复审（收口至 `0 Blocker / 0 Major`）+ `MERGE-LOCK` 线性快进合流；
2. 实施 Cut A2（独立 worktree `worktrees/NotDec-bin2llvm2`，分支 `refactor-unify-native-frame-keep-and-alloca-utils`）：将剩余 6 个文件（`NativeStackFrame.cpp`、`NativeVarArgRewrite.cpp`、`RegisterModel.cpp`、`RegisterDemandExitSources.cpp`、`RegisterExternalShapes.cpp`、`RegisterInterfaceCleanup.cpp`）中全部硬编码 `"notdec.register.native_frame.keep"` 与残余 `notdec_stack.*` 判定统一委托 `NativeFrameUtils`，补充 `NativeFrameUtils` 单测，独立只读复审并线性合流；
3. 主仓 `-j4` 重编 `notdec-native-llvm`，单独跑全量 **`clang22` 428 `sem-equiv`** 语义护栏（SHA-256 比对 + 变更 case Alive2 验证 0 回归），并抽测 `bench2-large` 关键大件纯静态收益（验证 `FS_OFFSET: 21 → 0` 与 `FUN_47a2a0` `RSP` 清理）。

### 波次 3（线 B 存量历史 Hints 集中清洗 + 全套 `--strict-soundness` 端到端验收 + 文档收尾）

1. 在新静态 `notdec-native-llvm` 与新 `--strict-soundness` 护栏下，委派 `dsh` 对全部 6 件存在告警的存量历史 hints（`ffmpeg-libavcodec`、`ffmpeg-libavfilter`、`ffmpeg-libavformat`、`ffmpeg-libavutil`、`ffmpeg-libswscale`、`vim`）逐一清洗（先备份 `semantic-hints.pre_soundness_clean.json`）：
   - 清除全部 19 条 `external_prototype_override_preloaded` 重复原型；
   - 清除全部 35 个常规 C 函数中被伪造的 callee-saved / `FS_OFFSET` 形参（仅保留该函数的真实 SysV 签名，若清理后条目无必要或无效则移除）；
   - 清除 `libavutil`（3 处）与 `libswscale`（15 处）中将“被保留寄存器”误写为间接调用点 `returns` 的违规条目；
   - 逐件在最新静态 `notdec-native-llvm` 上执行 `verify_agent_hints.py --strict-soundness` 端到端重跑（LLVM 22 `llvm-as` + `opt -passes=verify`），确保 **13/13 件全部达到 `verify=OK`、`unmatched_hints=0`、`soundness_warnings=0`**！
2. 顺带复测其余 `bench2-large` 已闭环样本在新静态底座上的收益（如 `vim` 8 条 `FS_OFFSET` 静态归零），用新版 `summarize_bench2_agent.py` 刷新 `runs/latest-bench2large/agent_closure_summary.{md,tsv}`；
3. 更新 `Arch2.md`、`docs/skills/notdec-semantic-override/SKILL.md` 及本日志并提交。
