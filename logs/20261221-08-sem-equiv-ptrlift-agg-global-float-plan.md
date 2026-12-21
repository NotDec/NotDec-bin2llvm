# sem_equiv：修复 canonicalize 指针槽提升、聚合返回对齐、i1 全局访存与 XMM 浮点参数桥接规划（2026-12-21）

## 1. 根因分析（覆盖 Group D 集群 C2、C3、C4、C5）

在 `runs/latest-clang22` 13 处 `provenance_inttoptr_external_signature` 中，定位到 4 个明确、100% sound 的 `scripts/sem_equiv/canonicalize.py` 缺陷：

1. **C2：`apply_ptr_lift` 中 `_reaches` 方向写反 & load-lift 忽略 `_qualify_slot_store_lift` 失败（`O0/od :: print_s_short`/`print_short`、`O0/[/test :: get_mtime`）**：
   - `canonicalize.py:5598-5615`：`_rev` 建的是 `operand -> result`，算法从 `inttoptr` 操作数沿 `_rev` 前向走，导致 `load -> add/sub -> inttoptr` 无法反向回溯到 `load`。
   - `canonicalize.py:5673-5689`：load-lift **先**插入平行 `load ptr` 并写入 `ptr_of`，**后**调用 `_qualify_slot_store_lift` 且忽略其返回值；当槽上仍有 `store i64`（如 `print_s_short` 递推槽）时，`load ptr` 从 `store i64` 读出丢失 provenance 的指针，Alive2 直接判 UB！
2. **C3：外部 callee 相同聚合返回类型被拒（`O0/[/test :: get_mtime`、`O0/tail :: record_open_fd` 3 处）**：
   - `canonicalize.py:333-335`：`sig_is_simple_for_callee` 无条件拒绝 `is_aggregate_type(gt_sig["ret"])`，即使 `gt_sig["ret"] == lifted_sig["ret"]`（如 `{ i64, i64 }` `@get_stat_mtime`），导致参数 `i64 -> ptr` 无法对齐。
3. **C4：GT `global i1` 声明与 lifted `load i8` 访存宽度冲突（`O2/O3/Os od :: print_float`/`print_double` 6 处首要 blocker）**：
   - `canonicalize.py:1191-1192`：符号化地址 `@input_swap` 时直接采用 GT 的 `global i1` 声明，但 lifted 仍执行 `load i8, ptr @input_swap`，读到未定义高 7 位产生 `poison` 并在分支上触发 UB。
4. **C5：外部 callee 浮点形参 `float`/`double` 无法对齐 lifted 整数 XMM 槽（`O2/O3/Os od :: print_float`/`print_double` 6 处第二 blocker）**：
   - `canonicalize.py:330-332, 344-372, 2688-2727`：`sig_is_simple_for_callee` 拒绝 GT `float`/`double` 参数对齐 lifted 的 `i128`/`i64`/`i32` 整数寄存器槽（如 `ftoastr`/`dtoastr`），导致 `unadapted_callees`。

## 2. 修复方案与 Soundness 护栏

全部属于 **100% sound 的 harness bug 修复**（不放宽任何 oracle、不修改 C++、不涉及 `Arch2.md` 阶段增减）：

1. **C2（`apply_ptr_lift`）**：
   - 修复 `_reaches` 为从 `inttoptr` 操作数沿 `result -> operands` 反向闭包；
   - **Fail-safe load-lift**：在插入平行 `load ptr` 前，必须先校验槽的 store 资格（只有槽上所有 store 都可安全改写为 `store ptr` 或原本就是 `store ptr` 时，才插入 `load ptr` 并改写对应 store；若 `_qualify_slot_store_lift` 失败，绝不插入孤立的 `load ptr`，保守保留原 `i64 + inttoptr` 链，杜绝 `store i64` + `load ptr` 导致的 Alive2 必然 UB！）。
2. **C3（`sig_is_simple_for_callee`）**：
   - 允许 `is_aggregate_type(gt_sig["ret"])` 当且仅当 `gt_sig["ret"] == lifted_sig["ret"]`（返回类型逐字一致无需转换，仅桥接参数）。
3. **C4（`global i1` vs `load i8`）**：
   - 当已符号化的标量全局在 GT 声明为 `global i1`（align 1）且 lifted 侧对其所有访问仅为直接标量 `load i8` / `load i1` / `store i1`（非 `volatile`/`atomic`、无 GEP/数组/聚合、且无任何 `store i8`）时，将 lifted 的 `load i8, ptr @sym` 规范化为 `%tmp = load i1, ptr @sym; %res = zext i1 %tmp to i8`（多个 `global i1` 共享计数器与已用 SSA 名集合防重名；遇 `store i8` 保守跳过不改写）。
4. **C5（XMM 整数槽 → `float`/`double` 外部参数桥接）**：
   - `sig_is_simple_for_callee` 中，当 GT 形参为 `float` 且 lifted 形参为整数位宽 `>= 32`（如 `i32`/`i64`/`i128`），或 GT 形参为 `double` 且 lifted 形参为整数位宽 `>= 64`（如 `i64`/`i128`）时，允许对齐；
   - `_transform_arg` 生成合法两步转换：若宽度大于 32/64 先 `trunc iW to i32/i64`，再 `bitcast i32/i64 to float/double`（精确对应 x86_64 SysV ABI 中 XMM 低 32/64 位传递 `float`/`double` 的硬件语义）。

## 3. 允许修改文件白名单
- `scripts/sem_equiv/canonicalize.py`
- `tests/sem_equiv_canonicalize_test.py`

## 4. 验收与复审记录
- **复审修订**：首轮独立复审指出的 4 项阻塞已全部修复（多 `global i1` 共享计数器与 `%` 前缀防重名、C4 含 `store i8` 保守跳过、C5 `_sysv_wrapper_arg_map` 识别 `XMM/YMM/ZMM` 槽位防参数错位、C2 `_qualify_slot_store_lift` 正向证明 `global ptr` / 至少一条可证明 store 且拒绝无 store / `global i64` 槽）。
- **单测**：`python3 tests/sem_equiv_canonicalize_test.py` → **55/55 passed，0 failed**（退出码 0，全部经 LLVM 22 `opt -passes=verify`）。
- **定向验证（`runs/latest-clang22` `out.ll`，产物 `/tmp/wt4-reverify/`）**：
  - `O0/test :: get_mtime`、`O0/tail :: record_open_fd`：`get_stat_mtime` 成功对齐（`unadapted=[]`），均由 `NEQ` 变为非 NEQ（`TIMEOUT`）；
  - `O2/od :: print_float`、`print_double`：`@input_swap` poison 与 `@ftoastr`/`@dtoastr` UB 全部消除（`i1g=2/0`），由 `NEQ` 变为非 NEQ（`TIMEOUT`）；
  - `O0/od :: print_s_short`：`store i64 + load ptr` UB 消除（`fix3_store_lifted=1, fix3_load_lifted=1`）。
