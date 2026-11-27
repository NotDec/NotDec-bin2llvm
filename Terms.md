# 术语表（Terms）

本文件只记录**已经讨论并达成一致**的术语。未讨论过的词不登记。

规则：

- 未登记的术语/概念，首次出现必须用一句话精确定义，或先讨论定下来；不要自造术语。
- 代码标识符和英文缩写可以保留，中文表述按本表。

## 已统一

### 寄存器读（register read）

直接以寄存器 global 为地址的 `load`，或 `notdec.partial_read.*(@REG, offset)`；也就是在 IR 里直接读寄存器文件，不是从函数参数/返回值拿到的值。

旧称“裸读”，不再使用；中文统一说“寄存器读”。

### seed → initialize

寄存器活跃性 / useful 分析里，旧的 `seed` 标识符统一改为 `initialize...`：

- `seedAbiReturns` → `initializeAbiReturnLive`；
- `seedSinks` → `initializeSinkSet`；
- `seedOperand` → `initializeObservationRoot`；
- 原来的 `SeedAllWrittenCarriers` → `InitializeAllWrittenLive`。

中文按角色说：

- **活跃性分析初始值**：放进活跃性定点、作为传播起点的位段；
- **初始观察值**：值层被观察位分析里作为观察根的值。

不新造一个总称。

### 寄存器活跃性（register liveness）

寄存器位级的反向 May 分析，配合跨过程传播：某位在程序点 P 之后是否可能被读到。
每个函数两个位掩码：

- **入口活跃位（`LiveIn`）**：函数入口处已被需要的寄存器位（live-in）；
- **出口活跃位（`LiveOut`）**：函数返回后 caller / 外部还会读的寄存器位（live-out）。

中文不写“需求”，也不写 `Demand`。同一套词分四类，不要混用：

- 寄存器层：**活跃性**（`LiveIn` / `LiveOut` / 活跃性定点）；
- 效应事实：**`MayBeEntry` / `MayBeDefined` / `MayUseEntry`**（见下节）；
- 值层：**被观察位 / demanded bits**（`computeDemandedBits`）；
- 接口裁剪：**使用闭包（useful closure）**，不叫 demand 闭包。

### 效应事实（MayBeEntry / MayBeDefined / MayUseEntry）

前向 May 的摘要，描述每个寄存器位在出口处的值来源：

- **`MayBeEntry`**：某条到达出口的路径上，该位仍是入口值（入口定值可能到达出口；补集就是 must-def）；
- **`MayBeDefined`**：某条到达出口的路径上，该位被本函数或其 callee 改写过（may-def）；
- **`MayUseEntry`**：入口值在被改写前被读到（向上暴露使用，upward exposed use）。

`ReturnEntryMask = LiveOut ∩ MayBeEntry ∩ MayBeDefined`：返回槽里“可能还是入口值”的混合位。

### 接口签名重建（interface signature rewrite）

interface-pruning 的执行步骤：按使用闭包（useful closure）确定每个函数的新签名，重建函数体以匹配新签名，
再整体替换旧函数。子步骤叫“函数体重建（body rebuild）”；不加限定的“签名重写”专指已有的
register signature rewrite。中文不使用被禁用的旧称，统一用上面的术语。

### IR 生成与接口重建

- **生成 IR（emit into IR）**：把分析结果、宽度计划、占位值（`notdec.unknown`、寄存器读）、
  标志位等变成 IR 指令或常量。具体说“生成寄存器读”“生成 `notdec.unknown`”
  “把宽度计划生成到 IR”。
  - 宽度计划 → IR：`partial_read` 收窄、寄存器写入值截断。
  - 标志位 / 零扩展链 → IR：lifter 发出的 CF/OF/SF/ZF/PF 与 32 位写零扩展形态。
  - `notdec.unknown` / 寄存器读 / 实参 → IR。
- **IR 寄存器读**：`--register-read-audit` / metrics 中实际出现在 IR 里的 `load @REG` /
  `partial_read`，与 `latent_clobber_reads`（潜伏 clobber 读）相对。
- **签名重建**：接口签名重建里“最后确定/生成签名”这一步；不改写已有的
  register signature rewrite（后者叫“签名重写”）。
- **延后接口重建（deferred interface rebuild）**：先建值图、后确定接口；入口/调用后状态
  先用符号节点表示，接口值晚点再重建。
- **接口值（interface value）**：由入口形参 / 返回槽 / 调用点实参承载的寄存器值。
  值的优先级：接口值 > 寄存器读 > `notdec.unknown`。
