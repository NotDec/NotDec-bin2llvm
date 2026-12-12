# 语义等价验证试点 — 阶段 2：函数对齐、IR 规范化与 Layer 1 结构一致性检查

- **日期**：2026-12-12
- **前置依赖**：`20261212-01-sem-equiv-pilot-clang-gt-build-plan.md`（12 个试点 case 已生成 `bin.debug`、`bin.stripped`、`gt_manifest.json`、`lifted.ll`）
- **工作区**：`/sn640/sem-equiv-pilot/tools/`（严禁修改 `/sn640/NotDec-bin2llvm-Bench` 及 `/sn640/NotDec` 源码）
- **目标**：利用 `bin.debug`（仅在验证/对齐阶段使用），实现 Lifted IR 与 GT IR 之间的精确函数对齐、符号/常量地址规范化、ABI 包装生成，并产出 Layer 1 结构与接口一致性报告。

## 1. 核心模块设计

### 1.1 函数对齐（`align_functions.py`）
- 读取 `bin.debug` 的 `.symtab`（`STT_FUNC`）与 DWARF `.debug_info`（`DW_TAG_compile_unit` + `DW_TAG_subprogram`），建立：
  `func_addr (hex) -> { name, linkage_name, size, cu_file, gt_bc_path }`
- 扫描 `lifted.ll` 中所有 `define ... @<name>(...)`：
  - 对 `@FUN_<hex>` 按地址查表匹配；
  - 对已有符号名（如 `@main`）直接按名称 + 地址核对；
  - 过滤 CRT 启动胶水函数（`_start`, `deregister_tm_clones`, `register_tm_clones`, `__do_global_dtors_aux`, `frame_dummy`, `_init`, `_fini`），单独归类统计。
- 输出每个 case 的 `alignment.json`：
  - `matched`：1-to-1 对齐的 `(lifted_name, gt_name, gt_bc_path, addr, size)`；
  - `missing_in_lifted`：GT 中存在且编译进了二进制、但 Lifted IR 缺失的函数；
  - `extra_in_lifted`：Lifted IR 中存在但无 GT 对应的非 CRT 函数（例如误拆分/冷片段）。

### 1.2 地址与符号规范化 + ABI 适配（`canonicalize_pair.py`）
针对每个对齐后的函数对 `(gt_func, lifted_func)`，生成可供后续 SMT/差分引擎直接消费的独立对文件 `pairs/<opt>/<prog>/<func_name>/{gt.ll, lifted_canon.ll, pair_meta.json}`：
1. **抽取单函数 GT IR**：用 `/sn640/NotDec/llvm-22.1.0.obj/bin/llvm-extract -func=<gt_name> -S <gt.bc>`（同时保留引用的 globals/string constants，并剥离 DWARF metadata `!dbg` 避免干扰验证器）。
2. **裸虚拟地址符号化（基于 `bin.debug` + `bin.stripped` 的 section 内容）**：
   - 建立 `bin.debug` 中所有全局对象符号（`.data`/`.bss`/`.rodata`）地址表；
   - 解析 `lifted.ll` 中指向 `.rodata` 的整型常量（如 `i64 21739`）与指向 `.data`/`.bss` 的 `inttoptr (i64 <addr> to ptr)`：
     - `.rodata` 字符串常量：从 `bin.stripped` 读出字节内容，与 GT IR 中的 `@.str*` 常量按字节内容精确匹配并替换为对应 `@.str*`；
     - `.data`/`.bss` 全局变量：按 `.symtab` 映射回 GT IR 中的 `@global_name`；
     - 内部函数引用 `@FUN_<hex>`：替换为对应 GT 函数名 `@<gt_callee>`。
3. **清理与标准化**：
   - 剥离 `!notdec.*` 自定义 metadata、移除空操作 `@notdec.register.native_frame.keep` 调用（或其声明改为无副作用）；
   - 生成一份 `lifted_nopoison.ll`（剥离 `nsw`/`nuw`/`exact`/`disjoint` 标志），同时保留原始标志版本用于对比实验；
   - 尝试轻量折叠 `inttoptr (add i64 (ptrtoint ptr %p to i64), i64 C) to ptr` → `getelementptr i8, ptr %p, i64 C`（用于评估对 Alive2 provenance 问题的改善效果）。
4. **ABI Wrapper / Shim 生成**：
   - 按 x86-64 System V ABI（整数/指针参数依次 `RDI, RSI, RDX, RCX, R8, R9`；浮点 `XMM0..7`；返回值 `RAX`/`XMM0`），自动生成与 `gt_func` 签名完全一致的包装函数 `@<gt_name>_lifted_wrapped`，内部调用 `@<gt_name>_lifted` 并做必要的 `ptrtoint`/`inttoptr`/`trunc`/`zext` 适配；
   - 同步对齐外部 callee 声明（如把 lifted 中 `call i64 @strcmp(i64, i64)` 适配为与 GT 一致的 `call i32 @strcmp(ptr, ptr)`）。
   - 用 LLVM 22 `opt -passes=verify` 校验每一个生成的 `gt.ll` 和 `lifted_canon.ll`。

### 1.3 Layer 1 结构与接口一致性检查（`run_layer1.py`）
对 12 个 case 的所有对齐函数执行快速静态检查：
1. **函数覆盖率**：`matched / (matched + missing_in_lifted)`；
2. **ABI 参数与返回值匹配**：比较 Lifted 函数参数个数/寄存器槽与 GT 签名经 System V ABI 降级后的期望（标注：`OK` / `ARITY_MISMATCH` / `RET_MISMATCH` / `COMPLEX_ABI_SKIP` 如结构体/varargs）；
3. **Callee 集合一致性**：比较符号化后的直接调用目标集合（区分外部库函数与内部函数）；
4. **Global / 字符串常量引用一致性**：比较引用的全局符号与 `.rodata` 字符串集合。

## 2. 验收标准

1. 12 个 case 全部产出 `alignment.json` 和 `layer1_report.json`；
2. 抽取并规范化的函数对中，生成 `lifted_canon.ll` 全部通过 LLVM 22 `opt -passes=verify`（如有暂不支持的复杂 ABI，明确记入 `pair_meta.json` 的 `skip_reason` 而非静默失败）；
3. 汇总输出 `/sn640/sem-equiv-pilot/reports/layer1_summary.md`，清晰展示 12 个 case 的函数对齐率、Layer 1 通过率、以及按类别统计的不一致项与具体函数样例。
