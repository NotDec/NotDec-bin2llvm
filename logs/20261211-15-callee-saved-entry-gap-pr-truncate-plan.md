# 20261211-15 `O2/pr`、`O3/truncate`、`Os/truncate` Callee-Saved 入口 `entry.gap_read` 残留

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave7-gcc13-all107-6fee5c4`（commit `6fee5c4`）
- **问题类别**：callee-saved 寄存器（`R13`/`RBX`/`R12`）在函数内路径汇合处残留单条 `entry.gap_read`
- **受影响范围**：3 个 case（`O2/pr`、`O3/truncate`、`Os/truncate`），共 3 条残留寄存器读
- **Agent 工作流现状**：3 个 case 均已运行 Agent 语义覆盖工作流，均为零收益：
  - `gcc13/O2/pr`：`1 -> 1`（`improved=False`, `verify_ok=True`, `wall_sec=363.007`），见 `cases/gcc13/O2/pr/agent/status.json`
  - `gcc13/O3/truncate`：`1 -> 1`（`improved=False`, `verify_ok=True`, `wall_sec=261.761`），见 `cases/gcc13/O3/truncate/agent/status.json`
  - `gcc13/Os/truncate`：`1 -> 1`（`improved=False`, `verify_ok=True`, `wall_sec=366.622`），见 `cases/gcc13/Os/truncate/agent/status.json`
- **建议分支名**：`fix/callee-saved-entry-gap-pr-truncate`

## 1. 问题现象与关键指标

- 受影响 case 的 `audit.txt` 摘要与残留读位置：
  - `gcc13/O2/pr`：
    - `reads=1 entry=0 range_entry=1 post_call=0 placeholders=0 unobserved=0`
    - `sinks: control=1` | `units: R13=1`
    - `FUN_8930`: `%R13.entry.gap_read = call i32 @notdec.partial_read.i64.i32(ptr nonnull @R13, i64 0)`
  - `gcc13/O3/truncate`：
    - `reads=1 entry=1 range_entry=0 post_call=0 placeholders=0 unobserved=0`
    - `sinks: store=1` | `units: RBX=1`
    - `main`: `%RBX.entry.gap_read = load i64, ptr @RBX`
  - `gcc13/Os/truncate`：
    - `reads=1 entry=1 range_entry=0 post_call=0 placeholders=0 unobserved=0`
    - `sinks: control=1 external=1 intrinsic=1` | `units: R12=1`
    - `main`: `%R12.entry.gap_read = load i64, ptr @R12`

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
RUN=/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave7-gcc13-all107-6fee5c4

# 1. 查看终结 sink / unit 审计与追踪
"$TOOL" "$RUN/cases/gcc13/O2/pr/out.ll" --register-read-audit --register-read-trace 'FUN_8930:%R13.entry.gap_read'
"$TOOL" "$RUN/cases/gcc13/O3/truncate/out.ll" --register-read-audit --register-read-trace 'main:%RBX.entry.gap_read'
"$TOOL" "$RUN/cases/gcc13/Os/truncate/out.ll" --register-read-audit --register-read-trace 'main:%R12.entry.gap_read'

# 2. 复现增量 lifting（从缓存快照快速重跑）
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts O2 --cases pr \
  --run-id repro-pr-o2 --jobs 1 --start-stage local-register-ssa
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts O3,Os --cases truncate \
  --run-id repro-truncate --jobs 1 --start-stage local-register-ssa
```

---

## 3. Reviewer 阶段 A 归属判定与根因分析

### 3.1 现状复现（当前 `main` = `cd0db44`）与 Agent 零收益复盘

- 在当前 `main`（`cd0db44`，已含 `enqueueAtUser()` 的 `i1` 配对 PHI 剪枝）上，使用 `001-stack-frame-rewrite-after.bc` + `--start-stage local-register-ssa` 实测复现，3 个 case 仍各残留 1 条 `entry.gap_read`：
  - `gcc13/O2/pr`：`reads=1 (entry=0, range_entry=1, post_call=0, unobserved=0)`，`sinks: control=1`，`units: R13=1`（`FUN_8930:%R13.entry.gap_read`）
  - `gcc13/O3/truncate`：`reads=1 (entry=1, range_entry=0, post_call=0, unobserved=0)`，`sinks: store=1`，`units: RBX=1`（`main:%RBX.entry.gap_read`）
  - `gcc13/Os/truncate`：`reads=1 (entry=1, range_entry=0, post_call=0, unobserved=0)`，`sinks: control=1 external=1 intrinsic=1`，`units: R12=1`（`main:%R12.entry.gap_read`）
- **Agent 零收益复盘**：此前 3 个 case 运行 Agent 工作流均为 `1 -> 1`（耗时 363s / 262s / 367s），其 `agent/semantic-hints.json` 仅补充了 `__uflow` / `__isoc23_strtoimax` 等外部函数原型。对照 `002-local-register-ssa-after.bc` 与最终 `out.ll` 确认，这 3 条残余读并非外部函数签名或变参栈实参缺失，而是 C 源码中典型的“条件初始化局部变量 + 同源状态/判别变量守卫” idiom 经寄存器分配落到 callee-saved 寄存器（`R13`/`RBX`/`R12`）后的路径不敏感伪依赖，语义 override 无法解决。
- **归属判定**：**静态分析算法修复（纯 Bug 修复，不涉及 `Arch2.md` 分析阶段增减）**。

### 3.2 统一根因定位（`lib/passes/register/NativeRegisterDemandAnalysis.cpp`）

经检查 3 个 case 的 `002-local-register-ssa-after.bc`，3 条残余读的 `%REG.entry` 均只通过一处配对 PHI 汇合点流向观察点，但 `cd0db44` 在 `NativeRegisterDemandAnalysis.cpp` 新增的 `enqueueAtUser()`（L1816–1926）存在 4 处局限，导致 3 个 case 均未命中剪枝：

1. **`O3/truncate`（`main` 的 `RBX`）与 `Os/truncate`（`main` 的 `R12`）**——GNU coreutils `src/truncate.c` 中 `getopt_long` 循环的条件初始化 idiom（`bool got_size = false; off_t size;`）：
   - 在 `O3/truncate` 循环头 `bb_26f2`：
     - `%R12.range_summary_ssa = phi i8 [ 0, %bb_2692 ], [ self, %bb_2982 ], [ self, %bb_2976 ], [ self, %bb_2960 ], [ 1, %bb_2a00 ]`（`got_size`）
     - `%RBX.range_summary_ssa4079 = phi i64 [ %RBX.entry, %bb_2692 ], [ self, %bb_2982 ], [ self, %bb_2976 ], [ self, %bb_2960 ], [ %RBX.range_summary_ssa3704, %bb_2a00 ]`（`size`）
   - 在 `bb_2c72` 的下游汇合 PHI `%RBX.range_summary_ssa4077 = phi i64 [ %RBX.range_summary_ssa4079, %bb_2c66 ], [ %RBX.range_summary_ssa4079, %bb_2e2a ], [ %RSI..., %bb_2c6b ]` 中：
     - 入边 `%bb_2c66 -> %bb_2c72` 为 `bb_2c66: %101 = icmp eq i8 %R12.range_summary_ssa, 0; br i1 %101, %bb_2c6b, %bb_2c72` 的 **false 出边**（`got_size != 0`）；
     - 入边 `%bb_2e2a -> %bb_2c72` 被 `bb_2e21: %128 = icmp eq i8 %R12.range_summary_ssa, 0; br i1 %128, %bb_365c, %bb_2e2a` 的 **false 出边**支配（`got_size != 0`）。
   - `Os/truncate` 结构完全对称：循环头 `bb_272b` 的 `i8` 标志 PHI `%RBX.range_summary_ssa1824` 与拆成 `off0`/`off05248`/`off8`/`off32` 的 `%R12.range_summary_ssa3174.*` 配对；下游 `bb_2d87` 的汇合 PHI 两条引用 `%R12.range_summary_ssa3174.*` 的入边分别被 `bb_2d7c -> bb_2d87`（`%92 = icmp eq i8 %RBX..., 0` 的 false 边）和 `bb_2c3a -> bb_2d27`（`%84 = icmp eq i8 %RBX..., 0` 的 false 边）守卫。
   - 未命中原因：
     1. `transferInstruction()`（L5050–5220）中 `PHI` 入边和普通指令操作数仍直接调 `enqueue()`，未走路径敏感剪枝；
     2. 守卫条件是 `icmp eq/ne i8 %flagPhi, 0`（而非直接 `i1` PHI）；
     3. 下游使用者本身是 `PHINode`，守卫成立在入边 `predBB -> phiBB`（直接匹配 `predBB` 终结符分支，或支配 `predBB` 的分支出边）；
     4. 循环头存在**同步自环边**（`phi[i] == phi && guardPhi[i] == guardPhi`）：若剪掉 `%bb_2692` 后仍将自环的 `phi` 重新入队，`processValue(phi)` 会把被剪掉的入口边重新拉活。

2. **`O2/pr`（`FUN_8930` 的 `R13[0:32]`）**——GNU coreutils `src/pr.c` 中 `if (c != '\n') chars = char_to_clump(c); ... if (c != '\n') use(chars);`：
   - 在 `bb_898c`：
     - `%R15.range_summary_ssa692`（`i8`, offset 0）与 `%R15.range_summary_ssa703`（`i24`, offset 8）共同承载 32 位字符 `c`；
     - `%R13.range_summary_ssa733 = phi i32 [ %R13.entry_part, %bb_8976 ], [ %R13.entry_part, %bb_8b64 ], [ %RAX..., %bb_8980 ], [ %R13.entry_part, %bb_8cdd ], [ %R13.entry_part, %bb_8d41 ]`。
   - `%R13.range_summary_ssa733` 的全部使用（`zext` 与 `icmp eq`）均位于 `bb_8a9c`，而 `bb_8a9c` 被 `bb_8a8b` 的 `br i1 %30, %bb_8b88, %bb_8a9c`（`%30 = icmp eq i32 (or disjoint (shl (zext %R15_hi), 8), (zext %R15_lo)), 10`）的 **false 出边**支配（即 `R15[0:32] != 10`）。
   - 4 条携带 `%R13.entry_part` 的入边上，`R15[0:32]` 均可局部证明恒等于 `10`：
     - `%bb_8cdd`、`%bb_8d41`：入边值为常量 `(10, 0)`；
     - `%bb_8976`：`R15_hi = 0`，`R15_lo = %unique_dc80_1`，而 `bb_8976` 终结符为 `%2 = icmp eq i8 %unique_dc80_1, 10; br i1 %2, %bb_898c, %bb_8980`（true 边进 `bb_898c`）；
     - `%bb_8b64`：`R15_lo = %RAX.call_out771`, `R15_hi = %RAX.call_out773`，而 `bb_8b64` 终结符为 `%54 = icmp eq i32 (or disjoint (shl (zext %RAX.call_out773), 8), (zext %RAX.call_out771)), 10; br i1 %54, %bb_898c, %bb_8b71`（true 边进 `bb_898c`）。
   - 唯一保留的入边 `%bb_8980` 已由 `FUN_3be0` 返回值定义 `R13[0:32]`，故 `%R13.entry_part` 永远不会被观察到。

---

## 4. 修复规划与工单拆分

### 允许修改的文件白名单
1. `lib/passes/register/NativeRegisterDemandAnalysis.cpp`（L1810–1930 `enqueueAtUser` / 泛化守卫剪枝辅助函数，以及 L5050–5225 `transferInstruction` 调用点）
2. `tests/native_register_demand_test.cpp`（补充 `icmp` + 同步自环循环头 PHI、下游 PHI 入边守卫、位拼装多 PHI + 前驱终结符推导、以及非同步自环 / 非常量 / 反向条件等负例单测）

### 泛化设计与 Soundness 护栏
1. **统一守卫谓词（`PhiGuardPredicate`）**：
   - 支持直接 `i1` PHI（视为单 piece `{condPhi, 0, 1}`、`C = expected ? 1 : 0`、`isEq = true`）以及 `icmp eq/ne <expr>, C`（常量在任一侧，`isEq = (pred == EQ) == expected`）。
   - `<expr>` 经 `decomposeBitAssembly()` 拆解为无重叠位段列表 `{(Value*, bitOffset, bitWidth)}`（仅接受 `zext`、无截断的 `shl(..., const)`、`or` 及 0 常量，验证各段 `[off, off+w) ⊆ [0, W)` 两两不交；所有叶子必须都是目标 PHI 所在块 `B` 的 `PHINode`，且各 `guardPhi` 与 `phi` 入边块一一对应或入边块唯一可按块查找）。
2. **沿支配树查找守卫出边（`enqueueAtUseSite(BasicBlock *useBB, BasicBlock *phiEdgeSuccBB, Value *operand, const APInt &bits)`）**：
   - 若 `operand` 非 `PHINode`，或 `phi->getNumIncomingValues() < 2`，或 `Demand[phi]` 已完全覆盖 `bits`，直接 `enqueue(operand, bits)`；
   - 若来自 `PHINode` 的入边 `predBB -> phiUserBB`：先检查 `predBB` 自身终结符是否为条件分支 `condBr` 且 `condBr->getSuccessor(0) != condBr->getSuccessor(1)`、`phiUserBB != B`、`DT.dominates(B, predBB)`（直接匹配边 `predBB -> phiUserBB`），再从 `predBB` 沿 `DT` 向上走到 `B`；
   - 若来自普通指令 `user`（位于 `userBB`）：从 `userBB` 沿 `DT` 向上走到 `B`；
   - 对沿途每个支配树节点 `curr`（`curr != B`）及其 `idom = brBB`，若 `brBB` 终结符为条件分支 `condBr`（`succ0 != succ1`、`DT.isReachableFromEntry(brBB)`）且 `DT.dominates(BasicBlockEdge(brBB, curr), checkBB)`，则尝试用该边推导的 `PhiGuardPredicate` 对 `phi` 剪枝。
3. **入边矛盾判定与同步自环归纳跳过**：
   - **同步自环**：仅当 `phi->getIncomingValue(i) == phi` **且**守卫中每一个 `piece.phi` 满足 `incoming(piece.phi, i) == piece.phi` 时标记为同步自环；若仅 `phi` 自环而任一 `guardPhi` 非自环（或反之），不得跳过，必须保守保留；
   - **入边常量求值**：
     - 方式 A（逐 piece 求值）：若 `incomingVal` 为 `ConstantInt` 直接取值；否则若 `predBB` 终结符为条件分支（`succ0 != succ1`）且其 `icmp eq/ne` 在 `predBB -> B` 边上蕴含 `incomingVal == K`，或为 `SwitchInst` 且 `B` 非 default 且仅被唯一 `case K` 命中，则取值 `K`；所有 piece 均已知时按位拼装成 `val` 并校验是否与 `(C, isEq)` 矛盾；
     - 方式 B（整式位拼装匹配）：若 `predBB` 终结符为条件分支（`succ0 != succ1`）且在 `predBB -> B` 边上蕴含 `predExpr == pC`（或 `predExpr != pC`），将 `predExpr` 用同一 `decomposeBitAssembly` 拆解并与当前边各 piece 的非零 `incomingVal` 排序比对，完全一致时校验 `(pC, predIsEq)` 与 `(C, isEq)` 是否矛盾；
   - **回退与防污染**：仅当至少剪除 1 条非自环入边时才生效——此时跳过同步自环边，仅对剩余 `kept` 入边调用 `enqueue(incoming, bits)` 并直接返回（绝不把 `phi` 本身入队）；若无任何非自环入边被剪除，退回 `enqueue(operand, bits)`。
4. **`transferInstruction` 接线**：
   - `enqueueOperand` 改调 `enqueueAtUser(inst, inst.getOperand(index), operandBits)`；
   - `case llvm::Instruction::PHI:` 对每条入边 `i` 调用 `enqueueAtPhiEdge(phi, i, bits)`；
   - `default:` 对每个操作数调用 `enqueueAtUser(inst, operand, fullMaskFor(operand))`。

### 工单拆分
- **单工单 T1**：在独立 worktree（`NotDec-bin2llvm5`，分支 `fix/callee-saved-entry-gap-pr-truncate`）中完成 `NativeRegisterDemandAnalysis.cpp` 的泛化剪枝实现与 `tests/native_register_demand_test.cpp` 正/负例单测，编译并验证 `native_register_demand_test`、`native_register_interface_test`，以及重链 `notdec-native-llvm` 后对 `O2/pr`、`O3/truncate`、`Os/truncate` 执行增量重跑 + `--register-read-audit` + LLVM 22 `llvm-as`/`opt -passes=verify` 验收。

---

## 5. 实现摘要与验收结果

### 5.1 改动摘要（T1）
- `lib/passes/register/NativeRegisterDemandAnalysis.cpp`：
  - 新增 `decomposeBitAssembly()`（支持 `zext`、无截断常量 `shl`、`or`、零常量，校验位段非空、`<=4` 且两两不交）、`extractPhiGuard()`（统一支持直接 `i1` PHI 与 `icmp eq/ne` 单/多 PHI 位拼装守卫）、`provenConstantOnPhiEdge()`（前驱 `icmp eq/ne` 或唯一 case `switch` 常量推导）、`tryPrunePhiWithGuard()`（方式 A 逐 piece 常量求值 + 方式 B 整式位拼装匹配 + 同步自环归纳跳过）及 `enqueueAtUseSite()` / `enqueueAtPhiEdge()`（支持 PHI 入边直接分支匹配与沿支配树向上 32 层守卫查找）；
  - 在 `transferInstruction()` 中将 `enqueueOperand`、`PHI` 入边与 `default` 分支分别接入 `enqueueAtUser()` / `enqueueAtPhiEdge()`。
- `tests/native_register_demand_test.cpp`：补充 5 个正/负例单测（`testPhiGuardIcmpSyncLoopPrunesEntryRsi`、`testPhiGuardBitAssemblyPrPrunesEntryRsi`、`testPhiGuardNonSyncSelfLoopKeepsEntryRsi`、`testPhiGuardSwitchTwoCasesKeepsEntryRsi`、`testPhiGuardOppositeDirectionKeepsEntryRsi`）。

### 5.2 单测与复现基准验收（Reviewer 独立复跑）
- 单元测试（全部退出码 0）：
  - `native_register_demand_test`：PASS（含新增 5 个正/负例）
  - `native_register_interface_test`：PASS
- 3 个目标 case 增量重跑（`001-stack-frame-rewrite-after.bc` + `--start-stage local-register-ssa`）：

| Case | 修复前（`cd0db44`） | 修复后 | LLVM 22 `llvm-as` + `opt -passes=verify` |
|---|---|---|---|
| `gcc13/O2/pr` | `reads=1` (`range_entry=1, control=1, R13=1`) | **`reads=0`** (`entry=0, range_entry=0, post_call=0, unobserved=0`) | PASS |
| `gcc13/O3/truncate` | `reads=1` (`entry=1, store=1, RBX=1`) | **`reads=0`** (`entry=0, range_entry=0, post_call=0, unobserved=0`) | PASS |
| `gcc13/Os/truncate` | `reads=1` (`entry=1, control=1 external=1 intrinsic=1, R12=1`) | **`reads=0`** (`entry=0, range_entry=0, post_call=0, unobserved=0`) | PASS |

- 真实 IR 语义抽检：
  - `O2/pr`（`FUN_8930`）：`bb_898c` 的 `%R13.range_summary_ssa106` 保留 `%bb_8980`（`FUN_3be0` 返回值）入边，4 条不可达入口边转为 `0`，`bb_8a8b -> bb_8a9c` 守卫与循环逻辑完整保留，`entry.gap_read` 为 0；
  - `O3/truncate`（`main`）：循环头 `bb_26f2` 的 `%RBX.range_summary_ssa2119` 保留 `%bb_2a00` 定义边与同步自环，`%bb_2692` 入口边转为 `0`，`bb_2c72` 汇合与 `store` 完整保留，`entry.gap_read` 为 0；
  - `Os/truncate`（`main`）：循环头 `bb_272b` 的 `%R12.range_summary_ssa1659.off{0,8,32}` 保留 `%bb_2b26` 定义边与同步自环，`%bb_26da` 入口边转为 `0`，`bb_2d87` 汇合与后续计算完整保留，`entry.gap_read` 为 0。
