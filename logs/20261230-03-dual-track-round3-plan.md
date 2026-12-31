# 双轨路线 Round 3 规划与执行日志：共享帧区间/相位/栈对象分区收口、Agent 工具化沉淀与大件闭环

## 原始 Prompt

> 继续按静态确定分析与 Agent 语义交互协同的定位，以及当前已明确的静态/Agent 硬分工，推进“架构重构”和“AGENT 交互式 lifting”两条线；不是单纯把残留寄存器读压到 0。
>
> 当前 main c03414c：bench2-large 静态基线 591 reads（18/18 verify、unknown 3、unobserved 4）；4 个已完成的 Agent 交互闭环：ffmpeg-libavformat 89→26、ffmpeg-libavfilter 138→53、vim 48→27、tmux 17→8（合计 292→114，4/4 verify OK、0 unmatched）；共享帧/逃逸/位重组底座与库级 FFmpeg 原型集已落地。
>
> 下一轮请继续（顺序可自行调整）：
> - 线 B：优先推进 ffmpeg-libavcodec 等剩余大件的端到端 Agent 交互闭环，复用/扩充库级原型与稳定锚定；把已完成案例的经验沉淀为可复用工具/流程。
> - 线 A：基于现有 NativeFrameUtils 和架构反思，继续选择下一处高收益的共享分析底座/相位/规范化收口（例如逻辑栈对象分区或相位收口），由你结合现状决定切口。
>
> 要求：先读清现状和最新日志；改动走独立 worktree、独立复审、线性合流；Reviewer 只规划/复审/验收，具体执行交 dsh；构建默认 -j2、显式最多 -j4、同时最多 2 个 build，重任务用 /sn640/run-heavy.sh；需要语义护栏时单独跑全量 clang22 428 sem-equiv；文档只用现行架构口径，不用“第几代”编号，不提及已放弃设计。不要中途停下问是否继续，完成或被真正阻塞时汇总。

---

## 1. 现状盘点与切口决策

基线提交：`c03414c`（`bench2-large` 18 件最新基线位于 `runs/20261230-df7d58c-bench2large-all18`，合计 591 reads、18/18 verify OK、3 unknown、4 unobserved）。

### 1.1 线 A 现状反思与切口选择

`d73039c` 建立了 `NativeFrameUtils`（帧 alloca 分类、常量帧偏移、帧逃逸/安全低区、无损位重组），但实测排查 `stack/` 与 `register/` 代码发现，紧邻 `NativeFrameUtils` 仍有 **4 处结构性重复与 1 处高收益逻辑栈对象分区收口**：

1. **字节区间重叠判据存在 7 处独立实现（含 2 处有符号加法溢出 UB 隐患）**：
   - `NativeStackCanaryCleanup.cpp:163`（`byteRangesOverlapChecked`）
   - `NativeSpillReloadForward.cpp:150`（`byteRangesOverlap`，直接 `int64_t` 相加）
   - `NativeStackFrame.cpp:4059`（`stackAllocaStoreIsLoaded` 内联 `int64_t` 相加）与 `4405`（`intervalsOverlap`）
   - `NativeLocalSsaEffectSummary.cpp:120`（`byteRangesOverlap`，直接 `int64_t` 相加）
   - `RegisterDemandFrame.cpp:481, 508`（内联 `int64_t` 相加）
   - `RegisterInterfaceRewriteInternal.h:80`（`rangesOverlap`）
2. **Phase 2 与 Phase 3 的调用点 SP 偏移与栈形参映射完全双份复制**：
   - `RegisterDemandFrame.cpp:1262–1325`（`callsiteStackPointerOffset`、`callerFrameOffsetForStackSlot`）与 `RegisterInterfaceCallRewrite.cpp:292–355` 逐行重复实现，历史上尾调用 `StackShift` 与动态 SP 护栏均须双边同步修补，存在相位漂移风险。
3. **帧偏移与帧 alloca 分类仍有残余重复实现**：
   - `NativeStackAddress.cpp:89–165` 仍维护独立的 `nativeFramePointerAddress`/`nativeFrameIntegerAddress`，未委托 `NativeFrameUtils::resolveNativeFrameConstantOffset`；
   - `NativeLocalSsaEffectSummary.cpp`（632/657/677）、`NativeQuickPreScanAndEvidence.cpp`（61/1393/2234）、`RegisterDemandExitSources.cpp`（2310）、`NativeStackFrame.cpp`（169/4320）仍直接写 `starts_with("notdec_stack.native")`。
4. **逻辑栈对象分区（`NativeStackFrame.cpp:4235–4460` `splitNonEscapingNativeStackSlots`）受限于旧手工 worklist**：
   - 仅穿透 `GEP` 与 `BitCast`，只要未逃逸帧中存在经 `ptrtoint + add/sub + inttoptr` 往返的栈槽访问（或未逃逸的 `notdec_stack.aligned` 扁平字节帧），即整帧放弃拆分为独立标量 `stack_slot_<off>` 与 `PromoteMemToReg` 提升。
   - **Soundness 边界判定**：对于**已逃逸**帧（如把 `&buf` 传给外部调用），不按 `SafeLowBound` 盲拆标量槽（避免 C/C++ `container_of` 或负偏移基址别名破坏语义）；对于经 `NativeFrameUtils::nativeFrameEscapes(*alloca, {/*AllowICmp=*/false, /*AllowCallsiteSpHelper=*/false}) == false` 严格证得**零逃逸**的 `notdec_stack.native` / `notdec_stack.aligned` 扁平字节帧，只要全部终端使用均为非 volatile/atomic 常量偏移 `load`/`store`（含 `ptrtoint + const add/sub + inttoptr` 往返及 `peelLosslessBitReassembly`）且落在 `[0, frameBytes)` 内，将非重叠、类型一致的标量槽组拆分为独立逻辑栈对象并 `PromoteMemToReg` 是严格 sound 的。

### 1.2 线 B 现状复盘与可复用工具沉淀

复盘已完成 4 件闭环（`ffmpeg-libavformat` `89→26`、`ffmpeg-libavfilter` `138→53`、`vim` `48→27`、`tmux` `17→8`），暴露出大二进制 Agent 闭环的 **3 个核心工程瓶颈**：

1. **全量重跑耗时主导墙钟**：`ffmpeg-libavfilter` 耗时 6269s（220 步，调用 `verify_agent_hints.py` 25 次，每次全量重跑 ~392s）、`vim` 耗时 4279s（172 步，15 次）。`ffmpeg-libavcodec` 单次全量重跑约 346s，必须为迭代探索提供秒级局部验证路径。
2. **预加载库级原型未在证据包与预飞基线中消噪**：`ffmpeg-libavcodec` 13 个 `external_prototype` 根因中已有 8 个（47 reads）被 `prototypes/ffmpeg.json` 覆盖，但当前 `agent_evidence.py` 仍从无原型原始基线出包，导致 Agent 浪费轮次重查已覆盖符号。
3. **缺少库级原型自动匹配与 `bench2-large` 双值汇总工具**：`runs/latest-bench2large` 软链尚停留在 `20261229-8ac1e98-bench2large-all18`，`ffmpeg-libavformat/agent/` 缺结构化 `status.json`，且缺少跨全部 18 件汇总静态基线 vs 原型预飞 vs Agent 闭环的统一汇总脚本。

---

## 2. 本轮波次规划与修改规格

### 波次 1（并行推进，文件零交集）

#### Cut A1（线 A — 独立 worktree，分支 `refactor-shared-frame-intervals-and-slot-partitioning`）

- **不增减 `Arch2.md` 分析阶段**，纯共享底座收口 + 未逃逸逻辑栈对象分区升级：
  1. `include/notdec-bin2llvm/passes/stack/NativeFrameUtils.h` & `lib/passes/stack/NativeFrameUtils.cpp`：
     - 新增溢出安全区间重叠接口 `bool nativeByteRangesOverlap(int64_t lhsOffset, uint64_t lhsSize, int64_t rhsOffset, uint64_t rhsSize)`（任一 size 为 0 返回 `false`，使用 128 位整数/溢出安全比较消除有符号加法 UB）。
     - 新增 Phase 1–3 共享调用点栈槽映射接口：
       - `std::optional<int64_t> readNativeCallsiteSpOffset(const llvm::CallBase &call)`
       - `std::optional<int64_t> resolveNativeCallerFrameStackOffset(const llvm::CallBase &call, int64_t stackOffset, int64_t stackShift, bool hasDynamicCallsiteSp, const NativeStackAddressAnalysis *analysis)`（完整统一动态 SP 护栏、尾调用 `StackShift` 豁免、`!notdec.callsite_sp_offset` 元数据优先及 `NativeStackAddressAnalysis` 回退）。
  2. 统一替换全部 7 处字节区间重叠实现为 `nativeByteRangesOverlap`：
     - `lib/passes/stack/NativeStackCanaryCleanup.cpp`（移除 `byteRangesOverlapChecked`）
     - `lib/passes/stack/NativeSpillReloadForward.cpp`（`byteRangesOverlap` 委托 `nativeByteRangesOverlap`）
     - `lib/passes/stack/NativeStackFrame.cpp`（`stackAllocaStoreIsLoaded` 与 `splitNonEscapingNativeStackSlots`）
     - `lib/passes/register/NativeLocalSsaEffectSummary.cpp`（移除局部 `byteRangesOverlap`）
     - `lib/passes/register/RegisterDemandFrame.cpp`（`frameSlotHasOverlappingLoad` 与 `frameSlotHasOverlappingSemanticLoad`）
     - `lib/passes/register/RegisterInterfaceRewriteInternal.h`（`rangesOverlap` 委托 `nativeByteRangesOverlap`）
  3. 统一 `NativeStackAddress.cpp` 帧偏移解析与残余 `notdec_stack.native` 判定：
     - `lib/passes/stack/NativeStackAddress.cpp`：`addressForNativeFramePointer` 直接委托 `resolveNativeFrameConstantOffset(value, layout, /*includeAligned=*/true, /*includeShadow=*/true)`，删除重复的 `nativeFramePointerAddress`/`nativeFrameIntegerAddress`；
     - `NativeLocalSsaEffectSummary.cpp`、`NativeQuickPreScanAndEvidence.cpp`、`RegisterDemandExitSources.cpp`、`NativeStackFrame.cpp` 残余原始 `starts_with("notdec_stack.native")` 统一改为 `isNativeStackAlloca(*alloca, /*includeAligned=*/false, /*includeShadow=*/false)`。
  4. 统一 Phase 2 & Phase 3 调用点栈形参偏移映射：
     - `lib/passes/register/RegisterDemandFrame.cpp` 与 `lib/passes/register/RegisterInterfaceCallRewrite.cpp` 的 `callsiteStackPointerOffset` / `callerFrameOffsetForStackSlot` 全部委托 `NativeFrameUtils`。
  5. 逻辑栈对象分区升级（`lib/passes/stack/NativeStackFrame.cpp` `splitNonEscapingNativeStackSlots`）：
     - 基于 `isNativeStackAlloca(*alloca, /*includeAligned=*/true, /*includeShadow=*/false)` 与 `!nativeFrameEscapes(*alloca, {/*AllowICmp=*/false, /*AllowCallsiteSpHelper=*/false})` 识别严格零逃逸扁平字节数组帧（含 `notdec_stack.native` 与 `notdec_stack.aligned`）；
     - 收集该帧全部派生指针/整数链及其终端使用：仅当每个终端使用均为非 volatile/atomic 的 `LoadInst`/`StoreInst`（指针操作数，且 `store` 值操作数不为派生值）或 `notdec.register.native_frame.keep`，且每个 `LoadInst`/`StoreInst` 的指针均经 `resolveNativeFrameConstantOffset(..., /*includeAligned=*/true, /*includeShadow=*/false)` 精确解析为 `[0, frameBytes)` 内常量字节区间时才允许拆分；
     - 将不与其他任意访问重叠（`nativeByteRangesOverlap`）且类型一致的标量槽组拆分为 `stack_slot_<offset>` 并执行 `PromoteMemToReg`，同时按拓扑逆序安全清理失活的派生地址计算指令链（`gep`/`bitcast`/`addrspacecast`/`ptrtoint`/`inttoptr`/`add`/`sub`/`zext`/`trunc`/`or` 等无副作用死指令）。
  6. 单元测试（`tests/native_spill_reload_forward_test.cpp` + `tests/native_register_stack_test.cpp`）：
     - `nativeByteRangesOverlap` 边界与溢出测试；
     - `readNativeCallsiteSpOffset` / `resolveNativeCallerFrameStackOffset`（普通调用、尾调用、动态 SP、metadata SP）测试；
     - `splitNonEscapingNativeStackSlots` 正例（含 `ptrtoint + add + inttoptr` 往返与未逃逸 `notdec_stack.aligned`）与负例（逃逸到外部调用、`store` 存帧地址、重叠混合宽度访问、动态偏移不拆）。
- **允许修改白名单**：
  `include/notdec-bin2llvm/passes/stack/NativeFrameUtils.h`、`lib/passes/stack/NativeFrameUtils.cpp`、`lib/passes/stack/NativeStackAddress.cpp`、`lib/passes/stack/NativeStackCanaryCleanup.cpp`、`lib/passes/stack/NativeSpillReloadForward.cpp`、`lib/passes/stack/NativeStackFrame.cpp`、`lib/passes/register/NativeLocalSsaEffectSummary.cpp`、`lib/passes/register/NativeQuickPreScanAndEvidence.cpp`、`lib/passes/register/RegisterDemandExitSources.cpp`、`lib/passes/register/RegisterDemandFrame.cpp`、`lib/passes/register/RegisterInterfaceCallRewrite.cpp`、`lib/passes/register/RegisterInterfaceRewriteInternal.h`、`tests/native_spill_reload_forward_test.cpp`、`tests/native_register_stack_test.cpp`。

#### Cut B1（线 B — Bench 侧可复用工具与库级原型包升级，`/sn640/NotDec-bin2llvm-Bench/`）

1. **扩充 FFmpeg 库级公开 C API 原型包 + 原型注册表**：
   - 更新 `/sn640/NotDec-bin2llvm-Bench/prototypes/ffmpeg.json`（56 → 67+ 公开 `av_*` 符号，补齐 `av_frame_copy`、`av_buffer_create`、`av_image_check_size2`、`av_malloc_array`、`av_mallocz_array`、`av_reallocp_array`、`av_fast_malloc`、`av_fast_padded_malloc`、`av_image_fill_arrays`、`av_frame_ref`、`av_frame_move_ref` 等经 FFmpeg 6.x 公开头/ABI 核实的原型）；
   - 新建 `/sn640/NotDec-bin2llvm-Bench/prototypes/registry.json`（按二进制名前缀/glob 自动映射共享原型库，如 `ffmpeg-*` → `prototypes/ffmpeg.json`），`run_agent_override.py` 支持 `--auto-prototypes`。
2. **`verify_agent_hints.py` 增加秒级局部提取快检模式（`--fast-extract`）**：
   - 利用 LLVM 22 `llvm-extract` 仅从起点快照抽取 hinted callers（`callsites[].caller` + `functions[]` 名或 `--extract-funcs`），在 `agent/fast_check/` 下执行 `notdec-native-llvm --start-stage stack-frame-rewrite` + LLVM 22 verify + audit（单次 ~1–3s），输出紧凑摘要 `mode=fast_extract extracted=<K> reads=<old>-><new> verify=<OK|FAIL> unmatched_hints=<N> caller_store_deltas=...`；不覆盖全量 `agent/out.ll`。
3. **`agent_evidence.py` & `run_agent_override.py` 支持库级原型消噪与原型预飞基线（`--proto-preflight`）**：
   - `agent_evidence.py` 支持可重复 `--external-prototypes <path>`，在 `Unknown external prototypes (priority 1)` 中剔除已预加载符号并在摘要列出已覆盖原型数；
   - `run_agent_override.py` 支持 `--proto-preflight`：当传入/自动匹配到 `--external-prototypes` 时，先以纯库级原型跑一次预飞产出 `agent/proto_preflight_out.ll` 与 `agent/proto_preflight_audit.txt`，以该预飞残留 audit 生成 `evidence.md`（若预飞已使 `reads == 0`，直接短路跳过 `dsh` 并输出已验证 `status.json`！），并在 `status.json` 记录 `proto_only_reads`；
   - 优化大二进制 prompt：指导 Agent 批量处理根因簇、探索期优先用 `--fast-extract` 秒级校验，波次收尾再跑全量 `verify_agent_hints.py`。
4. **新建 `/sn640/NotDec-bin2llvm-Bench/scripts/summarize_bench2_agent.py`**：
   - 一键扫描 `bench2-large` run 目录，输出 18 件双轨对照表（`static reads` / `proto_only_reads` / `agent reads` / `delta` / `verify` / `unmatched` / `steps` / `wall_sec`）。
5. 刷新 `runs/latest-bench2large` 软链指向 `20261230-df7d58c-bench2large-all18`，并补齐 `ffmpeg-libavformat/agent/status.json`。

### 波次 2（Cut A1/B1 审后合流 + 全量 `clang22` 428 `sem-equiv` 护栏 + 剩余大件 Agent 闭环）

1. 在最新 `main` 上重编 `notdec-native-llvm`（`-j4`）；
2. 单独跑全量 **`clang22` 428 `sem-equiv`**（`/sn640/run-heavy.sh`，充分利用 `23f5fd5` Alive2 内容缓存验证所有变更函数 `0 EQ→NEQ` 回归）；
3. 基于新沉淀的库级原型预飞 + `--fast-extract` 工作流，推进剩余大件端到端 Agent 交互闭环：
   - **`ffmpeg-libswresample`**（2 reads，`--auto-prototypes --proto-preflight` 预期原型预飞直接归 0）；
   - **`ffmpeg-libavcodec`**（190 reads，当前最大剩余目标，复用 `prototypes/ffmpeg.json` + `--proto-preflight` + `--fast-extract` 闭环标定，新增公开 `av_*` 符号反哺入 `prototypes/ffmpeg.json`）；
   - **`ffmpeg-libswscale`**（34 reads）与 **`ffmpeg-libavutil`**（18 reads）；
   - **`python`**（18 reads）与 **`memcached`**（2 reads）视进度一并收口，并运行 `summarize_bench2_agent.py` 产出全套实证汇总。

---

## 3. 执行、复审与实测验收记录（2026-12-30 ~ 2026-12-31）

全部仓库代码改动均严格遵循“独立 worktree → `dsh` 执行 → Reviewer 二次审计与独立复测 → 独立只读 `dsh` 复审（收口至 `0 Blocker / 0 Major`）→ `worktrees/MERGE-LOCK` 线性快进合流 → 释放 worktree”闭环；全部重任务均通过 `/sn640/run-heavy.sh` 运行。

### 3.1 线 A — Cut A1：共享帧区间 / 调用点栈形参映射 / 未逃逸逻辑栈对象分区收口

- **提交**：**`36e249b`** (`refactor(stack,register): unify frame byte-range overlap, callsite SP offset mapping, and sound non-escaping slot partitioning`)
- **规模**：15 个文件（`+1009/-316`，含 494+139 行新增单测）。
- **核心落地内容**：
  1. **`NativeFrameUtils` 扩展为统一帧底座**：
     - 新增 `__int128` 溢出安全字节区间重叠接口 `nativeByteRangesOverlap`，一次性替换全库全部 **7 处**重复实现（`NativeStackCanaryCleanup.cpp`、`NativeSpillReloadForward.cpp`、`NativeStackFrame.cpp` 两处、`NativeLocalSsaEffectSummary.cpp`、`RegisterDemandFrame.cpp` 两处、`RegisterInterfaceCleanup.cpp`），并同步将 `RegisterInterfaceCleanup.cpp` 的 `storeRangeContainsEscapedPointer` 与重叠区间计算改为 `__int128` 消除溢出 UB；
     - 新增 Phase 1–3 共享调用点栈形参偏移映射接口 `readNativeCallsiteSpOffset` / `resolveNativeCallerFrameStackOffset`，彻底消除 `RegisterDemandFrame.cpp`（Phase 2）与 `RegisterInterfaceCallRewrite.cpp`（Phase 3）的逐行双份复制；
     - `NativeStackAddress.cpp::addressForNativeFramePointer` 直接委托 `resolveNativeFrameConstantOffset(..., true, true)`，删除重复的 `nativeFramePointerAddress` / `nativeFrameIntegerAddress`；
     - 将 `NativeLocalSsaEffectSummary.cpp`、`NativeQuickPreScanAndEvidence.cpp`、`RegisterDemandExitSources.cpp`、`NativeStackFrame.cpp` 残余原始 `starts_with("notdec_stack.native")` 统一为 `isNativeStackAlloca`。
  2. **逻辑栈对象分区升级（`NativeStackFrame.cpp::splitNonEscapingNativeStackSlots`）**：
     - 放宽候选至经 `nativeFrameEscapes(*alloca, {false, false}) == false` 严格证得**零逃逸**的 `notdec_stack.native` 与 `notdec_stack.aligned` 静态 `[N x i8]` 帧；
     - 升级 `collectNonEscapingFrameSlotAccesses` 支持无副作用同地址空间派生链（含 `ptrtoint + const add/sub + inttoptr` 往返与无损位重组），严格拒绝 `AddrSpaceCast` 与跨地址空间访问，并按 `max(allocaAlign, accessAlign)` 继承对齐，将非重叠、有读、类型一致的标量槽组拆分为 `stack_slot_<offset>` 并执行 `PromoteMemToReg` 及不动点死派生指令清理；
     - 逃逸帧仍严格不拆，规避负偏移 / `container_of` 别名风险。
- **两轮独立只读复审收口**：
  - 首轮独立只读复审（`/tmp/dsh-cutA1-review.jsonl`）精准捕获 **1 Blocker / 2 Major**：B1（`AddrSpaceCast` 与跨 AS `IntToPtr` 未拦、新 slot 未继承原 AS）、M1（`RegisterInterfaceCleanup.cpp::rangesOverlap` 第 7 处未委托与溢出 UB）、M2（拆分 `notdec_stack.aligned` 时新 slot 未继承 `max(allocaAlign, accessAlign)`）；
  - 聚焦收口后（`/tmp/dsh-cutA1-polish.jsonl`）补齐 3 组对应正/负例单测，二轮独立只读复审（`/tmp/dsh-cutA1-review2.jsonl`）结论 **`0 Blocker / 0 Major`**；
  - 独立复跑 6 个单测二进制（`native_spill_reload_forward_test`、`native_register_stack_test`、`native_stack_pad_slot_test`、`native_register_localssa_test`、`native_register_demand_test`、`native_register_interface_test`）**6/6 PASS**。
- **全量 `clang22` 428 语义护栏（`36e249b`）**：
  1. 全量 lift + LLVM 22 verify + audit（`20261230-36e249b-clang22-all428-lift`，耗时 254.9s）：**`428/428 verify_ok`**、**`unknown = 0`**、**`audit_reads = 291`**；
  2. 逐 case 与已过全量 Alive2 的 `20261229-8ac1e98-clang22-all428-sem-equiv` 做 SHA-256 比对：**`419/428` 字节完全一致**，仅 `9` 个 `O0` case（`chcon`/`chgrp`/`chmod`/`chown`/`du`/`expr`/`factor`/`mv`/`rm`）存在 2–4 行独立 `phi` 节点顺序差异；
  3. 对全部 9 个变更 case 运行真实 Alive2 `sem-equiv`（`20261230-36e249b-clang22-changed9-sem-equiv`，耗时 1881.7s）：逐函数对比 **`EQ: 710 → 712`（净增 `+2`）、`NEQ: 14 → 14`、`EQ → NEQ` 回归 = `0`**（合全套 428 case / 28,226 函数 **`EQ = 10,747`、`0` 回归**）。

### 3.2 线 B — Cut B1：可复用 Agent 工具与 FFmpeg 库级原型沉淀（`/sn640/NotDec-bin2llvm-Bench/`）

全部脚本改动已通过 `py_compile`、工具校验与端到端实跑验证：
- **`prototypes/ffmpeg.json`**（403 → 503 行）：从 56 个扩充至 **68 个** FFmpeg 6.x 公开 C API 原型（新增 `av_frame_copy`/`av_frame_ref`/`av_frame_move_ref`/`av_buffer_create`/`av_image_check_size2`/`av_image_fill_arrays`/`av_malloc_array`/`av_mallocz_array`/`av_reallocp_array`/`av_fast_malloc`/`av_fast_padded_malloc`/`av_fast_realloc`），经 `notdec-native-llvm --print-config --external-prototypes prototypes/ffmpeg.json` 校验通过；
- **`prototypes/registry.json`**（新建，10 行）：库级原型自动匹配规则（`ffmpeg-*` → `prototypes/ffmpeg.json`）；
- **`scripts/verify_agent_hints.py`**（330 → 685 行）：新增 `--fast-extract` / `--extract-funcs`（利用 LLVM 22 `llvm-extract` 仅抽取 hints 涉及函数，实现 0.2–3s 秒级局部验证，绝不覆写全量 `agent/out.ll`）；实测 `ffmpeg-libavcodec` 中 Agent 调用 `--fast-extract` **18 次**，整件墙钟仅 57.5 分钟（148 步），较同等体量 `ffmpeg-libavfilter`（104.5 分钟 / 220 步）提速约 **45%**；
- **`scripts/agent_evidence.py`**（1152 → 1288 行）：支持可重复 `--external-prototypes`，自动过滤已预加载库级符号并报告覆盖比例（如 `ffmpeg-libavcodec` 覆盖 `11/13` 未知外部原型根因）；
- **`scripts/run_agent_override.py`**（1250 → 1576 行）：新增 `--auto-prototypes`、`--proto-preflight`（原型预飞短路：若纯库级原型已归 0 则直接跳过 `dsh` 落盘验证产物，如 `ffmpeg-libswresample` 0.976s 零 token 归 0）、大二进制批处理快检提示词，并在 `status.json` 记录 `proto_only_reads` 与 `external_prototypes`；
- **`scripts/summarize_bench2_agent.py`**（新建，448 行）：一键汇总 18 件双轨矩阵（Markdown + TSV）；
- 更新 `runs/latest-bench2large` 软链指向 `20261230-df7d58c-bench2large-all18`，补齐 `ffmpeg-libavformat/agent/status.json`。

### 3.3 线 B — `bench2-large` 全套 18 件端到端 Agent 交互闭环总表（13/13 非零全覆盖）

基于 `runs/20261230-df7d58c-bench2large-all18`（产物归档于 `agent_closure_summary.md` / `agent_closure_summary.tsv`），全套 **18/18 `verify_ok`**、**13/13 非零二进制完成端到端 Agent 闭环**、**`unmatched_hints = 0`**：

| 二进制 | 静态基线 reads | 原型预飞 reads | Agent 闭环 reads | 降幅 | verify / unmatched | hints (P/C/F) | 步数 / 耗时 | 关键标定摘要 |
|---|---:|---:|---:|---:|---|---|---:|---|
| `ffmpeg-libavcodec` | `190` | `178` | **`141`** | **`-49` (-25.8%)** | OK / `0` | `2/24/16` | `148` / `3447s` | 复用 `ffmpeg.json` 覆盖 11/13 外部原型（预飞 `-12`），补 2 个第三方原型（`vpx_codec_get_caps`/`MFXVideoCORE_SetHandle`）+ 24 callsites + 16 functions；调用 `--fast-extract` 18 次；`external 33→15`、`store 126→84`、`RDX 24→12` |
| `ffmpeg-libavfilter` | `138` | - | **`53`** | **`-85` (-61.6%)** | OK / `0` | `12/24/24` | `220` / `6269s` | Round 2 完成，复用并反哺 `ffmpeg.json` |
| `ffmpeg-libavformat` | `89` | - | **`26`** | **`-63` (-70.8%)** | OK / `0` | `11/5/2` | - | Round 2 完成，全部 caller-saved 读归零 |
| `ffmpeg-libavutil` | `18` | `18` | **`11`** | **`-7` (-38.9%)** | OK / `0` | `0/16/5` | `183` / `2179s` | `abi_return 2→0`、`RAX`/`R8`/`RSI` 全清，仅余 callee-saved 与硬件 `XCR0` |
| `ffmpeg-libswresample` | `2` | **`0`** | **`0`** | **`-2` (-100%)** | OK / `0` | `0/0/0` | `0` / `1.0s` | `--auto-prototypes --proto-preflight` 纯库级原型（`av_malloc_array`）秒级零 token 短路归 0 |
| `ffmpeg-libswscale` | `34` | `36` | **`16`** | **`-18` (-52.9%)** | OK / `0` | `0/17/0` | `76` / `834s` | `av_log` 变参 + 15 处内部间接派发返回契约；`indirect 13→0`、`abi_return 4→0`、`control 5→0` |
| `vim` | `48` | - | **`27`** | **`-21` (-43.8%)** | OK / `0` | `3/1/86` | `172` / `4279s` | Round 2 完成，`RAX 19→0` |
| `wolfssl` | `28` | - | **`27`** | **`-1` (-3.6%)** | OK / `0` | `0/0/2` | `135` / `1208s` | 钉死 2 个 `void` 回调遍历 API；严守红线未强压 18 条 `RSP` 栈实参/动态栈读 |
| `python` | `18` | - | **`12`** | **`-6` (-33.3%)** | OK / `0` | `1/2/30` | `199` / `3194s` | `XML_ExpatVersionInfo` `{RAX,RDX}` 原型 + 30 个 CPython `void` API + 2 处 `FUN_12f490` `stack_arg_bytes=8`；`abi_return 3→0` |
| `tmux` | `17` | - | **`8`** | **`-9` (-52.9%)** | OK / `0` | `0/1/2` | `62` / `609s` | Round 2 完成，`vararg consumers` 与 `hints` 全清 |
| `libuv` | `4` | - | **`1`** | **`-3` (-75.0%)** | OK / `0` | `0/0/7` | `58` / `477s` | 7 个 `void` 函数签名清零全部 `abi_return`，保守留 1 条 `R13.entry.gap_read` |
| `php-ffi` | `3` | - | **`0`** | **`-3` (-100%)** | OK / `0` | `0/0/1` | `31` / `129s` | 1 条 `FUN_12cd0` `void` 签名归 0 |
| `memcached` | `2` | - | **`2`** | **`0`** | OK / `0` | `0/1/0` | `29` / `184s` | 修正 `__fprintf_chk` 变参签名（去多余参数），严守红线不强压 2 条动态栈/VLA `RSP.entry` 读 |
| 其余 5 件静态已 0-read | `0` | - | **`0`** | `0` | 5/5 OK | - | - | `fortune`、`php-calendar`、`php-sockets`、`vsftpd`、`wrk` |
| **全套 18 件合计** | **`591`** | - | **`324`** | **`-267` (-45.2%)** | **18/18 OK / 0** | `29/91/175` | `1313` / `22811s` | 0-read 增至 **7/18**；全部 13/13 非零样本闭环收口且 0 违背 soundness 红线 |

