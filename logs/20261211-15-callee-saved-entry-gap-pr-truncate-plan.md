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
