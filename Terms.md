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

寄存器 Demand / useful 分析里，旧的 `seed` 标识符统一改为 `initialize...`：

- `seedAbiReturns` → `initializeAbiReturnDemand`；
- `seedSinks` → `initializeSinkSet`；
- `seedOperand` → `initializeObservationRoot`；
- 原来的 `SeedAllWrittenCarriers` → `InitializeAllWrittenDemand`。

中文按角色说：

- **Demand 分析初始值**：放进 Demand 定点、作为传播起点的位段；
- **初始观察值**：值层需求分析里作为观察根的值。

不新造一个总称。

### 寄存器 Demand

寄存器 Demand 分析里，中文不使用“需求”，统一写 `Demand`（例如 `ExitDemand`、`EntryDemand`、`Demand 定点`）。

### 接口签名重建（interface signature rewrite）

interface-pruning 的执行步骤：按 demand 闭包确定每个函数的新签名，重建函数体以匹配新签名，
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
