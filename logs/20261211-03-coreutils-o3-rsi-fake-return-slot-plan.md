# 20261211-03 O3 `[`/`test` `FUN_2e80` 的 RSI 假返回槽（caller-saved LiveOut 扩散）

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/verify-o3-brackets`（HEAD `f5559a1`，工具为 `worktrees/NotDec-bin2llvm2/build/bin/notdec-native-llvm`，`--start-stage stack-frame-rewrite` 增量）。
- **问题类别**：`O3/[`、`O3/test` 各 `reads=26`，其中 `RCX=15` 属于动态格式串边界（**不在本单**），`RSI=11` 是本单目标：一个单参 `i8` 函数被强行加上 `{ i8, i32 }` 返回槽，产生 1 条 `RSI.entry.gap_read` + 10 条 `RSI.clobber_read`。
- **受影响范围**：`gcc13/O3/[`、`gcc13/O3/test`；`FUN_2e80`（gnulib `binop`，`define internal { i8, i32 } @FUN_2e80(i64 %RDI.arg)`）及其调用者 `FUN_9ce0` 等；`O3/stat` 无此问题（只有 RCX=15）。
- **建议分支名**：`fix/o3-caller-saved-return-slot`
- **与前单关系**：`logs/20261211-01-coreutils-entry-gap-closure-plan.md` §4.2 已把该点记录为“caller-saved 寄存器的 `LiveOut` 假返回槽扩散，与本单判据不同”，本单接手。

## 1. 问题现象与关键指标

```text
# O3/[
Native register read audit: reads=26 entry=9 range_entry=17 unobserved=0 (dead=0 cycle=0)
  sinks: store=26
  units: RCX=15 RSI=11

# O3/test 同形；O3/stat reads=15 units: RCX=15
```

关键 IR（`O3/[.../out.ll`）：

```llvm
; FUN_2e80 本应是 i8(i64)，却被签名重建为 { i8, i32 }
define internal { i8, i32 } @FUN_2e80(i64 %RDI.arg) ... {
entry:
  %RSI.entry.gap_read = call i32 @notdec.partial_read.i64.i32(ptr nonnull @RSI, i64 0)
  ...
  %RSI.clobber_read = load i64, ptr @RSI, align 4
  ...
}

; 调用者：接住第二字段并在后面传给 FUN_a050(i32)
%2 = call { i8, i32 } @FUN_2e80(i64 %unique_df00_8)
...
%36 = call i8 @FUN_a050(i32 %ret.RSI)
```

前单已核实：`FUN_2e80` 体内 `MayUseEntry(RSI)==0`，只在 10 处 `strcmp` 调用处被 clobber，3 处早退路径保留 `RSI`；调用者 `FUN_9ce0` 后续 `FUN_a050(i32 %RSI.arg)` 把 `LiveOut(FUN_2e80, RSI)` 拉活，于是返回槽被撑成 `{i8,i32}`。RSI 是 caller-saved 且不是 ABI 返回寄存器，这个“返回槽”在真实 ABI 下不成立。

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/worktrees/NotDec-bin2llvm2/build/bin/notdec-native-llvm
OUT=/sn640/NotDec-bin2llvm-Bench/runs/verify-o3-brackets/cases/gcc13/O3/[/out.ll
"$TOOL" "$OUT" --register-read-audit
"$TOOL" "$OUT" --register-read-audit --register-read-trace 'FUN_2e80:%RSI.clobber_read'

# 增量重跑（快照已存在；工具请用自己 worktree 的 build）
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts O3 --cases '[',test,stat \
  --run-id repro-o3-rsi --jobs 3 --start-stage stack-frame-rewrite
```

## 3. 范围与验收

- 只处理 `FUN_2e80` 的 RSI 假返回槽；**不要**碰 `RCX=15` 动态格式串、`stat`、栈补位、`ln`/`numfmt`/`od`/`pr`。
- 目标：`O3/[`、`O3/test` 的 `RSI=11` 归零（reads 26→15，仅剩 RCX），且 `FUN_2e80` 恢复为 `i8(i64)`；调用者用自己的 RSI 值而不是“callee 返回值”。
- 必须核对真实语义：对照 `000-instcombine-after.bc` 与反汇编，确认 `FUN_2e80` 是 `binop` 且 RSI 不是它的返回值；不要为了减读把调用者的 RSI 使用错误地改成别的值。
- 单测：`native_register_demand_test` / `native_register_interface_test` 增加正/负例（caller-saved 非 ABI 返回寄存器不得因 clobber 进入返回槽；callee 真正定义 RSI 时仍可作为返回）。
- LLVM 22 `llvm-as` + `opt -passes=verify` 通过；按 `workflow/Reviewer.md` 阶段 D 情况 1 合流。
