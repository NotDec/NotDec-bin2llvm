# 20261211-05 coreutils callee-saved 寄存器 `entry.gap_read` 残留

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave5-gcc13-all107-4ddd750`（commit `4ddd750`）
- **问题类别**：函数入口处 callee-saved 寄存器（`RBX`/`R12`/`R13`/`R14`/`R15`）残留 `*.entry.gap_read`（共 30 条，主要流向 `store` sink，少数流向 `control`/`external`/`intrinsic`），属于寄存器需求分析 / 入口闭合 / 栈帧还原的真实 bug。
- **受影响范围**：13 个 case、共 30 条残留读（`entry.gap_read[full]` 28 条、`entry.gap_read[0]` 1 条、`entry.gap_read[32]` 1 条）。
- **建议分支名**：`fix/coreutils-callee-saved-entry-gap`

## 1. 问题现象与关键指标

- 代表性 `audit.txt` 摘要：
  - `gcc13/Os/cksum`（与 `Os/sum` 同构）：`reads=8 entry=8 range_entry=0 | sinks: store=8 | units: R12=2 R13=2 R14=2 RBX=2`
    - 典型读：`FUN_c576:%RBX.entry.gap_read` / `%R12.entry.gap_read` / `%R13.entry.gap_read` / `%R14.entry.gap_read` 均流向 `FUN_c576` `store`。
  - `gcc13/O3/cp`（与 `O3/install`、`O3/mv` 同构）：`reads=3 entry=3 | sinks: store=3 control=1 external=1 | units: R14=1 R15=1 RSP=1`
    - 典型读：`FUN_18300:%R14.entry.gap_read`、`%R15.entry.gap_read`。
  - `gcc13/Os/truncate`：`reads=1 entry=1 | sinks: control=1 external=1 intrinsic=1 | units: R12=1`
    - 典型读：`main:%R12.entry.gap_read` 流向 `ftruncate`、`llvm.sadd.with.overflow.i64` 与 `control`。
  - `gcc13/O2/pr`：`reads=1 entry=0 range_entry=1 | sinks: control=1 | units: R13=1`
    - 典型读：`FUN_8930:%R13.entry.gap_read`（`R13[0:32]`）流向 `control`。
- 受影响 case 列表（13 个）：
  - `gcc13/Os/cksum` (8: RBX/R12/R13/R14), `gcc13/Os/sum` (8: RBX/R12/R13/R14)
  - `gcc13/O3/cp` (2: R14/R15), `gcc13/O3/install` (2: R14/R15), `gcc13/O3/mv` (2: R14/R15)
  - `gcc13/O2/dir` (1: R14), `gcc13/O2/ls` (1: R14), `gcc13/O2/vdir` (1: R14), `gcc13/O2/mkdir` (1: R12)
  - `gcc13/O3/truncate` (1: RBX), `gcc13/Os/truncate` (1: R12), `gcc13/O2/pr` (1: R13), `gcc13/Os/cp` (1: RDX)

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
OUT=/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave5-gcc13-all107-4ddd750/cases/gcc13/Os/cksum/out.ll

# 1. 查看终结 sink / unit 审计
"$TOOL" "$OUT" --register-read-audit

# 2. 追踪代表性 entry.gap_read
"$TOOL" "$OUT" --register-read-audit --register-read-trace 'FUN_c576:%RBX.entry.gap_read'
"$TOOL" /sn640/NotDec-bin2llvm-Bench/runs/20261211-wave5-gcc13-all107-4ddd750/cases/gcc13/Os/truncate/out.ll \
  --register-read-audit --register-read-trace 'main:%R12.entry.gap_read'

# 3. 复现单 case 增量 lifting（从缓存快照快速重跑）
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts Os --cases cksum \
  --run-id repro-callee-saved-gap-cksum --jobs 1 --start-stage local-register-ssa
```
