# 20261211-17 `Os/ln` 与 `Os/cp` 高 16-bit（`offset=16`）`RCX/RDX` `clobber_read` 残留

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave7-gcc13-all107-6fee5c4`（commit `6fee5c4`；其中 `Os/ln` 的 `FS_OFFSET` 残留已在 `bbad555` / `20261211-11` 修复）
- **问题类别**：`-Os` 下 caller-saved 寄存器（`RCX`/`RDX`）的 16-bit 偏置读 `notdec.partial_read.i64.i16(ptr nonnull @REG, i64 16)` `clobber_read`（`range_entry=1, store=1`）
- **受影响范围**：2 个 case（`Os/ln`、`Os/cp`），各剩 1 条同形态 `i16` `offset=16` `clobber_read`（共 2 条残留读）
- **Agent 工作流现状**：2 个 case 均已运行 Agent 语义覆盖工作流，该类 `i16` `clobber_read` 均未消除：
  - `gcc13/Os/ln`：`25 -> 2`（`improved=True`, `verify_ok=True`, `wall_sec=656.707`，其中 `FS_OFFSET=1` 已于 `bbad555` 修复，现仅剩 `RCX=1`），见 `cases/gcc13/Os/ln/agent/status.json`
  - `gcc13/Os/cp`：`1 -> 1`（`improved=False`, `verify_ok=True`, `wall_sec=551.625`），见 `cases/gcc13/Os/cp/agent/status.json`
- **建议分支名**：`fix/os-ln-cp-i16-clobber-read`

## 1. 问题现象与关键指标

- 受影响 case 的 `agent/audit.txt` 摘要与残留读位置：
  - `gcc13/Os/ln`：
    - `agent/audit.txt`: `reads=2 entry=1 range_entry=1`（`FS_OFFSET=1` 已修），剩余 `sinks: store=1 | units: RCX=1`
    - `FUN_6acd`: `%RCX.clobber_read = call i16 @notdec.partial_read.i64.i16(ptr nonnull @RCX, i64 16)`
    - `semantic override hints`: `variadic_callsite caller=FUN_6acd block=bb_793e callee=fpathconf occurrence=0 reads=1`
  - `gcc13/Os/cp`：
    - `agent/audit.txt`: `reads=1 entry=0 range_entry=1 post_call=0 placeholders=0 unobserved=0`
    - `sinks: store=1` | `units: RDX=1`
    - `FUN_b470`: `%RDX.clobber_read = call i16 @notdec.partial_read.i64.i16(ptr nonnull @RDX, i64 16)`
    - `semantic override hints`: `variadic_callsite caller=FUN_b470 block=bb_b908 callee=fpathconf occurrence=0 reads=1`

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
RUN=/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave7-gcc13-all107-6fee5c4

# 1. 查看 Agent 产物审计与追踪
"$TOOL" "$RUN/cases/gcc13/Os/ln/agent/out.ll" --register-read-audit --register-read-trace 'FUN_6acd:%RCX.clobber_read'
"$TOOL" "$RUN/cases/gcc13/Os/cp/agent/out.ll" --register-read-audit --register-read-trace 'FUN_b470:%RDX.clobber_read'

# 2. 复现单 case 增量 lifting（从缓存快照快速重跑）
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts Os --cases cp ln \
  --run-id repro-os-ln-cp-i16-clobber --jobs 1 --start-stage stack-frame-rewrite
```
