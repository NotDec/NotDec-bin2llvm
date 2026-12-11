# 20261211-01 Coreutils 入口寄存器读未闭合（entry gap）

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：
  - `/sn640/NotDec-bin2llvm-Bench/runs/verify-os-store-wave3-t4-all107`（Os 全 107 case，`git_head=244aeac`，二进制含 `63e7d96` 的 stack 修复）
  - `/sn640/NotDec-bin2llvm-Bench/runs/verify-os-store-wave3-t4-o2o3`（O2/O3 20 个重点 case，同一 `git_head`）
  - 全量旧基线为 `20261210-wave3-gcc13-all107-1b4d63b`（commit `1b4d63b`），仅作对照，不要沿用其绝对值。
- **问题类别**：函数入口处的寄存器被观察位没有对应形参，或只有半宽形参；IR 里表现为 `%REG.entry.gap_read`（`load @REG` / `notdec.partial_read(@REG, off)`）与相邻的 `zext/shl/or` 拼装，或干脆是无形参的整宽 `load @REG`。
- **受影响范围**：跨 6 个二进制族、11 个 case-run，共 **34 条**寄存器读：
  - `install` Os `FUN_b1a6`/`FUN_c4db`：R14=2（`FUN_b1a6` 有 `i32 %R14.arg` + gap@32；`FUN_c4db` 无形参、gap@0）
  - `mv` Os `FUN_a11e`/`FUN_b33b`：R14=2（同源代码）
  - `ls`/`dir`/`vdir` Os：各 RBX=1（`FUN_e66f`/`FUN_e64f` 入口整宽 `load @RBX`）
  - `ls`/`dir`/`vdir` O2：各 R14=1
  - `truncate` Os `main`：R12=1（入口整宽 `load @R12`）
  - `who` Os `FUN_726f`：RDX=1（入口整宽 `load @RDX`）
  - O3 `[`/`test` `FUN_2e80`：各 RSI=11（签名无 RSI 形参；入口 `i32 gap@0` + 多条调用后整宽 `load @RSI` 混合）
- **建议分支名**：`fix/entry-gap-closure`
- **不在本单范围**：`RSP.entry`（`wc`、O2/O3 `ls` 族的 RSP）、`RDI.clobber_read`（`ls`/`dir`/`vdir`/`df`/`du`）、`__snprintf_chk` 补位 `push`、动态格式串 RCX（135 条）、`ln`/`numfmt`。这些由其它单或后续 wave 处理，本单不要顺手扩。
- **判据边界**：先证 `install`/`mv`（4 条）的机制；若 `FUN_2e80` 的 RSI 与 callee-saved 子形态判据不同，允许停在 O3 部分并在日志记录，不硬扩。

## 1. 问题现象与关键指标

代表性 `audit.txt` 摘要：

```text
# Os/install: reads=2 entry=0 range_entry=2 unobserved=0; sinks: external=1 store=2; units: R14=2
# Os/mv:      reads=2 entry=0 range_entry=2 unobserved=0; sinks: external=1 store=2; units: R14=2
# Os/ls:      reads=3 entry=0 range_entry=3 unobserved=0; units: RBX=1 RDI=2
# Os/truncate:reads=1 units: R12=1
# Os/who:     reads=1 units: RDX=1
# O3/[:       reads=26 units: RCX=15 RSI=11
```

代表性 IR：

```llvm
; install Os FUN_b1a6
%R14.entry.gap_read = call i32 @notdec.partial_read.i64.i32(ptr nonnull @R14, i64 32)
%R14.entry.wide = zext i32 %R14.arg to i64
%R14.entry.wide2869 = zext i32 %R14.entry.gap_read to i64
%R14.entry.shl2870 = shl nuw i64 %R14.entry.wide2869, 32
%R14.entry.or2872 = or disjoint i64 %R14.entry.shl2870, %R14.entry.wide

; install Os FUN_c4db
%R14.entry.gap_read = call i32 @notdec.partial_read.i64.i32(ptr nonnull @R14, i64 0)

; O3/[/test FUN_2e80（签名只有 RDI.arg）
%RSI.entry.gap_read = call i32 @notdec.partial_read.i64.i32(ptr nonnull @RSI, i64 0)
%RSI.clobber_read = load i64, ptr @RSI, align 4
```

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
RUN=/sn640/NotDec-bin2llvm-Bench/runs/verify-os-store-wave3-t4-all107
OUT="$RUN/cases/gcc13/Os/install/out.ll"

"$TOOL" "$OUT" --register-read-audit
"$TOOL" "$OUT" --register-read-audit --register-read-trace 'FUN_b1a6:%R14.entry.gap_read'

# 单 case 增量重跑（快照已存在）
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts Os --cases install,mv,ls,dir,vdir,truncate,who \
  --run-id repro-entry-gap --jobs 4 --start-stage stack-frame-rewrite

# O2/O3 代表 case
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts O2,O3 --cases '[',test,ls,dir,vdir \
  --run-id repro-entry-gap-o2o3 --jobs 4 --start-stage stack-frame-rewrite
```

## 3. 验收要求（Reviewer 按 workflow/Reviewer.md 执行）

- 先读 `workflow/Reviewer.md`、`AGENTS.md`、`Arch2.md`、`workflow/DSH-AGENT.md`；涉及寄存器接口判据时按 `Terms.md` 的术语。
- 追根因时必须用 `--register-read-trace` / stage `.bc` / 反汇编核对，不能只按读数增减去猜。
- 只需增量重跑本日志涉及的 case，不跑全量 benchmark、不跑全量 ctest。
- 通过后按阶段 D 情况 1 合流；若发现需要改 `Arch2.md` 的分析阶段，按情况 2 写 `worktrees/messages.md` 并保留 worktree。
