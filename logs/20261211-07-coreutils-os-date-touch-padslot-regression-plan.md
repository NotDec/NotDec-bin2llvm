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

## 3. Reviewer 根因分析与架构判定

### 3.1 根因定位

通过 `--register-read-audit`、`--register-read-trace`、`NOTDEC_TRACE_PAD` 及 `objdump -d` 对 `gcc13/Os/date` 与 `gcc13/Os/ls` 逐一溯源，确认 `489510c` 引入的 pad-slot 回归来自同一处精确缺陷：

- **位置**：`lib/passes/stack/NativeStackPadSlot.cpp` `applyPairFixpoint()` L4925（commit `489510c` 新增）：
  ```cpp
  if (record->Blocked && record->Key == found->second.Key) {
    ...
    toUnmark.push_back(store);
    break;
  }
  ```
- **意图 vs 实现偏差**：L4911–4913 注释明确说明该护栏是针对**序言补位多调用放宽路径**的：当 `store == ProloguePadPush` 时，若存在同槽的保留 `pop` 且其到达定义搜索被更早调用截断（`record->Blocked`，或同理 `record->Unresolved`）而未能走到入口块的 `ProloguePadPush`，该保留 `pop` 仍可能读到序言补位槽，因此必须连带取消 `ProloguePadPush`。但条件漏写了 `store == ProloguePadPush`，导致**所有调用点补位 `store`（`CallsitePadPushes`）**只要同槽偏移处存在任意一个被保留的 `Blocked` `pop`（即使来自完全不同的调用点或 GCC `-Os` 跨后续调用延后回收的死 `pop`），都会被误取消（`PADUNMARK ... witness=kept-blocked-pop`）。
- **实测证据**：
  1. `gcc13/Os/date` `FUN_b03d`（与 `Os/touch` 同构，各 +258 读）：`bb_d255` 有 `push %r15; push %r14; call __snprintf_chk; call dcgettext; call FUN_86b7; pop %rax; pop %rdx`，延后 `pop %rdx` 位于 `off=-2240` 且 `Blocked=true`；结果把 `FUN_b03d` 其他基本块里位于同偏移 `off=-2240` 的 3 条 `call FUN_4a53` 调用点补位（`push %r10`/`push %r11`）全部误 unmark（`PADUNMARK FUN_b03d off=-2240 witness=kept-blocked-pop bb=bb_d255` x3），残留 `store @R10/@R11` 把 `R10`/`R11` 的 clobber 读扩散到整函数（258 条）。
  2. `gcc13/Os/ls` `FUN_fcd3`（与 `dir`/`vdir` 同构，RDX +4 读）：`bb_ffaf` 为 `push %rdx`（`call FUN_e66f` 补位，`off=-784`）+ `push %r14; call FUN_e66f; call free; call FUN_76e0; pop %rcx; pop %rsi`（`%rsi` 随后被 `readdir` 覆写为死寄存器）。延后 `pop %rsi` 触发 `PADUNMARK FUN_fcd3 off=-784 witness=kept-blocked-pop bb=bb_ffaf`，误取消 `push %rdx`，迫使 `FUN_76c2`→`FUN_76e0`→`FUN_76fb` 返回 `RDX`。
  3. `gcc13/Os/ls` `FUN_efb0`（与 `dir`/`vdir` 同构，RSI +6 读）：`bb_f3be` 为 `push %r11; push %rax; call __sprintf_chk; call FUN_76fb; pop %rax; pop %rdx`（`off=-4944`），延后 `pop %rdx` 触发 `PADUNMARK FUN_efb0 off=-4944 witness=kept-blocked-pop bb=bb_f3be` x2，误取消其他基本块里 `call FUN_105e2` 的 2 条 `push %r8`/`push %rsi` 补位，迫使 `FUN_ed2a`→`FUN_ef26` 返回 `RSI`。
- **附注**：`Os/install`/`Os/mkdir`（+2 `RAX`，`FUN_6e95` 新增 `!notdec.vararg`）与 `O3/factor`/`Os/ln`（+1 `FS_OFFSET`）来自 `a7afb26` 帧尾/变参变化，与 `489510c` pad-slot 无关，不在本次回归修复范围内。

### 3.2 架构判定

不涉及 `Arch2.md` 分析阶段的增减，属于 `NativeStackPadSlot::applyPairFixpoint()` 的纯 bug 修复，按 `workflow/Reviewer.md` 阶段 D 情况 1 处理（审后 `rebase main` + `merge --ff-only` 线性合流并释放 worktree）。

## 4. 修复规划与工单

### 4.1 精确修复方案与 Soundness 护栏

- **修改 `lib/passes/stack/NativeStackPadSlot.cpp` L4925**（`applyPairFixpoint`）：
  将
  ```cpp
  if (record->Blocked && record->Key == found->second.Key) {
  ```
  收窄为仅针对序言补位，并同步覆盖 `Unresolved`（同样可能未回溯到入口块 `ProloguePadPush`）：
  ```cpp
  if (store == ProloguePadPush &&
      (record->Blocked || record->Unresolved) &&
      record->Key == found->second.Key) {
  ```
- **Soundness 护栏**：
  - 对 `ProloguePadPush`：仍完整保留 `489510c` 的安全护栏（任何同槽的保留 `Blocked` / `Unresolved` `pop` 都会连带 unmark `ProloguePadPush`，防止多调用放宽路径下只留 `pop` 读未定义槽），且不影响 `Os/basenc` `FUN_4bd8` 等全部正例（其尾声 `pop` 已被 `isProloguePadEpilogueReclaim` 标记为 `Rewrite=true`，不在未重写集合中）。
  - 对 `CallsitePadPushes`（`store != ProloguePadPush`）：恢复 `489510c` 前已验证的行为——仅当 `store` 确实出现在保留 `pop` 的 `record->Defs` 中，或存在同槽非 `pop` load 时才 unmark，不再被其他调用点或跨调用延后回收的 `Blocked` `pop` 误杀。

### 4.2 允许修改的文件白名单

1. `lib/passes/stack/NativeStackPadSlot.cpp`（L4905–4940）
2. `tests/native_stack_pad_slot_test.cpp`（L3790–3855 末尾新增正/负例单测）

### 4.3 待补单元测试规格（正例 + 负例）

1. **正例（调用点补位不被同槽其他调用点的 `Blocked` 延后 `pop` 误取消）**：
   - 分支 1：在 `off = -24` 处 `push %r10`（callsite pad）+ `push %r14`（stack arg）+ `call @known_d8`（`D=8`）+ `add $16, %rsp`；
   - 分支 2：在同偏移 `off = -24` 处 `push %r15` + `push %r14` + `call @ext1` + `call @ext2` + `pop %rax; pop %rdx`（`pop %rdx` 落在 `off = -24`，被 `ext1`/`ext2` 截断为 `Blocked=true` 且因 `non-outgoing` 保留）；
   - 断言：分支 1 的 `push %r10` 补位 store 被消除（`PadPushesRewritten >= 1`，`PairUnmarkedPushes == 0`），不因分支 2 的 `Blocked` `pop` 被误 unmark。
2. **负例（序言补位遇到同槽保留的 `Blocked` `pop` 仍必须连带 unmark）**：
   - 入口 `push %rbp; push %rbx; push %rcx`（`ProloguePadPush` 在 `off = -24`）；
   - 经两次外部调用（`call @ext1; call @ext2`）后分两条出口：
     - 出口 1：`pop %rdx; pop %rbx; pop %rbp; ret`（满足 `isProloguePadEpilogueReclaim` 放宽路径）；
     - 出口 2：`pop %rax; pop %rbx; pop %rbp; ret`（且出口 2 在 `ret` 前读取 `@RAX` 或 `pop %rcx` 后读取 `@RCX`，使出口 2 的 `pop` 保留且 `Blocked=true`）；
   - 断言：由于出口 2 的保留 `Blocked` `pop` 仍会读到 `off = -24` 的序言补位，入口 `push %rcx` 必须被 unmark 保留（不得消除，`PairUnmarkedPushes >= 1`）。

### 4.4 工单 1（聚焦单工单）

在独立 worktree `/sn640/NotDec/external/NotDec-bin2llvm/worktrees/NotDec-bin2llvm1`（分支 `fix/coreutils-os-padslot-regression`）中委派 `dsh` 完成上述修改与 2 个单测，编译并运行 `native_stack_pad_slot_test` 验证通过，同时编出 `notdec-native-llvm` 对 `Os/date`、`Os/ls`、`Os/basenc`、`O2/numfmt` 做增量审计与 LLVM 22 verify 验收。

## 5. 实施与验收结果（2026-12-11）

### 5.1 改动摘要
- `lib/passes/stack/NativeStackPadSlot.cpp`（+8/-4）：在 `applyPairFixpoint()` 中将 `kept-blocked-pop` 联动 unmark 条件收窄为 `store == ProloguePadPush && (record->Blocked || record->Unresolved) && record->Key == found->second.Key`，避免调用点补位被同槽其他调用点的 `Blocked` 延后 `pop` 误取消，同时保留并补全对 `ProloguePadPush` 的 `Blocked`/`Unresolved` 安全护栏。
- `tests/native_stack_pad_slot_test.cpp`（+156）：新增正例 `testCallsitePadNotUnmarkedByOtherBlockedPop` 与负例 `testProloguePadUnmarkedByKeptBlockedPop`。

### 5.2 单元测试与 Bench 增量验收（Reviewer 独立复核）
- 单元测试：`./build/bin/native_stack_pad_slot_test` → **PASS**（退出码 0）。
- Bench 增量验收（`000-instcombine-after.bc` + `--start-stage stack-frame-rewrite` + `default-pipeline.json` + LLVM 22 `llvm-as` & `opt -passes=verify`）：

| case | wave5 (`4ddd750`) | wave6 (`a7afb26`) | 修复后 | LLVM 22 verify |
|---|---:|---:|---:|---|
| `gcc13/Os/date` | 0 | 258 | **0** | PASS |
| `gcc13/Os/touch` | 0 | 258 | **0** | PASS |
| `gcc13/Os/ls` | 2 | 12 | **2** | PASS |
| `gcc13/Os/dir` | 2 | 12 | **2** | PASS |
| `gcc13/Os/vdir` | 2 | 12 | **2** | PASS |
| `gcc13/Os/basenc` | 4 | 2 | **2**（不回退） | PASS |
| `gcc13/O2/numfmt` | 2 | 0 | **0**（不回退） | PASS |
| `gcc13/Os/cksum` | — | 0 | **0**（不回退） | PASS |
| `gcc13/Os/wc` | — | 0 | **0**（不回退） | PASS |

### 5.3 真实 IR 语义抽检
- `Os/date` `FUN_b03d`：全函数 `clobber_read` 从 258 降至 0，`bb_d255` 延后回收段干净地保留 `__snprintf_chk` / `dcgettext` / `FUN_86b7` 真实调用与实参，无 `@R10`/`@R11` 残留读。
- `Os/ls` `FUN_76c2` 与 `FUN_ed2a`：签名分别从被污染的 `i64 @FUN_76c2`（返回 `%RDX.clobber_read`）与 `{ i8, i64 } @FUN_ed2a`（返回 `%RSI.clobber_read`）恢复为与源码语义一致的 `void @FUN_76c2(i64, i64)` 与 `i8 @FUN_ed2a(i64, i64)`。
