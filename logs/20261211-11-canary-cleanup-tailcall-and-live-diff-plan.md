# 20261211-11 Agent 后残余寄存器读全量盘点与栈 Canary 清理修复规划

## 原始用户需求

> 继续盘点剩下的即使带上agent了也无法消除的寄存器是什么问题，然后作为Reviewer修复试试吧

---

## 1. 全量盘点：即使带上 Agent 后仍残留的 16 个 Case（共 23 条读）

数据源：`/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave7-gcc13-all107-6fee5c4`（107 × 4 = 428 coreutils case 中，基线+Agent 后仅剩 **16 个 case / 23 条残留寄存器读**）。

按终结 sink、寄存器单位、反汇编与 IR 根因聚为 **5 大类**：

| 类别 | 受影响 Case（共 16） | 残留读 | 归属判定 | 根因摘要 |
|---|---|---:|---|---|
| **C1：栈 Canary 清理遗漏（本次修复）** | `O3/factor`（1）、`Os/ln`（2 中 1 条 `FS_OFFSET`） | 2 | **静态分析算法** | (a) `Os/ln` `FUN_434b` 尾声 canary 检查 `sub %fs:0x28, %rax; jne __stack_chk_fail` 后被内联尾调用读取 `@RAX`，`eraseStackCanaryPredecessor` 因 `!registerStoreIsDeadAfterCheck` 跳过改写而保留了 `sub %saved, %fs:0x28`；(b) `O3/factor` `FUN_7370` 内联尾调用块 `bb_753f` 中的孤儿 canary 序言 store 在 SSA 消除 `@RAX` 后变为单用户 store，且位于非 entry 块，未被 `eraseOrphanPrologueCanaryStores` 清理。 |
| **C2：内联尾调用 callee-saved 保存 + 动态 SP（`copy.c` 家族）** | `O3/cp`（2）、`O3/install`（2）、`O3/mv`（2） | 6 | **静态分析算法** | 3 个 case 共用同一 `copy.c`：(a) `FUN_18300`/`FUN_18ca0`/`FUN_17090` 尾调用 `0x18030` 被 Ghidra 合并进非 entry 块，其 `push %r14` 产生 `R14.entry.gap_read`；(b) `FUN_ed10`/`FUN_d3f0`/`FUN_cc10` 存在动态 `alloca`/VLA 导致 `RSP.entry` 流入 `__mempcpy_chk`。 |
| **C3：路径相关性 `entry.gap_read`（`ls.c` 等）** | `O2/ls`（1）、`O2/dir`（1）、`O2/vdir`（1）、`O2/pr`（1）、`O3/truncate`（1）、`Os/truncate`（1）、`O3/[`（1）、`O3/test`（1）、`Os/numfmt`（1） | 9 | **静态分析算法**（部分需排查是否语义覆盖） | 均表现为 PHI 合并了不可达/路径相关的入口未定值边（`%R14`/`%R13`/`%RBX`/`%R12`/`%RSI`/`%RDI.entry.gap_read`）与正常定值边，静态路径敏感性不足导致。 |
| **C4：`-Os` 变参/栈调用前 `clobber_read`** | `Os/du`（3，`RSI`）、`Os/ln`（2 中 1 条 `RCX`）、`Os/cp`（1，`RDX`） | 5 | **静态分析 / 语义覆盖混合** | `Os/du` `FUN_67e7`（`__sprintf_chk`）、`Os/ln` `FUN_6acd`、`Os/cp` `FUN_7dc1`（`FUN_b470`）均为 `-Os` 下调用点前补位/局部窄写产生的 `clobber_read`，需单独排查多路径 D 或静态 pad 槽规则。 |

---

## 2. 本次修复目标：Cluster 1（`NativeStackCanaryCleanup.cpp`）

### 2.1 归属判定与架构影响

- **归属**：100% **静态分析算法**问题（Agent 无法也不应通过 `--semantic-hints` 消除编译器插入的 `%fs:0x28` 栈 canary 读取）。
- **架构影响**：不增减 `Arch2.md` 中的分析阶段，仅修复既有 `NativeStackCanaryCleanup` pass，符合 `workflow/Reviewer.md` 阶段 D 情况 1（审后可线性快进合流 `main`）。

### 2.2 精确根因（对照 `001-stack-frame-rewrite-after.bc` 与反汇编）

1. **`Os/ln` `FUN_434b`（`bb_4625` → `bb_4634`）**：
   - 反汇编 `0x4625`–`0x4645`：`mov -0x38(%rbp), %rax; sub %fs:0x28, %rax; jne 0x4659 <__stack_chk_fail>; ...; jmp 0x36bf`（Ghidra 将尾调用 `0x36bf` 内联进 `FUN_434b`，其序言 `push %rax` 读取 `@RAX`）。
   - 源码位置：`lib/passes/stack/NativeStackCanaryCleanup.cpp:1882-1907`（`eraseStackCanaryPredecessor`）。
   - 问题：当 `store i64 %diff, ptr @RAX` 不满足 `registerStoreIsDeadAfterCheck` 时直接 `continue`，将 `sub %saved, %fs:0x28` 留在了 IR 中，钉住了 `%FS_OFFSET` 与栈槽读。
   - **Sound 修复**：移除 `fail` 分支后，唯一保留的 `success` 路径数学上必然满足 `saved == tls`，因此 `sub(saved, tls)` 与 `xor(saved, tls)` 的结果必然为 `0`。当 `!registerStoreIsDeadAfterCheck` 时，将 `store->setOperand(0, llvm::ConstantInt::get(diff->getType(), 0))`（用常量 `0` 替换 `%diff`），同时仍可删除紧邻其前的 `findPrecedingSavedRegisterStore`（因为已被 `store 0` 立即覆盖）。

2. **`O3/factor` `FUN_7370`（`bb_753f`）**：
   - 反汇编与 `001-stack-frame-rewrite-after.bc:35971-35983`：`bb_753f` 是内联尾调用目标的序言，执行标准 GCC canary 序言 `mov %fs:0x28, %rax; mov %rax, -0x38(%rbp); xor %eax, %eax`。
   - 源码位置：`lib/passes/stack/NativeStackCanaryCleanup.cpp:2584-2697`（`matchGccOrphanPrologueCanaryStore`）与 `2786-2854`（`eraseOrphanPrologueCanaryStores`）。
   - 问题：
     1. 首次 `runNativeStackCanaryCleanup` 在 `NativeLocalRegisterSSA` 阶段运行，此时 `RBP - 56` 尚未提升为 `notdec_stack.native` alloca；
     2. 第二次 `runNativeStackCanaryCleanup` 在 `NativeRegisterInterfaceRewrite` 末尾运行，此时 `RBP - 56` 已提升为 `%notdec_stack.native.ptr6`，且 `@RAX` 的暂存与清零已被 SSA 消除——`tlsLoad`（`%unique_6b00_875`）此时仅剩 **1 个用户**（`store i64 %tlsLoad, ptr %notdec_stack.native.ptr6`），且 `functionCallsStackCheckFail(*function)` 为 `false`；
     3. `orphanCanaryStoreIsSafe` 因 `%notdec_stack.native` 上其它局部数组传给 `__gmpz_*` 而保守返回 `false`；`matchGccOrphanPrologueCanaryStore` 又硬编码要求 `userCount == 2 && scratchRegStore != nullptr` 且 `store.getParent() == &function->getEntryBlock()`，导致孤儿 canary 序言 store 残留。
   - **Sound 修复**：
     1. 在 `eraseOrphanPrologueCanaryStores` 中，若 `!functionCallsStackCheckFail(function)` 且 `tlsLoad->hasOneUse()`（唯一用户即该 `store` 到常量偏移 `notdec_stack.native` 槽）且 `!orphanCanarySlotHasDirectUseOrEscape(function, *slot->first, slot->second, size)`，安全删除该孤儿 canary store 与死 `tlsLoad`；
     2. 在 `matchGccOrphanPrologueCanaryStore` 中，放宽块限制为 `store.getParent() == scratchRegStore->getParent()`（不强制要求为 entry 块），并在 `!functionCallsStackCheckFail(*function)` 时允许存在多个孤儿序言 canary load（不强制 `confirmedCanaryLoadCount == 1`）。

---

## 3. 工单 T1 规格（委派 `dsh` 执行）

- **工作目录**：`$WT`（`worktrees/NotDec-bin2llvm1`，分支 `fix/canary-cleanup-tailcall-and-live-diff`）
- **白名单文件**：
  - `lib/passes/stack/NativeStackCanaryCleanup.cpp`（重点行 1880–1965、2584–2697、2786–2855）
  - `tests/native_register_stack_test.cpp`
- **单元测试规格**：
  1. **正例 1（live canary diff 归零）**：函数尾声执行 `sub %saved, %fs:0x28` 写入 `@RAX`，分支 `jne __stack_chk_fail`，且 `success` 块读取 `@RAX` 并存入栈或返回。运行 `runNativeStackCanaryCleanup` 后，确认 `__stack_chk_fail` 分支与 `FS_OFFSET` 读取全部消除，且 `@RAX` 存储被替换为常量 `0`；
  2. **正例 2（post-SSA 单用户非 entry 孤儿 canary store）**：函数不含 `__stack_chk_fail`，在非 entry 块从 `FS_OFFSET + 40` 读取 canary 并存入 `notdec_stack.native` 常量槽（`tlsLoad` 仅此 1 个用户），同时函数内把 `notdec_stack.native` 另一不重叠偏移或未知偏移传给外部调用（使 `orphanCanaryStoreIsSafe` 保守跳过，但 `orphanCanarySlotHasDirectUseOrEscape` 为 `false`）。运行 `runNativeStackCanaryCleanup` 后，确认该 store 与 `FS_OFFSET` load 被消除；
  3. **负例（槽位仍有直接读取）**：同正例 2 结构，但同一常量偏移槽位存在活跃 `load`。运行 `runNativeStackCanaryCleanup` 后，确认该 store 与 `FS_OFFSET` load 被保留（绝不误删）。
- **轻量验收**：
  1. `ninja -C build native_register_stack_test && ./build/bin/native_register_stack_test`（exit 0）；
  2. `ninja -C build notdec-native-llvm`；
  3. 增量验证 `O3/factor`（从 `001-stack-frame-rewrite-after.bc` + `--start-stage local-register-ssa`）确认 `reads=1 -> 0` 且 LLVM 22 `llvm-as` + `opt -passes=verify` 通过；
  4. 增量验证 `Os/ln`（从 `000-instcombine-after.bc` + `--start-stage stack-frame-rewrite` + 既有 `agent/semantic-hints.json`）确认 `FS_OFFSET` 消除（`reads=2 -> 1`，只剩 `RCX=1`）且 LLVM 22 verify 通过。

---

## 4. 执行与二次审计验收记录（2026-12-11）

- **改动文件**：
  - `lib/passes/stack/NativeStackCanaryCleanup.cpp`（+107/-15）：
    1. `eraseStackCanaryPredecessor`：live `canaryDiff` 写寄存器全局在删除 `fail` 边后改写为常量 `0`（`diffStoresToZero`）并删去紧邻被覆盖的前置 `savedLoad` 写寄存器，解除 `%diff`/TLS/saved 引用；
    2. `matchGccOrphanPrologueCanaryStore`：允许非 entry 块（要求 `store` 与 `scratchRegStore` 同块），且在 `!functionCallsStackCheckFail` 且其余 confirmed TLS load 均为孤儿候选时放宽 `confirmedCanaryLoadCount == 1`；
    3. `eraseOrphanPrologueCanaryStores`：新增 post-SSA 单用户孤儿 canary store 清理路径（要求 `!functionCallsStackCheckFail`、`tlsLoad->hasOneUse()`、`!orphanCanarySlotHasDirectUseOrEscape`，且全函数无任何活跃 `load` 可能与该槽重叠）。
  - `tests/native_register_stack_test.cpp`（+237/-10）：追加 3 个正/负例单元测试，并同步更新 2 处因 live diff 归零后 prologue save 得以消除的既有测试预期。
- **Reviewer 独立复测结果**：
  - `native_register_stack_test`：PASS（exit 0）；
  - `gcc13/O3/factor`（`001-stack-frame-rewrite-after.bc` + `--start-stage local-register-ssa`）：`reads=1 -> 0`（`FS_OFFSET` 完全消除），LLVM 22 `llvm-as` + `opt -passes=verify` 通过；
  - `gcc13/Os/ln`（`000-instcombine-after.bc` + `--start-stage stack-frame-rewrite` + 既有 `agent/semantic-hints.json`）：`reads=2 -> 1`（`FS_OFFSET` 完全消除，仅剩 `RCX=1`），抽检 `FUN_434b` `bb_4634` 已准确生成 `store i64 0, ptr %notdec_stack.native.ptr2`，LLVM 22 verify 通过。
