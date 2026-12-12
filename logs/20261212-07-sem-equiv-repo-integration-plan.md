# 将函数级语义等价验证功能沉淀至 `NotDec-bin2llvm` 仓库规划

- **日期**：2026-12-12
- **目标仓库**：`/sn640/NotDec/external/NotDec-bin2llvm/`（不修改已有 C++ lifting 源码，仅在 `scripts/` 下新增可复用模块、CLI 入口、默认配置与文档）
- **目标**：把试点验证成熟的“Clang GT IR + 独立 `.debug` + Alive2 两级级联”函数级语义等价验证能力沉淀为 `NotDec-bin2llvm` 仓库内的通用工具，使任何用户或外部脚本都能对任意 stripped 二进制 + lifted IR 直接调用，而不绑定于特定 Benchmark。

## 1. 仓库目录结构设计

```
/sn640/NotDec/external/NotDec-bin2llvm/scripts/
├── config/
│   └── sem-equiv-default.json          # 默认工具路径（LLVM 22, alive-tv）、超时、unroll、级联与放宽策略
├── native-sem-equiv-verify.py          # 顶层可执行 CLI 入口（与现有 scripts/native-*.py 命名规范一致）
└── sem_equiv/
    ├── __init__.py
    ├── README.md                       # 使用说明（如何编 GT IR、分离 .debug、单二进制调用示例）
    ├── clang_gt_wrap.sh                # 通用两步非 LTO Clang 包装脚本（-emit-llvm GT .bc -> -disable-llvm-optzns .o）
    ├── align.py                        # 函数对齐：.symtab + DWARF CU/subprogram + gt_manifest.json <-> lifted.ll
    ├── canonicalize.py                 # 规范化引擎（整合 v2+v2b+v2c 全部逻辑：mem2reg、去 metadata/属性、
    │                                   #   .rodata/.data 基址+偏移符号化、call void 对齐、llvm.mem* 对齐、
    │                                   #   调用点返回值放宽、死参双向投影、指针提升消除 inttoptr、wrapper 内联与 verify）
    ├── verify_alive2.py                # Alive2 两级级联验证器（默认模式优先 -> NEQ 回退 --tgt-is-asm），
    │                                   #   多进程并行、断点续跑、结构化结果与反例摘要
    └── report.py                       # 生成单二进制 sem_equiv.json 与可读 sem_equiv.md（含 NEQ 诊断明细）
```

## 2. 顶层 CLI 接口约定（`scripts/native-sem-equiv-verify.py`）

```bash
scripts/native-sem-equiv-verify.py \
  --lifted <lifted.ll> \
  --debug-elf <bin.debug> \
  --stripped-elf <bin.stripped> \
  --gt-manifest <gt_manifest.json> \
  --out-dir <out_dir> \
  [--config scripts/config/sem-equiv-default.json] \
  [--workers 8] [--smt-to 15000] [--wall-timeout 40] [--unroll 2] \
  [--no-relax-ret] [--no-cascade-tgt-asm] [--resume] [--keep-pairs]
```

- 也支持直接传入 `--gt-bc <single.gt.bc>`（针对单文件/单 TU 小程序，无需手写 `gt_manifest.json`，极大降低外部用户使用门槛！）；
- 输出产物：
  - `<out_dir>/sem_equiv.json`：包含汇总计数（`matched`, `ready`, `skip_complex_abi`, `eq`, `neq`, `timeout`, `error`, `relaxed_ret_count`, `over_pruned_ret_count`）以及逐函数状态、耗时、类别、反例摘要；
  - `<out_dir>/sem_equiv.md`：可读报告，直接列出全部 `NEQ` 函数及其地址、类别、Alive2 报错/反例片段。
- 退出码：执行流程无内部异常时退出 `0`（或支持 `--fail-on-neq` 参数在 CI 中遇到 `NEQ` 返回非 0）。

## 3. 验收标准

1. `scripts/native-sem-equiv-verify.py --help` 正常输出；
2. 独立调用 `scripts/native-sem-equiv-verify.py` 在 `/sn640/sem-equiv-pilot/cases/O2/dirname` 和 `O2/echo` 上运行（退出码 0），产出合法的 `sem_equiv.json` 与 `sem_equiv.md`，结果与试点阶段 C 一致；
3. 独立测试 `--gt-bc` 单文件模式（用一个极简 C 文件经 `clang_gt_wrap.sh` 编译 + `objcopy`/`strip` + `notdec-native-llvm` 端到端跑通）；
4. 不修改 `NotDec-bin2llvm` 任何已有 C++ 源码或现有测试；不 git commit/push。
