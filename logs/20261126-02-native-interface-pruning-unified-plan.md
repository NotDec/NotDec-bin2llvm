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
- G5 单遍收敛：先保留两遍换分析；再做实验 A（删第一遍）/ B（物化提前），取不回归者。
- G6 最终报告：工具层输出每条残留读的源头（真 sink / 无观察者）+ metrics。

**非目标**

- 不改寄存器值表示准则（载体 > 寄存器读 > unknown；不用 poison/undef 表示未知）。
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

两遍存在的原因是 `final-cleanup` 在中间**物化** IR（placeholder→读、lower helper、poison）。
候选：

- **A（先试）**：删掉第一遍 `interface-pruning`，只保留 `final-cleanup` 之后那遍。
  改动小，能直接量“少一遍”的代价；风险是 final-cleanup 在未裁剪接口上工作，中间态更大。
- **B**：把物化三步（lowerValueRangeHelpers、replaceResidualClobberPlaceholders、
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
| S0 | 基线固化：hexx64 快照迭代 + metrics matrix + ctest + fortune；记录当前 5,128/21/5.6 s | 数据可复现 |
| S1 | 统一图分析（只读）：实现 `InterfaceValueGraph`，输出与 `Justifier` 同口径的 param/return/useful 统计 + 读级 root；不改决策 | hexx64 上 useful_params/return_fields 与旧值差异可解释；无 IR 变化 |
| S2 | 决策切到统一图：`Justifier` 变成薄包装；`UsefulValues` 与旧口径一致 | hexx64 读/unknown 不变；ctest |
| S3 | 变参返回字段裁剪：apply 拆分跳过条件、保留 vararg 尾参；先只对 `internal` vararg 函数 | 225 条 entry 读下降；verify；fortune |
| S4 | 变参尾参裁剪：`va_list` 消费分析 + `trimVarArgCallArgs`；只对 dead/bounded | 3,814 条 vararg-only 读下降；unknown 不增 |
| S5 | 无观察者通道收紧：`usedDroppedReturns` + 迭代删死值 | 441 条 post-call 无观察者读下降 |
| S6 | 单遍实验 A/B + stage 内折叠 | 读/unknown 不回归，时间不回归，ctest |
| S7 | 最终报告 + metrics + 文档（Arch2 §10、DEBUG、Terms 如需） | 报告可读、数字稳定 |

每步独立提交；S3/S4/S5 各自跑 hexx64 + fortune + ctest，不能合并成一次验证。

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
| 物化读合计 | 5,128 | **5,104** |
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
