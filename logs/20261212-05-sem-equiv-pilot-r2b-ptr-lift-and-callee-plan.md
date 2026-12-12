# 语义等价验证试点 — 第二轮（阶段 B）：指针类型提升（消除 `inttoptr` 超时）与 `call void` / 死参 callee 对齐

- **日期**：2026-12-12
- **前置诊断**（来自阶段 A 实测 `reports/r2_alive2_summary.md`）：
  - 阶段 A 已将 Alive2 `UNSUPPORTED_OR_ERROR` 从 **234 降到 2**（99.1% 消除），`EQ` 从 **40 提升到 151**（3.8×）；
  - 剩余 **72 个 `NEQ`** 中，58 个是 `call void @ext(i64 ...)` 未对齐到 GT 的 `call <ret> @ext(ptr/i32 ...)`（如 `fdadvise`/`emit_mandatory_arg_note`），14 个是内部 callee 死参裁剪未在 GT 调用点同步投影（如 `set_binary_mode` 调 `__gl_setmode`）；
  - 剩余 **338 个 `TIMEOUT`** 中，抽查仅 7 条指令的无环函数 `O2/base64/locale_charset` 也超时 15s，根因是 `select`/`phi`/`add` 作用在 `ptrtoint` 上再 `inttoptr`，强制触发了 Alive2 极慢的物理地址分配 + provenance 求解器（且 LLVM `instcombine` 不会主动折叠 `inttoptr(select(ptrtoint, ptrtoint))`）。
- **工作区**：`/sn640/sem-equiv-pilot/`（输出到 `pairs_v2b/` 与 `reports/r2b_*`；**严禁修改** `/sn640/NotDec`、`/sn640/NotDec-bin2llvm-Bench`、`/sn640/NotDec-bin2llvm2`、`/sn640/coreutils`）
- **目标**：通过 3 项精准规范化修复，将 Alive2（`--tgt-is-asm`）的 `EQ` 覆盖率大幅拉升、将假阳性 `NEQ` 压到接近真实偏差，并检查剩余 `TIMEOUT` 与 2 例 `getndelim2` crash 的根因。

## 1. 三项核心修复（`tools/canonicalize_v2b.py`）

### 1.1 指针提升与 `ptrtoint`/`inttoptr` 消除（攻克 338 个 TIMEOUT 的核心）
在 `lifted_v2.ll` 内联 wrapper 之后，做一轮迭代不动点重写（保持 100% 位级等价，对所有指向内存的 `i64` 值尽可能恢复为 `ptr`）：
1. **源头识别**：标记所有已知来自指针的 `i64` 值：
   - `%x = ptrtoint ptr %p to i64`（含常量表达式 `ptrtoint (ptr @sym to i64)`）；
   - `select i1 %c, i64 %a, i64 %b`，其中 `%a`、`%b` 均为已知指针（或一方为 `0` 即 `null`）→ 提升为 `%p = select i1 %c, ptr %pa, ptr %pb` + `ptrtoint`；
   - `phi i64 [ %v1, %bb1 ], ...`，其中所有入边均为已知指针或 `0` → 提升为 `phi ptr` + `ptrtoint`；
   - `add i64 %p_int, %off` / `sub i64 %p_int, %off`（当仅一边为已知指针、另一边为整型偏移）→ 提升为 `getelementptr i8, ptr %p, i64 %off`（或 `-off`）+ `ptrtoint`；
   - `icmp eq/ne i64 %p_int, 0` → `icmp eq/ne ptr %p, null`；`icmp eq/ne i64 %p1, %p2` → `icmp eq/ne ptr %p1, %p2`；
   - `inttoptr i64 (ptrtoint ptr %p to i64) to ptr` → 直接替换为 `%p`！
2. 跑一遍 `/sn640/NotDec/llvm-22.1.0.obj/bin/opt -passes='instcombine,dce' -S` 清理残留的死 `ptrtoint` 和冗余转换；
3. 用 `O2/base64/locale_charset` 做冒烟验收：确认其 `lifted_v2b.ll` 中 `inttoptr` 为 0，且 Alive2 在 `< 0.5s` 内证出 `EQ`！

### 1.2 补齐 `call void @ext(...)` 到 GT 外部声明的签名对齐（攻克 ~58 个 NEQ）
- 在 `canonicalize_pair.py` / `canonicalize_v2b.py` 中，修复此前跳过 `call void @callee(...)` 的逻辑：
  - 当 GT 中声明为 `declare <gt_ret> @callee(<gt_args>...)`（`<gt_ret> != void`），而 Lifted 中为 `call void @callee(<lifted_args>...)` 时：
  - 统一改写 Lifted 侧声明为 `declare <gt_ret> @callee(<gt_args>...)`，并把 `call void @callee(...)` 改写为 `%_discard = call <gt_ret> @callee(<adapted_gt_args>...)`（自动对 `i64→ptr` 用 `inttoptr`、对宽整型用 `trunc` 等适配）；
  - 验收样例：`O0/base64/fdadvise`、`O0/base64/emit_mandatory_arg_note`、`O0/base64/clear_ungetc_buffer_preserving_position` 均应由 `NEQ` 转为 `EQ`。

### 1.3 内部 callee 死参调用点双向投影（攻克 ~14 个 `target_more_undefined` NEQ）
- 扫描本 case 的全部 GT `.gt.bc`：对每个内部定义函数 `g`，记录哪些参数在 `g` 的 GT 定义中**完全没有 user**（dead param，如 `__gl_setmode(i32, i32)` 两个参数均无 user）；
- 当在调用方函数 `f` 中遇到对 `g` 的调用，且 Lifted 侧因 NotDec 跨过程死参裁剪省略了 `g` 的死参（导致阶段 2 补了 `0`）时：
  - 在 `gt_v2b.ll` 和 `lifted_v2b.ll` 中同步将 `g` 的声明与调用点投影为去掉死参后的签名（如统一为 `call i32 @__gl_setmode()`）；
  - 验收样例：`O0/base64/set_binary_mode`、`O0/base64/xset_binary_mode` 应由 `NEQ` 转为 `EQ`。

## 2. 全量评测与诊断（`engines/run_alive2_r2b.py`）

- 在全部 563 个 `READY` 函数对上运行 Alive2（仅跑 `--tgt-is-asm` 主配置，加快速度；参数 `--disable-undef-input --disable-poison-input --smt-to=15000 --src-unroll=2 --tgt-unroll=2 --tgt-is-asm`，wall timeout=40s，8 进程并行，支持 `--resume`）；
- 额外复现检查 `O0/cut/getndelim2` 的 `Alive2 crashed (signal)`，记录崩溃栈或报错行；
- 输出 `/sn640/sem-equiv-pilot/reports/r2b_alive2_results.json` 和 `/sn640/sem-equiv-pilot/reports/r2b_alive2_summary.md`：
  1. **Round 1 → Round 2A (`r2_tgt_asm`) → Round 2B (`r2b_tgt_asm`)** 的 `O0 / O2 / ALL` 演进对比表；
  2. 剩余 `NEQ` 的完整分类与逐项样例（重点区分：是否已基本清零假阳性，剩下的有多少是真实语义偏差）；
  3. 剩余 `TIMEOUT` 的特征分布（平均基本块数、是否含循环、是否仍有残留 `inttoptr`）。

## 3. 验收标准

1. `O2/base64/locale_charset`、`O0/base64/fdadvise`、`O0/base64/emit_mandatory_arg_note`、`O0/base64/set_binary_mode` 全部证出 `EQ`；
2. 563/563 `pairs_v2b/` 全部通过 LLVM 22 `opt -passes=verify`（0 `VERIFY_FAIL`）；
3. `reports/r2b_alive2_results.json` 与 `reports/r2b_alive2_summary.md` 完整覆盖 563 个函数对，退出码 0。
