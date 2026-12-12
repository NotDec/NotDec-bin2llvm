# 语义等价验证试点 — 第二轮（阶段 C）：默认模式优先级联 `--tgt-is-asm` 与 `llvm.mem*` Intrinsic 对齐

- **日期**：2026-12-12
- **工作区**：`/sn640/sem-equiv-pilot/`（输出到 `pairs_v2c/` 与 `reports/r2c_*`；**严禁修改** `/sn640/NotDec`、`/sn640/NotDec-bin2llvm-Bench`、`/sn640/NotDec-bin2llvm2`、`/sn640/coreutils`）
- **背景与目标**：
  - 阶段 B 发现 `--tgt-is-asm` 虽能消解部分 provenance `NEQ`，但会强制对全部全局块启用重型地址分配求解，导致已完成指针提升的简单函数（如 `O2/base64/locale_charset`）反而超时（默认模式 0.1s 即 `EQ`）；
  - 同时，阶段 B 剩余 49 例 `NEQ` 中有大量是 GT 使用 `llvm.memset`/`llvm.memcpy`/`llvm.memmove` intrinsic 而 Lifted 调用 `@memset`/`@memcpy`/`@memmove`（如 `mbszero` ×6）。
  - 本阶段验证两项优化在全部 563 个函数对上的效果：
    1. **两级级联调用 Alive2**：先跑默认模式（无 `--tgt-is-asm`）；仅当返回 `NEQ`（且属于 provenance/UB 类）时回退加 `--tgt-is-asm` 二次验证；
    2. **`llvm.mem*` Intrinsic 对齐**：将 Lifted 侧对 `@memset`/`@memcpy`/`@memmove` 的调用（当 GT 侧使用的是对应 `llvm.memset.*`/`llvm.memcpy.*`/`llvm.memmove.*` intrinsic 时）规范化为同名 intrinsic（`isvolatile = false`），或双向统一声明。

## 1. 验收标准

1. `pairs_v2c/` 全部 563 对通过 LLVM 22 `opt -passes=verify`（0 `VERIFY_FAIL`）；
2. `reports/r2c_alive2_results.json` 与 `reports/r2c_alive2_summary.md` 覆盖 563/563；
3. 汇总展示 Round 1 → Round 2A → Round 2B → Round 2C 的完整演进表，以及 `locale_charset`、`mbszero` 的转化情况和剩余 `NEQ` 清单。
