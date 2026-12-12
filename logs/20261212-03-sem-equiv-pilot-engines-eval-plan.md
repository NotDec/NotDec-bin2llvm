# 语义等价验证试点 — 阶段 3：多引擎语义等价验证对比（Alive2 / Flat-Memory Z3 / 差分执行）

- **日期**：2026-12-12
- **前置依赖**：`20261212-02-sem-equiv-pilot-align-and-layer1-plan.md`（12 个 case 的函数对 `pairs/<opt>/<prog>/<func>/` 已生成并通过 LLVM 22 verify）
- **工作区**：`/sn640/sem-equiv-pilot/engines/` 与 `/sn640/sem-equiv-pilot/reports/`（严禁修改 `/sn640/NotDec-bin2llvm-Bench` 及 `/sn640/NotDec` 源码）
- **目标**：在相同的试点函数对集合上，并行试跑三种语义等价验证引擎，系统对比它们的覆盖率、准确率、误报原因、超时分布与耗时，为后续是否集成以及如何选型提供实证数据。

## 1. 三种试点验证引擎

### Engine A：Alive2 (`alive-tv`)
- 脚本：`/sn640/sem-equiv-pilot/engines/run_alive2.py`
- 使用 `/sn640/alive2/build/alive-tv` 对每对 `(gt.ll, lifted_canon.ll)` 运行：
  - 默认参数：`--disable-undef-input --disable-poison-input --smt-to=15000 --src-unroll=2 --tgt-unroll=2`（并对比开启/关闭 `nopoison` 和 `inttoptr->gep` 折叠的效果差异）；
- 解析输出为统一状态：`EQ`（Transformation seems to be correct）、`NEQ`（Transformation doesn't verify，提取反例摘要）、`TIMEOUT`、`UNSUPPORTED/ERROR`（记录具体报错如 unsupported instruction / signature mismatch / memory model）。

### Engine B：平展内存 Z3 符号执行原型（Flat-Memory SMT）
- 脚本：`/sn640/sem-equiv-pilot/engines/run_flat_z3.py`
- 专门针对 bin2llvm 特点设计的轻量 Python + `z3` LLVM IR 语义等价验证器：
  - **内存模型**：单一 64 位地址空间的平展字节数组 `Array(BitVecSort(64), BitVecSort(8))`（小端序读写），栈 `alloca` 分配互不重叠的符号/固定基址区间，彻底消除 LLVM poison/undef/provenance 误报；
  - **指令覆盖**：常见整型算术/位运算/比较/转换（`add/sub/mul/udiv/sdiv/urem/srem/shl/lshr/ashr/and/or/xor/icmp/select/trunc/zext/sext/ptrtoint/inttoptr/getelementptr/load/store/phi/br/switch/ret`），忽略 `nsw`/`nuw`/`exact`；
  - **外部调用建模**：对每个 `call @ext(args...)` 记录为有序事件 `(callee_name, arg_bvs...)`，返回值用新鲜未解释符号（或相同参数返回相同值的 uninterpreted function），比较两边最终的 **(返回值, 外部调用序列, 非栈全局内存状态)**；
  - **循环处理**：支持有界展开（默认 `k=2` 次循环头访问，超过上限的路径截断并标记为 `BOUNDED_EQ` 以区分无环完全证明 `EQ`）；
  - **超时**：单函数 15s。
- 输出统一状态：`EQ`（无环完全等价）、`BOUNDED_EQ`（有界展开内等价）、`NEQ`（给出 Z3 具体反例模型）、`TIMEOUT`、`UNSUPPORTED`（记录未覆盖指令，如浮点/向量/复杂 indirect call）。

### Engine C：函数级差分执行（Differential Execution / Fuzzing）
- 脚本：`/sn640/sem-equiv-pilot/engines/run_diff_exec.py`
- 选取签名可自动构造测试驱动的函数（整型/指针/C 字符串/简单缓冲区参数，纯函数或仅调用可 stub/安全 libc 函数的函数）：
  - 用 Clang 22 将 `gt.ll`（重命名为 `gt_fn`）和 `lifted_canon.ll`（重命名为 `lifted_fn`）与自动生成的 C 测试驱动链接为一个微型测试二进制；
  - 对每个函数运行多组测试向量（边界值 `0, 1, -1, INT_MIN, INT_MAX`、空串/短串/路径串 `"/a/b/c"`, `"/"`, `""`、随机字节缓冲区等，如 50~100 组）；
  - 捕获信号（SIGSEGV/SIGABRT）并比对返回值与输出缓冲区；
- 输出统一状态：`PASS`（全部测试向量输出一致）、`NEQ`（具体反例输入 + 两边输出差异，0 误报）、`SKIP`（签名/外部副作用过于复杂无法自动 harness）。

## 2. 对比分析与报告产物

生成 `/sn640/sem-equiv-pilot/reports/pilot_comparison.md` 与 `pilot_results.json`，包含：
1. **全局统计总表**：3 种引擎 + Layer 1 在 12 个 case（按 `O0` 和 `O2` 分开汇总）上的 `EQ / BOUNDED_EQ / PASS / NEQ / TIMEOUT / UNSUPPORTED` 数量与平均耗时；
2. **交叉一致矩阵**：例如 Alive2 报 `NEQ` 但 Flat-Z3 报 `EQ` 的函数（揭示 Alive2 的 provenance/UB 误报），以及两者都报 `NEQ` 或 Diff-Exec 复现反例的函数（重点怀疑真实 NotDec lifting 语义 bug！）；
3. **典型 Case 深度剖析**：抽取 3~5 个有代表性的 `NEQ` / `UNKNOWN` 案例，附上 GT IR vs Lifted IR 片段与根因分类（规范化不足 / 引擎局限 / 真实 NotDec 语义偏差）；
4. **技术路线建议**：基于实测数据，给出后续接入 `NotDec-bin2llvm-Bench` 的推荐引擎组合方案。

## 3. 验收标准

1. 三个引擎脚本均可独立运行且退出码为 0；
2. 12 个试点 case 上均完成三种引擎评测，产出 `pilot_results.json` 与 `pilot_comparison.md`；
3. 对任何被标记为 `NEQ` 的函数，报告中必须给出明确差异证据（反例或差异点），且至少抽样人工/脚本复核 3 个 `NEQ` 和 3 个 `EQ` 样本确保结果可信。
