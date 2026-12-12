# 语义等价验证试点 — 第二轮（阶段 A）：面向 Alive2 的规范化 v2、调用点返回值放宽与 `--tgt-is-asm` 实测

- **日期**：2026-12-12
- **工作区**：`/sn640/sem-equiv-pilot/`（输出到独立目录 `pairs_v2/`、`tools/canonicalize_v2.py`、`engines/run_alive2_r2.py`、`reports/r2_*`，保留第一轮产物用于对比；**严禁修改** `/sn640/NotDec`、`/sn640/NotDec-bin2llvm-Bench`、`/sn640/NotDec-bin2llvm2`、`/sn640/coreutils`）
- **目标**：收敛到单主力引擎 Alive2，在不改动 Alive2 源码的前提下，先通过规范化 v2 + `mem2reg` + 调用点返回值需求放宽 + 开启 `--tgt-is-asm`，量化评估 Alive2 在 563 个试点函数对上的 `EQ / NEQ / TIMEOUT / UNSUPPORTED_OR_ERROR` 改善幅度，并精确归类剩余需要改 Alive2 C++ 源码才能消除的误报/报错项。

## 1. 针对第一轮 Alive2 瓶颈的四项改进

### 1.1 GT IR 清理与 `mem2reg`
- 对每个抽取出的 `gt.ll`（已 strip debug）：
  1. 运行 `/sn640/NotDec/llvm-22.1.0.obj/bin/opt -passes=mem2reg -S`，消除 O0 下大量局部 `alloca` 导致的内存别名求解超时（第一轮 O0 超时 131 个，O2 仅 1 个）；
  2. 彻底剥离非语义指令/模块 metadata（`!tbaa`, `!prof`, `!noalias`, `!alias.scope`, `!range`, `!nonnull`, `!noundef`, `!invariant.load`, `!llvm.loop` 等，保留必需的模块结构），目标直接清零第一轮 133 个 `ERROR: Unsupported metadata`；
  3. 统一剥离函数定义、参数与返回值、外部 callee 声明上的严格属性（`noundef`, `signext`, `zeroext`, `nonnull`, `noalias`, `readonly`, `writeonly`, `nofree`, `nosync`, `willreturn`, `memory(...)`, `dereferenceable(...)`, `captures(...)` 等），目标清零第一轮 27 个 `parameter_attributes_not_refined`。

### 1.2 `.rodata` / `.data` 基址+偏移表达式符号化
- 在第一轮常量地址符号化基础上，扩展支持：
  - `add i64 %idx, <section_addr>` / `add i64 <section_addr>, %idx`（以及 `sub` / `inttoptr` / `getelementptr` 中出现的段内基址字面量）；
  - 优先匹配 `bin.debug` `.symtab` 中对应地址（或落入其 `[st_value, st_value + st_size)` 区间）的符号（如 `O2/base64` 的 `@b64` / 解码查表），改写为 `getelementptr i8, ptr @sym, i64 %offset` 或 `ptrtoint (ptr @sym to i64)`；
  - 若目标地址位于 `.rodata` 且无独立符号，根据字节内容匹配 GT 中的 `@.str*` / `@__const.*` 全局常量。

### 1.3 按调用点实际使用位宽放宽内部函数返回值
- 实现静态调用点需求分析（扫描 `gt_manifest.json` 中所有 `.gt.bc` 的 `call` 指令）：
  - **禁止放宽的入口**：`main` 以及 `bin.unstripped`/`.dynsym` 中导出的符号；
  - 对其余内部函数 `f`（GT 返回类型为整型 `iW`）：
    - 若在全程序 GT `.bc` 中所有 `call` 均无任何 user → `demanded_ret = void`；
    - 若所有 `call` 的 user 仅消费低 `K` 位（如全部立刻 `trunc iW to iK` 或 `and iW %r, (1<<K)-1`）→ `demanded_ret = iK`；
    - 若找不到任何直接调用点（如仅被间接调用/函数指针取地址）→ 保守设为 `full_gt_ret`（不放宽）；
    - 否则 `demanded_ret = full_gt_ret`。
  - **双向投影统一签名**：
    - 当 `lifted` 返回 `void` 且 `demanded_ret == void`：在 GT 侧包一层薄 wrapper（调用原 GT 函数后 `ret void`），两边统一为 `void`，标记 `relaxed_ret: "iW->void"`；
    - 当 `lifted` 返回 `iL`（`L < W`）且 `demanded_ret` 允许（`demanded_ret == void` 或 `demanded_ret == iK` 且 `K <= L`）：在 GT 侧包一层薄 wrapper（调用原 GT 函数后 `trunc iW to iL` 返回），两边统一为 `iL`，标记 `relaxed_ret: "iW->iL"`；
    - 若 `lifted` 窄于 `demanded_ret`（疑似过剪）：不放宽，标记 `over_pruned_ret: true`，交由 Alive2 报 `NEQ`。

### 1.4 Alive2 第二轮对比评测（`--tgt-is-asm` 对照）
- 在 `pairs_v2/` 全部 `READY` 函数对（含将 `_lifted` 内联进 wrapper 后的单函数模块）上运行 `/sn640/alive2/build/alive-tv`：
  - 配置 1（`r2_default`）：`--disable-undef-input --disable-poison-input --smt-to=15000 --src-unroll=2 --tgt-unroll=2`
  - 配置 2（`r2_tgt_asm`）：在上述参数基础上追加 `--tgt-is-asm`
- 汇总输出 `/sn640/sem-equiv-pilot/reports/r2_alive2_results.json` 与 `/sn640/sem-equiv-pilot/reports/r2_alive2_summary.md`：
  1. 第一轮 vs 第二轮（`r2_default`）vs 第二轮（`r2_tgt_asm`）的 `O0 / O2 / ALL` 对比表；
  2. 返回值放宽统计（多少个函数触发 `relaxed_ret`，其中多少变成 `EQ`，是否有 `over_pruned_ret`）；
  3. 剩余 `UNSUPPORTED_OR_ERROR` 与 `NEQ` 的 Top 失败原因精确计数与代表样本（直接指导下一阶段是否及如何小改 Alive2 源码）。

## 2. 验收标准

1. `tools/canonicalize_v2.py` 与 `engines/run_alive2_r2.py` 退出码为 0；
2. `pairs_v2/` 所有 `READY` 函数对的 `gt_v2.ll` 与 `lifted_v2.ll` 100% 通过 LLVM 22 `opt -passes=verify`（0 `VERIFY_FAIL`）；
3. `reports/r2_alive2_results.json` 与 `reports/r2_alive2_summary.md` 覆盖全部 563 个 `READY` 函数对，并清晰列出剩余 Top 报错与 Top NEQ 类别及样例。
