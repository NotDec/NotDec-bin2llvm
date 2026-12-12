# 将语义等价验证集成到 `NotDec-bin2llvm-Bench` 与 `PROGRESS.md` 规划

- **日期**：2026-12-12
- **前置依赖**：`20261212-07-sem-equiv-repo-integration-plan.md`（`/sn640/NotDec/external/NotDec-bin2llvm/scripts/native-sem-equiv-verify.py` 已就绪并通过独立验收）
- **目标仓库**：`/sn640/NotDec-bin2llvm-Bench/`（严禁破坏现有 `gcc13` 428 case 流程与 `PROGRESS.md` 中既有 `## coreutils (gcc13)` 和 `## bench2-large` 区块）
- **目标**：在 `NotDec-bin2llvm-Bench` 接入基于 `NotDec-bin2llvm/scripts/sem_equiv/` 的 Clang 22 coreutils GT 构建与末尾语义比较阶段，使 `PROGRESS.md` 同步汇报函数级语义不一致数量，且每次 run 目录产出具体不一致函数与诊断信息。

## 1. 新增与改造内容

### 1.1 Clang 22 Coreutils GT 构建与导入脚本（`scripts/build_coreutils_clang_gt.py`）
- 调用 `/sn640/NotDec/external/NotDec-bin2llvm/scripts/sem_equiv/clang_gt_wrap.sh` 编译 `/sn640/coreutils`（副本 out-of-tree 构建，不污染 `/sn640/coreutils`）；
- 支持 `--opts O0,O2`（默认可扩展至 `O0,O2,O3,Os`）与 `--bins dirname,basename,...`（支持指定子集或 `--all` 全量构建）；
- 按 Bench 目录规范落盘：
  - `binaries/coreutils/clang22/<opt>/<prog>`（`strip --strip-all` 产物，NotDec 唯一二进制输入）；
  - `debug-info/coreutils/clang22/<opt>/<prog>.debug`（`objcopy --only-keep-debug` 产物）；
  - `gt-ir/coreutils/clang22/<opt>/<prog>/gt_manifest.json`（指向对应的 `.gt.bc` 集合）；
  - 更新 `binaries/coreutils/clang22/manifest.tsv`。

### 1.2 在 `scripts/run_coreutils_bench.py` 末尾挂载语义比较阶段
- 新增可选参数 `--sem-equiv`（以及 `--sem-equiv-workers`、`--sem-equiv-smt-to`、`--sem-equiv-tool` 默认指向 `/sn640/NotDec/external/NotDec-bin2llvm/scripts/native-sem-equiv-verify.py`）；
- 当 `--sem-equiv` 开启且当前 case 存在对应的 `.debug` 与 `gt_manifest.json`（且 `verify_ok == True`）时，在 `lift + verify + audit` 之后自动调用 `native-sem-equiv-verify.py`：
  - 输出到 `cases/<compiler>/<opt>/<prog>/sem_equiv/{sem_equiv.json, sem_equiv.md}`；
  - 将 `sem_eq`, `sem_neq`, `sem_timeout`, `sem_error`, `sem_skip`, `sem_ready` 写入该 case 的 `status.json`。
- 保留不传 `--sem-equiv` 时的原有行为 100% 不变（向下兼容 `gcc13` 流程）。

### 1.3 汇总与 `PROGRESS.md` 更新（`scripts/summarize_run.py` + `scripts/update_progress.py`）
- `summarize_run.py`：
  - 在 `summary.tsv` 增加 `sem_ready`, `sem_eq`, `sem_neq`, `sem_timeout`, `sem_error` 列（无语义数据时留空或 `-`，不破坏旧 run 解析）；
  - 当 run 包含语义数据时，额外生成 `runs/<run_id>/sem_equiv_report.md` 与 `sem_equiv_summary.json`，按 case 与函数维度列出**所有 `NEQ` 函数的具体名称、地址、失败类别与 Alive2 诊断片段**。
- `update_progress.py`：
  - 保留既有 `## coreutils (gcc13)` 与 `## bench2-large` 区块原样不变；
  - 支持 `--clang-run <run_id>`（或自动检测最新带 `clang22` 语义数据的 run），在 `PROGRESS.md` 中新增/更新 `## coreutils (clang22, 语义等价验证)` 区块：
    - 顶部摘要报告总函数数、`EQ`、`NEQ`（函数语义不一致总数）、`TIMEOUT`、`SKIP`、以及指向该 run `sem_equiv_report.md` 的链接；
    - 表格按 Binary × `O0 / O2`（及后续 `O3 / Os`）展示每个 case 的语义状态（如 `✅ 0 neq (EQ/Ready)` 或 `⚠️ N neq (EQ/Ready)`）及主要不一致函数名。

## 2. 端到端验收标准

1. 用 `scripts/build_coreutils_clang_gt.py` 导入 6 个试点 coreutils × `{O0, O2}` = 12 个 `clang22` case（可复用已编译好的 `.gt.bc`/二进制或通过脚本干净生成）；
2. 运行 `scripts/run_coreutils_bench.py --compiler clang22 --opts O0,O2 --sem-equiv ...` 完成全部 12 个 case 的 lifting + 末尾语义验证；
3. 运行 `scripts/summarize_run.py` 和 `scripts/update_progress.py`，确认：
   - `runs/<run_id>/sem_equiv_report.md` 正确列出所有 `NEQ` 函数的详细信息；
   - `PROGRESS.md` 中 `## coreutils (gcc13)` 和 `## bench2-large` 保持原样无损，同时新增的 `## coreutils (clang22, 语义等价验证)` 准确汇报语义不一致数量与明细链接；
4. 不 git commit / push。
