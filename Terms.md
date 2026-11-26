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
register signature rewrite。中文不写“物化”。
