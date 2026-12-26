# 2026-12-25 寄存器静态分析架构重构计划（第 6.5 代底座收口 → 第 7 代单引擎统一）

## 原始 Prompt

> 讨论一下messages里面有什么需要决策的，准备都处理一下
>
> 重新思考和盘点一下，当前的寄存器静态分析的思路，思考一下当前这种透传的方式，相关的文档还有什么值得改进的地方。比如当前2. §6.1 内部函数全寄存器多返回槽与未使用返回字段裁剪问题，如果跳出当前架构的束缚，或者从改进架构的角度考虑有没有更好的方式？
>
> 对，按照这个做吧，但是在某个worktree里面单独的新分支开发，主仓库的子模块那边保留当前的状态，等这次重构完成后，效果对齐当前水平后，再一次性rebase+fast forward。同样，具体执行交给dsh。

---

## 0. 开发约束与对齐基线

- **工作树与分支隔离**：全部开发与提交严格限制在独立 worktree `/sn640/NotDec/external/NotDec-bin2llvm/worktrees/NotDec-bin2llvm1`、新分支 `refactor-reg-analysis-v7`（起点 `cc15ca1`）。主仓库 `/sn640/NotDec/external/NotDec-bin2llvm` 的 `main` 保持原状不动，待全部重构完成并验证对齐当前水平后再一次性 `rebase main` + `merge --ff-only`。
- **执行分工**：Reviewer 负责架构规划、拆单、只读复审、验收、以及 `logs/` / `Arch2.md` / `Terms.md` 文档维护；全部 `include/` / `lib/` / `tools/` / `tests/` 改动交由 `dsh` 执行。
- **对齐基线（`fa11fa5` / `bdd9a12` / `main`）**：
  - `gcc13` coreutils full clean (428 cases)：`428/428` verify OK、`unknown=4`、`reads=1300`、`unobserved=0`
  - `gcc13-aarch64` (106 cases)：`106/106` OK、`reads=25`、`unknown=0`
  - `msvc2022-x64` (165 cases)：`165/165` OK、`reads=8`、`unknown=0`
  - `clang22` coreutils 428 `sem-equiv`：重点对照 0 新增语义回归（EQ 不退化、NEQ 不新增）
  - `bench2-large` 重点：`vim`（`bdd9a12`: `38,602 reads`, `3.73 GiB RSS`）、`python`（`4,850 reads`, 其中 `3,712 / 76.5% unobserved`）、`ffmpeg-libavfilter`（`4,741 reads`）、`ffmpeg-libavcodec`（`742 reads`）
  - `fortune` x86_64/i386 & `hexx64`：LLVM 22 `llvm-as` + `opt -passes=verify` 全通过。

---

## 1. 两阶段重构总路线

### 第一阶段（底座定型：改变“默认全寄存器自由透传”底座）

1. **Step 1-A：Post-Rewrite DRFE/DAE（纯 LLVM IR 级死返回字段 & 死形参不动点裁剪）**
   - 新增独立模块 `lib/passes/register/NativeDeadInterfaceElimination.cpp`，在 `NativeRegisterInterfaceRewrite::finalize()` 尾部简化完成后运行（受 `!Options.Sound` 门控）。
   - 100% 编译器级 sound：仅处理接口可改（`AbiConvention::Internal`、`!isVarArg`、非 pinned、非 `use_empty` 根函数、所有 use 均为同类型非 `musttail` 直接 `CallInst`）的内部函数。
   - 裁剪：无任何调用点 `extractvalue` 的死返回字段、所有调用点 `use_empty` 的标量返回值、`use_empty` 的死形参；配合 `runInterfaceSimplification` 迭代至不动点（上限 8 轮），彻底终结 `python` 76.5% 死返回字段与 `unobserved` 读。
2. **Step 1-B：ABI-First 分层通道（Tier 1 标准 ABI + `throughBits` 直通 vs Tier 2 非 ABI 扩展强准入）**
   - 区分 **IPA-RA 直通保留（`MayBeDefined == 0`，走 `throughBits`，不进签名）** 与 **非 ABI 自定义返回槽（`MayBeDefined == 1 && R ∉ ABI.Outputs`）**。
   - 默认模式（`!Options.Sound`）下：
     - 内部函数返回槽收口至 Tier 1（`Abi.InternalReturnRegisters`，即 ABI Outputs ∪ 罕见改写的 `Unaffected`），禁止将非 ABI caller-saved 临时寄存器（`RCX/RSI/RDI/R8/R9/R10/R11` 等）借普通 `call_out` 观察升格为返回槽并跨函数雪崩传播；
     - 非 ABI caller-saved 入口读采用局部阻断（containment）：仅无条件必观察时升格为形参，条件路径/PHI 诱导的非 ABI 读就地保留为局部 `notdec.partial_read`，切断跨函数形参/返回槽扩散（覆盖 §6.3 / C1 / C9）。
   - 同步评估将 `wt2`（`ExactStackReadSet`）与 `wt3`（vtable 间接调用收紧）的净收益与正交修复纳入或对齐验证。
3. **Step 1-C：第一阶段全量验收**
   - 跑 `fortune`、`hexx64`、`vim`、`python`、`ffmpeg-libavcodec`、`ffmpeg-libavfilter`、`gcc13`/`aarch64`/`msvc` 与 `clang22` `sem-equiv` 验证，钉死第一阶段黄金基线。

### 第二阶段（第 7 代单引擎重构：取消两遍沉重数据流，统一精细分析至 Phase 2）

1. **Step 2-A：前置完备性验证与补齐**
   - 验证局部 SSA 侧 `forwardNativeSpillReloads` + 未逃逸帧槽转发对复杂控制流 callee-saved 保存恢复的 100% 覆盖；
   - 在 `InstCombine` 前保留 `FloatLocal` 轻量写标记。
2. **Step 2-B：把结构效应摘要与外部/间接调用证据推断迁入 Phase 2（已化简局部 SSA 值图）**
   - 在已化简局部 SSA 上按 SCC 直接算 `MayBeDefined / MayBeEntry / MayUseEntry`（零 `StableFlows` 块状态拷贝）；
   - 在局部 SSA 值图上统一做未知外部 / vararg / 间接调用点实参证据推断；
   - 将 Phase 1 的重型 `NativeRegisterSummary` 替换为毫秒级粗粒度函数 mod/ref 预扫。
3. **Step 2-C：拆分瘦身 `NativeRegisterDemandAnalysis.cpp` + 文档更新 + 全量对齐验收**
   - 更新 `Arch2.md`、`Terms.md`；全量对标第一阶段与主仓库基线（质量不退化、性能/内存大幅提升、verify & `sem-equiv` 对齐），准备一次性 `rebase main` + `merge --ff-only`。

---

## 2. 实施与验收记录

### Step 1-A：Post-Rewrite DRFE/DAE（✅ 已通过审计并提交于 `refactor-reg-analysis-v7`）
- 新增 `lib/passes/register/NativeDeadInterfaceElimination.cpp`（390 行）并接入 `NativeRegisterInterfaceRewrite::finalize()`（受 `!Options.Sound` 门控）。
- 审计修补：消除 $O(F \times I)$ 全模块重复扫描，改为每轮单遍构建 `callOrder` + $O(\text{deg}(F))$ `uses()` 稳定排序；`returnTypeChanged` 剥离存活参数 `Attribute::Returned`；删除冗余嵌套索引死分支。
- 验证：`native_register_interface_test`（含 5 条新增正/负/自递归单测）与 `native_register_demand_test` 全量 PASS。

### Step 1-B1：ABI-First 分层通道 — Tier 2 返回槽强准入 + Hard/Soft 观察分级（✅ 已通过审计并提交于 `refactor-reg-analysis-v7`）
- 修改 `lib/passes/register/NativeRegisterDemandAnalysis.cpp`（+145 / -39）：引入 `HardDemand` 与 `CurrentPropagationHard` 两级单调传播；对间接调用、未知外部/vararg 尾参、非 ABI/ReturnEntry 反灌以及 Tier 2 非 ABI `exit` 显式标 Soft；`processCallOut` 对非 ABI caller-saved 寄存器实施 Tier 2 三重强准入（Hard 观察 + Callee Must-Def `MayBeEntry==0` + 非纯 clobber/入口护栏）。
- 验证：`native_register_demand_test`（103 项含 3 条新增单测）与 `native_register_interface_test`（132 项含 1 条端到端单测）全量 PASS。

### Step 1-B2 / 1-C：第一阶段全量验收与黄金基线（✅ 已完成并提交于 `refactor-reg-analysis-v7` `34020eb`）
- **Step 1-B2 (`3759b23`)**：新增 `HardEntryDemanded`/`HardLiveOut` 彻底杜绝 Soft 观察洗白为 Hard；新增 `exitFloatRegisterHasOnlyNonFloatClobberOrEntrySources`（带顶层缓存）与浮点 ABI 输出槽 Soft-only 混合路径护栏。
- **Step 1-A 语义护栏修补 (`34020eb`)**：经 `clang22` smoke-14 `sem-equiv` 抓出 `Os/expr:c_strcasecmp`（被 `FUN_bd04` 级联将单标量返回裁成 `void`），将 DRFE 收紧为仅裁剪 `StructType` 多返回中的死字段与 `use_empty()` 死形参，绝不将普通单标量返回裁为 `void`。
- **第一阶段实测黄金基线**：
  - `vim`（`002` 快照）：`38,602 → 537 reads`（**-98.61%**；相对 `fa11fa5` 58,977 **-99.09%**），`unobserved=1`，LLVM 22 verify OK，`33.56s`。
  - `python`（`002` 快照）：`4,849 → 850 reads`（**-82.5%**），`unobserved=42`（-98.9%），LLVM 22 verify OK，`31.09s`。
  - `gcc13` 428 full clean：`428/428` verify OK、`unknown=4`、`reads=1300 → 990`（**-23.8%**，46s）。
  - `gcc13-aarch64` `O1` 106 full clean：`106/106` verify OK、`unknown=0`、`reads=27`（28s）。
  - `clang22` smoke-14 `sem-equiv`：56/56 `verify_ok=56`、`unknown=0`、`reads=86`；修补 `34020eb` 后 `Os/expr:c_strcasecmp` 恢复 `EQ`，**0 新增语义回归**。

### Step 2-A：局部 SSA 值图上的零-State SCC 结构效应求解器（✅ 已提交于 `refactor-reg-analysis-v7` `f4f2886`）
- 新增 `lib/passes/register/NativeLocalSsaEffectSummary.cpp`（1,954 行），在已化简局部 SSA 边界 IR 上以零 per-block `State` 拷贝、单调 OR 格 worklist + SCC 增量 worklist 稀疏求解 `(MayBeDefinedMask, MayBeEntryMask, MayUseEntryMask, NoReturn)`，并补充 5 条单测全 PASS。
- 实测对比（`001-stack-frame-rewrite-after.bc` 起跑，LLVM 22 verify 全 OK）：
  - `fortune`：`4.5 ms`（旧 `30 ms`，**6.6×**），458/468（97.9%）精确一致，`MayBeDefined` 0 差异，`reads=0`；
  - `python`：`7.95 s`（旧 `31.61 s`，**4.0×**，相对 `fa11fa5` 278.7s **35×**），`NoReturn` 0 差异，`reads=934`；
  - `vim`：`11.26 s`（旧 `106.35 s`，**9.4×**，相对 `fa11fa5` 490.9s **43.6×**），`NoReturn` 0 差异，`reads=594`。

### Step 2-B1：毫秒级粗粒度 Mod/Ref 预扫 + 局部 SSA 调用点证据提取模块（进行中）
- 新增 `lib/passes/register/NativeQuickPreScanAndEvidence.cpp`，为彻底拔除 Phase 1 重型 `NativeRegisterSummary` 提供两个无 `StableFlows` 的基础组件与单测验证。
