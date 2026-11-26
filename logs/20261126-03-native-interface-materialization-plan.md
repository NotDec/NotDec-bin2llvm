# 原生接口函数体重建改造：一次闭包 + 一次签名重写（2026-11-26）

## 0. 用户原始 prompt

> 对，按这个推进吧，但是首先不要被之前的代码架构影响到了，没必要让改动小或者担心旧代码还需要用。
> 考虑先把之前的8轮和两遍Pass先重构彻底去掉，然后再按照当前Plan重新规划实现。Plan还没写的话，
> 按照这个思路写吧。没必要太担心什么，以及做太多A/B测量。也不要太在意指标（比如寄存器裸读的数量），
> 正确的技术方向更重要。
>
> 先写一个plan，然后讨论一下吧。
>
> plan里面要特别强调这次发现的点：不能围绕“先擦谁”做顺序妥协，确实把实现困难带进了算法。
> LLVM的改函数接口比较复杂，可能得遵循那边CloneModule或者CloneFunction的方式，创建新的替换旧的，
> 但是始终还是有办法的。所以需要先分析清楚，确定好每个函数要变成什么接口，最后再统一连函数签名一起改掉。

更早的方向确认：

> 我们本来就是一个改变接口的Pass。我知道 LLVM 的改函数接口比较复杂，可能得遵循 CloneModule 或
> CloneFunction 的方式，创建新的替换旧的，但是始终还是有办法的。所以需要先分析清楚，确定好每个函数
> 要变成什么接口，最后再统一连函数签名一起改掉。不能因为这个困难就在算法方面做妥协吧，应该算法优先，
> 这些细节再设计。

## 1. 这次的教训（写在最前面）

**不能围绕“先擦谁”做顺序妥协。** 之前的 `interface-pruning` 是“就地 apply”：

- 一个被裁返回字段的 `extractvalue` 还有用户时，`usedDroppedReturns` 就保留这个字段；
- 这些用户本身是死链的下一段（另一个函数的实参/返回字段），于是形成“谁都不能先删”的僵局；
- 为了解决删除顺序，先后尝试过 caller-first 顺序、两阶段 apply、逐字段两阶段 + 阶段 2 拓扑序；
  全部是在“就地改”的框架里为擦除顺序打补丁，把实现困难带进了算法。

LLVM 改函数接口确实复杂，但有成熟路子：**CloneFunction/CloneModule，先创建新函数/新模块，
再替换旧的**。所以正确做法是：

1. 先在全局把“每个函数最终要变成什么接口”分析清楚；
2. 再一次性函数体重建（建新签名、克隆函数体、批量替换），签名和调用点一起改；
3. 不去就地里“先擦谁”。

这次改造不以下面这些为约束：旧 apply 能不能继续用、改动是不是最小、指标会不会短暂波动。
8 轮循环和默认 pipeline 的两遍 pruning 本身就是为“就地部分删除”服务的，应该先去掉。

## 2. 现状（事实，仅作背景）

- 就地 apply 的 stage 内部有 `maxRounds = 8`：每轮 `scalarize → analyze → 删死值 → apply → 删死值`，
  直到没有类型级变化。原因是删掉一个字段/形参后，新的 extract/phi/store 才变死，下一轮才能继续删。
- 默认 pipeline 里 `interface-pruning` 出现两次：RE 之后一次、final-cleanup 之后一次。
  两遍不是“为了收敛”，而是处在两个不同的 IR 位置。
- `usedDroppedReturns` 是“被裁字段的 extract 还有用户就保留字段”的保守回退。
- hexx64 当前读数（只作背景，不是目标函数）：5,095 个读点，audit 判 628 条无观察者
  （591 条死链、37 条环）。这些数字不驱动本次算法设计；本次目标是接口语义正确、算法干净。

## 3. 目标

- **一次全局 demand 闭包**决定所有函数的最终接口（保留哪些形参/返回字段）；
- **一次函数体重建**：建新函数、按闭包克隆函数体、批量替换旧函数，签名与所有调用点一起改；
- **删除 8 轮循环**：闭包是不动点，一个 stage 一次分析；
- **删除默认 pipeline 的第二遍 pruning**：只保留一个 interface-pruning stage；
- **S0 就删除就地 apply 代码路径**（`usedDroppedReturns`、8 轮、两遍默认配置一起删）：
  不保留 fallback，也不保留双架构。

## 4. 算法

### 4.1 观察根（root）

与 read audit 的口径一致：

- 外部调用/间接调用的实参（被调用方未知或不可改）；
- store 的 value 和 address；
- 控制流条件（br/switch/indirectbr/resume）；
- 地址使用（load 的指针、被取地址的值）；
- 外部可见/pin 函数的 ABI 返回；
- intrinsic 实参（memory-writing 等）；
- **pin / 外部可见函数自身的接口**（形参与返回字段）也是根。

### 4.2 demand 闭包（最小不动点）

从根出发，后向传播：

- 指令被 demand ⇒ 它的操作数被 demand；
- 调用实参被 demand ⇒ callee 对应形参被 demand；
- 形参被 demand ⇒ callee 函数体里使用它的指令被 demand；
- 返回字段被 demand ⇒ callee 的 `ret` 值被 demand，并且**所有调用点**的对应
  `extractvalue` 被 demand；
- 调用结果被 demand ⇒ 调用的实参按 callee 形参的 demand 情况处理；
- **内部调用**：实参只在 callee 对应形参被 demand 时才进入闭包；
- **外部/间接调用**：所有实参都是根；
- **pin / 外部可见函数**：接口全部保留，闭包不穿过它改签名。

闭包产出（与现有 `analyzeNativeInterface` 的 `UsefulValues / UsefulParams /
UsefulReturns` 对应，但**不使用 `usedDroppedReturns` 回退**）：

- 每个函数保留的形参集合、返回字段集合；
- 被 demand 的指令/值集合（函数体重建内容）。

### 4.3 接口规划

对每个函数：

- 新形参列表 = 按原顺序的 kept params；
- 新返回类型：
  - kept returns 为空 → `void`；
  - 一个 → 该字段类型；
  - 多个 → 新 struct；
- 变参函数：固定形参不动，`...` 保留（尾参不参与形参裁剪）；
- pin / 外部可见函数：签名不变，只函数体重建函数体内部死值。

**为什么变参尾参保留：**

1. 固定形参在签名里有名字/位置，闭包可以按“callee 对应形参是否被 demand”逐个决定；
   `...` 尾参没有对应形参，callee 通过 `va_list` 动态索引读取，闭包无法把某个尾参和某个
   使用点对应起来。
2. `va_list` 的消费可能是间接的：IR 里 `va_start` 看起来没人用，二进制却可能把 `va_list`
   传给间接调用（预检里 FUN_4f650/245840/2ac740 就是这种情况，合计 838 条读）；裁尾参会改语义。
3. 所以尾参在函数体重建时原样保留，按 ABI 边界处理（类似外部/间接调用实参）；只有单独的、
   可证明的规则（`classifyVarArgFunction == unused` 且函数体无间接调用）才允许裁尾参，
   那是 vararg 专门策略，不混进闭包。
4. 保留尾参不妨碍固定形参/返回字段的裁剪，也不妨碍闭包的其它决策。

### 4.4 函数体重建（CloneFunction 式）

**Pass A：建新函数声明。** 按 4.3 给每个函数建新函数（新签名），旧函数先不动。
调用点暂时仍指向旧函数，IR 在中间状态不要求可 verify。

**Pass B：按闭包克隆函数体。** 对每个函数：

- 从根出发做 demand-driven clone：
  - 旧 `Argument` → 新形参；
  - 旧调用 → 新 callee + 新实参（按新签名；变参 callee 的 `...` 尾参原样保留）；
  - 保留字段的旧 `extractvalue` → 新 call 结果的新下标；
  - 被裁字段的 extract **不会被 demand**，不会出现在新 body；
  - `ret` 按保留字段的**字段来源**重建（insertvalue 链取插入值，call 结果取新下标，
    phi/select 逐字段），这样旧聚合链不会拖住新 ret；
  - 副作用指令（call/store/volatile load、terminator）作为根，操作数按 4.2 规则 demand；
- 若某个“被裁接口值”仍被 demand：说明规划与函数体重建不一致，直接断言（这是算法 bug，
  不允许用“保留字段”蒙混过去）。

**Pass C：批量替换。** 所有新函数建好后：

- 把旧函数的调用点改为调用新函数（参数/返回字段映射）；
- 新函数接管旧函数的名字、链接、属性、metadata（`remapRegisterInterfaceMetadata` 等）；
- 删除旧函数；
- `verifyModule`。

### 4.5 为什么一次分析就够

闭包按定义是最小不动点；函数体重建只去掉不在闭包里的值，保留下来的接口的 demand 链不变。
因此函数体重建后的 IR 再跑一次同样的闭包，不会产生新的接口裁剪（除非后面的其它 pass 改变了 IR）。
8 轮“分析→就地改→再分析”是为部分删除服务的，闭包函数体重建不需要。

### 4.6 pipeline 位置

- 删除默认配置里的两遍 pruning，改成**一次** `interface-pruning`；
- 位置按技术方向定在 **final-cleanup 之后**：闭包看到经过 RE/instcombine/peephole/final-cleanup
  的最终 IR，一次决定所有接口；
- 不再为了“两遍是否更好”做大量 A/B；如果下游出现明确的语义/结构问题，再调整位置，
  但目标始终是单 stage，而不是退回两遍。

## 5. 实施步骤

| 步骤 | 内容 | 验收 |
|---|---|---|
| S0 | 重构骨架：删掉 stage 内 8 轮循环、默认 pipeline 的第二遍、以及旧的**就地 apply**（`usedDroppedReturns` 等）；stage 暂时为 no-op 或从默认 pipeline 移除。不留 fallback，预期指标暂时变化，不作为回退理由 | 代码里不再有就地 apply/8 轮/双份 stage；能编译；hexx64 能跑通（此阶段允许读数变差） |
| S1 | 闭包分析（只读）：暴露 keptParams/keptReturns/UsefulValues，确认与根集合一致；不改 IR | 单测 + hexx64 上打印统计；pinned/vararg 行为可解释 |
| S2 | 函数体重建：新函数、demand-driven clone、批量替换；先不删旧 apply | 单测覆盖 pinned、vararg、aggregate ret、phi、store/call 副作用、间接调用；verify |
| S3 | 接入单 stage，改用函数体重建；hexx64 跑通并抽查关键函数（FUN_2a21b0、FUN_49350 等） | IR verify；接口与闭包一致；ctest / fortune |
| S4 | 清理配置开关/常量/文档；metrics/audit 更新（旧就地 apply 已在 S0 删除） | 代码里不再有 `usedDroppedReturns`；ctest / fortune |
| S5 | 收尾：记录方向、限制、后续项 | plan 末尾追加实现与结论 |

每一步单独提交；测量只作观察记录，不作为“必须降低多少读点”的目标。语义正确优先。

## 6. 验收

- `verifyModule` 通过；关键函数手工抽查 IR 语义与二进制对应关系一致；
- ctest：S0 后 21 个测试，20 通过（`notdec.register_elimination.stack` 是既有失败，单独记录）；
  S2/S3 会新增函数体重建单测；
- fortune x86_64/i386 通过；
- 确定性：同一输入重复运行输出一致；
- 接口与闭包一致：pin 函数签名不变；被裁字段/形参没有残留 use；
- hexx64 的读点/unknown 只作观察，不作为优化目标。

## 7. 风险与回退

- **闭包根不完整**：尤其间接调用、内存、地址被取函数；需要单测和 hexx64 抽查；
- **pin/外部可见边界**：接口必须原样保留，闭包不能穿过；
- **副作用**：call/store/volatile load 必须作为根；不能因为操作数死掉就丢副作用；
- **aggregate/phi 的字段映射**：ret 逐字段来源、phi 逐 incoming 映射；
- **metadata/debug/属性**：替换函数时重映射，保证后续 pass 的判据不丢；
- **性能/内存**：克隆整模块可能比就地 apply 慢；先保证正确，再优化；
- **不回退到旧 apply**：S0 就删除就地 apply，开发期出现语义问题用新路径的提交回退/修正，
  不重新引入 `usedDroppedReturns` 或双架构；任何语义回归回退对应提交并记录。

## 8. 先讨论的点（动手前确认）

1. 单 stage 放 final-cleanup 之后：已确认（A）；
2. 闭包根集合按 4.1：已确认（A）；
3. 变参策略：固定形参不动、返回字段可裁、尾参保留（原因见 4.3）；已确认（A）；
4. 旧 apply 删除时机：已确认 **S0 直接删除**（B），不保留 fallback。

## 9. 记录方式

本 plan 顶部保留用户原始 prompt；后续实现、测量、回退和结论直接追加在本文件末尾。
不引用旧 plan 的设计作为依据；旧 plan 只作为历史记录存在。

## 实现记录

### 2026-11-26 S0：删除旧就地 apply / 8 轮 / 两遍默认 pruning

按“算法优先、不留双架构”的约定，先做结构清理：

- 删除 `applyNativeInterfacePruning`（含 `usedDroppedReturns`、调用点校验、就地重建签名）
  以及只服务于它的 `scalarizeAggregateExtracts`、`eraseDeadInterfaceValueChains`、
  `trimUnusedVarArgTails` 和对应的 header 声明；
- `runInterfacePruningStage` 暂时改成 no-op（stage 注册保留，供 S3 接入函数体重建）；
- 默认 pipeline 去掉两处 `append("interface-pruning")`：binary 8 个 stage、IR 7 个 stage；
- 删除旧的 `native_interface_pruning_test` / `native_interface_pruning_vararg_test`；
  `native_pipeline_config_test` 按新 stage 位置更新（8/7）；
- ctest：21 个测试，20 通过，1 个既有失败（`notdec.register_elimination.stack`）。

预期：这一阶段没有 interface pruning，hexx64 读点会明显变差；这是有意的中间状态，
不做回退、不保留旧路径。S1 先做闭包只读验证，S2 函数体重建，S3 接回单 stage。

S0 的 hexx64 观察（无 pruning 的中间状态，仅记录，不回退）：

| 指标 | 有 pruning（旧） | S0（无 pruning） |
|---|---:|---:|
| local reads | 4,433 | 6,495 |
| boundary reads | 448 | 577 |
| 残留占位 | 214 | 241 |
| unobserved | 628 | 2,408 |
| unknown | 21 | 22 |
| 时间 | 286.4 s | 229.9 s |
| verify | ok | ok |

这是有意为之的中间状态：旧的就地 apply 已删，函数体重建还没接回来。S1 先做闭包只读验证，
S2 做函数体重建，S3 接回单 stage 后再看真实效果。

### 2026-11-26 S1：全局 demand 闭包（只读）

- `NativeInterfacePruningResult` 增加 `KeptParams` / `KeptReturns`（函数体重建直接使用的接口）；
  `UnusedParams` / `DroppedReturns` 保留为同一份闭包的补集；删掉从未赋值的 `DroppedParams`。
- 根集合补齐（对照 plan 4.1）：`indirectbr` 的地址、`callbr` 的全部实参/callee、
  volatile/atomic load 的指针（地址观察点）；其余根（外部/间接调用实参、observable store、
  条件分支/switch/resume、ABI/pin 返回、memory-writing intrinsic）沿用原实现。
- 工具新增只读模式 `--interface-closure`：在 IR 输入上跑闭包并打印
  useful/unused params、useful/dropped returns、useful 值统计，不改 IR。
- 新增单测 `tests/native_interface_closure_test.cpp`：覆盖内部调用实参按形参 demand、
  返回字段逐字段、pin 接口全保留、vararg 固定形参保留/返回可裁、store/间接调用/分支三类根；
  通过。
- hexx64（S0 的无 pruning 产物，只读观察，1.7 s）：

  ```text
  functions=6187 params=13754 useful_params=13422 unused_params=237
  return_fields=7479 useful_returns=4625 dropped_returns=2854
  register_reads=7072 useful=1264 dead=5808
  ```

  这份 IR 没有任何 interface pruning，数字只用于确认闭包能跑通/可解释；S3 接回单 stage
  后再看真实效果。
- ctest：22 个测试，21 通过，1 个既有失败（`notdec.register_elimination.stack`）。

### 2026-11-26 S2：CloneFunction 式函数体重建（已实现 + 单测）

`materializeNativeInterfaces(module, result)`：

1. 对每个定义按 `KeptParams` / `KeptReturns` 建新函数（`createReplacementFunction`
   拿旧名、复制属性/metadata，再 `remapRegisterInterfaceMetadata` 按 kept 下标重映射）；
2. 逐函数 demand-driven clone body：
   - 旧 `Argument` → 新形参；被裁形参不会被 demand（demand 到就报错）；
   - 调用点：内部 callee 只传 kept 实参、vararg 尾参原样保留；外部/间接调用全部实参；
   - `extractvalue`：单字段返回直接映射到新 call；多字段按新下标；phi/select/insertvalue
     走 `demandField` 逐字段函数体重建；
   - `ret` 按 kept 字段的**字段来源**重建（insertvalue 链取插入值、call 结果取新下标、
     phi/select 逐字段、标量直接取值）；
   - 副作用（call/store/volatile load、terminator）作为根；纯值只在 UsefulValues 里才克隆；
   - 死链值从头不复制，没有“先擦谁”；
3. 所有新函数建好后批量替换旧函数（opaque pointer 下 `replaceAllUsesWith` + 删除旧函数）。

单测 `tests/native_interface_materialize_test.cpp` 覆盖并通过：
- 形参裁剪 + 调用点实参删除；
- 结构体返回裁成单字段，extract 直接映射到新 call；
- pin 外部函数签名不变、函数体内调用点重写；
- vararg 固定形参保留、尾参保留、死返回裁成 void；
- 结构体 call 结果进 phi、只 extract 字段 0 的逐字段函数体重建。

已知限制（记录，S3 前处理/观察）：
- `callbr` 暂不支持（fatal）；hexx64 上若出现再补；
- 整块聚合 phi/select 只有在“所有字段都有用、类型不变”时才整块克隆；若分析判了部分字段裁，
  使用方一定是 extract，走逐字段路径；
- 还没有接入 pipeline（stage 仍 no-op），也没有 hexx64 全量验证；这是 S3。

### 2026-11-26 S3：接入 final-cleanup 之后的单 stage（hexx64 跑通）

- `runInterfacePruningStage` 不再是 no-op：一次 `analyzeNativeInterface` +
  一次 `materializeNativeInterfaces`；`RemoveParams`/`RemoveReturns` 只用来补全
  kept 集合，不再有逐轮 apply。默认 pipeline 在 `final-cleanup` 之后加一个
  `interface-pruning`（binary 9 个 stage、IR 8 个），配置测试同步。
- 闭包/函数体重建联调中修掉的不一致（都是“闭包说死、函数体重建仍需要”的真问题）：
  - **内部 vararg 尾参是根**：尾参没有命名形参、`va_list` 消费动态，不能当死值；
    函数体重建原样保留，分析也必须 mark（否则尾参的生产者被裁）。
  - **返回字段的 select 条件**：`markReturnField` / `markAggregateField` 之前只
    传播 true/false，漏了 condition（FUN_29ea30 的 `%RSI.arg` 因此被误裁）。
  - **本地 store**：只有“被保留下来的 load 读过该栈槽”时才保留，否则连值一起丢；
    和 `markAggregateStores` 的语义对齐。
  - 函数体重建：phi fixup 放到 terminator 之后（i1 条件 phi 会在 terminator 的 demand
    里才被克隆）；字段 extract 按块插入、不做跨块缓存（phi 每个前驱边各自成立）；
    间接调用的 called operand 也要 demand；标量返回不做 extractvalue；
    死掉的 `notdec.*` helper 调用（结果没人用）直接不克隆。
- hexx64（同 S0 条件，`--start-stage register-elimination`）：

  ```text
  Native interface materialization: functions=6187 params_removed=205 return_fields_removed=2331
  TIME 227.20  EXIT=0
  verify: llvm-as + opt -passes=verify OK
  register_reads: local 6495 -> 4154, boundary 577 -> 555, clobber 241, latent 241
  unknown: calls 22 -> 21 (by_reason 不变的结构，只有 binding 少一条)
  ```

- 语义抽查：
  - `FUN_2a21b0`：vararg `(i64,i64,i32,i8,...)` 固定形参全保留、调用点 3 个尾参
    原样；返回 8 字段裁成 1 字段（旧字段 7，`%R11.range_summary_ssa`），调用点
    返回类型同步成 `i64`。
  - `FUN_49350`：返回 9 字段裁成 `{i64,i64,i64}`，保留旧字段 0/5/6
    （`%RDI.arg`/`%R8`/`%R9`），其余 6 个字段的计算整段消失。
  - `FUN_128360`：返回 8 字段裁成 `{i32,i64,i64}`，4 个形参保留，调用点同步。
- ctest：23 个测试 22 通过（既有 `notdec.register_elimination.stack` 失败）；
  `notdec.native_llvm.realworld_fortune_x86_64` / `_i386` 均通过。

### 2026-11-26 S4：旧路径/文档/术语清理

- 代码里已经没有旧 apply 的残留：`usedDroppedReturns`、`trimUnusedVarArgTails`、
  `scalarizeAggregateExtracts`、`eraseDeadInterfaceValueChains` 均无引用；
  `NativeInterfacePruningConfig` 只剩 `Enable/RemoveReturns/RemoveParams/Report`，
  没有轮数/迭代开关。`RegisterSummaryRewrite.cpp` 里的 `MaxRounds` 是寄存器
  summary 自己的分层循环，和接口裁剪无关，保留。
- 术语对齐 `Terms.md`：中文统一“函数体重建（body rebuild）”，不再使用被禁用的旧称；
  `NativeInterfacePruning.h` / `InterfacePruning.cpp` / 工具注释 / 本 plan 已替换。
  顺手去掉 header 里重复的 `<set>`。
- `DEBUG.md` §2.4 改成单 stage 语义：一次 Demand 闭包 + 一次函数体重建、
  vararg 尾参按 ABI 边界保留、`--interface-closure` / `--materialize-interfaces`
  两个只读/调试入口，链接指向本 plan。
- `Arch2.md` §10 规则 3 和效果数字改成函数体重建版本（hexx64 local 6,495→4,154、
  boundary 577→555、unknown 22→21、ctest/fortune 结果），不再描述
  scalarize → analyze → 删死值 → 多轮 apply。
- ctest 23 个 22 通过（既有 `notdec.register_elimination.stack`）；fortune
  x86_64/i386 通过。

### 2026-11-26 S5：收尾与验收

验收证据（同一份 hexx64 输入，`--start-stage register-elimination`）：

| 项 | 结果 |
| --- | --- |
| IR verify | `llvm-as` + `opt -passes=verify` 通过（S3 产物 `/tmp/hexx-s3.ll`） |
| 全量运行 | exit 0，227.20 s；函数体重建 6,187 个函数、删 205 形参 / 2,331 返回字段 |
| 语义抽查 | `FUN_2a21b0`（vararg 4 固定 + 3 尾参，返回 8→1 字段，旧字段 7）、`FUN_49350`（返回 9→3 字段，旧 0/5/6）、`FUN_128360`（返回 8→3 字段）的返回来源和调用点与新类型一致 |
| ctest | 23 个测试 22 通过；唯一失败是既有的 `notdec.register_elimination.stack`（clean HEAD 同样失败） |
| fortune | `realworld_fortune_x86_64` / `_i386` 均通过 |
| 指标（只作观察） | local 6,495→4,154，boundary 577→555，clobber placeholders 241，unknown calls 22→21 |

交付状态：

- 旧就地 apply、8 轮 analyze→apply、默认 pipeline 两遍 interface-pruning 全部删除；
  没有 fallback，没有双架构。
- 算法是“一次全局 Demand 闭包 + 一次函数体重建（body rebuild）”：签名和函数体同时
  按闭包生成，死链从头不复制；不再有“先擦谁”的顺序问题，也没有每轮重算。
- 单 stage 固定在 `final-cleanup` 之后、最后一个 instcombine / erase-dead-helpers 之前。
- 已知边界：`callbr` 未支持（hexx64 上没有）；整块聚合 phi/select 只在所有字段都
  useful（类型不变）时整块重建，部分字段裁时使用方一定是 extract；指令级
  `!notdec.register.*` metadata 随指令克隆保留，但引用旧 SSA 值的节点在旧函数删除后
  可能退化成空/undef（verify 不受影响，审计归因可能变弱），留作后续。
- 提交：S0 `fe5616d`/`d46324e`，S1 `4786df7`，S2 `6595ebb`，S3 `cde9880`，
  S3 记录 `c37788b`，S4 `86eeb80`，本记录随后提交。

### 2026-11-26 后续：按 LLVM CloneFunction 源码重构函数体重建

用户要求克隆实现尽量照 LLVM `CloneFunction.cpp` 抄改，避免手写漏 corner case。
对照 llvmorg-22.1.0 的 `CloneFunction.cpp` / `ValueMapper.h` 后重构为：

- **Pass A**：按 Demand 用 `Instruction::clone()` 克隆指令（保留旧操作数，不递归改
  操作数）；维护 `Values`（旧值→新值）和每块的 `OldOrder` / `BlockClones`，新克隆
  按旧指令下标插入，保证“跨块提前克隆”（例如循环体里的 call 被前驱块先 demand）
  不会打乱块内定义顺序。`PhiFixups` 和手写 phi incoming 修补删除。
- **Pass B**：克隆 terminator（ret 的字段来源在 `demandField` 里生成）。
- **Pass C**：`materializeMissingOperands` 对闭包外仍被 live 指令引用的旧值按需
  补克隆（循环到不动点）；然后一次性 `llvm::RemapInstruction`（对应
  `CloneFunctionBodyInto` 的第二遍），`RF_IgnoreMissingLocals`；blockaddress 按
  `CloneBasicBlock` 的做法映射（hexx64 无 blockaddress，未触发）。
- **Pass D**：指令 metadata 重映射。LLVM 的 `CloneFunctionInto` 不重映射指令附件，
  这里保留 VMap-aware 的 tuple 重映射补上；真实 register metadata 是纯字符串
  tuple，重映射是 no-op，但引用函数的节点会指向新函数（单测覆盖）。
- 逐字段类型改变（extract / per-field phi / select）仍是 materializer 特有的适配层，
  LLVM 的整函数克隆不处理类型变化。

验证：

- `native_interface_materialize_test` 通过（含“克隆指令 metadata 指向新函数”断言）。
- hexx64：TIME 242.60 s，EXIT=0，verify OK；205 形参 / 2,331 返回字段；
  local reads 4,156（比手写版 +2：补克隆了闭包外仍 live 的操作数），boundary 555，
  unknown 21，clobber placeholders 241。
- ctest 22/23（既有 `notdec.register_elimination.stack`）；fortune x86_64/i386 通过。

### 2026-11-26 后续(a)：`Values` → `ValueToValueMapTy` 贯穿全程（不做 b）

决定只做 (a)，保留显式 `materializeMissingOperands` fixpoint，不用
`ValueMaterializer` 替换。

- `FunctionMaterializer` 的 `std::map<const Value*, Value*> Values` 改成
  `llvm::ValueToValueMapTy VMap`；`run()` 开始时一次性放入：kept 形参、所有
  `NewFunctions`、旧函数本身、全部旧 block，以及 `hasAddressTaken` 的
  `BlockAddress`。
- 所有克隆（`clonePhi` / `cloneExtract` / `cloneCall` / `clonePlain` / `demand` /
  `materializeMissingOperands`）直接读写这个 VMap。
- `remapClonedOperands` 不再临时构建 VMap，直接把成员 VMap 传给
  `RemapInstruction(..., RF_IgnoreMissingLocals)`。
- `remapInstructionMetadata` 不再构建第三份 `std::map`，`remapMetadata` 的签名
  改成接收 `const llvm::ValueToValueMapTy &`，复用同一个 VMap。

验证：

- `native_interface_materialize_test` 通过；hexx64 输出与上一版**逐字节相同**
  （`cmp` IR identical），metrics 完全一致：local 4,156、boundary 555、
  unknown 21、clobber 241；TIME 240.59 s，EXIT=0，verify OK。
- ctest 22/23（既有 `notdec.register_elimination.stack`）；fortune x86_64/i386 通过。
- (b) 不做的原因：`ValueMaterializer` 回调里不能递归调用顶层 remap；返回的 clone
  操作数仍是旧值，且回调插入位置可能被当前 remap 循环跳过，仍需额外一轮/多轮
  remap（本质仍是 fixpoint）；它更适合全局值/声明，局部缺失保留显式循环更稳。

### 2026-11-26 术语清理：去掉被禁用的旧称，旧术语改名 `接口值`

用户要求：全仓库不再出现被禁用的旧称；先分清各处指什么，签名重建的改成“签名重建”，
其他含义先讨论、补进 `Terms.md`，再做替换。

- 本 subproject（排除 `build/`）共 81 处旧称、25 个文件。唯一真正指“签名重建”的是
  `logs/20261124-02...:20` 的“最后一次…签名”，已改成“最后一次签名重建”。其余是：
  - 把宽度计划/标志位/零扩展链生成到 IR（约 40 处）；
  - 把 unknown/寄存器读/实参/常量等具体值生成到 IR（约 25 处）；
  - 审计/metrics 里的 IR 寄存器读计数（9 处）；
  - final-cleanup 在中间生成 IR、三步生成、生成提前（3 处）；
  - `--print-config` 打印具体配置（1 处）；
  - 原写法“延后接口…”改成“延后接口重建”（1 处）；
  - 术语规则/记录的自我引用（2 处）。
- `Terms.md` 新增总目 **IR 生成与接口重建**，分级列出：生成 IR（含宽度计划、
  标志位/零扩展链、unknown/寄存器读/实参）、IR 寄存器读、签名重建、
  延后接口重建、接口值；并删掉规则行里的旧称字样。
- 另一个旧术语全局改名 **接口值**，定义：由入口形参 / 返回槽 / 调用点实参承载的
  寄存器值；值优先级：接口值 > 寄存器读 > `notdec.unknown`。同时改
  `AGENTS.md`、`Arch2.md`、`paper/`、本 subproject 的 `logs/` 和代码注释；
  个别通用用法（Funcdata 的共享容器）改成“共享数据结构”。
- 验证：本 subproject 全文搜索两个旧词均为 0；代码 diff 只有注释变化
  （非注释行 0 增删）；`ninja notdec-native-llvm` 通过；ctest 22/23（既有
  `notdec.register_elimination.stack` 失败）。
- 外层 `/sn640/NotDec` 的文档（EVM/type inference 等）仍使用这些词，但属于
  另一套上下文，未纳入本次替换。
