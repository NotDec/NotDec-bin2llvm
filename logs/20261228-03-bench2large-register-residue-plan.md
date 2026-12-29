# 2026-12-28 bench2-large 大件寄存器残留治理与 087ce18 基线核对规划日志

## 原始 Prompt

> 上一轮 chown 子寄存器拆拼修复已合流 main 087ce18（9 套寄存器单测全过，21 个二进制 LLVM22 verify OK，20 个 x86_64 样本残留读 9→3，primary64 拆拼候选 66→0）。现在把重点转向 bench2-large 大件寄存器残留；NotDec 类型推理侧也开始在较大的 binary 上测试，这些大件残留优先处理。
>
> 当前已知大件基线（最近可比，2cb048e 时）：bench2-large 18 件合计 3,889 reads，其中 ffmpeg-libavfilter 973（RSI=744）、python 591（RSI=515）、ffmpeg-libavcodec 574（RSP=198 等）、vim 466（RDX=250）、ffmpeg-libavformat 511、php-ffi 268、wolfssl 262。请先核对 087ce18 上的最新数据。
>
> 本轮要求：
> 1. 在最新 main 上后台跑一次 bench2-large 全量 18 件（不阻塞分析；重件按内存安全约束串行，使用 /sn640/run-heavy.sh，避免与其他全量并行），刷新 runs/latest 与 PROGRESS.md 的大件基线。
> 2. 全量跑期间可先用已有 2cb048e 结果做只读分诊，优先处理 libavfilter、python、libavcodec、vim、libavformat 的寄存器残留（此前已记录 libavfilter 残余 RSI=744 的 FUN_620250 去虚化链等线索），能先修的简单问题先修；简单问题按流程复审合流，算法/架构/口径问题写入 worktrees/messages.md 并给推荐。
> 3. 修的时候同步反思当前寄存器分析架构设计，不要只修表象；文档继续只描述现行架构，不要用“第几代”编号，不要提及已放弃的旧设计。
> 4. Reviewer 只规划/复审/验收，具体执行交 dsh；构建默认 -j2、显式最多 -j4、同时最多 2 个 build；重任务用 /sn640/run-heavy.sh；大件 ddisasm/lift 一次一个；需要全量 sem-equiv 时单独跑。
> 5. 不要中途停下问是否继续，完成或被真正阻塞时汇总。

---

## 0. 总体计划

1. **087ce18 全量 18 件摸底与 P0 回归止血（Workstream 1）**：
   - 在 `087ce18` 快照二进制（`/tmp/notdec-native-llvm-087ce18`）上串行（`--jobs 1` + `/sn640/run-heavy.sh`）后台跑 `bench2-large` 18 件（`--start-stage local-register-ssa`）。
   - **已暴露 P0 回归**：`ffmpeg-libavcodec` 在 `local-register-ssa` 模块校验失败（`call void @notdec.reg.exit.i16(ptr @MM7, i64 48, i64 poison)`），已二分定位至单函数 `FUN_9eb2e7`，精确根因为 `FunctionBuilder::plannedRangesCovering`（`FunctionBuilderRanges.cpp:430`）检查 `range.BitOffset > cursor` 而非 `range.BitOffset != cursor`，叠加 `insertBitsIntoInteger`（`FunctionBuilderCore.cpp:175`）无符号回绕溢出；立即派 `dsh`（`wt1`）修复并合流。
2. **只读分诊与简单 Bug 并行修复**：
   - **Workstream 2（`php-ffi` `R9=256/268`）**：`DemandAnalyzer::extractPhiGuard` 补齐加减/异或常量偏移（`icmp eq (add %phi, K), C`）及多前驱全覆盖守卫剪枝（`useBB` 全部前驱边均蕴含矛盾守卫），100% 数学 sound。
   - **Workstream 3A（`ffmpeg-libavfilter` `RSI=744/432`：`FUN_620250` + `FUN_46b990`）**：在 `NativeQuickPreScanAndEvidence.cpp` 中补齐（a）间接调用目标加载链中间指针（`slot_0 -> load+ -> V -> load+ -> call.getCalledOperand()`）识别为 `ConsumedLocal`；（b）在同函数另一分支作为间接调用目标（`call *%rdx`）且在支配 `icmp` 中与 GOT/函数地址比对的去虚化寄存器识别为 `ConsumedLocal`。
   - 继续核查 `ffmpeg-libavcodec`（`RSP=198` 等）、`ffmpeg-libavformat`（`RDX=254` / `RSI=163`）、`wolfssl`、`vim`、`python` 剩余大头，区分简单 bug 与算法/口径决策。
3. **算法 / 架构 / 口径决策项写入 `worktrees/messages.md`**：
   - 分支守卫消费的 `LocalDefinition` 是否允许跨越未触碰非输入入口槽（`ForwardedEntry && !CallerInput`）架桥（涉及 `vim` `FUN_3252e0` `RDX=250`、`python` `PyObject_IsTrue` `RSI=515`、`libavformat` `avformat_free_context` `RSI=163`）；
   - 共享库导出根函数将次级 128-bit ABI 返回寄存器 `RDX` 无条件作为 Hard `LiveOut` 初始值（涉及 `libavformat` `RDX=254`）；
   - 其他在分析中发现的架构反思与策略权衡。
4. **刷新 `bench2-large` 18 件干净基线与 `PROGRESS.md`**（合流所有简单修复后重跑受影响/全量 18 件，确保 18/18 LLVM 22 verify OK 并刷新文档）。

---

## 1. Workstream 1（P0 回归修复）：`plannedRangesCovering` 起点精确对齐与 `insertBitsIntoInteger` 溢出护栏

### 根因（`087ce18` 实测暴露）
- 复现：`ffmpeg-libavcodec`（`FUN_9eb2e7`，已抽取 `/tmp/repro-one.bc`）在 `087ce18` 跑 `local-register-ssa` 时失败：
  - 关闭化简可见 `FunctionBuilder` 生成非法指令 `%MM4.partial_range.part_insert.shl = shl i64 %MM4.entry, i16 -48` 与 `or i16 0, i64 %shl`；
  - 开启化简后 `InstCombine` 折叠出 `i64 poison` 传入 `call void @notdec.reg.exit.i16(ptr nonnull @MM7, i64 48, i64 poison)`。
- 精确位置：
  1. `lib/passes/register/FunctionBuilderRanges.cpp:430`：`plannedRangesCovering` 对 `range = [0:64]`、查询 `[48:16]` 时，因只判断 `range.BitOffset > cursor`（`0 > 48` 为假）且 `range.BitOffset + range.BitWidth == end`（`64 == 64`），误将超宽的 `[0:64]` 当作 `[48:16]` 的精确覆盖返回，绕过了 `087ce18` 新增的 `plannedRangesOverlapping` 分支。
  2. `lib/passes/register/FunctionBuilderCore.cpp:175`：`insertBitsIntoInteger` 中 `bitOffset = range.BitOffset - readOffset = 0 - 48 = 0xffffffffffffffd0` 发生 `uint64_t` 回绕，`bitOffset + writeWidth (64) == 16 <= baseWidth (16)` 绕过越界检查。
  3. `lib/passes/register/FunctionBuilderRanges.cpp:860`：`assembleRangeReadIfDominating` 未在循环内断言/检查 `range.BitOffset >= readOffset && range.BitOffset + range.BitWidth <= readOffset + readWidth`。

### 修改规格（`wt1` 分支 `fix-planned-ranges-covering-exact-start`）
- 允许修改白名单：`lib/passes/register/FunctionBuilderRanges.cpp`、`lib/passes/register/FunctionBuilderCore.cpp`、`tests/native_register_localssa_test.cpp`。
- 修复点：
  1. `FunctionBuilderRanges.cpp:430`：`if (range.BitOffset != cursor || range.BitOffset >= end)`；
  2. `FunctionBuilderCore.cpp:175`：改为 `writeWidth > baseType->getBitWidth() || bitOffset > baseType->getBitWidth() - writeWidth`（杜绝无符号溢出）；
  3. `FunctionBuilderRanges.cpp` `assembleRangeReadIfDominating`：对每段 `range` 检查 `range.BitOffset < readOffset || range.BitWidth > readWidth || range.BitOffset - readOffset > readWidth - range.BitWidth`，违规直接返回 `nullptr`；
  4. 单测（`tests/native_register_localssa_test.cpp`）：构造 64 位寄存器（如 `@MM4` / `@RAX`）仅有顶端 `partial_read` `[48:16]` 与 `[32:32]`（以及 `[0:16]` 内读 `[8:8]`）的测试，校验 IR verify 通过且生成正确的 `lshr` + `trunc`，并对 `/tmp/repro-one.bc`（`FUN_9eb2e7`）验证通过。

---

## 2. Workstream 2（简单 Bug 修复）：`DemandAnalyzer` PHI 守卫支持双射常量算术与多前驱全覆盖（`php-ffi` `R9=257/260`）

### 根因
- 在 `php-ffi`（`087ce18` 共 260 reads，其中 `R9=257` 占 **98.8%**），经 `--register-read-trace` 溯源至单一根因函数 `FUN_1c570`（词法扫描 switch）。
- 在 `002-local-register-ssa-after.bc` 中，`bb_1cd67` 定义关联 PHI：
  - `%storemerge.off0 = phi i32 [ -1, %bb_1cd5e ], [ 77, %bb_1ccd8 ]`
  - `%R9.range_summary_ssa9377 = phi i64 [ %R9.entry, %bb_1cd5e ], [ %unique_6b00_8, %bb_1ccd8 ]`
- 唯一活消费位于 `bb_1cdb6`，其两个可达前驱 `bb_1cdac` 与 `bb_1d360` 均以 `br i1 (icmp eq (add nsw i32 %storemerge.off0, 1), 0), label %other, label %bb_1cdb6` 守卫进入 `bb_1cdb6`（`InstCombine` 未能折叠 `add %phi, 1` 为 `icmp eq %phi, -1`，因为 x86 标志 `SF`/`PF` 仍引用 `%add`）。
- 现行 `RegisterDemandPropagation.cpp` 存在两处纯实现缺口：
  1. `extractPhiGuard`（474–535 行）仅支持 `icmp eq/ne <phi>, C`，未剥离模 $2^W$ 双射常量运算（`add`/`sub`/`xor` 常量）；
  2. `enqueueAtUseSite`（927–965 行）仅沿单 `idom` 链回溯支配边，当 `useBB` 为多前驱汇聚块（`bb_1cdb6` 由 `bb_1cdac` 和 `bb_1d360` 共同进入，`idom` 位于两前驱之上）时，未能检查“全部可达前驱边均蕴含与同一 PHI 入边矛盾的守卫”。
- 两者均 100% 数学 sound，已派 `wt2`（分支 `fix-phi-guard-additive-and-allpreds`）实施并补齐正/负例单测。

---

## 3. Workstream 3A（简单 Bug 修复）：间接调用目标加载链中间指针与同函数去虚化目标比对（`libavfilter` + `python`）

### 根因
- **`ffmpeg-libavfilter` `FUN_620250`（95 reads）/ `FUN_620650`（20 reads）与 `python` `PySequence_Size` / `PyObject_Size`**：
  - `slot0 -> load+ -> V -> load+ -> call.getCalledOperand()`（例如 `FUN_620250` 中 `RDX = *RDI`，`RAX = *(RDX + 88)`，`call *RAX`；`PySequence_Size` 中 `RDX = *(RDI + 8)`，`RAX = *(RDX + 104)`，`RAX = *RAX`，`call *RAX`）。
  - `valueUsedAsIndirectCallTarget`（`NativeQuickPreScanAndEvidence.cpp:1290`）只检查直接作为 `call.getCalledOperand()` 的值，未识别位于 `slot0` 与 `call.getCalledOperand()` 之间的中间 vtable / type-slot 指针 `LoadInst`，导致 `RDX` 隔着未触碰的 `RSI` 架桥拉出假第 2 参数。
- **`ffmpeg-libavfilter` `FUN_46b990`（18 reads）**：
  - `RDX = *(vtable + 0x148)` 在 `entry` 中与 GOT 槽 `load i64, ptr inttoptr (CONST)` 比对（`rodata-materialize` 尚未运行，故不是 `ConstantExpr`），不相等时在 `bb_46ba20` 直接执行 `call *%rdx`；相等时继续检查 `vtable[+0x58]` 并在 `bb_46ba38` 执行 `call *%rax`，此时残留的 `RDX` 被误当实参。
  - `valueConsumedBeforeCall` 可在同时满足“被支配 `icmp eq/ne` 消费 + 在同函数另一间接调用直接作为 `getCalledOperand()`”时识别为 `ConsumedLocal`（100% 精准锁定去虚化函数指针）。
- 计划在 `wt1` 或 `wt2` 释放构建名额后派 `wt3`（`fix-vcall-chain-and-devirt-consumed-local`）实施。

---

## 4. 识别出的架构 / 算法 / 口径决策项（已登记 `worktrees/messages.md`）

### 决策项 1：间接调用中“分支守卫消费的 `LocalDefinition` 跨未触碰非输入入口间隙架桥”策略
- **实测影响（合计 ~900+ reads）**：
  - `python` `PyObject_IsTrue`（`RSI=405`，两臂 `icmp eq 0` 汇入 `%RDX.phi`）；
  - `ffmpeg-libavfilter` `FUN_5d7030`（174 reads，`movzbl 8(%rdi), %edx; cmp $6, %dl; je; call *%rcx`）；
  - `vim` `FUN_3252e0`（`RDX=167`，`mov g_flag, %ecx; test %ecx, %ecx; je; call *fp`）；
  - `ffmpeg-libavformat` `avformat_free_context`（`RSI=102`，`mov 0x248(%rdi), %ecx; test %ecx, %ecx; je; call *%rax`）。
- **架构反思与 soundness 权衡**：当前 `localDefinitionPrefix` 只要在某高编号槽见到未被标 `ConsumedLocal` 的局部写，就会把前面全部未触碰且 `!CallerInput` 的入口寄存器（如 `RSI`/`RDX`）架桥拉成参数，沿调用图放大出数百条 `clobber_read`。但纯局部语法上无法 100% 区分 `if (flag) fp(a, b)` 与极少数转发包装 `if (c) fp(a, b, c)`（`b` 仅转发给 `fp`、`c` 局部加载且测试后同时传参）。
- **候选方案**：
  - **方案 A**：保持现行策略不变，仅靠 `--semantic-hints` 逐点覆写；
  - **方案 B（推荐）**：默认模式下仅针对间接调用新增“跨未触碰间隙架桥收紧”——当槽 `j` 之前已存在未触碰非输入入口间隙（`ForwardedEntry && !CallerInput && !ExplicitCopy`），且槽 `j` 的值在调用前仅被支配条件分支 `icmp` 消费（或全入边均为判空 `icmp eq 0` 的 PHI）而无其他复用时，按 `ConsumedLocal` 阻断跨间隙架桥（`sound=true` 模式关闭）；合流前必须经全量 `clang22` 428 `sem-equiv` 验证 0 `EQ->NEQ` 回归；
  - **方案 C**：一律禁止跨越 `!CallerInput` 间隙架桥（风险过高，可能误截正常转发包装）。

### 决策项 2：共享库导出根函数对次级 128-bit ABI 返回寄存器 `RDX` 的 Hard `LiveOut` 初始值策略
- **实测影响**：`ffmpeg-libavformat` `RDX=150`（`avio_feof`、`avformat_close_input`、`av_seek_frame`、`avio_read`、`avio_seek` 等大量普通标量/`void` 导出函数被强制生成 `{ i64, i64 }` 返回槽，仅因某路径调用 `av_free`/`av_log` clobber `RDX` + 早退路径透传 `RDX.entry`，导致 `RDX.entry.gap_read` 与 `RDX.clobber_read` 遍布）。
- **架构反思**：`RAX` 是主标量返回寄存器，而 `RDX`（AArch64 为 `x1`）仅用于 9–16 字节结构体返回。现行 `initializeAbiReturnLive` 对 `.so` 所有导出根函数无差别将 `RDX` 注入 Hard `LiveOut`，且 Tier 1 不经过 `ExitOnlyClobberOrEntry` 过滤，导致所有带早退 + 外部调用的导出函数都长出假 `RDX` 返回槽。
- **候选方案**：
  - **方案 A**：保持现状；
  - **方案 B（推荐）**：扩展 Phase 1 Rich Summary 出口来源事实覆盖次级 ABI 输出寄存器（`RDX` / `x1`）；在 Phase 2 中，若某个次级 ABI 输出**仅由根函数 `initializeAbiReturnLive` 注入（无内部 caller 真实观察）**且 `ExitOnlyClobberOrEntry` 为真（出口仅来自入口透传或外部 clobber、无本地定值），则不建次级返回槽（`sound=true` 模式关闭）。既 100% 保留真实 128-bit 结构体返回（必有本地定值），又消除共享库 `RDX` 伪返回污染；
  - **方案 C**：根函数仅初始化主返回寄存器 `RAX`（会漏掉真实导出 128-bit 结构体返回，不推荐）。

### 决策项 3：`ffmpeg-libavcodec` `RSP=198` 尾调用就地覆写入参栈槽与对齐帧返回地址保存
- **实测影响**：`ffmpeg-libavcodec` 共 198 处 `%RSP.entry`，其中 **119 处**为 FFmpeg DSP 尾调用包装（如 `FUN_8da170` 读 `8(%rsp)` 后就地 `store` 新值到 `8(%rsp)` 再 `jmp FUN_8d9280`，导致现行重写不仅残留 `%RSP.entry`，还把尾调用传出栈参误填为 `0`，属语义缺口），另有 **10 处**为 AVX 对齐帧序言（`and $-32, %rsp; push -0x8(%r10)` 保存返回地址 `[RSP+0]` 供 unwinder 使用）。
- **推荐**：专项在 `stack-frame-rewrite` + `RegisterInterfaceCallRewrite` 协同支持（a）尾调用入参栈槽的读后覆写→尾调用传出实参建模；（b）对齐帧序言只写不读的 `[RSP+0]` 返回地址保存槽静态清理。

---

## 5. `087ce18` 全量 18 件实测结果（`20261228-087ce18-bench2large-all18`）与新增简单修复点

- 串行增量跑完（`--start-stage local-register-ssa --jobs 1`，耗时 14m32s）：`17/18 verify_ok`，已通过 17 件合计 **2,462 reads**（相对 `2cb048e`/`7f67405` 同 17 件 `3,315 reads` 净降 **-25.7%**，且大件提速 ~2x：`libavfilter` 973→627 / 662s→343s、`libavformat` 511→322 / 104s→44s、`python` 591→453 / 259s→122s、`wolfssl` 262→119、`vsftpd` 6→0）。
- **暴露的问题**：
  1. `ffmpeg-libavcodec` 校验失败（`wt1` 修复中），同时 `ffmpeg-libavfilter` `FUN_9557e0` 新增 `unknown=4`（待 `wt1` 修复后复测确认是否同源）；
  2. **Workstream 3B（`vim` `RSI: 27→162`，`lib/abi/NativeExternalPrototype.cpp` 补齐缺失的标准 C/libm/POSIX 原型）**：溯源 `FUN_1fbd60`（61 读）→ `FUN_31a320` → `towlower` 与 `FUN_231580` → `FUN_318eb0` → `iswupper`，发现标准 C99 `<wctype.h>` / `<ctype.h>` / `<wchar.h>`（`towlower`/`towupper`/`iswupper`..`iswblank`/`wcslen`/`wcschr`/`wcscmp`/`wmemchr` 等）及 `<math.h>`（`ldexp`/`frexp`/`modf`/`scalbn`/`fma`/`sincos`）与常用 POSIX 函数（`strncat`/`strpbrk`/`strspn`/`memrchr`/`fseeko`/`ftello`/`ungetc`/`sigaltstack`/`strsignal`/`tcgetpgrp`/`__cxa_guard_{acquire,release}`）缺失，被误推为变参 `(...)` 并在 `vim` 拉出约 140+ 条 `RSI` 读、在 `libavfilter`/`libavutil` 影响 `ldexp`/`modf`/`scalbn` 浮点调用点。计划作为简单原型表补全派发独立工单。

---

## 6. 合流记录与 `89d90d7` 最终全量 18 件验收结果

### 6.1 本轮线性合流提交（均经独立只读 `dsh` 复审与单测验收）
1. **`7327098`** `fix(register): require exact start alignment in plannedRangesCovering and guard insertBitsIntoInteger`
   - 改动：`lib/passes/register/FunctionBuilderRanges.cpp`、`FunctionBuilderCore.cpp`、`tests/native_register_localssa_test.cpp`（+198/-2）。
   - 验收：`native_register_localssa_test` 全绿；`ffmpeg-libavcodec` 89 个 MM6/MM7 函数全部 LLVM 22 verify OK；`ffmpeg-libavfilter` `FUN_9557e0` `unknown: 4 → 0`。
2. **`6a7604b`** `fix(register): support bijective constant offsets and all-predecessor guards in PHI demand pruning`
   - 改动：`lib/passes/register/RegisterDemandPropagation.cpp`、`tests/native_register_demand_test.cpp`（+728/-302）。
   - 验收：`native_register_demand_test` 全绿；独立只读复审 LGTM。
3. **`a77a8ea`** `feat(abi): add missing ISO C99 wctype/ctype/wchar/libm and POSIX builtin external prototypes`
   - 改动：`lib/abi/NativeExternalPrototype.cpp`（新增 74 条标准原型，经复审纠偏 `fseeko64`/`ftello64` 与 `memrchr` `I8`）、`tests/native_register_core_test.cpp`（+764）。
   - 验收：`native_register_core_test` 全绿（40/40）；`vim` `RSI: 162 → 14`。
4. **`91e5927`** `fix(register): mark indirect vcall chain intermediates and sibling devirt targets as consumed local`
   - 改动：`lib/passes/register/NativeQuickPreScanAndEvidence.cpp`、`tests/native_register_localssa_test.cpp`（+1,461；经一轮复审纠偏收紧纯 Cast/Freeze 穿透、非零 GOT/地址比对与前置未触碰间隙护栏，二轮独立只读复审 LGTM）。
   - 验收：`native_register_localssa_test`（113/113）及全部 10 套寄存器单测全绿；`ffmpeg-libavfilter` `627 → 441`（`RSI: 432 → 254`）、`python` `453 → 389`（`RSI: 405 → 341`）。
5. **`89d90d7`** `fix(register): peel TruncInst low-bit slices in PHI guard bit-assembly decomposition`
   - 改动：`lib/passes/register/RegisterDemandPropagation.cpp`（+10 行，适配 `087ce18` 后标量整宽 PHI 经 `trunc i64 to i32` 的守卫形态）、`tests/native_register_demand_test.cpp`（+108 行）。
   - 验收：`native_register_demand_test`（117/117）全绿；独立只读复审 LGTM；`php-ffi` **`260 → 3`**（-98.8%，`R9: 257 → 0`）。

### 6.2 `bench2-large` 18 件最终对照（`2cb048e`/`7f67405` → `087ce18` → `89d90d7`）
- 运行：`20261228-89d90d7-bench2large-all18`（已刷新 `runs/latest-bench2large`、`PROGRESS.md` 与 `Arch2.md`），串行 `--jobs 1` + `/sn640/run-heavy.sh`，耗时 `1012.884s`（16m53s），**`18/18 verify_ok`**，`unknown=3`（仅 `python`），`unobserved=27`（原 46），0-read `5/18`（原 4/18），**合计残留读 `3,889 → 2,274`（-41.5%）**：
  - `ffmpeg-libavcodec`：`574` → FAIL(`087ce18`) → **`467`**（-18.6%，`unknown=0`）
  - `ffmpeg-libavfilter`：`973` → `627(u:4)` → **`441`**（-54.7%，`RSI: 744→254`，`unknown=0`）
  - `python`：`591(u:3)` → `453(u:3)` → **`389(u:3)`**（-34.2%，`RSI: 515→341`）
  - `ffmpeg-libavformat`：`511` → `322` → **`322`**（-37.0%，`RDX: 254→150`）
  - `vim`：`466` → `454` → **`308`**（-33.9%，`RSI: 162→14`）
  - `wolfssl`：`262` → `119` → **`119`**（-54.6%）
  - `ffmpeg-libswscale`：`106` → `103` → **`101`**
  - `ffmpeg-libavutil`：`102` → `93` → **`93`**
  - `php-ffi`：`268` → `260` → **`3`**（-98.9%，`R9: 256→0`）
  - `vsftpd`：`6` → `0` → **`0`**（新增 0-read）
  - 其余：`tmux=17`、`ffmpeg-libswresample=8`、`libuv=4`、`memcached=2`、`fortune`/`php-calendar`/`php-sockets`/`wrk`=0。

### 6.3 架构反思小结
1. **单层抽象一致性（`087ce18` 与下游消费器联动）**：`087ce18` 取消标量 `<64`-bit 读切分后，带来 ~35% 读数下降与 ~2× 提速，但同时暴露了两处“隐含假设标量已切片”的下游位点：`plannedRangesCovering` 的起点精确性（`7327098`）与 `decomposeBitAssemblyImpl` 对 `trunc i64 %phi to i32` 的低位切片识别（`89d90d7`）。架构上每当上游表示从“拆碎”变为“整宽 + 显式 `trunc`/`lshr`”，必须成对审视所有消费 `PHINode`/range 的分析器。
2. **证据推断的“无间隙 vs 跨间隙”分层**：在 `NativeQuickPreScanAndEvidence` 中，`ConsumedLocal` 不应一刀切地剥夺所有先消费后传参的真实实参；区分“本身属于调用派发机制（vtable/type-slot 中间指针 + 兄弟去虚化目标）”与“普通分支守卫值跨越未触碰入口间隙”，将前者 100% sound 合流、后者交由 `worktrees/messages.md` 决策并配 `sem-equiv` 护栏，避免退回启发式打补丁循环。
3. **共享库根函数次级 ABI 输出**：当前 `Abi.Outputs` 对 `.so` 导出函数未区分主返回（`RAX`/`x0`）与 128-bit 次级返回（`RDX`/`x1`），成为 `libavformat` 等共享库最大的系统性残余源，已在 `worktrees/messages.md` 给出基于 Rich Summary 的方案 B 建议。




---

## 7. 决策项 1–3 批准实施、验收与架构反思（2026-12-28 / 2026-12-29）

### 7.1 用户原始批准 Prompt

> 这些项都按照推荐的方案处理吧。
> 按你推荐的总体顺序推进：3A 最高优先级（119 处尾调用覆写入参栈槽静默传 0 先修），3B 作为独立小单并行；随后决策项 1 按方案 B（拆 B1 常量零 PHI + B2 跨间隙分支守卫）实施，合流前必须跑全量 clang22 428 sem-equiv 且 0 例 EQ→NEQ 回归；决策项 2 按修正后的方案 B' 在项 1 合流后推进，先复测 libavformat 剩余 RDX，并评估 avio_closep 类导出函数主返回值 RAX 丢失问题。
> 继续以 bench2-large 大件残留为优先目标；推进时同步反思架构设计，不要只修表象；文档只用现行架构，不要用“第几代”编号，不提及已放弃的旧设计。Reviewer 只规划/复审/验收，具体执行交 dsh；构建默认 -j2、显式最多 -j4、同时最多 2 个 build；重任务用 /sn640/run-heavy.sh；大件一次一个；全量 sem-equiv 单独跑。不要中途停下问是否继续，完成或被真正阻塞时汇总。

### 7.2 执行计划与合流提交（均经独立只读 `dsh` 复审、单测与真机验证后线性 fast-forward 合流）

1. **`acbc37b`（决策项 3B，并行独立小单）** `fix(stack): clean dead DRAP aligned-frame return-address saves in frame cleanup`
   - **改动**：`lib/passes/stack/NativeStackFrame.cpp`、`tests/native_register_stack_test.cpp`。
   - **要点**：在 `cleanupStackAllocaAccesses` 中识别 GCC/Clang DRAP AVX 对齐帧序言向对齐帧顶端 `[frameBytes - ptrSize]` 保存 `[RSP_entry + 0]` 返回地址的死 store（严格校验无重叠 load、顶槽无逃逸、不跨越 `RSP` 写或别名写；排除其他无关局部 alloca 如 `%stack_params.local` 与 `notdec.register.native_frame.keep`），删除后同步清理孤立的返回地址 load 与 `inttoptr`。
   - **验证**：经两轮独立只读复审纠偏，`native_register_stack_test` 全绿；`ffmpeg-libavcodec` `FUN_29c9e0` 顶槽返回地址保存与 `%RSP.entry` 完全消除。

2. **`ecc6777` + `8c9272c`（决策项 3A，最高优先级语义缺口修复）**
   - `ecc6777` `fix(register): fix tail-call StackShift offset and clean consumed entry-stack arg stores`
   - `8c9272c` `test(register): fix sqrtl normal-call geometry and add tail-jump regression test`
   - **改动**：`lib/passes/register/RegisterDemandFrame.cpp`、`RegisterEliminationInternal.h`、`RegisterInterfaceBodyRewrite.cpp`、`RegisterInterfaceCallRewrite.cpp`、`RegisterInterfaceRewriteInternal.h`、`tests/native_register_demand_test.cpp`、`tests/native_register_interface_test.cpp`、`tests/native_register_stack_test.cpp`。
   - **根因与要点**：原生尾调用（`jmp`）不压返回地址，callee 的栈形参 `[RSP_callee + StackOffset]` 对应调用点 `[SP + StackOffset]` 而非 `[SP + StackOffset - Abi.StackShift]`（与 `NativeQuickPreScanAndEvidence.cpp:2163` 对齐）。修正 5 处 `stackOffsetToCallerDelta` 并补齐整数溢出护栏后，`ffmpeg-libavcodec` 中实际 **168 个**尾调用就地覆写入参栈槽函数（如 `FUN_8da170`）不再将尾调用栈参静默填 `0`，同时按 100% sound 护栏（按 store 聚合被消费字节区间须完整覆盖整条 store、无中间读写/原子/栅栏、无未建模逃逸，仅放行 `callsite_sp` 与 `<=8` 位标志操作）清理已被消费的入口栈槽传出 store。
   - **附带单测纠偏（`8c9272c`）**：`native_register_stack_test` 中 `testKnownSqrtlUsesLongDoubleStackAndSt0` 曾被旧迁移提交 `d72bfa27` 改写为绕过未修尾调用 `StackShift` bug 的矛盾 IR（`sub rsp, 32; store [rsp+0]=42; tail call sqrtl; load ST0`）；现已恢复为合法普通调用测试，并新增独立合法 x86-64 尾跳回归测试 `testKnownSqrtlTailJumpUsesEntryStackOffsetAndPreservesTailMarker`。
   - **验证**：经两轮独立只读复审与全部 10 套寄存器/栈/配置单测通过；`ffmpeg-libavcodec` 增量实测 `RSP` 读由 `210 → 16`（全量重跑后 `210 → 28`），`FUN_8da170` 实参恢复为 `tail call i64 @FUN_8d9280(..., i64 %unique_6b00_835)` 且无残余 `%RSP.entry`。

3. **`363212e`（决策项 1，方案 B = B1 + B2 + 全量 `clang22` 428 `sem-equiv` 护栏）** `feat(register): block cross-gap dead-zero PHI and load-backed branch guards on indirect calls`
   - **改动**：`include/notdec-bin2llvm/core/NativePipelineSpec.h`、`lib/core/NativePipelineSpec.cpp`、`lib/core/NativePipeline.cpp`、`include/notdec-bin2llvm/passes/register/NativeLocalRegisterSSA.h`、`lib/passes/register/RegisterEliminationInternal.h`、`lib/passes/register/NativeLocalRegisterSSA.cpp`、`lib/passes/register/NativeQuickPreScanAndEvidence.cpp`、`tests/native_register_localssa_test.cpp`。
   - **要点**：
     - 将 `sound`（`bool Sound = false`）贯通至 Phase 1 配置、流水线与证据推断；
     - **B1（恒开）**：`allIncomingZeroGuardedPhiBeforeCall`，当槽 `j` 之前存在未触碰 `!CallerInput` 间隙且其值为 PHI、全部入边均被支配 `icmp eq/ne 0` 守卫（仅剥离保零 cast，绝不剥离 `TruncInst`）时阻断跨间隙架桥；
     - **B2（默认开，`sound=true` 关闭）**：`branchGuardOnlyLocalBeforeCall`，要求定值由 `LoadInst` 支撑（适配 `insertBitsIntoInteger` 32 位零扩展重组树 `peelBitAssemblyToUniqueSource`），在调用前仅被支配条件分支守卫消费且无比较结果逃逸，穿透 pre-InstCombine 的 Sleigh 标志 intrinsic（`llvm.ctpop.*` / `llvm.*.with.overflow.*` + `extractvalue`）与标志 `call_in`，并经有界前/后向 BFS 跳过 CFG 不相交兄弟分支。
   - **全量 `clang22` 428 `sem-equiv` 强制护栏（`runs/20261228-363212e-clang22-all428-item1-sem-equiv`，3h20m）**：
     - **428/428 `verify_ok`**、`unknown=0`、总残留读 **`395 → 301`（-23.8%）**；
     - 相对 `runs/latest-clang22`（`977d906`）共出现 23 例 `EQ → NEQ`，全部集中于 3 个**不含任何间接调用**的直接变参函数（`diropen` 21、`dup_safer_flag` 1、`direct_mode` 1）；经在不含 Item 1 的 `ecc6777` 上复跑 `O2/chcon`、`O0/sort`、`Os/shred` 逐字节对照确认，这 3 个函数均为 `087ce18` 既有回归（重复传入 `zext i32 -> i64` 变参尾参，作为独立后续 bug 追踪）；**Item 1 净引入 `EQ → NEQ` 回归 = `0 / 28,226`**，且净改善 **6 例 `NEQ → EQ`**。
   - **真机靶向验证**：`python` `PyObject_IsTrue` 恢复为 1 参、`vim` `FUN_3252e0` 恢复为 2 参、`ffmpeg-libavfilter` `FUN_5d7030` 恢复为 1 参、`ffmpeg-libavformat` 单步由 `322 → 92`（`RDX: 150 → 12`、`RSI: 102 → 10`、结构体返回 `48 → 6`）。

4. **`7a1174e`（决策项 2，修正后的方案 B' + `avio_closep` 评估）** `feat(register): guard secondary integer ABI outputs with ExitOnlySecondaryIntClobberOrEntry`
   - **根因纠偏**：审阅 `RegisterDemandPropagation.cpp:1822-1826` 发现 `initializeAbiReturnLive` 本就只初始化主返回寄存器 `Abi.IntegerOutputsInOrder.front()`（`RAX`/`x0`），从未对根函数注入 `RDX`/`x1`；`libavformat` 原先 `RDX=150` 的真正源头是 Item 1 之前 `avformat_free_context` 误拉 `RDX` 经 Tier 1 `processCallOut` 级联放大（Tier 1 仅有浮点 `ExitOnlyNonFloatClobberOrEntry` 护栏，缺对称的次级整型输出护栏）。
   - **改动**：`lib/passes/register/RegisterEliminationInternal.h`、`RegisterSignatureSlots.cpp`、`NativeLocalSsaEffectSummary.cpp`、`NativeRegisterDemandAnalysis.cpp`、`RegisterDemandPropagation.cpp`、`tests/native_register_demand_test.cpp`、`tests/native_register_localssa_test.cpp`。
   - **要点**：统一 `isSecondaryIntegerAbiOutputUnit` 与 `mapLegacyX86ReturnRegisterForAbi`（修复 AArch64 `__divti3` `{RAX,RDX}→{x0,x1}` 映射），移除 `MaxReturnRegisters == 1` 默认值误判，限定 `isLikelyNonReturnIntegerAbiOutput` 仅用于 x86-64/AArch64，在 Phase 1 Rich Summary 中增加对称事实 `ExitOnlySecondaryIntClobberOrEntry` 并在 Phase 2 `processCallOut` 中于 `!Options.Sound` 下拦截次级整型纯 clobber/入口透传伪返回。
   - **效果**：`ffmpeg-libavformat` 残余由 `92 → 91`（`RDX: 12 → 11`），假结构体返回再消 2 个（`avio_open_dyn_buf`、`FUN_12cf20`，结构体返回 `48 → 6 → 4`），真实 128-bit 返回 `FUN_106700`（`{i64,i64}`）与 `FUN_12c7d0`（`{i64,i32}`）100% 保留；`wolfssl` `119 → 117`。
   - **`avio_closep` 类导出函数主返回值 `RAX` 丢失评估**：统计 Item 1 后 `ffmpeg-libavformat` 中 21 个“有内部调用者且返回 `void`”的导出函数，其中 **19 个在 C 源码中本就是真 `void`**（如 `avio_w8` 1,005 处调用、`avio_wb32` 1,123 处、`avio_wl32` 763 处、`avio_flush`、`avformat_close_input` 等，且 `avio_w8` 快路径用 `RAX` 作临时寄存器使 `MayBeEntry(RAX)==0`），仅 **2 个**（`avio_closep`、`avio_put_str16be`）是内部调用者均忽略返回值的真 `int` 函数。若对有内部 caller 的导出函数盲目注入 `RAX` 返回初始值，会把 ~19 个高频 `void` API 污染成假 `i64` 返回。结论：保持 `Callers.count(&function) == 0` 才注入 `initializeAbiReturnLive`，同步将 `Arch2.md` §3.2 措辞收紧为“无内部 caller 的根函数”，确需保留被忽略主返回值的少数导出 API 通过 `--semantic-hints` 声明。

### 7.3 `bench2-large` 18 件最终验收对照（`89d90d7` → `8c9272c`）

- 运行：`20261229-8c9272c-bench2large-all18`（已刷新 `runs/latest-bench2large`、`PROGRESS.md` 与 `Arch2.md`），不可变二进制 `/tmp/notdec-native-llvm-8c9272c`，串行 `--jobs 1` + `/sn640/run-heavy.sh`（`ffmpeg-libavfilter` 使用 `--timeout 900` 同二进制补跑合并），总有效墙钟 `1033.458s`（17m13s），**`18/18 verify_ok`**，`unknown=3`（仅 `python`），`unobserved=27`，0-read `5/18`，**18 件合计残留读 `2,274 → 1,176`（-48.3%，相对 `2cb048e` `3,889` 净降 -69.8%），全部 18 件均降至 290 读以内，零回归**：
  - `python`：`389(u:3)` → **`51(u:3)`**（**-86.9%**，`RSI: 341 → 3`）
  - `ffmpeg-libavformat`：`322` → **`91`**（**-71.7%**，`RDX: 150 → 11`、`RSI: 102 → 10`）
  - `ffmpeg-libavfilter`：`441` → **`215`**（**-51.2%**，`RSI: 254 → 33`、`RSP: 4 → 1`）
  - `ffmpeg-libavcodec`：`467` → **`285`**（**-39.0%**，`RSP: 210 → 28`）
  - `vim`：`308` → **`189`**（**-38.6%**，`RDX: 167 → 62`）
  - `wolfssl`：`119` → **`117`**（`RDX: 6 → 5`、`RSP: 19 → 18`）
  - 其余 12 件持平且均通过校验：`ffmpeg-libswscale=101`、`ffmpeg-libavutil=93`、`tmux=17`、`ffmpeg-libswresample=8`、`libuv=4`、`php-ffi=3`、`memcached=2`、`fortune`/`php-calendar`/`php-sockets`/`vsftpd`/`wrk`=0。

### 7.4 架构反思与后续追踪

1. **相位契约与“真机 IR 形态”对齐**：Phase 1 `collectLocalSsaExternalCallsiteEvidence` 运行在局部 `InstCombine` 之前，其看到的不是规整后 IR，而是原始 Sleigh 标志 intrinsic（`llvm.ctpop.*`、`llvm.*.with.overflow.*`）与 `FunctionBuilder` `insertBitsIntoInteger` 生成的 32→64 位重组树。本次在 `FUN_5d7030` 与 `avformat_free_context` 的实测验证说明：任何工作在 pre-InstCombine 的 Phase 1 分析器都必须显式兼容这两类前端形态（或未来评估将纯局部 `InstCombine` 前移），否则单测容易绿、真机大件却漏命中。
2. **数据驱动纠偏决策假设**：决策项 2 原始登记将 `libavformat` `RDX=150` 归因于导出根函数初始活跃性，而实际逐行核对 `RegisterDemandPropagation` 与 Item 1 后的复测证明，真正原因是 Item 1 误拉 `RDX` 后在 Tier 1 缺少对称次级整型护栏的级联效应。先查代码与因果 witness 再动方案，避免为了表象改动破坏 `avio_w8` 等 19 个真 `void` 导出函数。
3. **语义正确的物理 ABI 建模优先于表面降读**：3A 表面上看只是消除了 `ffmpeg-libavcodec` 182 条 `RSP` 读，但更本质的是修复了 168 处尾调用覆写入参栈槽静默传 `0` 的严重语义错误；同期暴露的 `sqrtl` 测试历史绕过也印证了“绝不能用违背硬件 ABI 的测试迁就分析器缺陷”。
4. **后续独立追踪项（非本轮引入）**：
   - `087ce18` 在 `clang22` `sem-equiv` 中引入的 3 个直接变参函数 `EQ → NEQ`（`diropen`、`dup_safer_flag`、`direct_mode` 重复传入 `zext i32 → i64` 变参尾参）；
   - `d7b2536` 在 `native_spill_reload_forward_test` (`strmode_like`) 中因 `splitNonEscapingNativeStackSlots` 忽略 `notdec.register.native_frame.keep` 导致的既有单测失败。
