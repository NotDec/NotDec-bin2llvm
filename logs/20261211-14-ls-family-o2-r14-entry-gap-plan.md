# 20261211-14 `O2/ls`、`O2/dir`、`O2/vdir`（`ls.c` 家族）`R14.entry.gap_read` 残留

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave7-gcc13-all107-6fee5c4`（commit `6fee5c4`）
- **问题类别**：`ls.c` 家族在 `-O2` 下的单条 `R14.entry.gap_read`（`entry=1, store=1`）残留
- **受影响范围**：3 个 binary × `-O2`（`O2/ls`、`O2/dir`、`O2/vdir`），共 3 条基线残留寄存器读
- **Agent 工作流现状**：3 个 case 均已运行 Agent 语义覆盖工作流，均为零收益（其中 `O2/ls` 的 `agent/out.ll` 甚至出现 `1 -> 4` 回归并被判定未改善）：
  - `gcc13/O2/ls`：`1 -> 1`（`improved=False`, `verify_ok=True`, `wall_sec=317.919`），见 `cases/gcc13/O2/ls/agent/status.json`
  - `gcc13/O2/dir`：`1 -> 1`（`improved=False`, `verify_ok=True`, `wall_sec=390.925`），见 `cases/gcc13/O2/dir/agent/status.json`
  - `gcc13/O2/vdir`：`1 -> 1`（`improved=False`, `verify_ok=True`, `wall_sec=268.094`），见 `cases/gcc13/O2/vdir/agent/status.json`
- **建议分支名**：`fix/ls-family-o2-r14-entry-gap`

## 1. 问题现象与关键指标

- 代表性 `audit.txt` 摘要（`gcc13/O2/dir`）：
  - `reads=1 entry=1 range_entry=0 post_call=0 placeholders=0 unobserved=0 (dead=0 cycle=0)`
  - `sinks: store=1`
  - `units: R14=1`
  - `agent/audit.txt` 提示：`variadic_callsite caller=FUN_14200 block=bb_1427b callee=__ctype_get_mb_cur_max occurrence=0 reads=1`
- 受影响 case 与残留读位置：
  - `gcc13/O2/dir`：`FUN_14200`: `%R14.entry.gap_read = load i64, ptr @R14`
  - `gcc13/O2/vdir`：`FUN_141f0`: `%R14.entry.gap_read = load i64, ptr @R14`
  - `gcc13/O2/ls`：基线 `reads=1 (R14=1)`；`agent/out.ll` 变为 `reads=4`（`FUN_b0f0`/`FUN_b210`/`FUN_b340`/`FUN_b460` 各 1 条 `%R14.entry.gap_read`）

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
OUT=/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave7-gcc13-all107-6fee5c4/cases/gcc13/O2/dir/out.ll

# 1. 查看终结 sink / unit 审计
"$TOOL" "$OUT" --register-read-audit

# 2. 追踪代表性寄存器读
"$TOOL" "$OUT" --register-read-audit --register-read-trace 'FUN_14200:%R14.entry.gap_read'

# 3. 复现单 case 增量 lifting（从缓存快照快速重跑）
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts O2 --cases ls dir vdir \
  --run-id repro-ls-family-o2-r14-entry-gap --jobs 1 --start-stage stack-frame-rewrite
```

## 3. Reviewer 根因分析与归属判定（阶段 A）

### 3.1 归属判定：路径 1（静态分析算法修复），不涉及 `Arch2.md` 分析阶段增减

- **Agent 流程零收益与回归复盘**：
  - `O2/dir`、`O2/vdir`、`O2/ls` 残留读位于同一函数（coreutils `ls.c` 中的 `quote_name_buf`：`dir` 为 `FUN_14200`、`vdir` 为 `FUN_141f0`、`ls` 为 `FUN_14240`），均为 `R14.entry.gap_read`（`sinks: store=1, units: R14=1`）。
  - `R14` 是 x86-64 SysV ABI callee-saved 寄存器（函数序言 `push %r14`、尾声 `pop %r14`），并非函数形参。
  - `audit` 给出的 `variadic_callsite caller=FUN_14200 block=bb_1427b callee=__ctype_get_mb_cur_max` 只是无 `clobber_read` 时退化到 BFS 邻近未知外部调用的启发式猜测，`R14` 路径根本不经过 `bb_1427b`，因此 `stack_arg_bytes=0` 为 no-op；而 `O2/ls` 的 Agent 尝试把 `R14` 强行 pin 为形参属于不 sound 的假签名，将 `R14.entry.gap_read` 上移扩散到 4 个 caller（`1 -> 4` 回归）。
  - 结论：本问题**不属于语义 override / Agent 工作流问题**，属于通用静态分析中的**相关分支不可达 PHI 入边（correlated-branch dead PHI incoming edge）**问题，可在既有 `NativeLocalRegisterSSA` 阶段的局部化简 `runLocalSimplification` 中 sound 解决，不增减 `Arch2.md` 分析阶段（适用阶段 D 情况 1）。

### 3.2 精确根因（对照 `O2/dir` 反汇编与 `001-local-register-ssa-after.bc`）

在 `FUN_14200`（`quote_name_buf`）中，`R8`（`size_t *width`）在入口写入帧槽 `-0x70(%rbp)`（`%notdec_stack.native.ptr7`）：

1. **前置条件分支**：`bb_14266`（`0x14271`）与 `bb_1449e`（`0x1449e`）是 `bb_142e0` 的**全部两个前驱**，两者均执行：
   `load i64, ptr %notdec_stack.native.ptr7` → `icmp eq ..., 0` → `br i1 %cond, label %bb_142e0, label %bb_1427b`。
   即仅当 `*ptr7 == 0`（`width == NULL`）时才进入 `bb_142e0`，此路径上 `%r14` 从未初始化（保持入口 callee-saved 值）。
2. **汇合与再判**：`bb_142e0` 无内存写 → 无条件/条件进入 `bb_142ed`（与 `bb_14680`/`bb_144e4`/`bb_142c5` 汇合，产生 `%R14.range_summary_ssa380/399 = phi [..., %bb_14680], [..., %bb_144e4], [%R14.entry_part*, %bb_142e0], [..., %bb_142c5]`）→ 无条件跳入 `bb_142f9`。
3. **后置守卫分支**：`bb_142f9` 在任何内存写之前再次执行 `load i64, ptr %notdec_stack.native.ptr7` → `icmp eq ..., 0` → `br i1 %18, label %bb_1430d, label %bb_14306`；唯一消费 `R14` 的 `store i64 %R14..., ptr ...` 位于 `bb_14306`（`*ptr7 != 0` 分支），`bb_1430d` 不使用 `R14`。
4. **为何未被现有局部化简消除**：
   - `%notdec_stack.native` 因 `ptr17`/`ptr18` 逃逸给 `mbrtowc` 而无法整体转发；
   - `NativeLocalRegisterSSA.cpp:406-430` 的 `runLocalSimplification` 只跑 `InstCombine + BDCE + InstCombine + SimplifyCFG`（即使单独在 `opt -passes='default<O2>'` 下，因跨越 `bb_14266/bb_1449e -> bb_142e0 -> bb_142ed -> bb_142f9` 三跳且涉及未转发的栈槽 `load`，LLVM `JumpThreading` 也未能线程化该不可行路径）。
   - 结果导致 `notdec.reg.entry.i64(@R14, 0)` 存活进入 `NativeRegisterDemandAnalysis`，因 `R14` 属 preserved callee-saved 不建形参，最终在 `NativeRegisterInterfaceRewrite.cpp:2056` 落成 `%R14.entry.gap_read`。

## 4. 修复规划与工单规格（阶段 B）

### 4.1 方案：`NativeLocalRegisterSSA` 内增加针对 `notdec.reg.entry` PHI 的相关分支边线程化

在 `lib/passes/register/NativeLocalRegisterSSA.cpp` 的 `runLocalSimplification`（行 406–430）中：
1. 先执行既有 `InstCombine + BDCE + InstCombine + SimplifyCFG`；
2. 对每个非声明函数运行 `threadCorrelatedEntryPhiEdges(llvm::Function &)`：
   - **候选筛选**：寻找有 `>= 2` 个前驱的基本块 `MergeBB`（非入口块）及其前驱 `PredBB`（且 `PredBB -> MergeBB` 非重复边），要求 `MergeBB` 中至少有一条 `PHINode` 来自 `PredBB` 的入值可追溯到 `notdec.reg.entry.*`（穿透 `CastInst` / 常量 `BinaryOperator` / `ExtractValueInst` / `ExtractElementInst` / `SelectInst`，深度上限 8）。
   - **直链收集**：从 `B_0 = MergeBB` 沿无条件跳转 `br label %Next` 收集至多 4 个互异基本块 `B_0 -> ... -> B_k`（`k <= 3`），直到 `B_k` 以条件分支 `br i1 %cond, label %TrueBB, label %FalseBB`（`TrueBB != FalseBB`）结尾；要求 `PredBB`、`TrueBB`、`FalseBB` 均不在 `{B_0..B_k}` 内。
   - **副作用与克隆规模护栏**：
     - `{B_0..B_k}` 非 PHI 指令总数 `<= 32`；
     - 不含 `AllocaInst`、不含 `isVolatile()`/`isAtomic()` 指令；
     - 不含 `CallBase`，除非是 `llvm::IntrinsicInst` 且 `doesNotAccessMemory()`（例如 `llvm.ctpop`，绝不克隆任何真实调用或 `notdec.reg.*` 边界 intrinsic）；
     - **SSA 逃逸/支配护栏**：`{B_0..B_k}` 中每条指令（含 PHI）的全部 use 必须位于 `{B_0..B_k}` 内，或是 `TrueBB`/`FalseBB` 中 `PHINode` 来自 `B_k` 的入边（保证克隆后 SSA 支配关系严格成立，无需复杂修复）。
   - **Sound 谓词证明**：
     - 支持 `ICmpInst` 与常量整数比较（含交换操作数规整）及直接 `i1` 条件；
     - **情况 A（内存 `LoadInst`）**：若 `%cond` 的左操作数为 `{B_0..B_k}` 中某块 `B_j` 内的非 volatile/非 atomic `LoadInst`（指针 `PtrK = stripPointerCasts()` 定义在 `{B_0..B_k}` 之外），要求 `B_0..B_{j-1}` 全部指令及 `B_j` 中位于 `LoadK` 之前的全部指令均无 `mayWriteToMemory()`；再以有界回溯（深度 `<= 2`，前驱数 `1..8`，拒绝自环/环）检查 `PredBB` 末尾是否必然满足 `Load(PtrK, TyK) <Pred> C` 为常真/常假：
       - 若块 `BB` 以条件分支指向 `TargetSucc`，且条件是同块内对同一 `PtrK`/`TyK` 的非 volatile/非 atomic `LoadInst` 与常量比较，且 `BB` 中该 `LoadInst` 之后无 `mayWriteToMemory()`，则用 `llvm::ConstantRange::makeExactICmpRegion` 精确判定蕴含关系；
       - 否则若 `BB` 全块无 `mayWriteToMemory()` 且非入口块，要求其**全部前驱**均推出相同的常真/常假结果。
     - **情况 B（SSA 值）**：沿 `PredBB -> B_0 -> ... -> B_k` 将左操作数反向穿过 PHI 还原到 `PredBB` 末尾的 SSA 值（若仍定义在 `{B_0..B_k}` 内则放弃），常量直接求值，否则用同样的有界全前驱 `ConstantRange::makeExactICmpRegion` 判定。
   - **精准收益护栏**：设证明结果为 `TakenBB` / `UntakenBB`，要求 `MergeBB` 中至少有一条来自 `PredBB` 的 entry-derived PHI 沿 `B_0..B_k` 传递后**在 `{B_0..B_k}` 非 PHI 指令与 `TakenBB` 的 PHI 中均未被使用**（即在克隆路径上彻底变死，只在 `UntakenBB` 被消费），才执行克隆。
   - **线程化变换**：克隆 `B_0..B_k` 为 `C_0..C_k`（折叠各块 PHI 为沿 `PredBB -> B_0 -> ... -> B_k` 的入值，将 `C_k` 终结指令替换为 `br label %TakenBB`），为 `TakenBB` 的 PHI 补充来自 `C_k` 的映射入值，将 `PredBB` 指向 `B_0` 的边改为指向 `C_0` 并调用 `B_0->removePredecessor(PredBB, /*KeepOneInputPHIs=*/true)`。单函数上限 32 次。
3. 若某函数发生了线程化，再对其运行一遍 `InstCombine + BDCE + InstCombine + SimplifyCFG` 清理死掉的 `notdec.reg.entry` 与冗余块。

### 4.2 允许修改的文件白名单

- `lib/passes/register/NativeLocalRegisterSSA.cpp`（行 1–60 头文件与行 406–435 `runLocalSimplification` 附近）
- `tests/native_register_localssa_test.cpp`（行 1720–1749 末尾新增正/负例单测）

### 4.3 单元测试规格（`tests/native_register_localssa_test.cpp`）

1. **正例 1（同 `quote_name_buf` 栈槽两级前驱相关分支）**：两前驱 `bb_p1`/`bb_p2` 均 `load ptr7; icmp eq 0; br bb_mid`，经无写 `bb_mid -> bb_merge`（合并 `R14` 入口值与定义值）→ `bb_guard`（再 `load ptr7; icmp eq 0; br bb_skip, bb_use`；`bb_use` 将 `R14` 存入全局内存，`bb_skip` 不用 `R14`）。验证 `NativeLocalRegisterSSA` 后 `notdec.reg.entry.*(@R14)` 被彻底消除，且 IR 通过 `verifyFunction`。
2. **正例 2（SSA 值相关分支）**：`R8` 入口值直接作为条件（不经栈槽），验证同样能消除不可达入口 PHI 边与 `notdec.reg.entry.*(@R14)`。
3. **负例 1（中间存在可能写内存指令）**：在 `bb_mid` 插入对未知指针的 `store` 或外部调用，验证不得线程化，`notdec.reg.entry.*(@R14)` 必须保留（soundness 护栏）。
4. **负例 2（前驱条件不一致）**：`bb_mid` 的一个前驱检查 `*ptr7 == 0`，另一前驱无条件跳转（不保证 `*ptr7 == 0`），验证不得线程化，`notdec.reg.entry.*(@R14)` 必须保留。

## 5. 实施记录、二次审计与验收结果（阶段 C）

### 5.1 改动摘要

- `lib/passes/register/NativeLocalRegisterSSA.cpp`：
  - 新增 `threadCorrelatedEntryPhiEdges(llvm::Function &)` 及配套 helper，集成于 `runLocalSimplification`（先跑既有 `InstCombine + BDCE + InstCombine + SimplifyCFG`，线程化后失效该函数分析并补跑一遍化简）；
  - 二次审计发现并经聚焦工单 `t2` 修复 3 处 soundness 边界：
    1. `correlatedProveLoadAtBlockEnd` 补充 `load->getParent() == block`，杜绝跨块 stale load 漏检中间块内存写；
    2. `correlatedImplication` 在 `ConstantRange` 运算前补充位宽一致守卫；
    3. 直链收集拒绝 `cursor->hasAddressTaken()`，`correlatedApplyThreading` 对同块 PHI 采用先收集 `phiUpdates` 再统一写入 `valueMap` 的并行折叠语义（`i == 0` 直接使用 `predBB` 原值不经 `mapValue`），防止循环头回边并行 PHI 串值。
- `tests/native_register_localssa_test.cpp`：新增 5 个单测（2 正例：栈槽两级前驱相关分支、SSA 值相关分支；3 负例：中间 store 阻断、前驱条件不一致阻断、跨块 stale load 夹中间 store 阻断，后者经临时撤回 Fix 1 灵敏度验证确认真实命中）。

### 5.2 验收结果

- **目标单测**：`./build/bin/native_register_localssa_test` 退出码 `0`（全部通过）。
- **代表性 Bench case 增量重跑（`000-instcombine-after.bc` + `--start-stage stack-frame-rewrite`）**：

| Case | 基线 reads | 修复后 reads | LLVM 22 `llvm-as` + `opt -passes=verify` | `R14.entry.gap_read` 数 |
|---|---:|---:|---|---:|
| `gcc13/O2/dir` | 1 (`store=1, R14=1`) | **0** | OK | 0 |
| `gcc13/O2/ls` | 1 (`store=1, R14=1`) | **0** | OK | 0 |
| `gcc13/O2/vdir` | 1 (`store=1, R14=1`) | **0** | OK | 0 |

- **真实 IR 语义抽检（`O2/dir` `FUN_14200`）**：
  - `bb_142e0`（`*ptr7 == 0`）跳转至 `bb_142f9.thread`，完成 `*ptr8 = ram_232c9 & (r13 ^ 1)` 后直接 `br label %bb_1430d`，跳过消费 `R14` 的 `bb_14306`；
  - `bb_142ed` 仅保留 `bb_14680`/`bb_144e4`/`bb_142c5` 三条定义了 `R14` 的前驱，`bb_14306` 的 `*width = r14` 语义完好，与 `ls.c` 中 `quote_name_buf` 源码逻辑一致。


