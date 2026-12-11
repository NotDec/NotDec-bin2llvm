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
