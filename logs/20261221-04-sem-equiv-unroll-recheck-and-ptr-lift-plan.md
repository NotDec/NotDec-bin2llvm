# sem_equiv：Alive2 unroll=0 NEQ 复核与循环指针 SCC 提升修复规划（2026-12-21）

## 用户原始 Prompt（节选）
> 目标：以最新 clang22 语义等价基线中的 84 个 NEQ 为输入，优先处理 12 个 value_mismatch_counterexample：
> - stat::nstrftime（O0/O2/O3/Os，4 处）
> - cp/install/mv O0::get_stat_atime_ns（3 处）
> - dir/ls/vdir O0::print_type_indicator（3 处）
> - dd O0::iread_fullblock（1 处）
> - factor O0::gcd_odd（1 处）

## 1. 根因分析（覆盖 `dd O0::iread_fullblock` 与 `factor O0::gcd_odd`）

两处 `value_mismatch_counterexample` 均已通过机器码反汇编、Ground-Truth IR、反编译 `out.ll` 以及 Alive2 `--unroll=0` 反证确认为 **NotDec-bin2llvm C++ 零语义错误**，根因位于 `sem_equiv` 验证 harness 与 Alive2 `Function::unroll`：

1. **Alive2 `Function::unroll` SSA exit-phi 缺陷（`dd O0::iread_fullblock` stage2 & `factor O0::gcd_odd` stage1/stage2）**：
   - `scripts/config/sem-equiv-default.json:8` 与 `scripts/sem_equiv/verify_alive2.py:90-96` 默认传入 `--src-unroll=2 --tgt-unroll=2`。
   - `/sn640/alive2/ir/function.cpp:578-840`（`Function::unroll`）在 `:600` 仅计算一次 `users = getUsers()`，随后在 `:766-795` 重写循环退出 phi 时存在两类 SSA 缺陷：
     - 嵌套循环（`factor O0::gcd_odd`）：内层循环在 `bb_676e.i` 新建 exit phi `%stack_slot_32.2.i#phi#0` 并更新外层 exit block `gcd_odd_lifted.exit` 后，`users` 表未刷新，导致外层 unroll 漏掉 `%bb_676e.i#2` 入边，目标端错误返回 0（GT 返回 1）。
     - 单循环含外部 merge 前驱（`dd O0::iread_fullblock`）：源端 `#17` 新建 exit phi `%.01#phi#2` 漏掉 `#12 -> #17` break 入边，源端错误返回 0（目标端返回 4）。
   - 在 `--src-unroll=0 --tgt-unroll=0` 下，`factor O0::gcd_odd` 在 stage1（0.04s）直接证明 **EQ**，`dd O0::iread_fullblock` 在 stage2（0.08s）直接证明 **EQ**。
2. **`scripts/sem_equiv/canonicalize.py::apply_ptr_lift` 无法提升循环携带的 `phi ↔ add/sub` 指针链（`dd O0::iread_fullblock` stage1）**：
   - `canonicalize.py:5694-5775` 的 fixpoint 要求 `phi i64` 的所有入边已解析，同时要求 `add/sub` 的基址已解析。对于循环指针推进（`%buf = phi [%ptrtoint, %entry], [%buf_next, %latch]; %buf_next = add i64 %buf, %n`），两者互相等待，导致 `%buf` 无法提升，调用 `@iread` 前残留 `inttoptr i64 %buf to ptr`，在 stage1 中因缺少 provenance 触发 `target_more_undefined`。

## 2. 修复方案与 Soundness 护栏（经独立复审修订）

> **独立复审关键修订**：原草案曾考虑在 `verify_alive2.py` 中对 `unroll>0` 的 NEQ 用 `--src-unroll=0 --tgt-unroll=0` 复核并在 clean EQ 时覆写为 EQ。独立只读复审通过源码与端到端反例证实：Alive2 的 `Function::unroll(0)` 不复制循环体，`sym_exec` 将回边导向 `#sink` 丢弃第 2 轮及之后的路径（`/sn640/alive2/ir/state.cpp:840-848`），因此 `unroll=0` 的 EQ **严格弱于** `unroll=2`，不能反证 `unroll>0` 的 NEQ（否则会将第 2 轮起分叉的真实循环 bug 洗成 EQ）。因此**彻底撤回 `verify_alive2.py` 改动**，保留 100% 严格的 `unroll=2` 判定口径；Alive2 外部 `Function::unroll` 缺陷单独记录待人工决策是否修复 `/sn640/alive2`。

本工单最终收口为**纯 `canonicalize.py` harness bug 修复**，不修改 `verify_alive2.py`、不修改 `include/`、`lib/` C++，不涉及 `Arch2.md` 分析阶段增减，也不放宽任何语义校验 oracle：

1. **`scripts/sem_equiv/canonicalize.py`（`apply_ptr_lift`，`:5478-6050`）**：
   - 在现有 `apply_ptr_lift` 之后增加**循环携带 `phi ↔ add/sub/select` 指针 SCC 乐观提升**（迭代 Kosaraju SCC + 多轮 fixpoint）：
     - 仅将真正含环的 SCC（多节点环或自环）计入 `fix3_scc_lifted` / `fix3_scc_nodes`；
     - 每个候选 SCC 必须有至少一个来自已知 `ptr_of`（非 `null`）的外部种子入边；
     - SCC 内每个 `phi`/`select` 的外部入边必须是已知指针或 `null`/`0`；每个 `add`/`sub` 恰好一侧为已知指针或 SCC 内节点，且 `sub` 禁止 `int - ptr`；
     - **Pointer-taint 护栏（`_compute_ptr_taint`）**：除 `icmp`/`fcmp` 和 ptr 类型结果外，对所有引用已污染整数 token（源自 `ptrtoint`）的指令（含 `and`/`or`/`xor`/`mul`/`shl`/`lshr`/`ashr`/`trunc`/`zext`/`sext`/`freeze`/`call` 等）保守传播 pointer taint，禁止任何 tainted 值或 SCC 外未解析 candidate 被当作 `add`/`sub` 的整数偏移；
     - 保持 LLVM IR 合法性：新 `phi ptr` 紧贴原 `phi i64` 插入（位于块首连续 phi 区），新 `getelementptr i8` 插在原 `add`/`sub` 处，保留原 `i64` 定义不删。
2. **单元测试（`tests/sem_equiv_canonicalize_test.py`）**：
   - 新增循环 `phi ↔ add`、`phi ↔ sub`、`phi ↔ select`、多 SCC 拓扑提升、以及多 phi 插入顺序连续性正例，全部经 LLVM 22 `opt -passes=verify` 强校验（缺失 `opt` 直接抛 `RuntimeError`）；
   - 新增负例：链式及循环 SCC 内的 `int - ptr`、`ptr + ptr`、纯整数无 seed 循环、`phi` 混入非零整数常量、offset 指向 SCC 外未解析 candidate、以及 `and`/`xor`/`lshr` 派生自 `ptrtoint` 的偏移均不得提升。

## 3. 允许修改文件白名单
- `scripts/sem_equiv/canonicalize.py`（`apply_ptr_lift`）
- `tests/sem_equiv_canonicalize_test.py`

## 4. 验收与复审记录
- **单测**：`python3 tests/sem_equiv_canonicalize_test.py` → **48/48 passed，0 failed**（退出码 0，覆盖链式/循环 SCC 的 `and`/`xor`/`lshr`/任意位宽 `ptrtoint`+`zext`/复合 `ptrtoint` 常量表达式等全部负例）。
- **定向验证（`dd O0::iread_fullblock`, `FUN_5440`）**：
  - `apply_ptr_lift` 消除循环指针 `inttoptr`：**1 → 0**（`fix3_scc_lifted=1, fix3_scc_nodes=2, fix3_inttoptr_eliminated=1`）；
  - stage1 不再报 `target_more_undefined` / provenance 失败（与 stage2 同样命中外部 `/sn640/alive2/ir/function.cpp:578-840 Function::unroll` exit-phi 缺陷，需在外部 Alive2 修复）。
- **Alive2 外部缺陷备忘（覆盖 `dd O0::iread_fullblock` 与 `factor O0::gcd_odd`）**：
  - `/sn640/alive2/ir/function.cpp:600, 766-795`（`Function::unroll`）在循环展开期间未刷新 `users` 且对含外部 merge 前驱的 exit phi 漏边；不在本仓库范围，待用户决定是否修复并重编外部 Alive2。

## 5. 外部 Alive2 更新与修复验收记录（2026-12-22）

- **决策**：先拉取 GitHub 上游最新 `origin/master`，再修复 `Function::unroll` 并重编 `/sn640/alive2/build/alive-tv`。
- **实施结果（`/sn640/alive2` 分支 `local-llvm22-unroll`，commit `9d6f433a`，基于 `origin/master` `6f298a47`）**：
  1. 切换至 `origin/master` `6f298a47` 并保留最小 LLVM 22.1.0 兼容补丁（`CMakeLists.txt`、`llvm_util/llvm2alive.cpp`、`llvm_util/known_fns.cpp`、`llvm_util/llvm_optimizer.cpp`）；上游 `6c6aa1bf`（`#1314`）已直接修复 `factor O0::gcd_odd`。
  2. 修复 `ir/function.cpp` 中 `Function::unroll` 在单循环 exit merge 块含外部 merge 前驱时漏边的 exit-phi 构造缺陷（沿完整 CFG 前驱递归物化 exit 值，异常/环回退至 memory spill），经独立只读 `dsh` 复审 **APPROVE**。
- **验证**：
  - `ninja -C /sn640/alive2/build alive-tv` 编译通过（退出码 0）；
  - Alive2 `tests/alive-tv/loops` **74/74 全部通过**；
  - 默认 `--src-unroll=2 --tgt-unroll=2` 下：`dd O0::iread_fullblock`（stage1 **EQ**, 12.532s）、`factor O0::gcd_odd`（stage1 **EQ**, 0.270s）。
