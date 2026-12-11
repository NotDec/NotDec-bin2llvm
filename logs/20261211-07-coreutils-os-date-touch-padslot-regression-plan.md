# 20261211-07 coreutils `-Os` `date`/`touch`/`ls` 序言补位回归（`489510c` 后 +552 读）

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave6-gcc13-all107-a7afb26`（commit `a7afb26`，较 `wave5` `4ddd750` 新增 +552 条读）
- **问题类别**：commit `489510c`（`fix(stack): tighten pad-slot prologue reclaim, error noreturn, and libc clobber prototypes`）修改 `NativeStackPadSlot.cpp` 后，导致 `-Os` 下原本为 0 读的 `date`/`touch`（各 `0 -> 258`，`R10`/`R11`）及 `dir`/`ls`/`vdir`（各 `2 -> 12`）出现严重 pad-slot 回归，属于明确的回归 bug。
- **受影响范围**：9 个回归 case，净增 +552 条残留读（其中 `Os/date` +258、`Os/touch` +258、`Os/dir` +10、`Os/ls` +10、`Os/vdir` +10、`Os/install` +2、`Os/mkdir` +2、`O3/factor` +1、`Os/ln` +1）。
- **建议分支名**：`fix/coreutils-os-padslot-regression`

## 1. 问题现象与关键指标

- `gcc13/Os/date`（与 `Os/touch` 同构）：
  - `wave5` (`4ddd750`): `reads=0`
  - `wave6` (`a7afb26`): `reads=258 entry=10 range_entry=248 | sinks: store=258 | units: R10=133 R11=125`
  - 典型读：`FUN_b03d:%R10.clobber_read`（`R10[32:32]`、`R10[0:32]`、`R11[32:32]`、`R11[0:32]`）流向 `FUN_b03d` `store`。
- 完整回归 case 列表（共 9 个）：
  - `gcc13/Os/date`: `0 -> 258` (+258)
  - `gcc13/Os/touch`: `0 -> 258` (+258)
  - `gcc13/Os/dir`: `2 -> 12` (+10)
  - `gcc13/Os/ls`: `2 -> 12` (+10)
  - `gcc13/Os/vdir`: `2 -> 12` (+10)
  - `gcc13/Os/install`: `0 -> 2` (+2)
  - `gcc13/Os/mkdir`: `0 -> 2` (+2)
  - `gcc13/O3/factor`: `0 -> 1` (+1)
  - `gcc13/Os/ln`: `24 -> 25` (+1)

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
OUT=/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave6-gcc13-all107-a7afb26/cases/gcc13/Os/date/out.ll

# 1. 查看审计与代表性读
"$TOOL" "$OUT" --register-read-audit
"$TOOL" "$OUT" --register-read-audit --register-read-trace 'FUN_b03d:%R10.clobber_read'

# 2. 复现单 case 增量 lifting（从 stack-frame-rewrite 快照重跑）
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts Os --cases date,ls \
  --run-id repro-os-padslot-regression --jobs 2 --start-stage stack-frame-rewrite
```
