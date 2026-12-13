# 批量补全缺失的标准 POSIX/glibc 外部原型（`copy_file_range`、`aligned_alloc`、`fdopendir`、`*_unlocked` 等）

- **日期**：2026-12-13
- **Reviewer 分支 / Worktree**：`fix-ext-proto-posix-batch2`（`/sn640/NotDec/external/NotDec-bin2llvm/worktrees/NotDec-bin2llvm2`）
- **归属判定**：**静态分析算法 — 默认外部原型表缺失**（纯 bug 修复，不涉及 `Arch2.md` 架构变化）

## 1. 问题复现与根因

对全量 428-case `20261213` 中全部 797 例 `NEQ` 自动扫描外部调用，发现 20+ 个高频标准 POSIX/glibc 函数缺失于 `lib/abi/NativeExternalPrototype.cpp`，直接导致大量静默丢参（如 `O2/cat/rpl_copy_file_range` 因缺 `copy_file_range` 6 参原型被裁成 0 参 `define i64 @FUN_36d0()`；`O2/cat/xalignalloc` 因缺 `aligned_alloc` 2 参原型丢参；`md5_sum_stream` / `blake2b_sum_stream` 因缺 `fread_unlocked`/`feof_unlocked`/`ferror_unlocked` 丢参）：

按系统头文件核对的标准 C ABI 原型清单（添加前须 grep 确认无重复 key）：
- `copy_file_range`：`ssize_t copy_file_range(int, off64_t*, int, off64_t*, size_t, unsigned)` → `{6, false, false, 1, {}, ValueType::PointerSized}`
- `aligned_alloc`：`void *aligned_alloc(size_t, size_t)` → `{2, false, false, 1, {}, ValueType::PointerSized}`
- `reallocarray`：`void *reallocarray(void*, size_t, size_t)` → `{3, false, false, 1, {}, ValueType::PointerSized}`
- `fdopendir`：`DIR *fdopendir(int)` → `{1, false, false, 1, {}, ValueType::PointerSized}`
- `fread_unlocked`：`size_t fread_unlocked(void*, size_t, size_t, FILE*)` → `{4, false, false, 1, {}, ValueType::PointerSized}`
- `fwrite_unlocked`：`size_t fwrite_unlocked(const void*, size_t, size_t, FILE*)` → `{4, false, false, 1, {}, ValueType::PointerSized}`
- `feof_unlocked` / `ferror_unlocked` / `feof` / `ferror`：`int fn(FILE*)` → `{1, false, false, 1, {}, ValueType::I32}`
- `clearerr_unlocked`：`void clearerr_unlocked(FILE*)` → `{1, false, false, 0}`
- `fflush_unlocked`：`int fflush_unlocked(FILE*)` → `{1, false, false, 1, {}, ValueType::I32}`
- `putchar_unlocked`：`int putchar_unlocked(int)` → `{1, false, false, 1, {}, ValueType::I32}`
- `getc_unlocked`：`int getc_unlocked(FILE*)` → `{1, false, false, 1, {}, ValueType::I32}`
- `mkstemp`：`int mkstemp(char*)` → `{1, false, false, 1, {}, ValueType::I32}`
- `mkostemp`：`int mkostemp(char*, int)` → `{2, false, false, 1, {}, ValueType::I32}`
- `linkat`：`int linkat(int, const char*, int, const char*, int)` → `{5, false, false, 1, {}, ValueType::I32}`
- `symlinkat`：`int symlinkat(const char*, int, const char*)` → `{3, false, false, 1, {}, ValueType::I32}`
- `fchdir`：`int fchdir(int)` → `{1, false, false, 1, {}, ValueType::I32}`
- `mkfifo`：`int mkfifo(const char*, mode_t)` → `{2, false, false, 1, {}, ValueType::I32}`
- `mknod`：`int mknod(const char*, mode_t, dev_t)` → `{3, false, false, 1, {}, ValueType::I32}`
- `tolower` / `toupper`：`int fn(int)` → `{1, false, false, 1, {}, ValueType::I32}`
- `bcmp`：`int bcmp(const void*, const void*, size_t)` → `{3, false, false, 1, {}, ValueType::I32}`

## 2. 允许修改的文件白名单

- `lib/abi/NativeExternalPrototype.cpp`
- `tests/native_register_interface_test.cpp`（补充批量断言单测）

## 3. 验收标准

1. `ninja -C build native_register_interface_test && ./build/bin/native_register_interface_test` 全过（exit 0）；
2. `ninja -C build notdec-native-llvm` 编译通过；
3. 在 `/tmp/test-fix-ext-proto-batch2/` 用本 worktree 的 `notdec-native-llvm` 复跑 `O2/cat`（复用 `/sn640/NotDec-bin2llvm-Bench/snapshots/coreutils/clang22/O2/cat/cat.gtirb`），确认：
   - `opt -passes=verify` 通过；
   - `rpl_copy_file_range`（`FUN_36d0`）完整恢复 6 参并传入 `@copy_file_range`；
   - `xalignalloc` 恢复 2 参并调用 `@aligned_alloc`；
   - 运行 `./scripts/native-sem-equiv-verify.py` 验证 `O2/cat` 中的 `rpl_copy_file_range` 与 `xalignalloc` 不再因丢参报 `NEQ`（显著减少 `O2/cat` 的 `NEQ` 且 0 退化）！

## 4. 审计与验收结果

- **改动文件**：`lib/abi/NativeExternalPrototype.cpp`（+32，新增 24 项标准 POSIX/glibc 原型）、`tests/native_register_interface_test.cpp`（+62，新增 `testPosixBatch2ExternalPrototypes`）。
- **独立复跑单测**：`./build/bin/native_register_interface_test` 退出码 `0`（全过）。
- **代表 case 复跑（`O2/cat`）**：
  - `opt -passes=verify` 退出码 `0`；
  - `rpl_copy_file_range`（`FUN_36d0`）恢复完整 6 参并直调 `@copy_file_range`，Alive2 由 `NEQ` 转为 **`EQ`**（0.97s）；
  - `xalignalloc`（`FUN_5980`）恢复完整 2 参并直调 `@aligned_alloc`，Alive2 由 `NEQ` 转为 `TIMEOUT`（无反例）；
  - `O2/cat` 全二进制 `NEQ` 从 **2 降至 0**（`EQ 16→17`，0 退化）。
