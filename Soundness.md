# 寄存器三事实的语义、转移与可靠性

> 范围：本文只讨论寄存器层的三个事实 **MayUseEntry / MayBeDefined / MayBeEntry**。
> 不涉及活跃性（LiveIn / LiveOut）、值层被观察位、接口物化与 pruning。
> 代码位置以当前仓库为准（`lib/passes/register/`）。

## 1. 代码位置

| 内容 | 位置 |
|---|---|
| `Cell`（U / D / P 三元组） | `lib/passes/register/RegisterSummaryInternal.h:78` |
| 格底 / 逐位运算 | `lib/passes/register/RegisterSummarySupport.cpp:106`（`defaultCell`）、`:713`（`joinCell`）、`:914`（`readRegister`）、`:924`（`writeRegister`）、`:953`（`restoreRegister`） |
| 指令转移 | `lib/passes/register/RegisterSummaryFlow.cpp:212`（`transferInstruction`） |
| 调用转移 | `lib/passes/register/RegisterSummaryRewrite.cpp:225`（`applyFunctionEffect`）、`:291`（`applyAbiCallClobbers`）、`:180`（`transferCall`） |
| 函数内求解 | `lib/passes/register/RegisterSummaryCore.cpp:248`（`solveFunction`） |
| SCC 自底向上 | `lib/passes/register/RegisterSummaryCore.cpp:172`（`runBottomUp`） |

## 2. 语义

### 2.1 入口值 / 新值

对函数 `F`、寄存器单元 `R` 的某一位：

- **入口值**：进入 `F` 之前该位携带的值（调用者给的、或更早的上下文给的）。
- **新值**：`F`（或 `F` 调用到的函数）写入的、与入口值来源不同的值。

这里用的是**来源（provenance）**而不是数值：一次写就算来源变成“新值”，即使数值碰巧相等；
反过来，把可证明来自入口值的值写回寄存器（`restoreRegister`）算“来源仍是入口值”。

### 2.2 三个事实

对 `(F, R)` 的每一位，定义三个集合（都是“存在一条有限路径”的存在性性质）：

| 事实 | 定义 |
|---|---|
| `MayUseEntry`（U） | 存在一条路径和一次读，这次读观察到的是**入口值**（读之前该位没有被写成新值）。 |
| `MayBeDefined`（D） | 存在一条**出口**路径，该位在出口处是**新值**。 |
| `MayBeEntry`（P） | 存在一条**出口**路径，该位在出口处仍是**入口值**。 |

两条出口路径性质是互补的：每一条出口路径上，该位要么是入口值（P 的见证），要么是新值（D 的见证），
所以恒有

```
P ∪ D = 全 1
```

这就是本文反复用到的**不变量**。它不是额外假设，是上面语义的直接推论；实现里
`writeRegister`（`P &= ~mask; D |= mask`）、`restoreRegister`（`P |= mask; D &= ~mask`）、
`joinCell`（三者都取并）都保持它。

## 3. 抽象域与两个序

每个位上的抽象状态是 `(U, P, D) ∈ {0,1}^3`，且 `P∪D=全1`。于是 `(P,D)` 只有三种取值：

| 名字 | P | D | 含义 |
|---|---|---|---|
| `preserved` | 1 | 0 | 出口仍是入口值 |
| `mixed` | 1 | 1 | 有的路径保留、有的路径被改成新值 |
| `written` | 0 | 1 | 出口一定是新值 |

配合 `U ∈ {0,1}`，每个位一共 6 个抽象值。本文用两个序：

**状态序 `≼`（函数内数据流用）**：逐位逐分量取子集，`P` 也是“越大越可能保留”。

**行为序 `⊑`（函数间定点用）**：`U`、`D` 越大、`P` **越小**，表示“行为越多”：

```
e1 ⊑ e2   ⇔   U1 ⊆ U2  ∧  D1 ⊆ D2  ∧  P1 ⊇ P2
```

`(P,D)` 在行为序下是一条链：

```
preserved  ⊑  mixed  ⊑  written
（identity / ⊥）          （clobber 方向）
```

这也是“空 `FunctionEffect` = identity”的由来：`cellIn` 对缺失寄存器返回 `defaultCell`
（`P=全1, D=U=0`），即 `(preserved, U=0)`——行为最少的元素。

注意 `P` 在两个序里方向相反，这是后文所有微妙之处（以及一个精度限制）的根源。

## 4. 转移规则

### 4.1 函数内

设当前状态为 `(U, P, D)`：

| 指令 | 转移 |
|---|---|
| 函数入口 | `U=0, P=全1, D=0`（identity） |
| `load @R` | `U \|= P & fullMask`（读的是入口值当且仅当该位可能还没被写） |
| `partial_read @R[o,w]` | `U \|= P & rangeMask(o,w)` |
| `store @R`（整寄存器） | `P &= ~mask; D \|= mask`（写新值） |
| 写回可证明的入口值（`restoreRegister`） | `P \|= mask; D &= ~mask` |
| `partial_write @R[o,w]` | 只对写到的位 `P &= ~mask; D \|= mask` |
| `partial_write` 写 x64 低 32 位（`E*`） | 整个寄存器 `P=0, D=全1`（高 32 位被清零） |
| 基本块汇合 | 三个分量都取并（“存在一条前驱路径”），见 `joinCell` |
| 内部函数调用 `call C` | `post.U = U \| (C.U & P)`；`post.P = C.P & P`；`post.D = (C.P & D) \| C.D` |
| 外部 / 未知 / 间接调用 | 对所有非 `Unaffected`、非段基址单元 `P=0, D=全1`（clobber） |
| 已知外部 shape / 变参 shape | 在 clobber 之外，按 shape 的 `Inputs` 记入口读（`U \|= mask`） |
| 未知外部 | RE 里用 `NoInputs`（只 clobber，不记输入）；`AbiInputs` 是可配策略，不是生产默认 |
| `noreturn` 调用 | 当前路径不再可达（`Reachable=false`），后续指令不参与出口 |

`markInstructionEntryValueReads` / `markEntryValueRead` 会把“把入口值用于其他指令”的情况也记进 `U`
（例如把入口值存回内存），口径与“读观察到入口值”一致。

### 4.2 两个引理

**引理 1（不变量保持）**：若 `P∪D=全1`，则 §4.1 的每条转移之后仍成立。

- 写：`P'=P&~m`、`D'=D|m`，`P'∪D' = (P&~m)|(D|m) = (P|D) = 全1`；
- 恢复：`P'=P|m`、`D'=D&~m`，同理；
- 汇合：`(P1|P2)∪(D1|D2) = (P1∪D1)∪(P2∪D2) = 全1`；
- 调用：`P'=C.P&P`，`D'=(C.P&D)|C.D`，`P'∪D' = (C.P&(P|D))|C.D = C.P|C.D = 全1`。

**引理 2（调用转移里 D 的化简）**：在 `P∪D=全1` 下，

```
post.D = (C.P & pre.D) | C.D  =  pre.D | C.D
```

证明：逐位看。若 `C.P=1`，则 `post.D = pre.D | C.D`；若 `C.P=0`，由不变量 `C.D=1`，右边也是 1。
所以 `D` 的转移实际上就是一个纯并集，**不依赖 `P`**。这条引理是 §6 里“D 精确”的基础。

## 5. 函数内：给定 callee 事实，结果是精确的 MOP

固定所有 callee 的 effect 之后，`solveFunction` 在函数 CFG 上做前向数据流：

- 转移函数（§4.1）对状态序 `≼` 单调：写只 kill `P`、gen `D`；读只 gen `U`；调用对 `U/P/D`
  都在 `≼` 下单调；汇合是 `≼` 的上确界（逐分量并）。
- 入口状态固定；对每个块，worklist 反复传播直到稳定。
- 由标准单调数据流理论，结果是所有路径状态的并（MOP），即每个块上“存在一条路径”的精确集合。

因为三个事实的语义都是“存在一条路径”的存在性性质，MOP 与 §2 的语义逐位一致；
`restoreRegister` 依赖 `ValueOrigins`（一个 must 性质的来源事实：只有可证明是入口值时才恢复），
在这个前提下它也是精确的。

所以：**函数内这一层没有近似，只有“给定 callee 事实”这个参数。**

## 6. 函数间：SCC 自底向上定点

### 6.1 迭代形式

把 `Effects` 当变量。对函数 `F`，定义

```
f_F(E) = solveFunction(F, E 作为 callee 事实) 得到的 effect
```

`runBottomUp` 按调用图 SCC 逆拓扑序处理：先算 callee 的 SCC，再算 caller；SCC 内部用
`while (changed)` 全量重算，直到一整轮无变化。初始化（修复后）是：

```
Effects = { 每个有函数体的函数 : identity }
```

identity 在行为序下是 ⊥：`(U=0, D=0, P=全1)`。对内部 callee，`Effects.count != 0` 恒成立，
于是走 `applyFunctionEffect(identity)`（无操作）；declaration / 间接调用仍然没有条目，走 clobber。

### 6.2 MayBeDefined：最小不动点 = 精确

由引理 2，跨调用时 `D` 的转移是纯并集 `post.D = pre.D | C.D`，**不依赖 `P`**。
函数内的写/恢复 kill 由 §4.1 的普通数据流处理，但它同样不读 `P`。于是 `D` 这个子系统是
“从入口到出口存在一条写了这位（且没有被可证明的恢复清掉）的路径”的可达性问题：

```
D_F = 函数内 D 数据流(G_F, ⋃_{call C in F} D_C)
```

其中对 callee 的唯一依赖是并集 `D_C`。在一个 SCC 内，从 `D=0` 出发的迭代是单调递增的
Kleene 序列，收敛到**最小不动点**——正好就是 §2 的 `D` 语义。SCC 归纳到整个模块，
所以 `D` 是**精确**的（在无 `NoReturn` 干扰的模型内，见 §7）。

这也解释了旧实现的问题：旧实现在 SCC 内部第一次求解时把尚未算出的 callee 当成未知外部调用
（`D=全1`），`D` 的迭代从 ⊤ 出发，收敛到**最大不动点**。对自递归且从不写该寄存器的函数
（hexx64 `FUN_10b230`，汇编里一条都不写 R8/R9/R10/RCX），最大不动点仍然是 `D=全1`，
于是凭空长出返回槽和入口寄存器读。

### 6.3 MayBeEntry：最大不动点，方向安全

`P` 的转移是 `post.P = C.P & pre.P`（交）加汇合处的并。在状态序 `≼` 里它单调；从 identity
（`P=全1`）出发的迭代只减不增，收敛到**最大不动点**。

设 `P_exact` 是 §2 的精确事实。可以证明 `P_exact` 是这套方程的一个解（存在性路径的组合
在调用边界上恰好是 `C.P & pre.P`：调用者前缀与 callee 路径可以自由组合）。于是最大不动点

```
P_analysis ⊇ P_exact
```

即 `P` 可能**过近似**“仍可能是入口值”。这不是 unsafe 的方向：`P` 越大，`ReturnEntryMask`
与 `U` 里的入口位只会更多，接口只会多出载体，不会少。

反例（自递归，所有出口路径都写、但递归调用给了一个“保留”的假象）：

```
A: if (c) write R; else call A; ret
```

方程 `P_A = 0 | P_A`，不动点有 0 和 1；精确值是 0（每条有限出口路径都写了），
分析从 identity 收敛到 1。多出来的 `P` 会让调用点多带一个入口载体，但不会少。

### 6.4 MayUseEntry：在无环调用图上精确，在 SCC 环上过近似

`U` 的转移 `post.U = U | (C.U & pre.P)` 对 `C.U` 单调、对 `pre.P` 单调，但 `P` 本身在迭代中
减小，所以 `U` 相对 callee 的 `D/P` 是**反单调**的：callee 写得越多，caller 的读越不可能是
入口值。这带来一个和新版初始化相关的精度限制：

- **无环调用图**：每个函数在 callee 事实最终确定后只算一次，`U` 精确。
- **有环 SCC**：联合迭代时，第一轮按 identity（callee 什么都不写）算出的读事实可能被“锁住”。
  由于 `U` 只并、不回退，这个过早的种子会通过环自我支撑，停在比最小不动点更大的解上，
  而且**取决于 SCC 内函数的处理顺序**。

最小反例（`R` 一位）：

```
A: call B; read R; ret
B: if (d) { call A; } write R; ret
```

`A`、`B` 在同一个 SCC。精确事实：`U(A)=0`（`B` 在返回前一定写了 `R`），`U(B)=0`（`B` 不读 `R`），
`P(A)=P(B)=0`，`D(A)=D(B)=1`。方程化简为

```
A.U = B.U | B.P        B.U = A.U        B.P = 0
⇒ A.U = B.U = 任意值（0 和 1 都是不动点）
```

- 先处理 `A`：第一轮 `B` 还是 identity（`P=1`），`A` 的读置 `U=1`；之后 `B.U=A.U=1`、
  `A.U=B.U=1`，收敛到 `U=1`（过近似）。
- 先处理 `B`：第一轮 `B` 就写了 `R`（`P=0`），`A` 的读不置 `U`；收敛到 `U=0`（精确）。

两种顺序都 sound（都不会把“真入口读”漏掉），但结果不唯一。`U` 偏大会让调用点多出入口形参，
属于“多载体”方向的代价，不会丢值。

### 6.5 结论

| 事实 | 初值 | 迭代方向 | 定点 | 相对精确值 |
|---|---|---|---|---|
| `MayBeDefined` | `∅`（⊥） | 只增 | 最小不动点 | **相等**（精确） |
| `MayBeEntry` | 全 1（identity） | 只减 | 最大不动点 | **过近似**（安全） |
| `MayUseEntry` | `∅` | 只增（但受 `P` 反单调影响） | 无环精确；环上可能高于最小 | **过近似**（安全） |

这三个方向正好是接口构造需要的方向：`D` 精确保证“该有的返回槽一个不少”；`P`、`U` 过近似
保证“该有的入口载体/形参一个不少”。漏 `D`、漏 `U`、漏 `P` 才会造成值链断裂；多出来只是接口膨胀。

## 7. `NoReturn` 的裂缝

上面所有“从底出发、只增/只减、收敛到最小/最大不动点”的论证都默认**转移函数 f 在迭代期间不变**。
`NoReturn` 是唯一的例外：它从 `false` 翻到 `true` 时，`markNoReturnExit` 让调用之后的路径消失，
出口路径集合变小，effect 可能**变小**——相当于迭代中途换了 f。这时 Kleene 定理的前提不成立：

- 序列不再保证单调，理论上可能停在比最小不动点更大的解上，也可能不终止；
- 当前 `while (changed)` 没有轮数上限。

hexx64（21 个 noreturn 函数）与 fortune 实测都收敛，但这是经验事实，不是证明。
严格化有两条路：

1. 把 `NoReturn` 作为独立的前置定点先算完并冻结（它只依赖出口可达性与 callee 的 `NoReturn`，
   不依赖 `U/P/D`），再跑三事实的迭代；
2. 或者在某轮出现 `NoReturn` 翻转时，把该 SCC 的成员重置回 identity 重新迭代。

## 8. 模型假设（“sound”是相对这些假设说的）

1. **外部 / 未知 / 间接调用 = clobber**：所有非 `Unaffected`、非段基址单元 `D=全1, P=0`；
   已知外部 shape 时再按 shape 记输入。这是抽象选择，不是从二进制证明出来的。
2. **`Abi.Unaffected`（callee-saved）**：`applyFunctionEffect` 跳过这些单元，按 ABI 认为 callee
   原样保留；这依赖 ABI 模型本身。
3. **部分写**：`partial_write` 只覆盖写到的位；x64 低 32 位写按“清零高 32 位”处理。语义来自
   lifter 的约定。
4. **`restoreRegister`**：依赖 `ValueOrigins` 的 must 性质（只有可证明来自入口值的值才恢复）。
5. **栈、canary、vararg 等**：不在本文范围；它们通过改写进入 `@R` 的读写，最终仍按 §4.1 记账。

## 9. 实测

- **不变量**：hexx64 当前产物里抽查 333 个共享 summary 节点，`P∪D=全1` 0 违反。
- **bug A 见证**：`FUN_10b230`（0x10b230，自递归）的汇编不写 R8/R9/R10/RCX，
  旧实现 `MayBeDefined=全1` → 返回 5 个字段 + 4 条入口读；修复后 `MayBeDefined=0`，
  签名收缩为 `i8 @FUN_10b230(i64, i64)`，0 条入口读。
- **规模**：hexx64 全量 `modified`（`D` 为真的 unit 数）178688 → 177637，形参 13789 → 13778，
  返回字段 7689 → 7649；`notdec.unknown` 23 → 23。

## 10. 已知限制与后续

1. `MayUseEntry` 在 SCC 环上的过近似与处理顺序依赖（§6.4）。最小修法不是把 `D` 单独拆出来算，
   而是在 SCC 收敛后**固定 `P/D` 再重算一遍 `U`**（`U` 对固定 `P` 是纯并集），这样 `U` 的
   定点与顺序无关；也可以给迭代加轮数上限并断言。
2. `NoReturn` 未冻结（§7）。
3. `MayBeEntry` 的最大不动点在某些环上会比精确值大（§6.3），代价是多出入口载体；
   如果以后要收紧，需要把“所有出口路径都写”（must 性质）单独建模，再从它推出 `P`，而不是从 `P` 的最大不动点反推。
4. 本文只证明到“三事实相对模型 sound 且方向安全”；接口物化（形参/返回槽/裁剪）另文讨论。
