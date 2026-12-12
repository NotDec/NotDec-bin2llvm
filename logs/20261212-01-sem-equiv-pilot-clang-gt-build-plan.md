# 语义等价验证试点 — 阶段 1：Clang 22 Ground-Truth IR 编译、独立 Debug Info 分离与 NotDec Lifting

- **日期**：2026-12-12
- **工作区**：`/sn640/sem-equiv-pilot/`（独立试点目录，**严禁修改** `/sn640/NotDec-bin2llvm-Bench` 及 `/sn640/NotDec` 源码）
- **目标**：使用 `/sn640/NotDec/llvm-22.1.0.obj/bin/clang` 对 `/sn640/coreutils` 的 6 个代表性工具进行两步非 LTO 编译（`O0`、`O2`，共 12 个 case），产出：
  1. 进入后端 CodeGen 前的源码级 Ground-Truth LLVM 22 IR（`.bc` + `.ll`，含 DWARF debug info，且保证之后不再发生中端优化/函数内联）；
  2. 通过 `objcopy --only-keep-debug` 分离的独立 `.debug` ELF 文件（含 `.symtab` + `.debug_*`）；
  3. 通过 `strip --strip-all` 彻底剥离符号与调试信息的输入二进制 `bin.stripped`；
  4. `ddisasm` + `notdec-native-llvm` 对 `bin.stripped` lift 出的 LLVM 22 IR `lifted.ll` 及其 `verify` / `metrics.json`。

## 1. 试点样本选择（6 个程序 × 2 个优化级别 = 12 cases）

选择覆盖不同控制流与语义特征的 coreutils 工具：
1. `dirname`：体量小、基础字符串/路径切片、无复杂循环；
2. `basename`：指针与字符串边界处理、简单分支；
3. `echo`：环境变量与选项分支、转义字符循环；
4. `base64`：位运算、查表、紧凑循环；
5. `cut`：`switch`/条件分支、缓冲区与动态内存操作；
6. `wc`：多计数器、结构体、统计循环与算术逻辑。

优化级别：`O0`、`O2`。

## 2. 两步非 LTO 编译设计（保证 GT IR 后零内联）

实现一个轻量级编译器包装脚本 `/sn640/sem-equiv-pilot/scripts/clang-gt-wrap.sh`：
- 仅在编译 C 源文件为目标文件（即参数含 `-c` 且输入为 `.c` 文件、目标为 `-o <obj>.o`）时启用两步流程：
  1. **中端产出 GT IR**：调用 `/sn640/NotDec/llvm-22.1.0.obj/bin/clang` 传入原参数（含 `-O0` 或 `-O2`、`-g`）并追加 `-emit-llvm`，输出到 `<obj>.gt.bc`（同时保留在统一目录或与 `.o` 同路径）；
  2. **纯后端 CodeGen**：调用 `/sn640/NotDec/llvm-22.1.0.obj/bin/clang -O<lvl> -Xclang -disable-llvm-optzns -c <obj>.gt.bc -o <obj>.o`（或等价 `llc`），**不重跑中端优化与内联**；
- 其他调用（如 configure 探测、预处理 `-E`、链接阶段）直接透传给 `/sn640/NotDec/llvm-22.1.0.obj/bin/clang`。
- 为避免污染 `/sn640/coreutils` 源码仓库：
  - 若 `/sn640/coreutils` 尚无 `configure`，可拷贝一份到 `/sn640/sem-equiv-pilot/coreutils-src` 再运行 `./bootstrap`（或若网络/gnulib 依赖受限，先检查 `/sn640/coreutils` 内的 gnulib submodule 状态再决定），然后分别在 `/sn640/sem-equiv-pilot/build-O0` 和 `/sn640/sem-equiv-pilot/build-O2` 做 out-of-tree 构建；
  - 构建时只编目标二进制（如 `make src/dirname src/basename src/echo src/base64 src/cut src/wc`），节省时间。

## 3. 产物目录布局

```
/sn640/sem-equiv-pilot/
├── scripts/
│   ├── clang-gt-wrap.sh
│   └── build_and_lift_pilot.py
├── build-O0/                # coreutils out-of-tree build (含各 .gt.bc)
├── build-O2/
└── cases/
    └── <opt>/<prog>/        # opt in {O0, O2}, prog in {dirname, basename, echo, base64, cut, wc}
        ├── bin.unstripped   # 原始链接产物（仅用于对照/调试）
        ├── bin.debug        # objcopy --only-keep-debug 产物
        ├── bin.stripped     # strip --strip-all 产物（NotDec 唯一二进制输入）
        ├── gt_manifest.json # 记录构成该二进制的所有 .gt.bc 路径及其源文件/CU 映射
        ├── bin.gtirb        # ddisasm 产物
        ├── lifted.ll        # notdec-native-llvm 产物
        ├── metrics.json     # notdec-native-llvm 指标
        ├── lift.log
        └── status.json      # verify_ok, residual_reads, wall_sec 等
```

## 4. NotDec Lifting 命令

对每个 `cases/<opt>/<prog>/bin.stripped`：
1. `/sn640/ddisasm/build/bin/ddisasm --threads 1 --ir bin.gtirb bin.stripped`
2. `/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm bin.stripped --all-confirmed --gtirb bin.gtirb --register-ssa-summary --metrics-json metrics.json -o lifted.ll`
3. `/sn640/NotDec/llvm-22.1.0.obj/bin/opt -passes=verify -disable-output lifted.ll`

## 5. 验收标准

1. 12 个 case 全部产出 `bin.debug`、`bin.stripped`、`gt_manifest.json`（至少包含对应 `src/<prog>.gt.bc` 且可用 LLVM 22 `llvm-dis` 正常反汇编）、`lifted.ll`；
2. 抽检 `readelf -S bin.stripped` 确认无 `.debug_*` 与 `.symtab`；
3. 抽检 `readelf -S bin.debug` 确认含 `.debug_info`、`.debug_line` 与 `.symtab`；
4. 12 个 `lifted.ll` 全部通过 LLVM 22 `opt -passes=verify`，并输出一份简洁的 `cases/pilot_build_summary.md`（列出各 case 函数数、verify 状态、residual reads）。
