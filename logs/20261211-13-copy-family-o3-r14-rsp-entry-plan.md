# 20261211-13 `O3/cp`、`O3/install`、`O3/mv`（`copy.c` 家族）`R14.entry.gap_read` 与 `RSP.entry` 残留

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave7-gcc13-all107-6fee5c4`（commit `6fee5c4`）
- **问题类别**：`copy.c` 家族在 `-O3` 下高度同构的双残留（每 case 各 1 条 `%R14.entry.gap_read` + 1 条 `%RSP.entry`）
- **受影响范围**：3 个 binary × `-O3`（`O3/cp`、`O3/install`、`O3/mv`），共 6 条残留寄存器读（均为 `entry=2`）
- **Agent 工作流现状**：3 个 case 均已运行 Agent 语义覆盖工作流，均为零收益：
  - `gcc13/O3/cp`：`2 -> 2`（`improved=False`, `verify_ok=True`, `wall_sec=541.764`），见 `cases/gcc13/O3/cp/agent/status.json`
  - `gcc13/O3/install`：`2 -> 2`（`improved=False`, `verify_ok=True`, `wall_sec=569.648`），见 `cases/gcc13/O3/install/agent/status.json`
  - `gcc13/O3/mv`：`2 -> 2`（`improved=False`, `verify_ok=True`, `wall_sec=380.838`），见 `cases/gcc13/O3/mv/agent/status.json`
- **建议分支名**：`fix/copy-family-o3-r14-rsp-entry`

## 1. 问题现象与关键指标

- 代表性 `audit.txt` 摘要（`gcc13/O3/cp` 基线与 Agent 后一致）：
  - `reads=2 entry=2 range_entry=0 post_call=0 placeholders=0 unobserved=0 (dead=0 cycle=0)`
  - `sinks: control=1 external=1 store=2`
  - `units: R14=1 RSP=1`
  - `agent/audit.txt` 提示：`variadic_callsite caller=FUN_ed10 block=bb_f1b7 callee=error occurrence=0 reads=1`
- 受影响 case 与残留读位置：
  - `gcc13/O3/cp`：
    - `FUN_18300`: `%R14.entry.gap_read = load i64, ptr @R14`
    - `FUN_ed10`: `%RSP.entry = load i64, ptr @RSP`
  - `gcc13/O3/install`：
    - `FUN_18ca0`: `%R14.entry.gap_read = load i64, ptr @R14`
    - `FUN_d3f0`: `%RSP.entry = load i64, ptr @RSP`
  - `gcc13/O3/mv`：
    - `FUN_17090`: `%R14.entry.gap_read = load i64, ptr @R14`
    - `FUN_cc10`: `%RSP.entry = load i64, ptr @RSP`

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
OUT=/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave7-gcc13-all107-6fee5c4/cases/gcc13/O3/cp/out.ll

# 1. 查看终结 sink / unit 审计
"$TOOL" "$OUT" --register-read-audit

# 2. 追踪代表性寄存器读
"$TOOL" "$OUT" --register-read-audit --register-read-trace 'FUN_18300:%R14.entry.gap_read'
"$TOOL" "$OUT" --register-read-audit --register-read-trace 'FUN_ed10:%RSP.entry'

# 3. 复现单 case 增量 lifting（从缓存快照快速重跑）
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts O3 --cases cp install mv \
  --run-id repro-copy-family-o3-r14-rsp-entry --jobs 1 --start-stage stack-frame-rewrite
```
