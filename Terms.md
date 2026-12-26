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

### 第 7 代分层通道与接口裁剪（2026-12-26）

- **直通位（through bits）**：callee 未改写（`MayBeDefined = 0`）从而调用后直接沿用调用前值的寄存器位。直通位在调用者内部走本地值流，不进入 callee 的返回槽或形参签名。
- **标准 ABI 通道 vs 非 ABI 扩展通道（Tier 1 vs Tier 2）**：
  - **标准 ABI 通道（Tier 1）**：ABI 定义的返回/参数寄存器（含罕见改写的 `Unaffected` 寄存器），常规观察即可建返回槽；
  - **非 ABI 扩展通道（Tier 2）**：非 ABI caller-saved 临时寄存器（如 x86_64 的 `RCX`/`RSI`/`RDI`/`R8`..`R11`），仅在强准入条件同时满足（强观察 + callee must-def `MayBeEntry = 0` + 非纯 clobber/入口来源）时才允许升格为自定义返回槽。
- **强/弱观察分级（Hard / Soft observation）**：活跃性与被观察位传播区分两级单调来源——**强观察（Hard）**来自直接内存写、分支/控制流、已知确定实参、根函数 ABI 返回等真实语义消费；**弱观察（Soft）**来自间接调用、未知外部/vararg 尾参、`ReturnEntry` 反灌或 Tier 2 非 ABI 出口。通过独立维护 `HardEntryDemanded` / `HardLiveOut` 防止 Soft 观察经 callee/caller 往返洗白为 Hard。
- **后置死接口裁剪（DRFE / DAE，Dead Return Field / Dead Argument Elimination）**：在 `register-interface-rewrite` 完成后、纯 LLVM IR 级按不动点执行的 100% 编译器级 sound 裁剪——仅针对接口可改的内部非变参函数，删除所有调用点均未 `extractvalue` 的结构体多返回死字段与函数体内 `use_empty` 的死形参（保留普通单标量返回类型以避免级联误删）。
- **局部阻断（containment）**：面对信息不足或仅条件路径诱导的非 ABI 寄存器读，宁可在局部保留一条 `load @REG` / `partial_read`，也不盲目升格为跨函数形参或返回槽引发全调用图扩散。
