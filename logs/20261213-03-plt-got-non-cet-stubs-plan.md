# 修复 `NativeLinkedImage.cpp` 仅支持 16 字节 CET `.plt.got` 导致非 CET 8 字节 `.plt.got`（`malloc@plt` 等）全部丢失符号的 P0 Bug

- **日期**：2026-12-13
- **Reviewer 分支 / Worktree**：`fix-plt-got-non-cet`（`/sn640/NotDec/external/NotDec-bin2llvm/worktrees/NotDec-bin2llvm2`）
- **归属判定**：**静态 ELF 链接解析 P0 Bug**（纯 bug 修复，不涉及 `Arch2.md` 分析阶段增减）

## 1. 问题复现与精确根因

在全量 428-case `clang22` 语义等价基准中，`xcharalloc`（18 例）、`xmalloc`（12 例）、`xalignalloc`（15 例）、`xmemdup`（12 例）等 **60+ 例**全部报 `return_domain_mismatch` / `target_more_undefined`。
抽查 `O2/dir/xcharalloc`（`FUN_17390`）：
- 汇编：`push %rax; call 4648 <malloc@plt>; test %rax,%rax; ...`，其中 `0x4648` 位于 `.plt.got`，为标准 8 字节非 CET 桩：
  `ff 25 <disp32>`（6B `jmp *disp(%rip)`）+ `66 90`（2B `nop`）。
- 当前 lifted IR：`define internal i64 @FUN_17390() { %0 = call i64 (...) @FUN_4648(); ... }`——由于 `0x4648` 未被识别为 `@malloc`，未知函数按 0 参处理，导致 `xcharalloc(size)` 丢掉 `%rdi` 并调用 0 参 `@FUN_4648()`！

**精确根因（`lib/link/NativeLinkedImage.cpp:887-935`）**：
- 第 891 行硬性要求 `pltGot->Size % 16 == 0`，且第 903–907 行仅匹配 16 字节 CET 形态 `f3 0f 1e fa ff 25 <disp32>`（`endbr64; jmp *disp(%rip)`，`gotAddress = stubAddress + 10 + disp`）；
- 对于非 CET 的 8 字节 `.plt.got` 桩（`ff 25 <disp32>` + 2 字节填充，`gotAddress = stubAddress + 6 + disp`），当 `.plt.got` 有奇数个桩（如 24B = 3 个桩）时直接因 `Size % 16 != 0` 放弃，偶数个桩时也因首字节不是 `f3 0f 1e fa` 全部跳过！

## 2. 修复规格

1. **允许修改的文件白名单**：
   - `lib/link/NativeLinkedImage.cpp`（参考第 887–935 行）
   - `tests/native_linker_test.cpp`（补充 8 字节非 CET `.plt.got` 桩解析单测，保留 16 字节 CET 兼容）
2. **核心修改（`NativeLinkedImage.cpp:887-935`）**：
   - 按 8 字节对齐（或按 `.plt.got` 实际桩步长）扫描 `.plt.got`：
     - 若 `pltGot->Size % 8 != 0`，记录 note 跳过；
     - 在当前偏移 `offset`（从 0 开始）：
       - 优先尝试 16 字节 CET 桩（剩余 ≥ 10B 且匹配 `f3 0f 1e fa ff 25 <disp32>`）：`gotAddress = stubAddress + 10 + disp`，步进 `+16`；
       - 否则尝试 8 字节非 CET 桩（剩余 ≥ 6B 且匹配 `ff 25 <disp32>`）：`gotAddress = stubAddress + 6 + disp`，步进 `+8`；
       - 否则步进 `+8`（或 `+1`）继续，保证混合/单形态都能安全匹配且不越界；
     - 用 `gotAddress` 在 `globDatFunctions`（以及需要时也检查 `jumpSlotFunctions`）中匹配符号并写入 `image.PltEntries_`。

## 3. 验收标准

1. `ninja -C build native_linker_test && ./build/bin/native_linker_test` 全过（exit 0）；
2. `ninja -C build notdec-native-llvm` 编译通过；
3. 在 `/tmp/test-fix-plt-got/` 用本 worktree 的 `notdec-native-llvm` 复跑 `O2/dir`（复用 `/sn640/NotDec-bin2llvm-Bench/snapshots/coreutils/clang22/O2/dir/dir.gtirb`），确认：
   - `opt -passes=verify` 通过；
   - `FUN_17390`（`xcharalloc`）完整恢复 1 参 `(i64 %RDI.arg)` 并直接调用 `@malloc(i64 %RDI.arg)`（不再是 `@FUN_4648()`！）；
   - 运行 `./scripts/native-sem-equiv-verify.py` 验证 `O2/dir` 中的 `xcharalloc` 与 `xmalloc` 由 `NEQ` 转为 **`EQ`**！

## 4. 审计与验收结果

- **改动文件**：`lib/link/NativeLinkedImage.cpp`（+75/-32，`.plt.got` 按 8B 步长扫描同时支持 16B CET `endbr64; jmp *disp(%rip)` 与 8B 非 CET `jmp *disp(%rip)` 桩，并兜底 `jumpSlots` 重定位）、`tests/native_linker_test.cpp`（+324，新增合成 ELF64 覆盖 `noncet3` 24B 奇数桩、`cet2` 回归及 `mixed` 混合段）。
- **独立复跑单测**：`./build/bin/native_linker_test` 退出码 `0`（全过）。
- **代表 case 复跑（`O2/dir`）**：
  - `opt -passes=verify` 退出码 `0`；
  - `FUN_17390`（`xcharalloc`）完整恢复 `(i64 %RDI.arg)` 并直调 `@malloc(i64 %RDI.arg)`（不再是 0 参 `@FUN_4648()`）；
  - Alive2 结果：`xcharalloc`、`xmalloc`、`xmemdup`、`ximemdup`、`dev_ino_free` 共 **5 例 `NEQ→EQ`**，`O2/dir` 整体 `EQ 75→80`、`NEQ 7→2`。
