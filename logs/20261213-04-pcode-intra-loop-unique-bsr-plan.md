# 修复 P-code 译码中指令内循环（如 x86 `bsr`/`bsf`）未持久化 `unique` 变量导致死循环与常量错误结果的 P0 Bug

- **日期**：2026-12-13
- **Reviewer 分支 / Worktree**：`fix-pcode-intra-loop-unique`（`/sn640/NotDec/external/NotDec-bin2llvm/worktrees/NotDec-bin2llvm3`）
- **归属判定**：**P-code → LLVM 语义译码 P0 Bug**（纯 bug 修复，不涉及 `Arch2.md` 分析阶段增减）

## 1. 问题复现与精确根因

在全量 428-case `clang22` 语义等价基准中，`count_leading_zeros_ll`（`O0/cat` 等 5 个 case）报 `value_mismatch_counterexample`。
抽查 `O0/cat/count_leading_zeros_ll`（`FUN_3fe0 @ 0x3fe0`，汇编核心为 `3ff3: bsr %rcx, %rax; xor $0x3f, %rax`）：
- `000-instcombine-before.ll`（刚从 P-code 翻译出来）就已经被破坏成：
  ```llvm
  bb_3ff3:                                          ; preds = %bb_3ff31, %bb_3fef
    %RCX = load i64, ptr @RCX, align 4
    %unique_30e80_8 = lshr i64 %RCX, 63             ; <-- 恒定右移 63，而不是变量 count！
    ...
    br i1 %19, label %bb_3ff32, label %bb_3ff31
  bb_3ff31:                                         ; preds = %bb_3ff3
    br label %bb_3ff3                               ; <-- 空死循环！count = count - 1 丢失！
  bb_3ff32:
    store i64 62, ptr @RAX, align 4                 ; <-- 恒定存 62！
  ```
- 根因：Sleigh 对 x86 `bsr` / `bsf` 生成指令内微循环（跨多个指令内 P-code 基本块 `bb_3ff3` / `bb_3ff31` / `bb_3ff32` 读写同一个 `unique` 计数变量 `count`）。`lib/core/PcodeToLLVM*` 当前把 `unique` 临时变量直接缓存为单基本块 SSA `Value*`（或未在跨指令内基本块时落为 `alloca`），导致循环回边 `bb_3ff31 -> bb_3ff3` 看不到更新后的 `count`，使整条 `bsr` 变成对任意正数死循环、对负数返回错误常量 `1`！

## 2. 修复规格

1. **允许修改的文件白名单**：
   - `lib/core/PcodeToLLVM*.cpp` / `lib/core/PcodeToLLVMInternal.h`（先读 `PcodeToLLVM` 中 `unique` 空间读写与指令内基本块 `CBRANCH`/`BRANCH` 分裂的实现，精确定位根因）
   - `tests/pcode_to_llvm_test.cpp`（补充 `bsr` / 指令内 P-code 循环读写 `unique` 变量的单元测试）
2. **修复原则（sound 且通用）**：
   - 若某条指令的 P-code 包含指令内分支/循环（即指令内产生多个 basic block，或某 `unique` offset 在跨 P-code block 中被读/写），将该 `unique` 槽位物化为函数入口 `alloca`（后续 `mem2reg` / `instcombine` 会自动把正确的 `alloca` 提成合法的 `phi`！），而不是跨块复用过期的 SSA `Value*`；
   - 保持单基本块内不跨块的 `unique` 快速 SSA 路径不变（零性能退化）。
   - 注意核对 `unique` 写后被后续 `load` 读取时的位宽/偏移一致性，以及在 `000-instcombine-after.ll` 中验证 `bsr` 逻辑语义完全正确（无死循环、无常量 `62`）。

## 3. 验收标准

1. `ninja -C build pcode_to_llvm_test && ./build/bin/pcode_to_llvm_test` 全过（exit 0）；
2. `ninja -C build notdec-native-llvm` 编译通过；
3. 在 `/tmp/test-fix-bsr/` 用本 worktree 的 `notdec-native-llvm` 复跑 `O0/cat`（复用 `/sn640/NotDec-bin2llvm-Bench/snapshots/coreutils/clang22/O0/cat/cat.gtirb`），确认：
   - `opt -passes=verify` 通过，`--register-read-audit` 残留读仍为 `0`；
   - `FUN_3fe0`（`count_leading_zeros_ll`）不再出现空死循环 `bb_3ff31: br label %bb_3ff31` 和常量 `1`，具备正确的位扫描循环；
   - 运行 `./scripts/native-sem-equiv-verify.py` 验证 `O0/cat` 中 `count_leading_zeros_ll` 不再报 `NEQ (value_mismatch_counterexample)`（转为 `EQ` 或循环展开 `TIMEOUT` 且 0 反例，并在小测试驱动下验证若干代表输入如 `0, 1, 2, 0x8000000000000000, 0x00ff0000` 返回值与 `__builtin_clzll` 100% 一致）！

## 4. 审计与验收结果

- **改动文件**：`lib/core/PcodeLowererCfg.cpp`（+186）、`lib/core/PcodeLowererOps.cpp`（+85）、`lib/core/PcodeToLLVMInternal.h`（+21）、`lib/core/PcodeLowererCore.cpp`（+19/-1）、`tests/pcode_to_llvm_test.cpp`（+155，新增 `testIntraInstructionLoopUniqueBackEdge`）。
- **独立复跑单测**：`./build/bin/pcode_to_llvm_test` 退出码 `0`（全过）。
- **代表 case 复跑（`O0/cat`）**：
  - `opt -passes=verify` 退出码 `0`；`--register-read-audit` 与基线一致（1，与 `FUN_3fe0` 无关，`FUN_3fe0` 内 0 残留读）；
  - `FUN_3fe0`（`count_leading_zeros_ll`）恢复正确自引用循环 `phi` 与 `lshr`/`add -1`/`xor 63`，200,076 组边界+随机输入与 `__builtin_clzll` 100% 一致；
  - Alive2 结果：`count_leading_zeros_ll` 由 `NEQ (value_mismatch_counterexample)` 转为 **`EQ (proved_correct)`**，`O0/cat` 全二进制 `NEQ` 从 1 降至 **0**（`EQ 26→27`）。
