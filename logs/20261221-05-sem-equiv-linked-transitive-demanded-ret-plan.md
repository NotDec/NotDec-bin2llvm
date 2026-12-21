# sem_equiv：基于链接二进制与全程序传递闭包的 demanded-ret Oracle 升级规划（待审批，2026-12-21）

> **审批状态**：本规划涉及 `scripts/sem_equiv/canonicalize.py::analyze_demanded` 语义校验 oracle 口径变更（从“扫描全部 GT archive TU 的函数内局部需求”升级为“仅扫描链接进目标二进制的 GT 函数的跨函数传递需求”），按工作流规范**绝不直接合并至 `main`**，在独立 worktree 提交实现、测试与定向复验结果，并登记 `worktrees/messages.md` 等待人工审批。

## 用户原始 Prompt（节选）
> 目标：以最新 clang22 语义等价基线中的 84 个 NEQ 为输入，优先处理 12 个 value_mismatch_counterexample：
> - stat::nstrftime（O0/O2/O3/Os，4 处）
> - cp/install/mv O0::get_stat_atime_ns（3 处）
> - dir/ls/vdir O0::print_type_indicator（3 处）
> - dd O0::iread_fullblock（1 处）
> - factor O0::gcd_odd（1 处）

## 1. 根因分析（覆盖 10 处 `value_mismatch_counterexample`）

全部 10 处均已对照反汇编、Ground-Truth IR、反编译 `out.ll` 及 `NativeRegisterDemandAnalysis` demand dump 确认为 **NotDec-bin2llvm C++ 零语义错误**——Phase 2/3 按 `Arch2.md` 的 `LiveOut ∩ MayBeDefined` 对内部函数做的返回槽裁剪在链接后的完整二进制中是 **whole-program sound** 的（`logs/20261215-01-p0-semantics-and-relro-repatriation-plan.md` 亦已明确确认不应削弱 C++ `LiveOut` 裁剪）。

触发 NEQ 的根因是 `scripts/sem_equiv/canonicalize.py::analyze_demanded`（`:3659-3775`）的两处过度近似，导致 `over_pruned_ret=true`、`decide_unified` 拒绝放宽 GT 返回类型，从而在 lifted wrapper 中填零/截断产生假 `value_mismatch_counterexample`：

1. **未链接的 archive member TU 污染（7 处）**：
   - **`stat::nstrftime`（O0/O2/O3/Os，4 处）**：`stat` 的 `gt_manifest` 包含 321 个 archive TU。其中 `libcoreutils_a-parse-datetime.gt.bc :: debug_strfdatetime` 调用了 `nstrftime` 并观察其低 32 位，但 `parse-datetime` **从未链接进 `stat` 二进制**（`.symtab` 无 `debug_strfdatetime`）。`stat` 二进制中唯一链接调用者 `human_time`（`src/stat.c:659`）忽略返回值，且 `nstrftime` 非 `.dynsym` 导出、无地址取用。
   - **`cp`/`install`/`mv` `O0::get_stat_atime_ns`（3 处）**：`libcoreutils_a-utimens.gt.bc :: utimens` 调用了 `get_stat_atime_ns` 并做 64 位比较（`== 0`），但 `utimens.o` **从未链接进 `cp`/`install`/`mv`**（`.symtab` 无 `utimens`）。三个二进制中唯一链接调用者 `utimecmpat`（`lib/utimecmp.c:273`）只取低 32 位（`int dst_a_ns = get_stat_atime_ns(dst_stat)`）。同文件无未链接 64 位调用者的 `get_stat_ctime_ns` 已正常放宽为 `i32` 并证 **EQ**。
2. **缺少跨函数死返回传递闭包（3 处）**：
   - **`dir`/`ls`/`vdir` `O0::print_type_indicator`（3 处）**：`print_long_format` 两处调用忽略返回值；`print_file_name_and_frills` 一处调用将其 `i1` 返回值累加到局部变量 `width`，但 `print_file_name_and_frills` 自身所有 5 个链接调用点全部忽略其返回值（无地址取用、非导出）。整条 `width` 计算链在全程序中完全不可观察。NotDec Phase 2 正确推出 `LiveOut=0` 裁剪为 `void`，而 `analyze_demanded` 仅做函数内局部扫描（把 `ret` 固定当成全宽需求），误报 `demanded_width=1`。

## 2. 为什么历史注释曾禁用过滤 & 新方案如何避免历史坑

`canonicalize.py:3664-3672` 注释记录了历史教训：
> "Narrowing the scan to a guessed caller set proved unsound in practice (name mismatches silently drop real demand), so no caller-name filtering is done here."

当时的问题在于“按猜测的名字集合做白名单过滤”，一旦发生 static 函数改名、内联/克隆后缀（如 `.isra`/`.constprop`）、或者对齐表遗漏，就会静默漏掉真实链接进来的调用者。

**新方案的 Soundness 设计（严格保守，绝不靠猜名字漏掉真实调用者）**：

1. **精确的已链接函数集合（来自 `debug_elf` `.symtab` + `alignment`，且对不确定情况保守回退）**：
   - 在 `native-sem-equiv-verify.py` 中，从 `args.debug_elf` 的 `.symtab`（`readelf -sW` / `nm`）提取**全部 `STT_FUNC` 实际定义符号名集合** `linked_defs`（包含 `LOCAL` static 函数与 `GLOBAL`/`WEAK` 函数，并做 `.part`/`.cold`/`.isra`/`.constprop` 等编译器后缀归一化，同时合并 `alignment` 中所有 matched/present 的 GT 函数名）。
   - 对于 `bc_paths` 中每个 GT 函数 `fn_name`：
     - 若 `linked_defs` 为空/不可用（例如无 debug 符号），**回退全量扫描**（与现有一致）；
     - 仅当 `fn_name` 明确**不在** `linked_defs`（且去掉 `.llvm.`/`__` 规范化前缀/后缀后也不在）时，才判定该 GT 函数未链接进目标二进制并跳过其函数体（模块级全局变量初始化器 `fn_name is None` 的地址取用仍**始终**扫描，或仅当对应 TU 至少有一个已链接符号时才计入，以保证保守性——建议：模块级 `fn_name is None` 仅在同 bitcode 文件中存在至少一个 `linked_defs` 函数时计入，否则该 archive `.o` 根本没被链接器拉入）。
     - 若 `fn_name` 在 `linked_defs` 中出现（哪怕存在多个同名 static 函数分布在多个 TU），**全部同名函数体都保守扫描**，绝不漏算。
2. **跨函数传递 demanded-ret 不动点（仅对 `ret` 位做跨函数传递，所有其他 sink 保持保守全宽）**：
   - 在每个已链接函数 `F` 内，区分两类对 callee `C` 返回值的观察：
     - **直接可观察 sink（`direct_mask`）**：store、外部/间接/内联汇编调用实参、分支/switch 条件、指针解引用/GEP 基址、除数等——这些直接进入 `demanded_width[C]`；
     - **仅流向 `F` 自身 `ret` 的位（`via_ret_mask`）**：当且仅当 `F` 的 `ret` 自身被需求时才传播。
   - 不动点初始化：
     - 根集合（`main`、`.dynsym` 导出符号、被取地址函数、任何有不可解析/未知 caller 的函数、以及 `linked_defs` 无法确认完全覆盖的符号）的 `ret_demanded[F] = full_width(F)`；
     - 非根内部函数初始 `ret_demanded[F] = 0`。
   - 单调不动点迭代（只增不减，最多 N 轮收敛）：
     - 若 `ret_demanded[F] > 0`，则按 `demanded_bits_in_function`（以 `F` 的 `ret` 需求为 `ret_demanded[F]`）计算 `F` 内所有调用点的需求位，并 `max=` 到对应 callee `C` 的 `ret_demanded[C]`；
     - 任何时候只要 `F` 对 `C` 的返回结果除了 `ret` 之外还有其他可观察 sink，`direct_mask` 立即计入 `ret_demanded[C]`（不依赖 `F` 自身返回值是否被观察）。
   - 若某函数在 `bc_paths` 中有地址取用（来自已链接 TU），强制 `ret_demanded[C] = full_width(C)`。
3. **显式可配置开关与诊断**：
   - 在 `analyze_demanded` 上保持向后兼容默认行为或通过参数 `linked_funcs=None, transitive_ret=False` 控制，在 `native-sem-equiv-verify.py` 中启用，并在 `demanded_map` 输出记录 `filtered_unlinked_callers` 与 `transitive_dead_callers` 审计字段，方便人工审阅每处放宽的完整依据。

## 3. 允许修改文件白名单（仅提交在独立分支，绝不合并 `main`）
- `scripts/sem_equiv/canonicalize.py`（`analyze_demanded` 及 `demanded_bits_in_function`，`:3540-3780`）
- `scripts/native-sem-equiv-verify.py`（提取 `debug_elf` `.symtab` 已链接函数集合并传入 `analyze_demanded`）
- `scripts/sem_equiv/README.md`（更新 oracle 语义说明）
- `tests/sem_equiv_canonicalize_test.py`（补齐正/负单元测试）

## 4. 验收标准与分支实测记录（待审批，未合并至 `main`）

### 4.1 独立只读复审与加固结果
- 经 2 轮独立只读 `dsh` 复审，最终结论 **APPROVE（无阻塞项）**。
- 首轮复审发现的 6 项 soundness/工程缺口已全部修复并加固：
  1. 已链接 data-only TU 的 `STT_OBJECT` 全局定义同步纳入 `linked_funcs` 与模块级 `outside` 地址取用扫描，`address_taken=True` 在两种模式下均强制全宽；
  2. `extract_linked_funcs` 优先使用 `pyelftools`（回退 `readelf -sW` 时强制校验 `Symbol table '.symtab'` 存在），对仅含 `.dynsym` 的 stripped ELF 返回 `None` 触发全量扫描回退，覆盖 `FUNC`/`GNU_IFUNC`/`IFUNC`/`OBJECT` 及 `.lto_priv.N`/`.localalias` 等后缀；
  3. `demanded_bits_in_function` 补齐 `store` 目标地址 SSA、外部/`volatile`/`atomic` `load` 地址 SSA、`ptr` 64-bit full mask、以及 `volatile`/`atomic` 多 store alloca 类型解析与保守回传；
  4. 审计字段拆分为全局 `filtered_unlinked_defines` 与 per-target `filtered_unlinked_call_sites`，连同 `transitive_ret`、`transitive_dead_callers` 透传至 `canonicalize_one_pair` `meta`。

### 4.2 单元测试
- 命令：`python3 tests/sem_equiv_canonicalize_test.py`
- 结果：**55/55 passed，0 failed**（退出码 0）。

### 4.3 10 处受影响函数定向语义复验（使用最新 `runs/latest-clang22` 产物，日志在 `/tmp/wt2-verify/`）

| case | 函数 | demanded_width | relaxed_ret | status |
|---|---|---:|---|---|
| `clang22/O0/stat` | `nstrftime` | 0 | `i64->void` | **EQ** |
| `clang22/O2/stat` | `nstrftime` | 0 | `i64->void` | **EQ** |
| `clang22/O3/stat` | `nstrftime` | 0 | `i64->void` | **EQ** |
| `clang22/Os/stat` | `nstrftime` | 0 | `i64->void` | **EQ** |
| `clang22/O0/cp` | `get_stat_atime_ns` | 32 | `i64->i32` | **EQ** |
| `clang22/O0/install` | `get_stat_atime_ns` | 32 | `i64->i32` | **EQ** |
| `clang22/O0/mv` | `get_stat_atime_ns` | 32 | `i64->i32` | **EQ** |
| `clang22/O0/dir` | `print_type_indicator` | 0 | `i1->void` | **EQ** |
| `clang22/O0/ls` | `print_type_indicator` | 0 | `i1->void` | **EQ** |
| `clang22/O0/vdir` | `print_type_indicator` | 0 | `i1->void` | **EQ** |

10/10 全部由 `NEQ (value_mismatch_counterexample)` 变为 **EQ**。分支已提交并保留在 `worktrees/NotDec-bin2llvm2`（`plan-sem-equiv-linked-demanded-ret`），已登记 `worktrees/messages.md` 等待人工审批。
