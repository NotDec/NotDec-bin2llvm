# clang22 剩余待决策 NEQ 聚类（C7 / C8 / C9）根因与路线决策规划（2026-12-22）

## 用户原始 Prompt（节选）
> 等待 C1+C3/C2 复审和全量基线期间，请并行推进两件记录/准备事项：
> 1. 旧基线预研中的待决策项 C7（secure_zero_memory 常量函数指针全局）、C8（stty::screen_columns×2 多逃逸子对象）、C9（Os/factor::factor_using_pollard_rho 递归 wrapper+聚合返回）请写清根因、候选路线与建议，尽快追加到 worktrees/messages.md（C10 O0/od::print_*×4 已有路线 B hints 验证，可注明不重复决策）；不要只留在口头。

> **说明（C10 不重复决策）**：`O0/od :: print_{s_char,char,s_short,short}`（×4，C10）与 `O2/O3/Os du :: call_addfn`（×3）已按既定路线 B 完成 `--semantic-hints` 独立维护（`configs/semantic-hints/clang22-route-b/`）与定向验证（7/7 消除 NEQ：5 EQ + 2 SMT TIMEOUT，0 NEQ），不再重复提请决策。

---

## 一、C7：`O0/cksum :: secure_zero_memory` 与 `O0/b2sum :: secure_zero_memory`（合计 2 处 `target_more_undefined` NEQ）

### 1. 根因分析
- **现象**：GT IR 通过只读函数指针全局 `@secure_zero_memory.memset_v = internal constant ptr @memset` 加载函数指针并做间接调用 `call ptr %3(ptr %dst, i32 0, i64 %len)`（源码通过 `volatile` 函数指针防编译器删清零）；lifted IR 经 `canonicalize.py:9559`（v2b `instcombine,dce`，仅在 lifted 侧执行）折叠为直接调用 `@llvm.memset.p0.i64(ptr align 1 %dst, i8 0, i64 %len, i1 false)`。
- **Alive2 不一致**：GT 侧是 opaque 间接调用（允许 `dst == null` 且 `len == 8` 等任意输入），TGT 侧是 `llvm.memset`（对 `null` 解引用触发 UB），导致 `target_more_undefined`。
- **源码定位**：
  - `scripts/sem_equiv/canonicalize.py:3377-3422`（`strip_text` 已剥除 `volatile`）；
  - `scripts/sem_equiv/canonicalize.py:828-913`（`fold_relro_got_function_loads` 仅折叠 ELF RELRO `.got` 槽，不处理内部 `constant ptr @fn` 全局）；
  - `scripts/sem_equiv/canonicalize.py:7391, 9559, 9589-9637`（v2b 仅跑在 lifted 侧；v2c `called_families` 仅匹配直接 libc/intrinsic 调用）。

### 2. 候选路线
- **路线 A（推荐，canonicalize 双侧对称折叠 `constant ptr @fn` 全局 load）**：
  - 在 `canonicalize.py` 对 GT 与 lifted 两侧对称执行“从只读 `constant ptr @fn` 全局加载函数指针 → 直接调用 `@fn`”的折叠（与现有 RELRO GOT 函数指针折叠语义对称，且严格要求全局具备 `constant` 属性、初始值为具名函数指针、零写访问），随后双侧均通过 v2c 的 `memset ↔ llvm.memset` 对齐。
  - 优点：不放宽 Alive2 oracle、双侧语义完全等价（常量全局 load 恒返回 `@memset`），改动小且通用。
  - 风险：仅适用于可证明只读的 `constant` 函数指针全局；需用护栏禁止折叠可变全局。
- **路线 B（禁止 lifted 侧把间接调用/直接 `@memset` 折叠成 `llvm.memset`）**：
  - 在 v2b 或 canonicalize 保留 `@memset` 直接调用不转 intrinsic，但 GT 侧仍是间接调用 `call ptr %3(...)`，双侧调用形式仍不匹配，除非同时做路线 A 的常量全局折叠。
- **路线 C（暂缓/标注为 `volatile` 防优化特例）**：
  - 保留该 1 处 NEQ，不动 canonicalizer。

### 3. 建议
推荐 **路线 A**（双侧对称折叠 `constant ptr @fn` 内部只读全局 load + 严格 `constant` 护栏）。

---

## 二、C8：`O0/stty :: screen_columns`、`Os/stty :: screen_columns` 与 `O0/Os touch :: date_relative`（合计 4 处 `target_more_undefined` NEQ，含 N2）

### 1. 根因分析
- **现象**：
  - `O0/stty :: screen_columns`：GT 存在 **2 个独立逃逸 alloca**（`%winsize` 8B 传给 `get_win_size`，`i64` 8B 传给 `xstrtol`）；lifted 侧落入单一栈帧 `[40 x i8]`，分别在偏移 `20` 与 `0` 逃逸。`split_nonescaping_stack_slots` 报 `slots_split=0`，Alive2 因源端 object offset 0 vs 目标端 offset 20 判定 `target_more_undefined`。
  - `Os/stty :: screen_columns`：同样为单帧 `[24 x i8]` 上 2 个逃逸偏移（`0` 与 `8`）；C1 已在 `bb4de0d` 修复 `21523` 立即数误符号化（`4cca985` 下转 TIMEOUT）。
  - **N2（`O0/Os touch :: date_relative`，×2，由 `62d3464` 解禁相同聚合返回 `{i64, i64}` 后首次评估暴露）**：GT 有 **2 个独立 16B 逃逸 `alloca %struct.timespec`**（分别传给外部 `parse_datetime`），lifted 侧落入单一 `[56 x i8]` 帧且 2 个逃逸基址位于偏移 `16` 与 `32`（另有 `frame+0` spill 槽），同样被单逃逸子对象上限挡住。
- **源码定位**：
  - `scripts/sem_equiv/canonicalize.py:7946`（`_parse_gt_escaped_alloca` 硬性要求 `len(escaped_offsets) == 1`）；
  - `scripts/sem_equiv/canonicalize.py:7988`（`_plan_escaping_slice` 硬性要求 `len(set(unks)) == 1`）；
  - `scripts/sem_equiv/canonicalize.py:8612-8626`（route-A 逃逸切片仅支持单个 GT 逃逸对象）。

### 2. 候选路线
- **路线 A（推荐，扩展 `canonicalize.py` 现有 route-A 切片至多不重叠逃逸子对象）**：
  - 将 `_parse_gt_escaped_alloca` / `_plan_escaping_slice` 从“单逃逸子对象”扩展为“多不重叠逃逸子对象”：当 GT 有 `k` 个独立逃逸 alloca 且每个分别作为实参传给可匹配的外部调用，lifted 帧上对应的 `k` 个逃逸基址偏移区间互不重叠（且每区间边界/对齐/访问均完全闭合、无跨区动态索引或未知大小逃逸）时，将它们拆分为 `k` 个独立子对象 alloca（每子对象自身偏移归零）。
  - 优点：沿用 `46b7865` 已验证的 soundness 护栏，不改变 C++ lifter 架构，可覆盖一般多局部变量取址函数。
  - 风险：必须严格校验所有子对象区间两两不重叠、无跨对象指针算术、无未知大小逃逸，否则回退原单帧。
- **路线 B（C++ 侧 `stack-frame-rewrite` 按逃逸子对象拆分栈帧）**：
  - 在 native 栈帧重写阶段引入多逃逸对象拆帧分析；涉及 `Arch2.md` 栈帧建模策略与大量非逃逸/别名保守性边界，风险与成本显著高于路线 A。
- **路线 C（暂缓）**：
  - 维持单逃逸子对象上限，保留这 2 处 NEQ。

### 3. 建议
推荐 **路线 A**（在 `canonicalize.py` 扩展多不重叠逃逸子对象切片，配严格区间不重叠与闭合访问护栏）。

---

## 三、C9：`Os/O2/O3 factor :: factor_using_pollard_rho`（合计 3 处 `wrapper_not_inlined` NEQ）

### 1. 根因分析
- **现象**：双层原因叠加：
  1. **递归 wrapper 未内联**：`canonicalize.py:2290-2303` 将自递归调用映射到 `@factor_using_pollard_rho_lifted`，`:4633-4650` `always-inline` 无法展开递归体，`:9305-9306` `gt-tail-inline` 跳过 `self_call`，导致目标 wrapper 留壳调用 `_lifted`（Alive2 判定外部调用 `triggered UB`）。
  2. **底层 C++ 返回槽过近似**：lifted 侧 callee `prime_p` 返回 `{ i8, i32 }`（多寄存器存活被放大进返回聚合）且 caller `extractvalue ..., 1`（`out.ll:4023-4029`），而 GT `prime_p` 仅返回 `i1`，导致 `canonicalize.py:2508-2535`（`_agg_slot0_uses_ok`）因 slot1 被使用而拒绝聚合返回对齐。
- **源码定位**：
  - `scripts/sem_equiv/canonicalize.py:2290-2303, 4633-4650, 9305-9306, 2508-2535`；
  - C++ Phase 2/3 返回寄存器活跃性 / 接口裁剪（`NativeRegisterDemandAnalysis.cpp` / `NativeRegisterInterfaceRewrite.cpp`）。

### 2. 候选路线
- **路线 A（推荐：暂缓，拆分为两步单独立项）**：
  - 第一步先排查 C++ 侧 `Os/factor :: prime_p` 为何将第 2 个返回槽（`i32`）留在返回聚合中（核查是否真实活跃还是假活跃/跨调用透传）；
  - 第二步再单独评估 `sem_equiv` 递归函数自调用重写策略（把递归 wrapper 内部自调用改指外层匹配函数而非 `_lifted`，需确认参数重排与 Alive2 递归语义等价性）。
  - 优点：不仓促改动递归 wrapper harness 或 Phase 2/3 返回槽分析，避免引入回归。
- **路线 B（立即动工同时改 Phase 2/3 与递归 wrapper）**：
  - 改动跨越 C++ 寄存器接口与 `sem_equiv` harness，且仅影响 1 处 `Os` NEQ，投入产出比低、涉及架构级评估。

### 3. 建议
推荐 **路线 A（暂缓，待本轮 P0/P1 批量合流并刷新全量基线后再单独立项）**。

---

## 四、决策结论（2026-12-23）

已与用户确认并清理 `worktrees/messages.md` 对应条目：
- **C7（`O0/cksum` + `O0/b2sum :: secure_zero_memory`，2 NEQ）**：拍板 **路线 A**，立即立项在独立 worktree 中推进（`canonicalize.py` 双侧对称折叠严格只读 `constant ptr @fn` 内部全局 load 为直接调用，配零写护栏）。
- **C8（`O0/stty::screen_columns` + `O0/Os touch::date_relative`，3 NEQ）**：拍板 **路线 A**，立即立项在独立 worktree 中推进（`canonicalize.py` 扩展 route-A 切片至多不重叠逃逸子对象，严格校验区间两两不重叠、无跨区动态索引、访问与对齐闭合，不动 C++ lifter 的平坦栈帧模型）。
- **C9（`Os/O2/O3 factor::factor_using_pollard_rho`，3 NEQ）**：拍板 **路线 A（暂缓）**，后续拆分为两步单独立项（先排查 C++ Phase 2/3 `prime_p` 多出第 2 返回槽根因，再评估递归 wrapper 自调用重定向策略）。

### C7 路线 A 落地记录（`e1c43db`，2026-12-23）
- **改动**：
  - `scripts/sem_equiv/canonicalize.py`：新增 `fold_constant_fnptr_global_loads(ir_text)`，在 v2c 之前对 GT 与 lifted 双侧对称折叠严格只读 `constant ptr @fn` 全局的普通 `load ptr`（拒绝 `global`、`weak`/`linkonce*`/`common`/`extern_weak`/`available_externally`/`appending`/`externally_initialized`/`external`、`dso_preemptable`、`thread_local`、非零 `addrspace`、非函数初值、模块内任何写引用、原子/GEP/非 `ptr` load），按精确 SSA token 边界替换并带独立 `verify_text` 回退护栏；同步修复 `convert_side` 声明清理条件，避免误删仍被全局初始化引用的 `declare ptr @memset(...)`。
  - `tests/sem_equiv_canonicalize_test.py`：新增正例（双侧折叠 + v2c 对齐）、全套负例护栏（含 `dso_preemptable`）与 SSA token 边界单测，并补 `load_tests` 支持 `unittest` 发现。
- **验证**：
  - `python3 -m unittest tests/sem_equiv_canonicalize_test.py`：**158/158 OK**（5.16s）；
  - `O0/cksum :: secure_zero_memory`：`NEQ → EQ`（0.112s），整例 `EQ 87→88, NEQ 1→0`；
  - `O0/b2sum :: secure_zero_memory`：`NEQ → EQ`（0.079s），整例 `EQ 41→42, NEQ 1→0`；
  - 独立复跑 `alive-tv` 两处均 `1 correct transformations, 0 incorrect, 0 errors`。

### C8 路线 A 落地记录（`2bdf1c8`，2026-12-23）
- **改动**：
  - `scripts/sem_equiv/canonicalize.py`：新增 `_parse_gt_escaped_allocas`（保留 `_parse_gt_escaped_alloca` 兼容单对象接口），记录各逃逸 `alloca` 的 `(callee_name, arg_index)` 调用特征；将 `_plan_escaping_slice` 与 `_validate_escaping_slice_ptrtoints` 扩展至多不重叠逃逸子对象，要求 GT 逃逸对象与 lifted 逃逸偏移建立严格 1-to-1 无歧义映射（相同 `(size, align)` 几何或精确 `(callee_name, arg_index)` 双射），并严格校验区间两两不重叠、无跨切片边界的 `load`/`store`/`memcpy`/`call`、`root_align` 与重基址对齐护栏；
  - `tests/sem_equiv_canonicalize_test.py`：补充多逃逸子对象正例（异大小按 callee 匹配、同大小多对象 + 帧外 spill 槽）与负例护栏（区间重叠、跨边界访问、匹配歧义、对齐违规）。
- **验证**：
  - `python3 -m unittest tests/sem_equiv_canonicalize_test.py`：**164/164 OK**（6.19s）；
  - `O0/touch :: date_relative`：**`NEQ → EQ`**（整例 `EQ=63, NEQ=0, VERIFY_FAIL=0`）；
  - `Os/touch :: date_relative`：**`NEQ → EQ`**（整例 `EQ=29, NEQ=0, VERIFY_FAIL=0`）；
  - `O0/stty :: screen_columns`：**`NEQ → TIMEOUT`**（`target_more_undefined` NEQ 清零，整例 `EQ=37, NEQ=0, VERIFY_FAIL=0`）；
  - `Os/stty :: screen_columns`：保持 `TIMEOUT`（整例 `EQ=18, NEQ=0, VERIFY_FAIL=0`，零回归）。
