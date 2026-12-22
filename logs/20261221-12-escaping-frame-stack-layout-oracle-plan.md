# escaping native frame 栈对象布局/尺寸与 sem_equiv 对齐口径规划（待审批，2026-12-21）

> **审批状态**：覆盖 `clang22/O0/{cp,install,mv} :: forget_created`（3 处）与 `clang22/O0/{chgrp,chown} :: {gid_to_str,uid_to_str}`（4 处）共 **7 处 `target_more_undefined` NEQ**，涉及二进制单帧 `alloca` 与 C 源码逐对象 `alloca` 在 Alive2 外部调用模型下的尺寸/偏移差异，需人工拍板处理口径。

## 1. 根因分析

1. **`gid_to_str` / `uid_to_str` ×4（`O0/chgrp`, `O0/chown`）**：
   - GT：`alloca [21 x i8]`（`char buf[INT_BUFSIZE_BOUND(intmax_t)]`），传入外部 `@umaxtostr(i64, ptr)` 后传 `@xstrdup`。
   - Lifted：`lib/passes/stack/NativeStackFrame.cpp:2943-2950` 按整栈帧生成单个 `alloca [40 x i8]`（`sub $0x20, %rsp` + saved RBP 8 字节）；因 base pointer 直接逃逸给外部 `@umaxtostr`，`canonicalize.py::split_nonescaping_stack_slots` 无法拆分，保留 `[40 x i8]`。
   - Alive2 对未知外部调用严格比较 local allocation block size：`[40]` vs `[21]` 报 `Source is more defined than target`。实验验证：仅把 target `alloca` 从 `[40]` 改为 `[21]` 立即 **EQ**（`[24]/[32]/[40]` 仍 NEQ）。
2. **`forget_created` ×3（`O0/cp`, `O0/install`, `O0/mv`）**：
   - GT：局部 `struct F_triple`（`alloca [24 x i8]`，offset 0），初始化 3 字段后传入 `@hash_remove`。
   - Lifted：整帧 `alloca [56 x i8]`，结构体位于 `frame + 8`；即使不拆分，Alive2 仍因 `block size 56 / offset 8` vs `block size 24 / offset 0` 报 NEQ。
   - **附带明确 harness bug**：`scripts/sem_equiv/canonicalize.py:6801-6838, 6920-6935, 7015-7034` 的 `split_nonescaping_stack_slots` 在 `root in base_escape_roots` 时仍把其内部字段 GEP 槽判为可拆，将 `+16/+24` 的初始化 `store` 改写到新 `alloca` 并被 `opt` 误删！该误删 bug 可独立修复（有未知范围 escaping pointer 时禁止拆分其重叠内部 slot），但单修后仍因整帧布局差异保持 NEQ。

## 2. 候选路线（待决策）

- **路线 A（在 `canonicalize.py` 中基于 GT local alloca 尺寸做 escaping 子对象切片/对齐）**：当 target 仅将 escaping frame 的某子区间（已知偏移）传给外部调用且其余字节未逃逸/未读写时，将对应子区间切片为匹配 GT 尺寸的独立 `alloca`（或先修复 `split_nonescaping_stack_slots` 误删并增加 escaping sub-object 对齐规则）。优点：可系统性解决 `gid/uid_to_str`、`forget_created` 等 O0 栈帧对齐假阳性；风险：属于 `sem_equiv` canonicalize 能力/oracle 扩展，需严格证明剩余帧字节不可被 callee 合法访问。
- **路线 B（接受此类 O0 整帧 size 差异为已知 Alive2 限制，仅修 `split_nonescaping_stack_slots` 误删 bug）**：二进制层面无法静态还原 21 字节 vs 40 字节的 C 局部数组精确声明长度，接受其为函数级 Alive2 外部调用模型的已知局限，仅修掉 `split_nonescaping_stack_slots` 误删初始化 `store` 的 bug。
- 请决策采用 **路线 A** 还是 **路线 B**。

## 3. 决策与落地验收记录（2026-12-22，已采用路线 A）

- **决策**：采用 **路线 A**（修复 `split_nonescaping_stack_slots` 误删 bug + 增加带严格 soundness 护栏的 escaping 子对象切片对齐）。
- **实现摘要**：
  - `scripts/sem_equiv/canonicalize.py`：
    1. 区分常量长度 `memcpy/memset/memmove` 逃逸与未知长度逃逸，补齐 frame root/GEP 别名闭包及未知指令保守兜底，禁止在未知长度逃逸起点 `esc_off` 之后拆分重叠内部槽；
    2. 新增 `_parse_gt_escaped_alloca`（严格校验单一逃逸局部 alloca 且逃逸发生在 offset 0，保守拒绝多 alloca、特殊 alloca、向量类型与未识别逃逸，保留 ABI 默认对齐）与 `_plan_escaping_slice`（校验无动态/链式 GEP、单偏移逃逸、区间外无跨界/重叠访问与合法对齐，切片后经 LLVM 22 `opt -passes=verify` 校验）。
  - `tests/sem_equiv_canonicalize_test.py`：新增 15 个正/负例回归单测（总计 86/86 全部通过）。
- **复审与定向复验**：
  - 经独立只读 `dsh` 复审并完成全部 7 项阻塞问题加固；
  - `python3 tests/sem_equiv_canonicalize_test.py`：**86/86 passed，0 failed**；
  - 7 处定向复验（`cp/install/mv :: forget_created`、`chgrp/chown :: {gid,uid}_to_str`）全部 stage1 **EQ**（日志 `/tmp/wt6-verify/summary.json`）。
