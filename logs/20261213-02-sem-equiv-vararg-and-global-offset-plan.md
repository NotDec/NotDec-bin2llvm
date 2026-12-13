# 提升 `scripts/sem_equiv/canonicalize.py` 精度：变参调用额外实参类型对齐与全局偏移裸地址符号化

- **日期**：2026-12-13
- **Reviewer 分支 / Worktree**：`fix-sem-equiv-vararg-and-global-off`（`/sn640/NotDec/external/NotDec-bin2llvm/worktrees/NotDec-bin2llvm3`）
- **归属判定**：**验证器规范化精度改进**（仅改 `scripts/sem_equiv/canonicalize.py`，不触碰 C++ 源码与 `Arch2.md`）

## 1. 问题复现与根因分析

全量 428-case `clang22` 分诊确认以下两大高频聚类 **NotDec lifting 本身完全正确**，完全属于 `scripts/sem_equiv/canonicalize.py` 假阳性：

1. **变参调用额外实参类型未对齐（172 例：`dup_safer` 135 + `rpl_fcntl_DUPFD` 37）**
   - `O0/b2sum/dup_safer` 中，GT 为 `call i32 (i32, i32, ...) @rpl_fcntl(i32 %0, i32 0, i32 3)`，Lifted 为 `call i32 (i32, i32, ...) @rpl_fcntl(i32 %RDI.arg, i32 0, i64 3)`。
   - 原因：`canonicalize.py` 对齐变参调用时仅把**固定前缀参数**（前 2 个）对齐到 GT 声明类型，而对第 3 个变参（Lifted 默认寄存器宽度 `i64`）没有参照 GT 中对应调用点的实参类型（`i32`）做 `trunc`/`inttoptr` 对齐，导致 Alive2 报 `external_call_ub`。
   - 修复：在对齐变参 callee 调用点时，从 GT 函数体中提取对同一 `@callee` 的调用点实参类型列表（当 GT 中对 `@callee` 的所有调用点同位置变参类型一致，或按出现顺序 1-to-1 对应时），将 Lifted 对应位置的额外变参 `i64` 按需 `trunc`（如 `i64 -> i32`/`i16`/`i8`）或 `inttoptr`（`i64 -> ptr`）对齐到 GT 实参类型。

2. **全局结构体字段偏移裸地址未符号化 + 多返回值结构体调用对齐（24 例：`quotearg_colon` 等）**
   - `O2/[/quotearg_colon`（`FUN_55d0`）中，Lifted 正确用 3 条 `load i128` + 1 条 `load i64` 从 `@default_quoting_options`（基址 57920，大小 56 字节）拷贝结构体到栈上，但地址 `57936`、`57952`、`57968`（即基址 `+16/+32/+48`）落在 `@default_quoting_options` 区间内，目前裸 `inttoptr (i64 57936 to ptr)` 未被改写为 `getelementptr inbounds i8, ptr @default_quoting_options, i64 16`。
   - 同时 `call { i64, i64, i64, i64, i64 } @FUN_51c0(...)` + `extractvalue ..., 0`（GT 中为 `call ptr @quotearg_n_options(...)`）：当 Lifted callee 返回多寄存器 aggregate 且仅槽 0（`RAX`）被使用（其余槽无有效语义差异）而 GT callee 返回单标量/`ptr` 时，规范化将其对齐为单返回值 `call <gt_ret> @<gt_callee>(...)`。

## 2. 允许修改的文件白名单

- `scripts/sem_equiv/canonicalize.py`（不改 C++ 代码、不改 Bench）

## 3. 验收标准

在 `/tmp/test-fix-sem-vararg-global/` 用本 worktree 的 `./scripts/native-sem-equiv-verify.py` 对以下 3 个代表 case 端到端回归验证（直接读取 `runs/20261212-clang22-all107-sem-equiv` 中对应 case 的 `out.ll` 及其 `.debug`/`.stripped`/`gt_manifest.json`）：
1. `O0/b2sum`：确认 `dup_safer` 与 `rpl_fcntl_DUPFD` 由 `NEQ` 转为 **`EQ`**，`VERIFY_FAIL=0`、`error=0`、0 例 `EQ→NEQ` 退化；
2. `O2/b2sum`：确认 `dup_safer` 由 `NEQ` 转为 **`EQ`**，`VERIFY_FAIL=0`、`error=0`、0 例 `EQ→NEQ` 退化；
3. `O2/[`：确认 `quotearg_colon` 由 `NEQ` 转为 **`EQ`**（或全局偏移已完全符号化为 `gep @default_quoting_options`），`VERIFY_FAIL=0`、`error=0`、0 例 `EQ→NEQ` 退化。

## 4. 审计与验收结果

- **改动文件**：`scripts/sem_equiv/canonicalize.py`（+228/-11）。初版曾引入不 sound 的“缺失形参字面量 0 替换”特判（使 `rpl_fcntl_DUPFD` 伪造 `EQ`），Reviewer 审计拦下并经纠偏工单彻底删除，仅保留 4 项 sound 修复：
  1. `_gt_call_tail_types` 变参尾部类型对齐（如 `i64 3 -> i32 3`）；
  2. v2b `apply_fix1` 保留原结果 SSA；
  3. 聚合体返回值 slot0 对齐；
  4. 全局偏移区间符号化回退。
- **3-case 回归验收**（`VERIFY_FAIL=0`，**0 例 `EQ→other` 退化**）：
  - `O0/b2sum`：`EQ 31→35`、`NEQ 7→3`（`dup_safer`、`quotearg_char_mem`、`nonnull`、`xrealloc` 转 `EQ`；`rpl_fcntl_DUPFD` 如实保留 `NEQ`）；
  - `O2/b2sum`：`EQ 11→12`、`NEQ 3→2`（`dup_safer` 转 `EQ`）；
  - `O2/[`：`EQ 11→12`、`NEQ 2→1`（`quotearg_colon` 转 `EQ`）。
