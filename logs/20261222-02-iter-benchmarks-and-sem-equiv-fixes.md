# 2026-12-22 迭代总结：三套静态基准、clang22 全量语义基线、路线 B Hints 与 8 项 P0/P1 修复合流

## 用户原始 Prompt（摘要）
> 1. 在最新 `main` `e29577a` 上重建 `notdec-native-llvm`，确认构建干净。
> 2. 并行刷新三套静态基准：x86_64 `gcc13` 428、AArch64 106、MSVC 165；更新 `runs/latest` 与 `PROGRESS.md`。
> 3. 新建全量 `clang22` coreutils 428 Alive2 语义等价 run（使用最新主二进制和 `/sn640/alive2` 默认 `unroll=2`，无 hints 口径）；保留旧 run `20261221-baseline-clang22-all107-sem-equiv-de452b0`；更新 `runs/latest-clang22` 与 `PROGRESS.md` 并对比旧基线 84 NEQ 分诊。
> 4. 路线 B 7 处（`du O2/O3/Os::call_addfn` ×3、`O0/od::print_{s_char,char,s_short,short}` ×4）独立维护 hints 并做定向验证，单独按“带 hints 口径”汇报。
> 5. 预研剩余 NEQ 聚类（尤其 `target_more_undefined` 未做部分），优先修复下一批明确简单的 NEQ（走独立只读复审 → APPROVE → 合流），待决策项（C7/C8/C9）写计划并登记 `worktrees/messages.md`。

---

## 1. 主二进制重建与快照（`main` `e29577a`）

- 增量构建：`ninja -C build notdec-native-llvm` 退出码 `0`（大小 `615,681,080` B，SHA-256 `26b3152260ba967ff2b069435fd8b929ad624a4c0fa89cc31d56ac4ecde9aad1`），固化不可变快照 `/tmp/notdec-native-llvm-e29577a`。
- 外部 Alive2：`/sn640/alive2/build/alive-tv` 可执行，位于 `9d6f433a`（含 `Function::unroll` exit-phi 修复）。

## 2. 三套静态基准刷新（`de452b0` → `e29577a`，零真实回归）

| 基准 | 新 Run ID | Cases / verify_ok / unknown | 0-read（旧 → 新） | total_reads（旧 → 新） | 变化说明 |
|---|---|---:|---:|---:|---|
| x86_64 `gcc13` | `20261222-postfix-gcc13-all107-e29577a` (`runs/latest`) | 428 / 428 / 0 | 400 → 400 | 266 → 355 (+89) | 427 个不变；`gcc13/Os/df` `2→91` 经只读追查确认为旧 run 复用 2026-12-11 陈旧快照所致（同快照下 `de452b0` 与 `e29577a` 逐字节一致，均 91 reads；见 `logs/20261221-02-agent-override-stale-snapshot-plan.md`） |
| AArch64 | `20261222-postfix-aarch64-all106-e29577a` | 106 / 106 / 0 | 85 → **91 (+6)** | 52 → **25 (-27)** | 8 个 case 改善，0 回归 |
| MSVC x64 | `20261222-postfix-msvc2022-x64-all55-e29577a` | 165 / 165 / 0 | 159 → 159 | 8 → 8 (0) | 0 变化 |

## 3. 全量 `clang22` 428 Alive2 语义等价基线与分诊（无 hints 口径）

- **新 Run**：`20261222-postfix-clang22-all107-sem-equiv-e29577a`（已更新 `runs/latest-clang22` 与 `PROGRESS.md`，保留旧 run `20261221-baseline-clang22-all107-sem-equiv-de452b0`；完整分诊位于 `/tmp/clang22-e29577a-vs-de452b0-triage.md`）。
- **核心结论（零 lifter IR 回归）**：
  1. **5 项已合流命名代码修复**：已评估的旧 NEQ **17/17 证 EQ、0 项留剩**（其余 20 项落入下述 62 个卡死 case 未评估）。
  2. **外部 Alive2 更新**：额外解决 6 项 EQ（`factor O0::gcd_odd`、`join O0/Os::string_to_join_field`、`uniq O0/Os::size_opt`、`tee Os::fwrite_wait`）；`dd O0::iread_fullblock` 落 15s 超时抖动（定向 12.5s EQ）。
  3. **暴露 3 项 `scripts/sem_equiv/canonicalize.py` P0 回归/卡死（均已在本轮修复合流）**：
     - **R1（62/428 cases 1800s SIGKILL）**：`split_nonescaping_stack_slots` 对 alloca-rooted `phi ptr ↔ gep` 环不收敛；
     - **R2（+103 处旧 EQ → 新 NEQ）**：`quotearg_char_mem` ×98 + `quotearg_n_custom_mem` ×5（lifted `out.ll` 逐字不变），因 `46b7865` 拒绝 `call align 16 > GT align 8` 切片；
     - **R3（+41 处旧 EQ → 新 NEQ）**：`triple_free` ×28 + `src_to_dest_free` ×9 + `heap_free`/`file_name_free`/`freebuffer`/`save_to_hold_area`（lifted `out.ll` 逐字不变），因 `62d3464` 拒绝无本地 store 的 trusted 指针槽 load-lift。

## 4. 路线 B 7 处带 hints 定向验证（独立口径，未混入主基线）

- Hints 维护路径：`/sn640/NotDec-bin2llvm-Bench/configs/semantic-hints/clang22-route-b/`（`O2-du.json`、`O3-du.json`、`Os-du.json`、`O0-od.json`），4/4 重新 lift 0 unmatched hints、4/4 LLVM 22 verify OK。
- 定向 Alive2 结果（默认 `unroll=2`）：**7/7 消除 NEQ（5 EQ + 2 SMT TIMEOUT，0 NEQ）**：
  - `O2/O3/Os du :: call_addfn` ×3：**3/3 EQ**（10.07s / 7.71s / 12.45s）
  - `O0/od :: print_s_char, print_char` ×2：**2/2 EQ**（0.40s / 0.42s）
  - `O0/od :: print_s_short, print_short` ×2：**0 NEQ（TIMEOUT）**（多余 `xprintf` 尾参已消除，超时源于循环栈指针槽量化内存公式，等价 SSA 化简后 ~1s 证 EQ）。

## 5. 本轮合流 `main` 的 8 项修复（均经独立只读 `dsh` 复审 APPROVE + 线性 ff-only）

| 序号 | Commit | 聚类 | 覆盖目标 / 修复要点 | 复验结果 |
|---:|---|---|---|---|
| 1 | `d93f8c4` | **C6** | `NativeRegisterPostRewritePeephole` 32/64 位 `part_insert` 指针重组（`O0/df::replace_problematic_chars`） | `native_register_peephole_test` 71/71 pass |
| 2 | `bb4de0d` | **C1+C3** | 整数立即数误符号化护栏（`gt_typed` + PHI/typed 共享过滤 + 常量 `ptrtoint` 不误 taint 栈帧）+ `resolve_address` 已知具名对象优先与 1B 常量保留（8 NEQ） | `cdb_advance_fd`×2/`get_win_size`/`copy_fd`×2 **EQ**；`getenv_quoting_style`×2 消 NEQ |
| 3 | `3a0fc82` | **C4** | `apply_ptr_lift` loop SCC 允许纯整数候选偏移（`Os/tee::fwrite_wait`） | stage1 **EQ** (0.798s)，`inttoptr` 1→0 |
| 4 | `5e85764` | **C5** | 间接调用两阶段无歧义尾参 `DROP` + `musttail` 护栏（`Os/vdir::dirfirst_check`） | stage1 **EQ** (0.464s)，`unadapted` 1→0 |
| 5 | `9f41f7a` | **C2** | GT 内部 `noreturn` 函数体 worklist 保守推导 + 双侧共享声明同步 + 排除 `error`/`error_at_line`/`naked`/`asm`（9 NEQ） | 9/9 目标函数 **EQ** (0.04s–0.44s) |
| 6 | `3ad45a1` | **R1** | `split_nonescaping_stack_slots` Kosaraju SCC 偏移累积环检测 + 单调 worklist + 范围与上限保护（62 卡死 case） | `O0/cat` 12.15s、`O2/du` 33.02s、`O0/cp` 56.26s（原 1800s SIGKILL） |
| 7 | `ac4de7e` | **R2** | `_plan_escaping_slice` 以 `root_align` 为上界且校验 `off % a == 0` / `(off - S) % a == 0` 与 `_MAX_SLICE_ALIGN=4096`（103 NEQ） | `quotearg_char_mem` / `quotearg_n_custom_mem` 及 `46b7865` 护栏全 **stage1 EQ** |
| 8 | `e53f5e6` | **R3** | `apply_ptr_lift` trusted 指针槽 load-lift + 通用 CFG 可达性（含多行 `invoke`/`catchswitch`/`callbr`/引号标签）+ 双向对称别名闭包 + 零 store 外部调用护栏（41 NEQ） | `triple_free` / `src_to_dest_free` / `heap_free` / `save_to_hold_area` 全 **stage1 EQ** (~0.03s) |

## 6. 待决策项登记与收尾状态

- **C7 / C8 / C9** 已建档于 `logs/20261222-01-sem-equiv-remaining-c7-c8-c9-decision-plan.md`（提交 `77309a9`）并登记 `worktrees/messages.md`（注明 C10 已走路线 B hints 验证，不重复决策）。
- 全部 6 个 worktree 槽位均已释放为 `FREE`，`main` 位于 `e53f5e6`（后续补记本日志），下一轮可直接在此基底上重编 `notdec-native-llvm`（纳入 C6）并重跑全量 `clang22` 428 语义等价基准验收。
