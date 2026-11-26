# interface-pruning 统一改造：读源头判据、vararg 裁剪、单遍收敛

## 用户原始 prompt

> 对，按这个重写一下plan吧，不要基于之前的plan去修补或加段落。然后再启动一个goal把相关的都试试

（前置讨论中已达成一致的判断：读源头审计、vararg 裁剪、变参返回字段裁剪都归
`interface-pruning`；`final-cleanup` 只保留机械 lowering/DCE；最终残留报告放工具层；
两遍 run 可以改，目标是“分析全面后一遍收敛”，两遍也可接受。）

## 1. 现状：三段清理各自的职责与缺口

默认 pipeline（`NativePipelineSpec.cpp:562`）：

```text
register-elimination
interface-pruning        ← 第一遍：channel 裁剪
instcombine
post-rewrite-peephole
final-cleanup            ← 占位兑现、lower helper、poison 替换、局部 DCE
interface-pruning        ← 第二遍：再裁一次
instcombine
erase-dead-helpers       ← 删死 helper 声明、兜底 poison
```

- `interface-pruning`（`InterfacePruning.cpp`）
  - 分析：`Justifier` 从 sink 出发做 value-level useful 传播；sink = 外部可见函数的 ABI 返回
    字段、逃逸 store、分支/switch/resume、外部/间接调用实参、写内存 intrinsic。
  - 决策：非 pinned 函数的未用形参 → `UnusedParams`（vararg 整段跳过）；未用返回字段 →
    `DroppedReturns`。
  - 执行：跳过 `isDeclaration/isVarArg/hasAddressTaken/外部可见`；调用点跳过 musttail、
    实参数不一致、非单层 `extractvalue` 用户；被裁字段的 extract 还有用户则保留
    （`usedDroppedReturns`）；重建函数类型与调用点；删死值链。
  - stage 内部迭代 `scalarize → analyze → 删死值 → apply`（最多 8 轮），轮间不跑 InstCombine。
- `final-cleanup`
  - `lowerValueRangeHelpers`、`replaceResidualClobberPlaceholders`、`replacePoison*`、
    `eraseDeadUnknownValueCalls`、`eraseDeadRegisterReads`（只删 `use_empty`）、删死 helper/
    全局、清 metadata。
- 工具层（`tools/notdec-native-llvm.cpp` 的 `reportRemainingUnknownValues`）
  - 在 pipeline 之后统计最终残留：`local_register_reads` / `boundary_register_reads` /
    `clobber_placeholders` / `unknowns`。这是最终报告应该待的地方。

**缺口**（2026-11-26 实测，hexx64）：

| 读的类型 | 为什么没被消掉 |
|---|---|
| 变参调用点尾部实参（3,814 条） | 尾参没有形参下标，`markParam` 不标记；但它是 call 的 operand，`use_empty` 不成立；F2 从不重写实参表 |
| 变参函数返回字段（225 条 entry 读） | 分析算出了 `dropped_returns`，apply 见到 `isVarArg()` 跳过整个函数；且重建 call 时只保留固定形参，会丢 vararg 尾参 |
| F2 说该删、apply 保留的字段（441 条 post-call 读） | `usedDroppedReturns`：被裁字段的 extract 还有用户（用户本身是死通道） |
| 241 条 RDX 占位 | 占位 metadata 缺 `bit_width`，`replaceResidualClobberPlaceholders` 跳过 |

## 2. 目标与非目标

**目标**

- G1 统一分析：`interface-pruning` 内部用一张接口图同时回答
  “形参是否有用 / 返回字段是否可观察 / vararg 尾参是否需要 / 读是否有观察者”，
  替换 `Justifier` 的 value-level useful 判据（先保证同口径，再增强）。
- G2 变参返回字段裁剪：释放 `isVarArg()` 对返回字段的限制（固定形参仍禁删）。
- G3 变参尾参裁剪：按 callee 的 `va_list` 消费状态，删掉“传了但 callee 读不到”的尾部实参。
- G4 无观察者通道删除：用 G1 的结论收紧 `usedDroppedReturns`，删无观察者的值链/通道。
- G5 单遍收敛：先保留两遍换分析；再做实验 A（删第一遍）/ B（生成提前），取不回归者。
- G6 最终报告：工具层输出每条残留读的源头（真 sink / 无观察者）+ metrics。

**非目标**

- 不改寄存器值表示准则（接口值 > 寄存器读 > unknown；不用 poison/undef 表示未知）。
- 不改 ABI 边界策略（unknown external / indirect 后的非 ABI post-state 仍是边界）。
- 不做 value-level 激进 DCE；删除必须走 channel/实参裁剪。
- `final-cleanup` 的 lowering 语义不动，只讨论它相对 pruning 的位置。

## 3. 设计

### 3.1 统一接口图

节点 `(Function*, Value*, field)`，`field` 非空表示返回聚合的字段。边：

- 同函数 use 边：phi/select/insertvalue/extractvalue 按字段传递；其余纯运算照常；
- 调用实参边：`call arg#i → callee 形参 i`（`i >= 固定形参数` 是 vararg 尾参，单独一类）；
- 返回边：`callee return field f → 每个 direct call site 的结果字段 f`；
- 终止（sink / 边界）：
  - ABI/external/indirect 调用实参；
  - 内部 vararg 实参（**按 §3.2 的消费状态**：dead/bounded 才算可裁候选，unbounded/unknown 是边界）；
  - 逃逸 store、控制流、load/store 地址、导出函数返回；
  - 地址被取/只被间接调用的函数：边界（不追）。

四类查询（同一张图）：

```cpp
bool paramUseful(Function*, unsigned index);          // 形参值可达 sink
bool returnFieldUseful(Function*, unsigned field);    // 返回字段可达 sink
bool varArgSlotNeeded(CallBase*, unsigned argIndex);  // callee 的 va_list 能读到该槽
ReadVerdict readObserved(Function*, Instruction*);    // 读的 root 集合/无观察者
```

复用现有 `NativeInterfacePruningResult` 的 `UsefulValues/UsefulParams/UsefulReturns`
字段，新增：

```cpp
// 内部 vararg callee 的消费上限：callee -> 可读寄存器/栈槽数（0 = dead）。
std::map<llvm::Function*, unsigned> VarArgReadableSlots;
// 调用点 -> 可删的尾参下标（只在 bound 成立时填）。
std::map<const llvm::CallBase*, std::vector<unsigned>> RemovableVarArgArgs;
```

分析要能处理环：用 worklist + 已访问集合（useful 是单调可达性，环不会误判）；
读级判定才需要 SCC/在栈切割，供 G6 报告用。

### 3.2 vararg 消费分析

对每个内部 `!notdec.vararg` 函数，从 `llvm.va_start` 的 alloca 出发：

- 只被 `va_start`/`frame.keep` 用 → **dead**（可读槽 0）；
- 被 `ptrtoint/gep/store/load` 消费且偏移可枚举 → **bounded**（可读槽集合）；
- 传给调用：
  - 已知 vararg 外部（`qvsnprintf`/`qvfprintf` 等有原型）→ **unbounded**；
  - 内部函数 → 递归（worklist + SCC + 深度上限）；
  - 间接调用 / 无原型外部 → **unknown**；
- `va_list` 转发后消费者调用里实参丢了（例如 `FUN_cc6d0` 的 `qvsnprintf(0,0)`）→ **dropped**。

裁剪规则：只对**内部变参 callee** 且状态为 `dead`/`bounded` 的调用点，删
`argIndex >= 可读槽数` 的尾部实参；`unbounded`/`unknown`/`dropped` 一律不动。
保守兜底：`dead` 但函数体含间接调用时不裁（IR 可能只是丢了 `va_list` 实参）。

### 3.3 apply 扩展

1. **变参返回字段**（G2）：
   - `applyNativeInterfacePruning` 的跳过条件拆成“删形参”和“删返回字段”两部分；
     `isVarArg` 只阻止形参删除；
   - 调用点校验允许 `call->arg_size() >= function->arg_size()`（callee 是 vararg）；
   - 重建 call 时保留 `oldCall` 在 `function->arg_size()` 之后的 vararg 实参。
2. **变参尾参裁剪**（G3）：新增 `trimVarArgCallArgs(Module, RemovableVarArgArgs)`，
   从尾部删实参；随后 DCE 删 feeding 读。
3. **收紧回退**（G4）：`usedDroppedReturns` 只对“分析证明该字段无观察者”的 extract 用户
   不再保留；否则保持原行为。
4. metadata：`remapRegisterInterfaceMetadata` 需要同时覆盖 vararg 尾参的 index 语义
   （尾参不在 params metadata 里，保持不变即可）。

### 3.4 单遍收敛

两遍存在的原因是 `final-cleanup` 在中间**生成** IR（placeholder→读、lower helper、poison）。
候选：

- **A（先试）**：删掉第一遍 `interface-pruning`，只保留 `final-cleanup` 之后那遍。
  改动小，能直接量“少一遍”的代价；风险是 final-cleanup 在未裁剪接口上工作，中间态更大。
- **B**：把三步生成（lowerValueRangeHelpers、replaceResidualClobberPlaceholders、
  replacePoison*）拆到 pruning 之前，pruning 只跑一遍 + 末尾 DCE。更干净，但要拆
  `final-cleanup`。

无论 A/B，stage 内部循环要补上“轮间 InstCombine 或等价的折叠”，否则还会留一个尾差。
先 A 后 B，用 metrics matrix 比较；两遍都可接受时保留两遍。

### 3.5 报告与 metrics

- 工具层新增 `reportResidualRegisterReads(Module)`，复用统一图的读级判定：
  - 每个 (读类型, 终点类别) 的计数；
  - 无观察者读的分组 + 代表链 + `survival_reason`
    （`vararg_return_skip` / `f2_conservative_keep` / `placeholder_metadata` / `demand_stale`）；
  - `--trace` 单条链。
- `--metrics-json` 增加：`register_reads`（保持）、`latent_clobber_reads`、
  `unobserved_register_reads`、`register_read_sinks{...}`、`vararg_args_removed`、
  `vararg_reads_removed`。

## 4. 实施步骤

| 步骤 | 内容 | 验收 |
|---|---|---|
| S0 | 完成 | 基线 5,128/21；全量重建暴露 3 个陈旧测试，2 修 1 记录；当前 ctest 23 个中 22 过（stack 为既有失败） |
| S1 | 完成（ce136f7） | `RegisterReadProvenanceAnalysis` + `--register-read-audit`；hexx64 1.17 s、reads=5,345、unobserved=599（保守边界口径） |
| S2 | 暂缓 | 审计与 `Justifier` 已交叉验证；切换决策只会把边界口径变保守（保留更多），没有读数收益，见下方说明 |
| S3 | 完成（f76dd88） | local 4,680→4,656（−24）；`FUN_2a21b0` 8 字段→i64；unknown 21 |
| S4 | 完成（部分，80bc02a） | 只对 `unused` callee 裁尾参：173 个尾参、−250 读点；`unused-but-indirect` 的 838 条因 IR 丢失 va_list 实参不裁；3,814 条 vararg-only 读未下降（原因已记录） |
| S5 | 已评估/暂缓 | 8→32 轮无收益；caller-first 顺序回归；两阶段 apply 原型回归（整函数谓词）；unobserved 628 = 591 dead + 37 cycle；详见下文 S5b–S5e |
| S6 | 完成 | 单遍回归：+262 local、+107 boundary、+27 占位，只省 26 s；保持两遍 |
| S7 | 完成（f68f911） | `--register-read-audit` 报告 + metrics（unobserved/latent_clobber_reads/by_sink/vararg_by_status）+ DEBUG 文档 |

每步独立提交；S3/S4/S5 各自跑 hexx64 + fortune + ctest，不能合并成一次验证。

S2 暂缓的理由：audit 采用“外部可见定义也当边界”的保守口径（external=505、abi_return=137），
而 `Justifier` 的 sink 集更窄；两者对同一批读的 observed/unobserved 判定已经能互相解释。
把 interface-pruning 的决策切到 audit 只会让更多通道被保留（裁得更少），不会降低读数；
真正能降读的是 S5 的 channel DAE，但它需要按依赖顺序删除“返回字段 → extract → 调用实参 →
callee 形参”的整条链，并处理 `!notdec.abi` pin，属于独立的一大步。

## 5. 验收矩阵

- hexx64：寄存器读总数、`unobserved_register_reads`、unknown、`llvm-as` + `opt -passes=verify`、
  IR 指令数、stage 时间。
- fortune x86_64/i386：residue audit 回到 header-only，ctest 全绿。
- 确定性：同一输入两次运行指标一致。
- 语义抽查：S3/S4 各抽 2 个函数对照原始汇编，确认删掉的实参/字段在二进制里确实未被消费。
- 性能：register-elimination 不增加运行次数；pruning 单遍时间不超过两遍的 1.2×。

## 6. 风险与回滚

- 统一图与 `Justifier` 口径漂移 → S2 前保留开关（`use_legacy_justifier`），数据不一致就回退。
- 变参裁剪语义风险 → 只对 dead/bounded，且 callee 无间接调用；配置项可整体关闭。
- 单遍回归 → 保留两遍配置（默认回退）。
- 图分析最坏情况（dispatcher 全连通）→ 节点预算 + 降级计数。

## 7. 记录

实现、测量与每次实验结论按 AGENTS.md 追加在本文件末尾（不新开 plan）。

## 实现记录

### 2026-11-26 S3：变参函数返回字段裁剪（已提交）

执行顺序调整：S3 不依赖统一图，先做它来验证 apply 的 vararg 改动（S4 也要用）。

改动（`lib/passes/register/InterfacePruning.cpp`）：
- `applyNativeInterfacePruning` 的整函数跳过条件去掉 `isVarArg()`；`droppedParams` 在
  vararg 函数上强制为空（删固定形参会移动 vararg 布局）；
- 调用点校验改为 `vararg ? arg_size >= 函数形参数 : arg_size == 函数形参数`；
- 重建 call 时把 `oldCall` 在 `function->arg_size()` 之后的尾参原样保留
  （旧代码只拷贝 keptParams，重建变参 call 会丢尾参，这正是之前整函数跳过的原因）。
- 新增 `tests/native_interface_pruning_vararg_test.cpp`（1 个固定形参 + 2 个尾参、
  3 字段返回只留字段 0；断言裁掉 2 个返回字段、call 仍有 3 个实参、verify 通过）。

hexx64（stage0 快照重跑，同一配置）：

| 指标 | 基线 | S3 |
|---|---:|---:|
| local register reads | 4,680 | **4,656**（−24） |
| boundary reads | 448 | 448 |
| IR 寄存器读合计 | 5,128 | **5,104** |
| 残留占位 | 241 | 241 |
| unknown | 21 | 21 |
| return_fields_removed（两遍合计） | 3,410 + 85 | 3,445 + 87 |
| skipped | 793 | 806 |
| verify | ok | ok |
| ctest | 22/22 | 22/22 |

结论与观察：
- 净 −24 读，unknown/verify/ctest 无回归，**保留**。
- 变参返回字段确实被裁了（`FUN_2a21b0` 的 8 字段返回 → `i64`，R8/R9/R10 的 entry 读消失），
  但 225 条“无观察者 entry 读”的大头不在 vararg 返回字段，而在 F2 的
  `usedDroppedReturns` 回退（dispatcher 的返回字段被“extract 还有用户”保住）。那部分归 S5。

### 2026-11-26 S0 补充：全量重建暴露 3 个陈旧测试

之前 ctest 的 21/21 是**旧二进制**跑出来的；`ninja` 全量重建后有 3 个测试在 HEAD 就失败
（与本次改动无关，已用 `git stash` 在干净树上复现）：

- `notdec.native_pipeline_config`：默认 pipeline 已经是 10/9 个 stage（interface-pruning /
  peephole 加进来后没更新）；
- `notdec.register_elimination.core`：residue 测试把读存进不逃逸 alloca，现在的 DSE 会正确删掉；
- `notdec.register_elimination.stack`：`push rcx` 场景仍会生成 RCX 入口形参，和测试期望不符，
  属 observable-input 相关行为差异，单独跟踪。

前两个已按当前契约修正（`tests/native_pipeline_config_test.cpp`、
`tests/native_register_core_test.cpp`）；stack 那个保持失败并记录，不混进本次回归口径。

### 2026-11-26 S1：统一读源头分析（只读，已提交 ce136f7）

- 新增 `RegisterReadProvenanceAnalysis`（`include/.../RegisterReadProvenance.h` +
  `lib/passes/register/RegisterReadProvenance.cpp`）：枚举IR 寄存器读/`partial_read`/残留
  `summary_clobber` 占位，按 `(value, field)` 建可达子图，用单调 worklist 求每个节点能到达的
  终点位集（外部/间接/变参/ABI 返回/store/控制流/地址/intrinsic/无直接调用者/unknown）。
  环由 worklist 收敛处理，不再做“在栈切割 + 不缓存”，因此不会指数级重扫。
- 工具新增 `notdec-native-llvm <module.ll> --register-read-audit [--register-read-trace FN:VAL]`，
  只读、不跑 pipeline。
- 单测：`tests/native_register_read_provenance_test.cpp`（observed → ABI return，
  dead_mid → dead，并检查 trace）。
- hexx64 S3 产物上：1.17 s，reads=5345、unobserved=599；sinks：
  vararg=3643 store=492 external=505 abi_return=137 control=120 address=84 indirect=40。
  与 Python 原型（798）的差异来自口径：C++ 把“外部可见定义”的调用实参和返回都当边界
  （更保守），Python 会继续跟进内部函数体；最终删除判据应采用 C++ 的保守口径。

### 2026-11-26 S4 预检：变参尾参裁剪目前没有安全目标

在动代码前，先按 §3.2 的口径核对了 hexx64 的 28 个变参 callee：

| callee | 读数 | va_start | 间接调用 | 外部调用 | 判定 |
|---|---:|---|---|---|---|
| FUN_cc790 / FUN_7b1c0 / FUN_4ae60 / FUN_4e530 | 631/482/442/224 | 有 | 无 | 转发到 qvsnprintf/qvfprintf | consumed（不可裁） |
| FUN_a3d80 | 431 | 有 | 无 | 有（invoke_callbacks） | unknown（不可裁） |
| FUN_2ad560 | 176 | 有 | 有 | 无 | unknown（不可裁） |
| FUN_4f650 | 434 | **dead** | **有** | 无 | dead-but-indirect |
| FUN_245840 | 353 | **dead** | **有** | 无 | dead-but-indirect |
| FUN_2ac740 | 51 | **dead** | **有** | 无 | dead-but-indirect |
| FUN_2a21b0 | 300 | 有 | 无 | 有（qvsnprintf） | consumed |

关键发现：三个“IR 里 va_start 没人用”的 callee（FUN_4f650/245840/2ac740，合计 838 条读）
**都有间接调用**，而 IR 的间接调用实参丢了（例如 FUN_4f650 的 `call void %0(i64 23)`，
二进制里是 `call *(%rcx)` 且 rdx=va_list）。按 §3.2 的保守兜底规则，这三个都不能裁。

结论：**变参尾参裁剪暂时没有安全目标**；3,814 条 vararg-only 读不是“传了没人用”，而是
“IR 丢了间接调用的 va_list 实参 / 变参消费不可判定”。正确的下一步是先补间接调用实参
（让 va_list 在 IR 里可见），再重新审计；在那之前裁任何一条都会破坏语义。S4 的代码改动押后，
先把 vararg 状态（consumed / unknown / dead-but-indirect）打进审计报告。

### 2026-11-26 S5 预检：无观察者读的终点是“没人用的调用结果 / 环”

抽样追踪（S3 产物）：

```text
FUN_10e290 %R11.range_entry3872
  ret field -> FUN_1156e0.%902 (unused call result)      [dead]
  ret -> FUN_10e290.%395                                  [cycle]

FUN_49350 %R10.call_read (post-call)
  ret -> FUN_493b0.%0 -> ret -> FUN_7f2c0.%7 (unused)     [dead]
  ret -> FUN_e46b0.%19 -> ... -> FUN_e46b0.%40            [cycle]
```

这些读的通道（FUN_49350/493b0/7f2c0/e46b0 的返回字段）F2 **已经在 `dropped_returns` 里算了**，
但 apply 的 `usedDroppedReturns` 因为“被裁字段的 extract 还有用户”保留了字段。那些用户正是
同一条死链上的下一个 channel（call 实参/返回），所以不是一条 `use_empty` 判断能解决的。

结论：S5 不是“放宽一行回退”，而是要做 **channel 级 DAE**：按依赖顺序删除
“返回字段 → 调用点 extract → 调用实参 → callee 形参”的整条链，然后再 DCE。
这会作为独立的一步（S5b）实现；在那之前，先把 audit 的 unobserved 组和 survival_reason
打进报告（当前 C++ 审计：599 条无观察者读，1.17 s）。

### 2026-11-26 S5 预检 B：把 prune 轮数 8 → 32 没有读数收益

在 S3 产物同样的输入上把 `maxRounds` 调到 32 重跑 hexx64：

| 指标 | 8 轮（S3） | 32 轮 |
|---|---:|---:|
| local reads | 4,656 | 4,656 |
| boundary reads | 448 | 448 |
| unknown | 21 | 21 |
| return_fields_removed（两遍） | 3,445 + 87 | 3,461 + 71 |
| skipped | 806 | 1,236 |
| 时间 | ~294 s | 293.9 s |

结论：轮数不是瓶颈（stage 在 6 轮左右已收敛）；无观察者通道卡在
`usedDroppedReturns` 的“extract 还有用户”回退上，不是层数不够。轮数已改回 8。

### 2026-11-26 S4 报告：vararg 消费状态进入 audit

`RegisterReadProvenance` 现在对每个变参 callee 做 va_list 消费分类（`classifyVarArgFunction`）：

- `unused`：`va_start` 的指针没有任何消费者，且函数体无间接调用 ⇒ **可安全裁尾参**；
- `unused-but-indirect`：同上，但函数体有间接调用（IR 可能丢了 va_list 实参）⇒ 不可裁；
- `consumed-external` / `consumed-indirect`：va_list 到达外部/间接调用；
- `bounded`：只被可直接计数的 load 消费；`escaped`：存内存/返回；
- `no-va-start`：变参但没有 va_start。

hexx64 S3 产物上的分类（只列有调用点的）：

| 状态 | callee（call_sites） |
|---|---|
| unused | FUN_1d8f30(7)、FUN_296910(18) |
| unused-but-indirect | FUN_4f650、FUN_245840、FUN_2ac740、FUN_2ad560、FUN_f5520、FUN_2e3dc0… |
| consumed-external | FUN_4ae60、FUN_4e530、FUN_2a21b0、FUN_a3d80、FUN_4acf0… |
| consumed-indirect | FUN_2ad560 等（与上表重叠的以扫描结果为准） |
| escaped | FUN_7b1c0、FUN_cc790、FUN_a5750… |

据此，S4 的**安全裁剪目标只有 `unused` 的两个 callee（25 个调用点）**；其余一律不动。
裁尾参的代码在 `NativePipeline.cpp::trimUnusedVarArgTails`，每轮 apply 后执行，
只重建 direct call（Invoke 保留 normal/unwind 边），并跳过 musttail。

### 2026-11-26 S4 测量：安全裁尾参净减 250 个读点（已提交）

hexx64（stage0 快照，同一配置）：

| 指标 | S3 | S4 |
|---|---:|---:|
| local reads | 4,656 | **4,433**（−223） |
| boundary reads | 448 | 448 |
| 残留占位 | 241 | **214**（−27） |
| IR 寄存器读合计 | 5,104 | **4,881** |
| 读点合计 | 5,345 | **5,095**（−250） |
| unknown | 21 | 21 |
| vararg_tails_removed | — | 173 |
| return_fields_removed | 3,445 + 87 | 3,459 + 114 |
| skipped | 806 + 558 | 777 + 600 |
| 时间 | ~294 s | 290.3 s |
| verify | ok | ok |
| ctest | 22/23 | 22/23（同一个既有 stack 失败） |

说明：
- `vararg_tails_removed=173` 比预检的 25 个调用点多：`trimUnusedVarArgTails` 每轮 apply 后都跑，
  前面的裁剪会把更多 callee 变成 `unused`（例如 callee 的间接调用被删掉），所以逐轮累积。
- C++ audit：reads=5,095、unobserved=**628**（S3 是 599）。无观察者数反而 +29，是因为
  之前这些读只通过“未被消费的 vararg 实参”这一条边被算成 observed（audit 把任何 vararg 实参
  都当 sink）；尾参被裁掉后它们暴露出真正无观察者的身份。这也说明 audit 的 vararg sink
  对 `unused` callee 是过度乐观的，应以尾参裁剪后的结果为准。
- 结论：**保留**。这是目前单步收益最大的一项（−250 读点，unknown/verify/ctest 无回归）。

### 2026-11-26 S6：单遍实验 A（删掉第一遍 interface-pruning）回归

用 `--config` 把第一遍 `interface-pruning` 删掉（保留 RE → instcombine → peephole →
final-cleanup → pruning → instcombine → erase-dead-helpers），hexx64 同输入：

| 指标 | 两遍（S4，默认） | 单遍（A） |
|---|---:|---:|
| local reads | **4,433** | 4,695（+262） |
| boundary reads | **448** | 555（+107） |
| 残留占位 | **214** | 241（+27） |
| unknown | 21 | 21 |
| vararg_tails_removed | 173 | 50 |
| return_fields_removed | 3,459 + 114 | 1,773 |
| 时间 | 290.3 s | 264.6 s |

结论：单遍只省 26 s，但多 262 条 local、107 条 boundary、27 个占位。**保持两遍**，
S6 的“单遍”方向不采纳；第二遍在 final-cleanup 之后仍然有真实收益（新增的
dead extract/占位需要再裁一轮）。

### 2026-11-26 S7：工具层报告与 metrics

- `--register-read-audit`（只读）输出：读点总量、按寄存器、按终点（external/vararg/store/
  abi_return/control/address/indirect/intrinsic）、无观察者分组、变参 callee 的消费状态；
  `--register-read-trace FN:VAL` 打印单条读的见证路径。
- `--metrics-json` 的 `register_reads` 新增：
  `latent_clobber_reads`（仍有观察者的残留占位）、`unobserved`、`by_sink`、`vararg_by_status`。
- `DEBUG.md` §2.4 已补 C++ 审计、vararg 状态含义和 metrics 字段说明。

当前最终口径（hexx64，S4 两遍默认）：reads=5,095（local 4,433 + boundary 448 + 占位 214），
unobserved=628，unknown=21，verify ok，290 s。

### 2026-11-26 S5 诊断：无观察者链的终点与 apply 跳过原因

- `--register-read-trace` 现在对无观察者读打印**完整死链**（`findDeadWitness`），例如：

  ```text
  FUN_49350:R10.call_read
    [dead] FUN_49350:%11 -> FUN_493b0:%0 -> FUN_493b0:%8 -> FUN_7f2c0:%7 -> dead: FUN_7f2c0:%7
  FUN_10e290:R11.range_entry3872
    [dead] FUN_10e290:%39 -> FUN_1156e0:%901 -> dead: FUN_1156e0:%901
  ```

  终点是“没人用的调用结果”或环，与 Python 原型一致；链上的返回字段都属于 F2 的
  `dropped_returns`，但 apply 因下游用户还在而保留。

- `applyNativeInterfacePruning` 增加 `SkipReasons`（每个函数只记第一个），hexx64 首轮：
  `skipped=777` 全部是 `non_extract_user`；第二遍 `skipped=600` 同样全部是
  `non_extract_user`。进一步拆分（`scalar_return_used` vs `aggregate_user:<opcode>`）的
  复跑用来区分：最终 IR 里结构体返回的整块用户只有 ~49 个（phi 46、ret 1、freeze 1、
  insertvalue 1），所以跳过的大头应该是**标量返回 + 调用结果还有人用**的死链，而不是
  结构体整块用户。

- 结论：S5 的“收紧 `usedDroppedReturns`”必须配合 **channel 级 DAE**：先按依赖顺序删掉
  死链下游的 extract/调用实参（或标量返回的调用结果用户），再删字段/形参；这需要把 apply
  改成“先重建所有函数类型和 ret、DCE 死链、再重写调用点”的两阶段流程。当前实现不具备
  这个顺序，贸然放宽会在 `extract->eraseFromParent()` 处踩到还有用户的断言。

#### S5b 设计草案（下一轮实现）

1. 分析不变（`UnusedParams` / `DroppedReturns`）。
2. **阶段 1（只重建类型）**：对每个有裁剪的函数建新函数、搬 body；重建 ret 时用
   `extractAggregateField(oldRetValue, index)` 逐字段取值（不是对整块 `extractvalue`），
   这样旧聚合链不再被新 ret 持有。暂不重写调用点、不删旧函数。
3. **死链 DCE**：`eraseDeadInterfaceValueChains` + 局部 DCE 把已死的 insertvalue/extract/phi
   删掉；被裁字段的 extract 在调用点失去用户。
4. **阶段 2（重写调用点）**：对每个旧函数的所有 direct call 建新 call（kept 形参 + vararg 尾参），
   保留字段的 extract 按新下标重建，被裁字段的 extract 此时应 `use_empty` 再删。
5. 删除旧函数；进入下一轮。
6. 进入阶段 1 之前，用递归 `removable(user)` 预检：被裁字段的 extract 用户必须是
   “死链上的纯值”或“要一起删的 channel”；有不可删用户就整函数跳过（保持现有保守策略）。
   这样既不会放宽语义，也不会在 `eraseFromParent` 处踩断言。

拆分后的实测（hexx64，两遍）：

| 跳过原因 | 第一遍 | 第二遍 |
|---|---:|---:|
| `scalar_return_used` | **682** | **509** |
| `aggregate_user:phi` | 80 | 83 |
| `aggregate_user:ret` | 15 | 8 |
| 其他 | 0 | 0 |

结论：跳过的大头是**标量返回、调用结果还有用户**（682+509）。这些用户都在死链上
（否则分析会把它标成 useful，不会进 `dropped_returns`），所以理论上可删；难点仍是删除顺序。
S5b 的“两阶段 apply”就按这个场景设计：阶段 1 重建类型/ret 并让死链自然失去根，DCE 后
调用结果变 `use_empty`，阶段 2 再重写调用点。

### 2026-11-26 S5c：ret 重建改逐字段取源（中性，保留）

`apply` 重建 ret 时不再对整块 `oldValue` 做 `extractvalue`，而是用
`extractAggregateField(oldValue, index)` 逐字段取源值（insertvalue 链直接拿插入值），
并校验取出的类型与字段类型一致，不一致退回 `extractvalue`。

hexx64：

| 指标 | S5 前 | S5c |
|---|---:|---:|
| local reads | 4,433 | 4,433 |
| 占位 | 214 | 214 |
| unobserved | 628 | 628 |
| unknown | 21 | 21 |
| dead_values_removed（第一遍） | 75,500 | 75,809（+309） |
| scalarized（第一遍） | 1,709 | **158** |
| skipped（第一/二遍） | 777 / 600 | 777 / 525 |
| 时间 | 295.5 s | 288.5 s |
| verify | ok | ok |
| ctest | 22/23 | 22/23 |

结论：读数/无观察者数不变，但死值多删 309、scalarize 工作从 1,709 降到 158，说明 ret 不再
持有旧聚合链；这是后续 channel DAE 需要的前置性质，**保留**。跳过函数仍有 ~97 个/轮
（777/8；第二遍 525/8），`scalar_return_used` 仍是大头，但减少轮次内的用户要等两阶段 apply。

### 2026-11-26 S5 收口证据：无观察者读按死链终点分类

audit 增加 `unobserved(dead/cycle)` 计数（用 `findDeadWitness` 判断路径是否落在环上）：

| 指标 | hexx64（S5c 产物） |
|---|---:|
| unobserved | 628 |
| 其中 dead（真有没人用的终点） | **591** |
| 其中 cycle（环，无法证明可删） | **37** |

结论：
- 591 条是有明确死端的链，理论上可删，但需要两阶段 apply（先类型/ret、DCE、再调用点），
  且要按调用依赖排序才能保证 dropped extract 在擦除前已经 use_empty；
- 37 条是纯环，除非改程序语义，否则不能删；
- 因此 S5 的“收紧 usedDroppedReturns”在当前单阶段 apply 下已到边界；进一步收益要靠
  channel DAE，工作量与风险都大，先记录证据、保持现状。

### 2026-11-26 S5d 实验：apply 改成“调用者优先”顺序（回归，已回退）

用 `CallGraph` 的 SCC 把 apply 的函数顺序改成 caller-first，想让调用者的 ret 重建先移除
call 结果的使用。hexx64：

| 指标 | 模块顺序（S5c） | caller-first |
|---|---:|---:|
| local reads | **4,433** | 4,466 |
| boundary reads | **448** | 555 |
| 占位 | 214 | 214 |
| return_fields_removed | **3,459 + 114** | 1,435 + 376 |
| skipped | 777 + 525 | 689 + 574 |
| 时间 | 288.5 s | 306.2 s |

回归明显：重建的函数从 2,797 掉到 831，boundary 读 +107。原因是 apply 的“分析→应用”是
按轮交替的，caller-first 让调用者先改类型，下一轮分析看到的调用图已变，callee 的裁剪
判定跟着变差；顺序不是纯粹的数据依赖问题。**已回退**，保持模块顺序。

### 2026-11-26 S5e 实验：两阶段 apply（channel DAE 原型，回归，已移除）

实现了一个受 `two_phase` 开关控制的两阶段 apply：
1. 依赖预检（`chainRemovable`）固定点求出可处理的函数集合：被裁字段的 extract 用户必须是
   死链纯值、会被重建的 ret、或会被删实参的形参；
2. 阶段 1 建临时声明承接旧调用、重建类型与 ret；
3. DCE；
4. 阶段 2 重写调用点、擦除被裁 extract。

单测（callee 两字段、caller 返回字段 1）通过。hexx64：

| 指标 | 单阶段（默认） | 两阶段 |
|---|---:|---:|
| local reads | **4,433** | 4,957（+524） |
| boundary reads | **448** | 449 |
| 占位 | 214 | 214 |
| unknown | **21** | 22 |
| return_fields_removed | **3,459 + 114** | 3,000 + 82 |
| 时间 | 288.5 s | 295.1 s |
| verify | ok | ok |

回归原因：谓词是**整函数**粒度——只要有一个被裁字段的用户链不可删，整个函数就被拒绝，
连它本来能裁的其它字段/形参一起丢掉；单阶段的 `usedDroppedReturns` 是逐字段的，反而裁得更多。
要做对必须把谓词改成逐字段计划（并且 ret 检查要读“过滤后的字段集”），复杂度和风险都高、
收益不确定。**已删除实现与开关**，只保留这一条负结果记录。

## 最终验证（2026-11-26，默认配置）

| 指标 | 基线 | 最终 |
|---|---:|---:|
| local register reads | 4,680 | **4,433**（−247） |
| boundary register reads | 448 | 448 |
| 残留占位 | 241 | **214**（−27） |
| 读点合计 | 5,369 | **5,095**（−274，−5.1%） |
| unknown | 21 | 21 |
| unobserved（audit） | 798（Python 旧口径） | **628**（C++ 保守口径：591 dead + 37 cycle） |
| verify | ok | ok |
| 时间 | ~294 s | 286.4 s |
| ctest | 21/21（旧二进制） | 22/23（唯一失败 `notdec.register_elimination.stack` 在干净 HEAD 上也失败，既有问题） |
| fortune x86_64/i386 | 通过 | 通过 |

metrics JSON（`hexx-final.metrics.json`）：
`local=4433 boundary=448 clobber_placeholders=214 latent_clobber_reads=214 unobserved=628`；
`vararg_by_status={consumed-external:655, consumed-indirect:94, escaped:303, unused-but-indirect:264}`
（`unused` 已全部被 S4 裁掉，所以没有该键）。

结论：S0/S1/S3/S4/S6/S7 完成并有测量记录；S2（把决策切到统一图）与 S5（删无观察者通道）
经实测没有安全收益（S2 只会更保守；S5 需要逐字段两阶段 DAE，整函数原型两次回归），
按“任何一步回归就回退该步并记录结论”的口径保留现状与证据。

### 2026-11-26 S5f 实验：逐字段两阶段 apply（仍失败，已移除）

在上一次“整函数谓词”版本的基础上改成逐字段：
- `fieldDroppable` 逐字段做依赖预检（extract 的死链用户必须可删）；
- 固定点求出每个函数真正可删的字段集合，其余字段保留（不再整函数拒绝）；
- 阶段 2 增加拓扑序：按“实参消费者先于字段所有者”排序，让消费 extract 的调用点先重写。

单测（callee 字段 0 保留、字段 1 传给未用形参的 sink）通过。hexx64 仍在阶段 2 触发
`dropped extract still used`：

- 根因：aggregate ret 的谓词只要求“该返回有任意字段被裁”，但新 ret 会**保留**字段，
  extract 可能经 `insertvalue` 进入一个保留字段；此时旧链仍被新 ret 引用。
  要判定必须把 insertvalue 的下标上下文一路传到 ret 检查，属于字段级数据流追踪；
- 另外还要求阶段 2 的依赖图覆盖所有间接消费链，否则仍可能先擦后删。

结论：逐字段两阶段 DAE 需要重写 apply 的**计划器 + 字段上下文追踪 + 依赖排序**，
不是当前单阶段 apply 上能安全叠加的改动；两次原型（整函数、逐字段）都实测回归/失败。
**实现、开关、单测已移除**，S5 保持“已评估、暂缓”，证据在本节与 S5b–S5e。
