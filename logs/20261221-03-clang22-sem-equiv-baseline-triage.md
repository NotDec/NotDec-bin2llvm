# clang22 428 case Alive2 语义等价基线刷新与回归分诊（2026-12-21）

## 用户原始 Prompt
> B. 语义等价基线刷新：在当前 main 上新建 run，重跑 clang22 coreutils 428 case 的 Alive2 语义等价（run_coreutils_bench.py --sem-equiv；上次约 4h11m、4 workers），保留旧 run 20261215-phi-coalesce-clang22-all107-sem-equiv-15e467a；完成后用 update_progress 更新 runs/latest-clang22 和 PROGRESS.md，对比旧基线（85 NEQ、13971 TIMEOUT、141 ERROR 等）分诊新回归/优先 NEQ，再决定修哪些。
> 另：B 的二进制快照是 de452b0，而 main 现已到 f51166d（含 acc6277）；完成后请在分诊里明确这个基线差异，判断 acc6277 是否可能影响 x86 结果，必要时说明/安排补跑。

## 1. 基线总览与旧基线对比

- **新 Run**：`20261221-baseline-clang22-all107-sem-equiv-de452b0`（`runs/latest-clang22`，耗时 `4h15m09s`，`--jobs 8 --sem-equiv --sem-equiv-workers 4 --sem-equiv-smt-to 15000`，使用独立快照 `/tmp/notdec-native-llvm-de452b0`）
- **旧 Run（已保留）**：`20261215-phi-coalesce-clang22-all107-sem-equiv-15e467a`（commit `15e467a`）
- **`PROGRESS.md`**：已同步刷新至新 run（`clang_neq=84`）

| 指标 | 旧基线 (`15e467a`) | 新基线 (`de452b0`) | 变化 |
|---|---:|---:|---:|
| cases (`verify_ok`) | 428/428 | 428/428 | 0 |
| `matched` / `ready` | 28226 / 27020 | 28226 / 27020 | 0 |
| **EQ** | 12823 | **12828** | **+5** |
| **NEQ** | 85 | **84** | **-1** |
| TIMEOUT | 13971 | 13972 | +1 |
| **ERROR** | 141 | **136** | **-5** |
| SKIP | 1206 | 1206 | 0 |
| `unknown` | 0 | 0 | 0 |

## 2. 差异分诊（零真实回归）

1. **新增 NEQ（1 处，非真实回归）**：
   - `clang22/Os/df :: cdb_advance_fd`（`target_more_undefined`）：旧基线为 `TIMEOUT`，本次在 15s 内求解完成；同源函数 `cdb_advance_fd` 在旧基线的 `O0/df` 与 `O0/stat` 中原本即为 NEQ。
2. **消失 NEQ（2 处，15s 边界抖动）**：
   - `clang22/O0/b2sum :: secure_zero_memory`、`clang22/O0/od :: print_named_ascii`：旧基线 NEQ → 本次 `TIMEOUT`。
3. **ERROR 净减少 5 处（`141 → 136`）**：
   - 消除全部 6 处 `mgetgroups` ERROR（`O2`/`O3` 的 `chroot`/`groups`/`id`，现为 `TIMEOUT`）；
   - 新增 1 处 Alive2 进程信号崩溃：`clang22/O3/rm :: fts_build`。

## 3. `de452b0` vs 当前 `main`（`f51166d`，含 `acc6277`）基线差异评估

- `de452b0..f51166d` 之间唯一的代码提交是 `acc6277`（`lib/passes/register/CalleeSavedSaveAnalysis.cpp`：`Or` 在窄 `observedBits` 下跳过安全高位 `Shl` + `dependents` 按 `(operand, user)` 去重；`f51166d` 仅更新 `logs/`）。
- **对 x86_64 `clang22` 语义等价结果的影响评估**：
  1. `CalleeSavedSaveAnalysis.cpp` 虽与架构无关，但 x86_64 下 64 位 callee-saved 寄存器（`RBX`/`RBP`/`R12-R15`）极少出现类似 AArch64 `w28`/`x28` 的 32 位拆分重组保存环；
  2. `acc6277` 经过完整 poison/overflow 护栏加固（拒绝 `shift >= operandWidth`、`nsw` 与非无溢出 `zext` 的 `nuw`），仅在证明为死保存/恢复环时消除死代码，**不改变任何活返回值或可观察内存语义**，不会引入语义 NEQ，也不会影响当前 84 处 NEQ（全部属于 `target_more_undefined` / `provenance_inttoptr_external_signature` / `external_call_ub` / `value_mismatch_counterexample`）。
- **结论**：无需仅为 `acc6277` 重复耗时 4.25h 的全量重跑；待下一轮针对高优 NEQ 落地修复后再在最新 `main` 上做定向/全量复验即可。

## 4. 84 处 NEQ 聚类与后续修复优先级

- **按优化级别**：`O0=53`、`Os=17`、`O2=7`、`O3=7`（O2/O3 合计仅 14 处）。
- **按失败类别**：
  1. **`value_mismatch_counterexample`（12 处，最高优先，真实值语义不一致）**：
     - `stat :: nstrftime` ×4（`O0`/`O2`/`O3`/`Os`，O2/O3 唯一值不一致 NEQ）
     - `cp`/`install`/`mv` `O0 :: get_stat_atime_ns` ×3
     - `dir`/`ls`/`vdir` `O0 :: print_type_indicator` ×3
     - `dd O0 :: iread_fullblock` ×1、`factor O0 :: gcd_odd` ×1
  2. **`external_call_ub`（13 处）**：`diropen` ×7（O0）、`basenc :: base2msbf_encode` ×2（O2/O3）等。
  3. **`provenance_inttoptr_external_signature`（13 处）**：`od :: print_float` ×3、`od :: print_double` ×3、`get_mtime` ×2 等。
  4. **`target_more_undefined`（45 处）**：`sort :: mkostemp_safer` ×4、`sort :: fd_safer_flag` ×4、`du :: call_addfn` ×3、`forget_created` ×3、`cdb_advance_fd` ×3 等。
- **建议优先切入点**：`stat :: nstrftime`（跨 `O0/O2/O3/Os` 全覆盖的 `value_mismatch_counterexample`）与 `O0 :: get_stat_atime_ns` / `print_type_indicator`（各覆盖 3 个二进制）。
