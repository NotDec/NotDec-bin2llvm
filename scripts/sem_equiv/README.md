# sem_equiv — 函数级语义等价验证工具

对任意 stripped 二进制的 lifted IR，用 Clang 生成的 GT（ground-truth）IR
做函数级语义等价验证：Alive2 两级级联（默认模式优先 → 仅 NEQ 回退
`--tgt-is-asm`）。工具不依赖特定的 Benchmark 目录：GT bitcode 通过
`clang_gt_wrap.sh` 随任意源码编译产生，`.debug` 通过 `objcopy` 从未剥离
二进制分离。

## 文件一览

| 文件 | 作用 |
|---|---|
| `../native-sem-equiv-verify.py` | 顶层 CLI 入口 |
| `../config/sem-equiv-default.json` | 默认工具路径与验证参数 |
| `clang_gt_wrap.sh` | 两步非 LTO Clang 包装脚本：`clang ... -emit-llvm -o foo.gt.bc` → `clang -O<lvl> -Xclang -disable-llvm-optzns -c foo.gt.bc -o foo.o`；底层 clang 可用 `NOTDEC_REAL_CLANG` 覆盖（默认 LLVM 22 `.../bin/clang`） |
| `align.py` | 由 `.debug` 的 `.symtab` + DWARF CU/subprogram 与 `lifted.ll` 对齐函数（支持 `gt_manifest.json` 与单文件 `--gt-bc` 两种模式） |
| `canonicalize.py` | 一步到位的配对规范化（base + v2 + v2b + v2c）：GT `mem2reg`、去 metadata/严格属性、常量对象基址+偏移符号化、`call void` 对齐、死参双向投影、基于链接 `.symtab` 与跨函数传递闭包的返回值被观察位宽放宽、指针提升消除 `inttoptr`、`llvm.memset/memcpy/memmove` 对齐、wrapper 内联 + `opt -passes=verify` |
| `verify_alive2.py` | Alive2 两级级联验证，多进程并行、原子 checkpoint + `--resume` |
| `report.py` | 生成 `sem_equiv.json` 与 `sem_equiv.md`（含全部 NEQ 的地址/类别/诊断片段） |

## 前置产物（以任意程序 `prog` 为例）

1. 编 GT bitcode（二选一）：

   单 TU 小程序直接用包装脚本编译一次即可拿到 `prog.gt.bc`：

   ```bash
   scripts/sem_equiv/clang_gt_wrap.sh -O2 -g -c prog.c -o prog.o
   # 产出 prog.o（链接用）与 prog.gt.bc（GT IR），随后照常链接得到 prog 本体
   ```

   多 TU 工程：用包装脚本替换构建中的 clang（`CC=.../clang_gt_wrap.sh`），
   并生成 `gt_manifest.json`——`{"build_dir": "<构建目录>", "tus":
   [{"source": "...", "gt_bc": "相对 build_dir 的 .gt.bc 路径"}, ...],
   "direct_objects": [...], "archives": {...}}`（`tus`/`direct_objects`/
   `archives` 条目都可带 `gt_bc`；相对 `build_dir` 按 manifest 文件所在
   目录解析）。

2. 分离 `.debug` 与 stripped（供对齐/常量解析用）：

   ```bash
   objcopy --only-keep-debug prog prog.debug
   strip --strip-all -o prog.stripped prog   # 或 cp+strip 均可
   ```

3. 用本仓库的 lifter 抬升 stripped 二进制：

   ```bash
   LD_LIBRARY_PATH=/sn640/capstone/build /sn640/ddisasm/build/bin/ddisasm --threads 1 --ir prog.gtirb prog.stripped
   build/bin/notdec-native-llvm prog.stripped --all-confirmed --gtirb prog.gtirb \
       --register-ssa-summary --metrics-json prog.metrics.json -o prog.lifted.ll
   ```

## 命令行示例

单文件模式（`--gt-bc`，适合单 TU 小程序）：

```bash
scripts/native-sem-equiv-verify.py \
  --lifted prog.lifted.ll \
  --debug-elf prog.debug \
  --stripped-elf prog.stripped \
  --gt-bc prog.gt.bc \
  --out-dir out/prog
```

多 TU 模式（`--gt-manifest`）：

```bash
scripts/native-sem-equiv-verify.py \
  --lifted prog.lifted.ll \
  --debug-elf prog.debug \
  --stripped-elf prog.stripped \
  --gt-manifest gt_manifest.json \
  --out-dir out/prog \
  --workers 8 --smt-to 15000 --wall-timeout 30 --unroll 2 \
  --keep-pairs
```

常用选项：`--config <json>`、`--no-relax-ret`（关返回值位宽放宽）、
`--no-cascade-tgt-asm`（关级联第二级）、`--resume`（从
`<out-dir>/alive2_checkpoint.json` 断点续跑）、`--keep-pairs`（保留
`<out-dir>/pairs/` 下的规范化模块）、`--fail-on-neq`（有 NEQ 时退出码 1，
CI 用）、`--alive2-cache-dir <dir>`（跨 case 共享的 pair 结果缓存；
按规范化 GT/lifted IR 内容 + 配置 + alive-tv 指纹哈希分桶原子写入，
`alive_invocation_failed` 不缓存）、`--fast-timeout`（非默认快速档：
未显式指定时把 SMT 超时降为 7500ms、墙钟超时降为 15s；默认口径仍为
15000ms / 30s）。默认退出码 0 = 流水线本身完成；逐函数结果见报告。

配置优先级：内置默认 < `--config` 文件 < `SEM_EQUIV_*` 环境变量 <
CLI 参数。环境变量：`SEM_EQUIV_LLVM_BIN_DIR`、`SEM_EQUIV_ALIVE_TV`、
`SEM_EQUIV_CLANG`、`SEM_EQUIV_WORKERS`、`SEM_EQUIV_SMT_TO_MS`、
`SEM_EQUIV_WALL_TIMEOUT_SEC`、`SEM_EQUIV_UNROLL`、
`SEM_EQUIV_CASCADE_TGT_ASM`、`SEM_EQUIV_RELAX_CALLER_DEMANDED_RET`、
`SEM_EQUIV_ALIGN_MEM_INTRINSICS`、`SEM_EQUIV_PROJECT_DEAD_CALLEE_PARAMS`、
`SEM_EQUIV_ALIVE2_CACHE_DIR`。

## 输出

`<out-dir>/` 下：

- `sem_equiv.json`：`summary`（`matched`、`ready`、`skip_complex_abi`、
  `eq`、`neq`、`timeout`、`error`、`VERIFY_FAIL`、`relaxed_ret_count`、
  `over_pruned_ret_count`、级联统计、`cache_hits` 缓存命中数、总耗时；
  基础计数亦镜像到顶层，但 `cache_hits` 仅出现在 `summary` 中）与
  `functions` 逐函数条目（状态、类别、耗时、级联阶段、`relaxed_ret`、
  Alive2 错误行与反例摘要、规范化层级）。
- `sem_equiv.md`：可读报告，`NEQ functions` 一节逐条列出全部 NEQ 的
  函数名、地址、类别与诊断片段，后附全函数状态表。
- `alignment.json`：对齐明细（匹配数/缺失/多余/CRT 跳过）；
  `alive2_checkpoint.json`：续跑断点；`pairs/`：规范化配对模块
  （`--keep-pairs` 时保留）。

逐函数状态：`EQ` / `NEQ` / `TIMEOUT`（SMT 或墙钟超时，非语义结论）/
`ERROR`（Alive2 不支持/崩溃）/ `SKIP_COMPLEX_ABI`（签名无法自动适配）/
`VERIFY_FAIL`（规范化后 IR 未能通过 `opt -passes=verify`）。

## demanded-ret oracle 语义

`native-sem-equiv-verify.py` 在放宽返回值位宽前，先由 `debug_elf` 的
`.symtab` 提取实际链接进二进制的符号集合 `linked_funcs`：优先使用
pyelftools，否则用 `readelf -sW` 并显式确认存在
`Symbol table '.symtab'` 块（仅含 `.dynsym` 的 stripped ELF 不会被
当成权威全集；无 `.symtab` 或解析失败返回 `None` 回退全量扫描）。
提取所有非 `UND` 的 `FUNC` / `GNU_IFUNC` / `IFUNC` / `OBJECT` 符号
（含 LOCAL static 与 GLOBAL/WEAK；未知函数类符号保守纳入而不静默
忽略），保留原名与去掉 `.part.N` / `.cold[.N]` / `.isra.N` /
`.constprop.N` / `.llvm.N` / `.lto_priv.N` / `.localalias[.N]` /
`.clone.N` 后缀的基础名，再合并 `alignment["matched"]` 的全部
`gt_name`，然后调用
`canonicalize.analyze_demanded(..., linked_funcs=linked_funcs,
transitive_ret=True)`：

- 仅扫描名字命中 `linked_funcs` 的 GT define 函数体（同名 static 函数
  分布在多个 TU 时全部保守扫描）；未链接 archive `.o` 的函数体被跳过
  并计入全局诊断字段 `filtered_unlinked_defines`，按目标统计未链接
  调用点数计入 `filtered_unlinked_call_sites`。模块级非函数行（全局
  初始化器中的函数指针取地址）仅在其 bitcode 文件至少有一个已链接
  define，**或**有命中 `linked_funcs` 的全局对象定义（
  `@^@name = ... global/constant ...`，覆盖无 define 函数的已链接
  data-only TU）时扫描。
- `transitive_ret=True` 对 `ret` 位做跨函数单调不动点传递：直接可观察
  sink（store 的存储值与目标地址、load 的外部指针/volatile/atomic
  地址、调用实参、间接调用/内联汇编的全部 SSA 操作数、分支/switch、
  GEP/除余等）立即计入 callee 的返回需求；仅经 `ret` 流出的位在 caller
  自身返回被观察后才传播。指针/未知宽度 SSA 保守按 64-bit 全宽处理；
  非本函数未逃逸 alloca 槽按类型（跳过 volatile/atomic 修饰后）在多
  store 时把 load 需求回传给全部 stored SSA，未知宽度（ptr 等）或
  不可确定 load 需求时保守传全宽。`main`、`.dynsym` 导出、被取地址
  函数以及无内部 body 的函数初始为全宽根。
- 若符号表提取失败或为空，`linked_funcs` 返回 `None`，自动回退到保守
  的全量扫描（所有 GT 函数体都算作潜在 caller 且不被跨函数死返回放宽）。

返回字典每个目标条目附带 `filtered_unlinked_defines`、
`filtered_unlinked_call_sites`、`transitive_ret`、
`transitive_dead_callers` 审计字段；`canonicalize_one_pair` 将
`demanded_ret`、`demanded_width`、`transitive_ret`、
`filtered_unlinked_call_sites`、`transitive_dead_callers` 透传到
`pair_meta.json`。`linked_funcs=None` 或 `transitive_ret=False`
保持旧的局部/全量行为。

## 已知边界

- 仅支持单文件 `--gt-bc` 与 manifest 两种 GT 供给方式；函数按
  `.debug` 的符号地址（`FUN_<hex>`）或符号名与 lifted define 对齐。
- `--stripped-elf` 建议提供：`.rodata`/`.data` 符号化依赖其 section 内容，
  缺省时退化为仅符号的弱解析（不报错，但对齐的常量恢复会变弱）。
- TIMEOUT 是预算耗尽而非反例；大函数建议保持默认 `smt-to 15000` +
  `wall-timeout 30`（约 30s/阶段），级联只对 NEQ 触发第二级。
