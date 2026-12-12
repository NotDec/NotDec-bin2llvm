# 提升 `scripts/sem_equiv/` 规范化精度：修复 `.plt.got` 解析、`(...)`/变参/noreturn 对齐与非逃逸栈槽拆分

- **日期**：2026-12-12
- **Reviewer 分支 / Worktree**：`fix-sem-equiv-canon-neqs`（`/sn640/NotDec/external/NotDec-bin2llvm/worktrees/NotDec-bin2llvm3`）
- **归属判定**：**验证工具规范化精度改进**（仅改 `scripts/sem_equiv/`，不涉及 `NotDec-bin2llvm` C++ 分析代码与 `Arch2.md`）

## 1. 问题复现与根因分析

对 `20261212-clang22-pilot6-sem-equiv` 中全部 41 例 `NEQ` 逐类溯源后，除 4 例真实 NotDec 外部原型缺失（`fpurge`/`fadvise`，另单修复）外，剩余 **35 例（85%+）** 集中在 `scripts/sem_equiv/` 的 3 个明确可修复短板：

1. **未对齐 `(...)` 变参声明 / `noreturn` callee（~23 例：`nonnull`×6、`xrealloc`×6、`xalloc_die`×6、`__argmatch_die`×2、`xmalloc`、`xcharalloc`、`argmatch_invalid`）**
   - `nonnull` / `xrealloc` 中，GT 为 `declare void @xalloc_die()` + `call void @xalloc_die(); unreachable`，Lifted 为 `declare i64 @xalloc_die(...)` + `%1 = call i64 (...) @xalloc_die(); ret ...`。`canonicalize.py` 此前未把 `(...)` 变参声明与调用对齐到 GT 的非变参声明，且剥离了 `noreturn` 属性导致 Alive2 认为 target 调用 `@xalloc_die` 后继续执行或触发 UB。
   - `xalloc_die` 中，GT 为 `call void (i32, i32, ptr, ...) @error(...)`，Lifted 为 `call i64 (i64, i64, i64, ...) @error(...)`——固定前缀参数类型与返回类型未对齐到 GT 的变参声明。
   - 修复：
     - 在 `canonicalize.py` 对齐 callee 时，支持把 Lifted 的 `(...)` / 固定前缀变参调用与声明统一对齐到 GT 声明（包括 `i64 (...) @xalloc_die()` → `void @xalloc_die()`，以及 `i64 (i64, i64, i64, ...) @error(...)` → `void (i32, i32, ptr, ...) @error(...)`）；
     - 保留/同步 `noreturn` 属性：若 GT 声明（或原 `.gt.bc` 定义）中某 callee 具备 `noreturn`（或后紧跟 `unreachable`），则在 GT 和 Lifted 两侧的该 callee 声明上**同步保留 `noreturn`**（且当 Lifted 调用 `noreturn` 函数后紧跟不可达代码时可保持一致）。

2. **单块扁平栈帧 `alloca [N x i8]` 的非逃逸溢出槽别名假阳性（6 例：全部 6 例 `quotearg_char_mem` 的 `value_mismatch_counterexample`）**
   - `quotearg_char_mem` 中，Lifted 将逃逸局部结构体 `[0..56)` 与非逃逸的调用者溢出槽 `[63..88)`（保存 `%gt_arg0`/`%gt_arg1`/`%gt_arg2`）放在同一个 `%notdec_stack.native = alloca [88 x i8]` 内。
   - 当调用 `@set_char_quoting(ptr %notdec_stack.native, ...)` 时，Alive2 认为未知外部函数有权改写整个 88 字节 `alloca`，从而报“调用后从 `[64..80)` 读回的值可能已被改写”。
   - 修复：在 `canonicalize.py` 中新增保守的**非逃逸栈槽拆分**：
     - 分析 `%notdec_stack.native` 的所有 use：若基址（offset 0）仅作为实参传给某外部调用，且已知被逃逸前缀（或仅检查常量偏移的独立 slot `[off, off+sz)`）：凡是某个常量偏移槽位 `[off, off+sz)` **完全不与任何逃逸指针的偏移重叠（仅限严格位于函数自身参数/寄存器 spill 保存区，即所有对该偏移的访问均为简单 `load`/`store` 且该 GEP 本身从未逃逸、从未被传参/ptrtoint/动态索引）**，将其拆分为独立的局部 `alloca` 并随后跑 `opt -passes=mem2reg` 提成 SSA。
     - Soundness 护栏：只要存在任何非常量索引 GEP（如动态偏移 `add`）或逃逸指针指向该偏移及以上区间，**绝不拆分**，宁可保守保留原样。

3. **`.plt.got` 桩未映射回外部符号名（6 例：`argv_iter_init_argv`×2、`argv_iter_init_stream`×2、`argv_iter_free`×2）**
   - 例如 `O0/wc` 中 `0x2448` 位于 `.plt.got` 段（`ff 25 <disp32>` = `jmp *got_entry(%rip)` 指向 `malloc@GLIBC_2.2.5`），但 `align.py` 仅解析了 `.symtab` 和常规 `.plt`，导致 `@FUN_2448` 未被重命名为 `@malloc`。
   - 修复：在 `align.py` 中解析 `stripped_elf`（或 `debug_elf`）的 `.plt.got` 段：扫描每条 `ff 25 <disp32>`（6 字节指令，RIP 相对目标 `addr + 6 + disp32`），查 `.rela.dyn` 的 `R_X86_64_GLOB_DAT` / `R_X86_64_JUMP_SLOT` 重定位表映射到 `.dynsym` 符号名（如 `0x2448 -> malloc`），纳入 `addr_to_func` 符号表。

## 2. 允许修改的文件白名单

- `scripts/sem_equiv/align.py`
- `scripts/sem_equiv/canonicalize.py`
- `scripts/sem_equiv/verify_alive2.py`（仅在需要透传 `noreturn` 或小配置时）
- 严禁修改任何 C++ 源码、CMake 或 `/sn640/NotDec-bin2llvm-Bench/`。

## 3. 验收标准

1. 在 `/tmp/test-fix-sem-equiv-canon/` 上，用本 worktree 的 `scripts/native-sem-equiv-verify.py` 复测 `O0/base64`、`O2/base64`、`O0/wc`、`O2/wc` 四个代表性 case（直接读取 `/sn640/NotDec-bin2llvm-Bench/runs/20261212-clang22-pilot6-sem-equiv/cases/clang22/<opt>/<prog>/out.ll` 及其对应 `.debug`/`.stripped`/`gt_manifest.json`）：
   - `VERIFY_FAIL == 0`，`error == 0`；
   - `O0/base64` 的 `quotearg_char_mem`、`nonnull`、`xrealloc` 转为 `EQ`（NEQ 从 3 降至 0！）；
   - `O2/base64` 的 `xalloc_die` 转为 `EQ`；
   - `O0/wc` 的 `argv_iter_init_argv`、`argv_iter_init_stream`、`argv_iter_free` 中的 `@FUN_2448` 正确解析为 `@malloc`（并显著降低 `O0/wc` 与 `O2/wc` 的 NEQ 数）；
   - 不得引入任何已有 `EQ` 函数的退化（regression = 0）。

## 4. 审计与验收结果

- **改动文件**：`scripts/sem_equiv/align.py`（+159，新增 `.plt.got` `ff 25 <disp32>` + `.rela.dyn`/`.dynsym` 符号解析）、`scripts/sem_equiv/canonicalize.py`（+808/-30，补齐 `(...)`/变参/`noreturn` callee 对齐与保守非逃逸栈溢出槽拆分）。
- **4-case 独立全量回归对比**（均 `VERIFY_FAIL=0`、`error=0`、**0 例 `EQ→NEQ` 退化**）：
  - `O0/base64`：`EQ 29→32`、`NEQ 3→0`（`quotearg_char_mem`、`nonnull`、`xrealloc` 全转 `EQ`）；
  - `O2/base64`：`EQ 13→15`、`NEQ 3→2`（`xalloc_die` `NEQ→EQ`、`finish_and_exit` `TIMEOUT→EQ`；剩余 2 例 `fadvise`/`fpurge` 已由 `21aa3f6` 修复）；
  - `O0/wc`：`EQ 29→36`、`NEQ 9→1`（`__argmatch_die`、`argv_iter_init_argv`、`argv_iter_init_stream`、`quotearg_char_mem`、`xmalloc`、`nonnull`、`xrealloc` 7 例转 `EQ`，仅余 `avx2_supported`）；
  - `O2/wc`：`EQ 16→21`、`NEQ 7→1`（`argmatch_invalid`、`xalloc_die`、`__argmatch_die`、`argv_iter_init_argv`、`argv_iter_init_stream` 5 例转 `EQ`，仅余 `xcharalloc`）。
