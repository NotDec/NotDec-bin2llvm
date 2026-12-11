# 20261211-16 `O3/[`、`O3/test`、`Os/numfmt` Agent 覆盖后残余单条 `RSI/RDI` 32-bit `entry.gap_read`

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave7-gcc13-all107-6fee5c4`（commit `6fee5c4`）
- **问题类别**：Agent 语义覆盖后已消除绝大部分寄存器读，但仍各残留最后 1 条参数寄存器（`RSI`/`RDI`）的 32-bit `notdec.partial_read.i64.i32` `entry.gap_read`（`range_entry=1, store=1`）
- **受影响范围**：3 个 case（`O3/[`、`O3/test`、`Os/numfmt`），基线 17/17/23 读 → Agent 后各剩 1 读（共 3 条残余读）
- **Agent 工作流现状**：3 个 case 均已运行 Agent 语义覆盖工作流且显著改善，但均卡在最后 1 条未能归零：
  - `gcc13/O3/[`：`17 -> 1`（`improved=True`, `verify_ok=True`, `wall_sec=315.917`），见 `cases/gcc13/O3/[/agent/status.json`
  - `gcc13/O3/test`：`17 -> 1`（`improved=True`, `verify_ok=True`, `wall_sec=373.769`），见 `cases/gcc13/O3/test/agent/status.json`
  - `gcc13/Os/numfmt`：`23 -> 1`（`improved=True`, `verify_ok=True`, `wall_sec=533.411`），见 `cases/gcc13/Os/numfmt/agent/status.json`
- **建议分支名**：`fix/arg-partial-entry-gap-test-numfmt`

## 1. 问题现象与关键指标

- 受影响 case 的 `agent/audit.txt` 摘要与残留读位置：
  - `gcc13/O3/[`：
    - `reads=1 entry=0 range_entry=1 post_call=0 placeholders=0 unobserved=0`
    - `sinks: store=1` | `units: RSI=1`
    - `FUN_a050`: `%RSI.entry.gap_read = call i32 @notdec.partial_read.i64.i32(ptr nonnull @RSI, i64 0)`
    - `semantic override hints`: `variadic_callsite caller=FUN_a050 block=bb_a499 callee=FUN_89d0 occurrence=0 reads=1 func_occurrence=1 causal=store_before_call`
  - `gcc13/O3/test`：
    - `reads=1 entry=0 range_entry=1 post_call=0 placeholders=0 unobserved=0`
    - `sinks: store=1` | `units: RSI=1`
    - `FUN_91b0`: `%RSI.entry.gap_read = call i32 @notdec.partial_read.i64.i32(ptr nonnull @RSI, i64 0)`
  - `gcc13/Os/numfmt`：
    - `reads=1 entry=0 range_entry=1 post_call=0 placeholders=0 unobserved=0`
    - `sinks: store=1` | `units: RDI=1`
    - `FUN_3889`: `%RDI.entry.gap_read = call i32 @notdec.partial_read.i64.i32(ptr nonnull @RDI, i64 32)`
    - `semantic override hints`: `variadic_callsite caller=FUN_6024 block=bb_693a callee=__fprintf_chk occurrence=0 reads=1 func_occurrence=7 causal=store_before_call`

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
RUN=/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave7-gcc13-all107-6fee5c4

# 1. 查看 Agent 产物审计与追踪
"$TOOL" "$RUN/cases/gcc13/O3/[/agent/out.ll" --register-read-audit --register-read-trace 'FUN_a050:%RSI.entry.gap_read'
"$TOOL" "$RUN/cases/gcc13/O3/test/agent/out.ll" --register-read-audit --register-read-trace 'FUN_91b0:%RSI.entry.gap_read'
"$TOOL" "$RUN/cases/gcc13/Os/numfmt/agent/out.ll" --register-read-audit --register-read-trace 'FUN_3889:%RDI.entry.gap_read'

# 2. 带既有 semantic-hints.json 增量重跑验证
# 参照 cases/gcc13/O3/[/agent/semantic-hints.json 与 cases/gcc13/Os/numfmt/agent/semantic-hints.json
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts O3 --cases '[' test \
  --run-id repro-o3-test-rsi --jobs 1 --start-stage stack-frame-rewrite
```

---

## 3. Reviewer 阶段 A 归属判定与根因分析

经直接检查 3 个 case 的 `agent/out.ll`、`agent/semantic-hints.json`、`agent/audit.txt`、`agent/dsh.jsonl`、阶段快照（`000-instcombine-after.bc` 与 `local-register-ssa-after.bc`）以及 `--register-read-audit --register-read-trace` 实测，确认本日志登记的 3 条残余 `entry.gap_read` **均属于静态分析算法缺陷（纯 bug 修复，不涉及 `Arch2.md` 分析阶段增减）**，Agent 语义覆盖已将真正的变参栈实参/伪形参消净，剩余 1 条无 sound 的语义 override 可解。具体对应两个独立根因：

### 3.1 根因 1：`gcc13/O3/[`（`FUN_a050`）与 `gcc13/O3/test`（`FUN_91b0`）——路径相关布尔 PHI 守卫下的条件未初始化寄存器

- **实测定位**：
  - `O3/[` 与 `O3/test` 同源（GNU coreutils `src/test.c`）；`--register-read-trace 'FUN_a050:%RSI.entry.gap_read'` 指向 `FUN_a050` 内的内存 `store`。
  - 在 `local-register-ssa-after.bc`（及最终 `agent/out.ll`）中，`FUN_a050` 的循环头 `bb_a0bb` 同步定义了一对配对 PHI：
    - `%19 = phi i1 [ false, %bb_a0b2 ], [ true, %bb_a080 ]`
    - `%RSI.range_summary_ssa64 = phi i32 [ %9, %bb_a0b2 ], [ %RSI.range_summary_ssa66, %bb_a080 ]`
  - 仅来自 `%bb_a080` 的边（此时 `%19 == true`）携带入口的 `%RSI.entry.gap_read`（经 `%RSI.range_summary_ssa80 -> %RSI.range_summary_ssa66`）；而 `%RSI.range_summary_ssa64` 所有真实内存观察点（`bb_a0d4`、`bb_a335` 写全局 `inttoptr (i64 61896 to ptr)`）均被 `br i1 %19, label %skip, label %store_bb` 严格守卫，**仅当 `%19 == false`（即来自 `%bb_a0b2`，`RSI` 已由 `%9` 定义）时才执行**。
  - `%RSI.range_summary_ssa64` 的其余使用均为未逃逸 `notdec_stack.native` 的 spill/reload 死循环，无其他外部观察点。
  - 根因在 `lib/passes/register/NativeRegisterDemandAnalysis.cpp`（约 L1990–2027）：`initialize()` 对 `StoreInst` 等指令直接调用 `enqueue(store->getValueOperand(), ...)`，对 PHI 做路径不敏感传播，导致 `EntryDemanded`/`EntryObserved` 把不可达的 `%bb_a080` 入边拉活；即使 Agent 用 `pin: true` 去掉 `FUN_a050` 的 `RSI` 形参，Phase 3 `buildEntryValue`（`NativeRegisterInterfaceRewrite.cpp` L2092–2135）仍因 `EntryObserved(RSI)` 非零而物化 `%RSI.entry.gap_read`。

### 3.2 根因 2：`gcc13/Os/numfmt`（`FUN_3889` / `FUN_6024` `bb_693a -> bb_6959`）——`identifyFp80DoublePushPads` 仅限单基本块，漏识别跨块 `long double` 双 push 分配

- **实测定位**：
  - `--register-read-trace 'FUN_3889:%RDI.entry.gap_read'` 追踪为 `FUN_3889:%54 -> FUN_6024:%194 -> FUN_6024:<badref>`（即 `FUN_6024` `bb_693a` 处的 `store i64 %ret.RDI821, ptr %notdec_stack.native.ptr18`）。
  - 在 `000-instcombine-after.bc` 中，`FUN_6024` 在 `bb_693a` 执行 GCC `-Os` 为 `long double` 栈参分配 16 字节槽的 `push %rdi; push %rdi`（写入 `[SP-8]`、`[SP-16]`），随后仅因 `cmov` 式的格式串选择产生一个 1 指令菱形分支 `bb_693a -> {bb_6955, bb_6959}`（`bb_6955` 只写 `@RDX`，不改 `@RSP`、不访栈、无调用），在汇合块 `bb_6959` 立即执行 `store i80 %ST0, ptr %RSP`（覆写低 10 字节 `x86_fp80`）+ `call @__fprintf_chk` + `pop %r8; pop %r9`。
  - 根因在 `lib/passes/stack/NativeStackPadSlot.cpp` 的 `identifyFp80DoublePushPads()`（L3851–4080）：该函数已有完整的 `Fp80State::None -> ExpectLow -> ExpectFp` 状态机与 `validateForwardLayout(..., IsFp80Pair=true)` + `slotHasOnlyVerifiedReaders` 校验，但外层仅按单基本块循环，块尾停在 `ExpectFp` 时直接丢弃状态，导致跨过菱形块 `bb_693a -> bb_6955 -> bb_6959` 的 `push %rdi; push %rdi; ...; fstpt (%rsp)` 漏识别，高 6 字节 padding 残留 `%RDI` 写，反向把 `FUN_3889` 的 `RDI[32:64]` 拉进返回槽并产生 `%RDI.entry.gap_read`。

---

## 4. 修复规划与工单拆分

### 允许修改的文件白名单
1. `lib/passes/register/NativeRegisterDemandAnalysis.cpp`（约 L500–560 成员/DT 缓存、L1788–1815 `enqueue` 附近新增 `enqueueAtUser`、L1990–2030 `initialize()` 根指令调用点）
2. `lib/passes/stack/NativeStackPadSlot.cpp`（约 L3851–4085 `identifyFp80DoublePushPads()` 及其局部跨块前向辅助函数）
3. `tests/native_register_demand_test.cpp`（补充路径相关布尔 PHI 正/负例单测）
4. `tests/native_stack_pad_slot_test.cpp`（补充跨块 diamond `fp80` 双 push 正/负例单测）

### Soundness 护栏
1. **路径相关布尔 PHI 裁剪（`NativeRegisterDemandAnalysis.cpp`）**：
   - 仅当 `operand` 是块 `B` 中的 `PHINode *phi`（入边数 >= 2），且同块 `B` 存在 `i1` `PHINode *condPhi`、其入边块序列与 `phi` 完全一致（或所有入边块唯一并按块对应）时才尝试裁剪；
   - 仅当存在 `condBr = br i1 condPhi, label %T, label %F`（位于 `BrBB`）满足：`DT.isReachableFromEntry(BrBB)`、`user.getParent() != BrBB`、`Target != B`、且 `DT.dominates(BasicBlockEdge(BrBB, Target), user.getParent())` 时，才可判定 `user` 处 `condPhi == expected` 且与 `phi` 来自同一次动态进入 `B`；
   - 仅剪除 `condPhi` 对应入边值为 `ConstantInt` 且等于 `!expected` 的边；非常量入边一律保守保留；
   - 若无任何入边被剪除，退回普通 `enqueue(operand, bits)`。
2. **跨块 `fp80` 双 push 识别（`NativeStackPadSlot.cpp`）**：
   - 仅当块尾处于 `state == Fp80State::ExpectFp`、`pendingHigh != nullptr && pendingLow != nullptr`、`currentDelta && *currentDelta == d0 - 16` 时触发有界前向 CFG 检查（块预算 `MaxForwardBlocks = 8`）；
   - 要求**所有**从该块出发的可达路径（不允许回边成环、不允许在遇到 `fpStore` 前抵达无后继块 `ret`/`unreachable`、不允许超预算）在**不修改 `@RSP`、不调用非 helper 函数、不读写 `[d0-16, d0)`、不逃逸 SP** 的前提下，均抵达一条位于 `d0 - 16` 的非 volatile/non-atomic 10 字节 `i80`/`x86_fp80` `StoreInst`；
   - 收集所有路径上的 `fpStore` 后，逐条运行既有的 `validateForwardLayout(*fpStore, shifted, verified, options)`（累加 `verified`），并校验 `isAlreadyTaken`、volatile/atomic/SP push-load 护栏以及 `slotHasOnlyVerifiedReaders(*high, verified) && slotHasOnlyVerifiedReaders(*low, verified)`。

### 工单拆分
- **单工单 T1**：一次性在独立 worktree 中完成上述两处 C++ 修复与对应正/负例单测，增量编译并运行 `native_register_demand_test`、`native_register_interface_test`、`native_stack_pad_slot_test`，以及重链 `notdec-native-llvm` 后对 `O3/[`、`O3/test`、`Os/numfmt` 执行增量重跑 + `--register-read-audit` + LLVM 22 verify 验收。

---

## 5. 实现摘要与验收结果

### 5.1 改动摘要（T1 + Reviewer 审计纠偏 T2）
- `lib/passes/register/NativeRegisterDemandAnalysis.cpp`：新增 `enqueueAtUser()`，在 `initialize()` 的根指令（`StoreInst`、`ReturnInst`、`BranchInst`、`SwitchInst`、`CallBase` 实参）上对配对同块 `i1` 条件 PHI 守卫的 PHI 入边执行路径敏感剪枝（含 `succ0 != succ1`、`Target != B`、`userBB != brBlock`、`DT.isReachableFromEntry(brBlock)`、`BasicBlockEdge` 支配与入边块唯一性护栏）。
- `lib/passes/stack/NativeStackPadSlot.cpp`：扩展 `identifyFp80DoublePushPads()`，抽出同块/跨块共用的 `tryAcceptFp80()`，对块尾停留在 `ExpectFp` 且 `currentDelta == d0 - 16` 的双 push 执行有界（`MaxForwardBlocks = 8`）跨块前向全路径校验（继承前驱 `ValueDeltaMap` 防漏检跨块 SP 派生值），所有路径均在不改 SP/不访 `[d0-16, d0)`/不调用非 helper 的前提下抵达 10B `i80`/`x86_fp80` 覆写且通过 `validateForwardLayout` 与 `slotHasOnlyVerifiedReaders` 时识别消除。
- `tests/native_register_demand_test.cpp` 与 `tests/native_stack_pad_slot_test.cpp`：各补充 2 个正/负例单测。

### 5.2 单测与复现基准验收（Reviewer 独立复跑）
- 单元测试（全部退出码 0）：
  - `native_register_demand_test`：PASS（含新增配对布尔 PHI 正/负例）
  - `native_register_interface_test`：PASS
  - `native_stack_pad_slot_test`：PASS（含新增跨块菱形 `fp80` 双 push 正/负例）
- 3 个目标 case 增量重跑（`000-instcombine-after.bc` + `--start-stage stack-frame-rewrite` + 既有 `agent/semantic-hints.json`）：

| Case | 修复前（Agent 后） | 修复后 | LLVM 22 `llvm-as` + `opt -passes=verify` |
|---|---|---|---|
| `gcc13/O3/[` | `reads=1` (`range_entry=1, store=1, RSI=1`) | **`reads=0`** (`entry=0, range_entry=0, post_call=0, unobserved=0`) | PASS |
| `gcc13/O3/test` | `reads=1` (`range_entry=1, store=1, RSI=1`) | **`reads=0`** (`entry=0, range_entry=0, post_call=0, unobserved=0`) | PASS |
| `gcc13/Os/numfmt` | `reads=1` (`range_entry=1, store=1, RDI=1`) | **`reads=0`** (`entry=0, range_entry=0, post_call=0, unobserved=0`) | PASS |

- 真实 IR 语义抽检：
  - `O3/[` (`FUN_a050`) 与 `O3/test` (`FUN_91b0`)：保留了 `br i1 %19` 守卫与 `bb_a0d4` / `bb_9234` 对全局变量的 `store`，无 `%RSI.entry.gap_read`，签名为 `define internal i8 @FUN_a050()`；
  - `Os/numfmt` (`FUN_3889` / `FUN_6024`)：`bb_693a` 处 `-Os` 哑元双 `push %rdi` 已消除，保留 `store x86_fp80` 与 `__fprintf_chk` 调用；`FUN_3889` 签名恢复为干净的 `define internal x86_fp80 @FUN_3889(i32 %RDI.arg, i80 %"stack+8.arg")`，无冗余 `{ i64, x86_fp80 }` 返回与 `%RDI.entry.gap_read`。
