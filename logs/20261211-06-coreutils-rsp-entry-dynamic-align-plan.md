# 20261211-06 coreutils 动态栈对齐与 `RSP.entry` 残留读

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave5-gcc13-all107-4ddd750`（commit `4ddd750`）
- **问题类别**：函数入口残留单条 `%RSP.entry = load i64, ptr @RSP`（如 `Os/wc FUN_7b5f` 的 `and rsp, -32` 动态栈对齐及 `O2/O3` 下 `ls`/`dir`/`vdir`/`cp`/`install`/`mv`/`mkdir`），属于 `stack-frame-rewrite` 栈帧模式识别缺失的真实 bug。
- **受影响范围**：11 个 case、各 1 条 `RSP.entry` 残留读（共 11 条）。
- **建议分支名**：`fix/coreutils-rsp-entry-dynamic-align`

## 1. 问题现象与关键指标

- 代表性 `audit.txt` 摘要：
  - `gcc13/Os/wc`：`reads=1 entry=1 range_entry=0 | sinks: address=1 control=1 external=1 store=1 | units: RSP=1`
    - `FUN_7b5f` 入口：`%RSP.entry = load i64, ptr @RSP` 后接 `add %RSP.entry, -48`、`and %0, -32`、`add %1, -16360`（32 字节动态栈对齐）。
  - `gcc13/O2/ls`（与 `O2/dir`、`O2/vdir` 同构）：`FUN_8280:%RSP.entry`（`sinks: store`）。
  - `gcc13/O2/mkdir`：`FUN_e4b0:%RSP.entry`（`sinks: store, address`）。
- 受影响 case 列表（11 个，每个均含 1 条 `RSP` 读）：
  - `gcc13/Os/wc`
  - `gcc13/O2/dir`, `gcc13/O2/ls`, `gcc13/O2/vdir`, `gcc13/O2/mkdir`
  - `gcc13/O3/dir`, `gcc13/O3/ls`, `gcc13/O3/vdir`, `gcc13/O3/cp`, `gcc13/O3/install`, `gcc13/O3/mv`

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
OUT=/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave5-gcc13-all107-4ddd750/cases/gcc13/Os/wc/out.ll

# 1. 查看终结 sink / unit 审计
"$TOOL" "$OUT" --register-read-audit

# 2. 追踪 RSP.entry 寄存器读
"$TOOL" "$OUT" --register-read-audit --register-read-trace 'FUN_7b5f:%RSP.entry'

# 3. 复现单 case 增量 lifting（从 stack-frame-rewrite 快照重跑）
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts Os --cases wc \
  --run-id repro-rsp-entry-wc --jobs 1 --start-stage stack-frame-rewrite
```
