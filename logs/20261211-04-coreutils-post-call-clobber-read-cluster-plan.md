# 20261211-04 coreutils 调用后 caller-saved `clobber_read` 残留集群

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave5-gcc13-all107-4ddd750`（commit `4ddd750`）
- **问题类别**：外部/内部调用后 caller-saved 寄存器（`RCX`/`RDX`/`RSI`/`RDI`/`R8`/`R10`）产生大量子区间或全宽 `*.clobber_read`（及 2 处 `range_summary_ssa`）残留读，绝大多数流向 `store` sink，属于 lifter/寄存器分析真实 bug（占当前 coreutils 全部 296 条残留读的 86.1%）。
- **受影响范围**：25 个 case、共 255 条残留读（全部 428 case 中总计 296 条）。其中 `clobber_read[0]` 92 条、`clobber_read[32]` 89 条、`clobber_read[8]` 66 条、`clobber_read[full]` 5 条、`clobber_read[16]` 1 条、`range_summary_ssa[full]` 2 条。
- **建议分支名**：`fix/coreutils-post-call-clobber-read`

## 1. 问题现象与关键指标

- 代表性 `audit.txt` 摘要：
  - `gcc13/O2/[`（与 `O2/test`、`O2/stat` 同构）：`reads=30 entry=0 range_entry=30 post_call=0 placeholders=0 unobserved=0 | sinks: store=30 | units: RCX=30`
    - 典型读：`FUN_5790:%RCX.clobber_read`（`RCX[32:32]`、`RCX[8:24]`、`RCX[0:8]`），紧跟在 `%117 = call i64 @__errno_location()` 之后。
  - `gcc13/Os/od`：`reads=10 entry=0 range_entry=10 | sinks: store=10 | units: RDX=10`
    - 典型读：`FUN_9563:%RDX.clobber_read`（`RDX[32:32]`、`RDX[0:32]`），紧跟在 `@__snprintf_chk(...)` 之后。
  - `gcc13/Os/ln`：`reads=24 entry=1 range_entry=23 | sinks: store=24 control=4 | units: R10=4 RCX=1 RDX=19`
    - 典型读：`FUN_3863:%RDX.range_summary_ssa` 经跨函数链流向 `FUN_6acd` `store`。
  - `gcc13/Os/basenc`：`reads=4 entry=2 range_entry=2 | sinks: store=4 | units: RCX=4`
    - 典型读：`FUN_4bd8:%RCX.clobber_read` 紧跟在 `@dcgettext(...)` 和 `@FUN_4bb7()` 之后。
- 受影响 case 列表（25 个，按残留读数降序）：
  - `gcc13/O2/[` (30, RCX), `gcc13/O2/stat` (30, RCX), `gcc13/O2/test` (30, RCX)
  - `gcc13/Os/ln` (24, RDX/R10/RCX), `gcc13/Os/numfmt` (22 RSI + 1 RDI), `gcc13/O2/mkdir` (18: RCX=12, R8=6)
  - `gcc13/O3/[` (17: RCX=15, RSI=2), `gcc13/O3/test` (17: RCX=15, RSI=2), `gcc13/O3/stat` (15, RCX)
  - `gcc13/Os/od` (10, RDX), `gcc13/Os/pr` (10, RDX), `gcc13/O2/env` (6, RDX)
  - `gcc13/Os/basenc` (4, RCX), `gcc13/O2/basenc` (3, RDX), `gcc13/O3/basenc` (3, RDX), `gcc13/Os/du` (3, RSI)
  - `gcc13/O2/numfmt` (2, RDI), `gcc13/O3/numfmt` (2, RDI), `gcc13/Os/df` (2, RDI), `gcc13/Os/dir` (2, RDI), `gcc13/Os/ls` (2, RDI), `gcc13/Os/vdir` (2, RDI)

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
OUT=/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave5-gcc13-all107-4ddd750/cases/gcc13/O2/[/out.ll

# 1. 查看终结 sink / unit 审计
"$TOOL" "$OUT" --register-read-audit

# 2. 追踪代表性 clobber_read 寄存器读
"$TOOL" "$OUT" --register-read-audit --register-read-trace 'FUN_5790:%RCX.clobber_read'

# 3. 查看 Os/od 与 Os/ln 的同类读
"$TOOL" /sn640/NotDec-bin2llvm-Bench/runs/20261211-wave5-gcc13-all107-4ddd750/cases/gcc13/Os/od/out.ll \
  --register-read-audit --register-read-trace 'FUN_9563:%RDX.clobber_read'

# 4. 复现单 case 增量 lifting（从缓存快照快速重跑）
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts O2 --cases '[' \
  --run-id repro-clobber-read-bracket --jobs 1 --start-stage local-register-ssa
```
