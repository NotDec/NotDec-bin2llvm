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
