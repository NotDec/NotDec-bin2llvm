# 术语表（Terms）

本文件只记录**已经讨论并达成一致**的术语，以及**正在讨论、尚未定稿**的候选词。未讨论过的词不登记。

规则：

- 只把讨论一致的词写进“已统一”；未定稿的放在“讨论中”。
- 未登记的术语/概念，首次出现必须用一句话精确定义，或先讨论定下来；不要自造术语。
- 代码标识符和英文缩写可以保留，中文表述按本表。

## 已统一

### 寄存器读（register read）

直接以寄存器 global 为地址的 `load`，或 `notdec.partial_read.*(@REG, offset)`；也就是在 IR 里直接读寄存器文件，不是从函数参数/返回值拿到的值。

旧称“裸读”，不再使用；中文统一说“寄存器读”。

## 讨论中：seed 的含义与替换

`seed` 在本仓库不是随机种子，也不是搜索起点；它指**算法开始时放进 worklist / demand 的初始元素**，是单调传播的起点。当前有三类用法：

1. **需求初值**：初始化 `Demands` 的非零位段，让需求定点有东西可传。
   例如 `seedAbiReturns` 把 ABI 返回寄存器作为根函数的初始退出需求；
   `SeedAllWrittenCarriers` 把每个 internal callee 的 `MayNonEntry` 全部作为初始退出需求。
2. **汇点初值**：初始化 useful 反向分析的汇点集合。
   例如 `seedSinks` 把 external 返回、逃逸 store、条件分支、external/indirect 调用实参、`resume` 放进 worklist。
3. **观察初值**：初始化值层需求分析的观察根。
   例如 `seedOperand` 把返回值、调用实参、store 值、分支/switch 条件、比较操作数按满宽放进 worklist。

之前讨论的候选（注入、预置、补入、播种/种子）都不合适：它们只描述“把东西加进去”的动作，无法覆盖三种不同角色；`seedSinks` 和 `seedOperand` 并不是“注入”。

当前倾向：**不找单一替换词**，按角色命名：

- 需求初值 → `initializeAbiReturnDemand` / `initializeAllWrittenDemand` 等；
- 汇点初值 → `initializeSinkSet`；
- 观察初值 → `addObservationRoot` / `initializeObservationRoots`。

中文可以描述为“作为初始需求 / 初始汇点 / 初始观察值”，不新造一个总称。状态：未定稿，待确认。
