# 局部 Range SSA + 纯只读跨函数分析 + 延后接口重建架构规划

## 原始 Prompt

> 当前在第二遍那边带有自顶向下的算法的设计上，我还是有点没想清楚，怎么弄合适，下面是之前讨论的我的思考过程
>
> ```text
> 阅读Arch2.md，充分理解代码。当前第二遍NativeRegisterSummary中，两遍liveness分析中，有个窄化这个步骤。当前第二遍NativeRegisterSummary中，自底向上和自顶向下的分析主要是为了什么，是不是主要是为寄存器消除，即range SSA服务的？如果是的话，那中间有个窄化这个会改变IR的步骤就不太合理。窄化应该都拆开，拆成有价值的部分，以及没有价值的部分。然后没有价值的部分交由后续的DCE消除。特别是当前存在这个矛盾的点：为什么窄化后需要重算facts，重跑 runBottomUp，这个结构就不合理。
>
> 认真思考，我说的对不对。只阅读文档和代码，不要阅读logs/下面的日志
>
> 我依然觉得，寄存器消除部分就不应该引入这种导致语义变化的部分，从而保证语义一致，分析不需要算两遍。这样架构上更加简洁，分工明确。
>
> 窄化的具体场景到底是什么，使用到了哪些分析的结果？
> - 是否可以不使用这些静态分析的结果，挪到summary前面，
> - 或者保证语义一致，挪到summary后面？（可能思路还是从“把窄化拆开，拆成有价值的部分和无价值的部分”这一点出发。读部分的窄化对接口的影响，可以算法内怎么注意和处理一下吧，即不把没有价值的窄化纳入接口的分析上。）
>
> 能不能把自底向上和自顶向下的分析弄成一个Analysis Pass，然后这个改写弄成一个使用它的pass，但是preserve前面的analysis Pass，比如通过调整分析结果，映射到重写后的IR？
> 然后后面的签名细化和重写也用签名的自底向上和自顶向下的分析的Analysis Pass的结果，总之分析Pass只需要跑一遍。
> 后续的post-rewrite cleanup弄成一个Pass，不需要使用Analysis Pass的结果。
>
> 这种分析Pass，以及Pass的拆分还是比较外围的改动。当前我觉得最重要的核心还是，我还是不太理解，为什么窄化这个操作必须放在这个位置，它解决的是什么问题，可以通过在其他位置弄独立的Pass解决吗？难道它影响了函数接口的推断？
>
> 感觉得回退到加入窄化之前，比如先把窄化关掉，看看IR里会出现什么问题？然后再重新思考窄化的这种解决方式对不对。需要这样做吗？还是可以直接举出例子？
>
> 写和读怎么理解，寄存器写对应的可能是某个值的定义，所以如果后面没有使用点的话，就很容易被消除掉，留着也行。读的话，寄存器读代表可能有对应的使用，所以应该多消除读吗？
> 另外，第一个例子里面，寄存器读的话，我们读出来是SSA Value，有哪些使用都是确定的，毕竟后面别的地方要用的话，直接会重新从全局变量寄存器里面load。第一个例子真的依赖我们的自底向上自顶向下静态分析吗？举例的同时，分析一下窄化对应的几个情况（好像是4个），具体为什么依赖我们静态分析的结果
>
> range SSA是负责消除寄存器的吗？它是怎么做的来着？能不能先跑一个初步的range SSA，在不知道函数签名的情况下，消除函数内确定可以消除的寄存器部分。
>
> 或者，有没有可能这样更好：把range-SSA构建算法直接拓展到跨函数？感觉就是和函数签名的确定这一块怎么合并一下？感觉好像有点复杂，可能不如前面的方法？我也不太确定
> ```
>
> 什么样的分析架构更加合理？窄化处理的几种情况，能否有更好的方式去处理？或者说当前的各种分析怎么更合理地组织起来
>
> 针对中长期的最合理的架构，这个方向直接改的话，大致要怎么改？logs/下写一个规划文件吧。同时涵盖当前对话给出的整体的问题分析和思路流程

---

## 实施计划总览

- [x] **Phase 0：止血与基线快照**（2026-12-01 完成：Mode B 默认关闭、x64 低 32 位
  零扩展回归测试、hexx64 快照与基线指标；fortune 两架构回归通过）
  - 关闭存在语义风险的写声明宽度窄化（`NarrowDeclaredWriteWidth` / Mode B），补充回归测试覆盖 x86-64 低 32 位写零扩展场景。
  - 按 `DEBUG.md` §2.1.1 保存 `fortune`（x86_64/i386）与 `Bench2`（如 `hexx64`）在 `register-elimination` 前的快照及当前指标基线（IR 体积、寄存器读、unknown、形参/返回槽数、耗时）。
- [~] **Phase 1：引入符号边界表示 + 函数内局部 Range SSA + 局部标准优化**
  （2026-12-01：边界节点、局部 SSA、标准位运算、InstCombine/BDCE、call_in 证据、
  块尾扫描、回放 A/B 已完成；剩 x87 纳入与 hexx64 回放 A/B）
  - 定义边界 helper（入口值、调用前/调用后寄存器状态、出口值），实现独立的函数内 pass `NativeLocalRegisterSSA`（不依赖函数签名，100% 保持语义等价）。
  - 在局部 Range SSA 中将函数内部分读写直接转成标准位运算 / SSA 值流（含 x86-64 低 32 位写显式 `zext i32 -> i64`），紧接标准 LLVM `InstCombine + BDCE + DCE`。
  - 验证此阶段后 IR 语义等价（LLVM 22 `verify`），并统计自动消除的死标志位、局部死写与局部宽读数量。
- [x] **Phase 2：纯只读跨函数分析**（2026-12-01 完成：`register-demand-analysis`
  stage、边界位级工作队列、入口/返回/边界读/外部返回事实、shape 推导与旧
  pipeline 交叉验证；见 §6.7–6.8）
  - 基于局部 Range SSA 的符号边界实现只读跨函数分析，**彻底不再修改 IR**：
    1. 第一遍（外部调用点证据采集）：直接检查 `call_in` 的 SSA 定义来源（替代全局 `State` 上手工维护的 `RegisterOriginBits`/`EntryCopies`/`ValueOrigins`），复用 `inferExternalCallShapes` 推断未知外部 / vararg 签名，并完成 `noreturn` 闭包截断。
    2. 第二遍——结构效应（自底向上 SCC，只跑一遍）：计算不变的 `MayBeDefined`、`MayBeEntry`、`NoReturn`，并对内部 callee `MayBeDefined = 0` 的寄存器位接通调用前后的透传关系。
    3. 第二遍——统一跨函数按位被观察位 / 活跃性单调不动点（只跑一遍）：从可观察 sink 与 ABI 根出发，沿函数内 SSA def-use 边与跨函数调用边单调 `|=` 收敛，直接产出精确的 `EntryDemanded`（替代经窄化修正的 `MayUseEntry`）与 `LiveOut`。
- [~] **Phase 3：延后接口签名重建（`NativeRegisterInterfaceRewrite`）**
  （2026-12-01：新 pass/stage 已落地，内部接口、已知/未知外部调用类型化、
  地址取用 thunk 全部接通，fortune 双架构与 hexx64 verify 通过；剩
  `interface-pruning` 收口、默认 pipeline 切换与指标对齐）
  - 复用 `RegisterSignatureSlots` / `RegisterSignatureRewrite` 的签名规则（保持默认模式与 `sound` 模式两套策略不变），基于 Phase 2 的只读分析结果确定函数与调用点签名。
  - 将 Phase 1 留下的符号边界节点直接替换为函数形参、调用实参、调用返回值与 `ret` 值；未被接口承载的边界按“接口值 > 寄存器读 > `notdec.unknown`”准则退化为寄存器读。
  - 保留独立的 `post-rewrite cleanup` + `NativeRegisterFinalCleanup` + `InstCombine + BDCE` + `interface-pruning` 收口。
- [x] **Phase 4：清理历史补丁与全面回归验证**（2026-12-02 已完成核心清理：`T11a` 删除旧夹心窄化代码 1,047 行、`T11b` 切换 `fortune` fixtures 与清理 `Arch2.md` §9/§10.1）
  - 移除第二遍 Summary 中的 `applyPartialWidthNarrowing`、`WidthPlans`、`UseDemandedBitsLayer` 以及重复的 `runBottomUp()` / 第二遍 `runTopDownLiveness()`。
  - 移除 `FunctionBuilder` 中重复的寄存器 SSA 构建与 `computeDemandedBitMap` / `rewriteZeroDemandedStoreOperands`。
  - 逐项审查并清理已被“局部 Range SSA + `InstCombine/BDCE/DCE`”覆盖的 `NativeRegisterPreSummaryPeephole` 启发式补丁；按相同条件对比 `fortune` 与 `Bench2` 性能及 IR 质量。

---

## 一、现状问题分析：为什么当前第二遍 Summary 的“夹心窄化”不合理

### 1.1 当前结构及其矛盾

在 `lib/passes/register/RegisterSummaryCore.cpp`（`Analyzer::run()`）中，第二遍 `NativeRegisterSummary` 的实际步骤是：

```text
① runBottomUp()                    // 按 IR 声明宽度自底向上算 MayUseEntry / MayBeEntry / MayBeDefined
② computeUsedInputs()              // 仅诊断输出，未接入裁剪
③ UseDemandedBitsLayer = true
   runTopDownLiveness()            // 函数内做"值层 computeDemandedBits ↔ 寄存器层反向活跃性"两层不动点 -> 产出 WidthPlans
④ applyPartialWidthNarrowing()     // 【修改 IR】把宽度计划生成到 IR
⑤ if (narrowed != 0) runBottomUp() // 因为 IR 变了，清空结果重跑前向效应定点
⑥ UseDemandedBitsLayer = false
   runTopDownLiveness()            // 按纯寄存器层再跑一遍跨函数活跃性定点
⑦ attachMetadata() / buildPublicSummary()
```

这个夹心结构暴露出两个核心矛盾：
1. **分析与改写耦合，被迫重复求解**：分析本应是只读的，但这里把 IR 当成分析的“中间暂存区”，改写 IR 后又把整套自底向上 + 跨函数活跃性重跑一遍。
2. **根因不是“窄化本身”，而是“在全局寄存器 IR 上硬做跨函数分析”**：
   - `runBottomUp()`（`RegisterSummaryFlow.cpp`）按 IR 里的声明宽度盲扫，见到 `partial_read.i32(@RAX, 0)` 就把 32 位全记进 `MayUseEntry`，不懂值层被观察位（demanded bits）。
   - 如果一条宽读的高位其实是死位，它会直接**污染函数接口**：不仅把形参撑宽（`i8` 变 `i32`），更会在“先写 `AL`、再读 `EAX` 但只用 `AL`”时，在 `MayBeEntry` 仍为 1 的 `[8:32)` 上造出**中段假入口读**，随后经 `applyCallLiveness` 沿调用图向所有 caller 扩散假活跃位。
   - 同时因为寄存器还未转成 SSA，一旦一个值写进另一个寄存器全局变量（如 `@RCX`）再被读出，SSA 的 def-use 链就断了，值层 `computeDemandedBits` 无法穿透，只能靠寄存器层把 `observedWrites` 反向喂回值层，做两层交替迭代。

### 1.2 读与写的本质区别，以及窄化 4 种情况的精确拆解

在 `RegisterSummaryRewrite.cpp` 中，`applyPartialWidthNarrowing()` 实际涵盖 4 类改写站点（2 类读 + 2 类写）。

**先区分读与写的语义角色**：
- **寄存器读**（`partial_read` / 整寄存器 `load`）是 `MayUseEntry` 和活跃性的源头：读的死高位如果进入接口分析，会直接扭曲形参宽度、制造假入口读和假跨函数活跃性。
- **寄存器写**（`partial_write` / 整寄存器 `store`）是值的定义，并杀死（kill）被覆盖位上的旧值：写出的高位如果后续没人观察，**不改声明宽度、留给后续 DCE/BDCE 消除**完全等价于窄化；相反，改窄写的声明宽度不仅多余，还可能破坏语义。

**4 种窄化站点按真实依赖拆解如下**：

| 窄化站点 | 具体改写 | 细分场景与例子 | 真正依赖的分析 | 归属判断 |
|---|---|---|---|---|
| **Case 1: `partial_read`**<br>**Case 2: 整寄存器 `load`** | 把宽读换成窄 `partial_read.iN + zext` | **子场景 A（纯 SSA 值链）**：`%x = partial_read.i32(@RDI, 0)` → `add` → `trunc i8` → `store mem`/`br`，中间不经过其他寄存器。 | 仅依赖**函数内 SSA 值层 demanded bits**。读出来已是确定 SSA 值，所有用户确定。 | **完全不依赖跨函数分析**；局部 SSA + BDCE 直接解决。 |
| 同上 | 同上 | **子场景 B（经由函数内另一个寄存器中转）**：GCC 常见形态 `leal -lo(%rdx), %ecx; cmpb $range, %cl`（读 32 位 `@RDX` → 算完写 32 位 `@RCX` → 后面只读 8 位 `@RCX`）。 | 当前依赖“值层 ↔ 寄存器层两层不动点”，**唯一原因是 `@RCX` 还没 SSA 化**（`NativeRegisterPreSummaryPeephole.cpp` 的 `narrowObservedReads` 只是该场景的脆弱局部模式匹配）。 | **本质不依赖跨函数分析**；先做函数内局部 Range SSA 打通 `@RCX` 后退化为子场景 A，标准 BDCE 一网打尽。 |
| 同上 | 同上 | **子场景 C（经由函数出口或调用点跨函数传递）**：`f` 读 32 位 `@RDI` → `add 1` → 写 32 位 `@RAX` → `ret`，而所有 caller 只观察 `f` 返回后的 `AL`（`LiveOut[f][RAX] = 0xFF`）。 | 真正依赖**跨函数 `LiveOut`（或 callee 实参位宽）**与函数内值层 demanded bits 联动。 | **唯一真正跨函数的窄化场景**；应在纯只读跨函数按位活跃性 / demanded-bits 不动点中直接算出精确 `EntryDemanded`，**无需改 IR、无需重跑**。 |
| **Case 3: `partial_write`**<br>**Case 4: 整寄存器 `store`** | **B' 模式**：声明宽度不变，写入值改 `trunc + zext` | 截断写入值的死高位，便于上游 DCE 删死计算。 | 依赖 `observedWrites` + `LiveOut`。 | **无需在 Summary 中改写 IR**：局部 SSA 化后，函数内中间写直接变成普通 SSA 值（由 BDCE 自动删死高位）；边界写由 `LiveOut` 控制。 |
| **Case 3: `partial_write`** | **B 模式**（`NarrowDeclaredWriteWidth = true`，当前默认开启）：真改声明宽度 `.i32 -> .i8` | 企图缩小 `MayBeDefined` 宽度。 | 依赖 `observedWrites` + `LiveOut`。 | **有害且多余，应立即移除**：<br>1. 返回槽宽度本就是 `LiveOut ∩ MayBeDefined`，`LiveOut` 窄时无需缩小 `MayBeDefined`；<br>2. 改窄写声明宽度会把原本 `MayBeEntry = 0` 的高位改回 `1`，反向制造入口透传依赖；<br>3. **存在真实语义 bug**：x86-64 低 32 位 GPR 写（`isX64Low32GprWrite`）会零扩展清零高 32 位，但 `RegisterSummarySignature.cpp` 的 `observedWrites` 只与 `[0:32)` 求交，`RegisterSummaryRewrite.cpp` 又把 `observedInValue` 和 `exitInValue` 都截断到 32 位，**完全漏检 `[32:64)` 是否活跃**——若后续 64 位读依赖零扩展，Mode B 会把它改写成保留高位的 `.i8` 写，直接篡改语义。 |

### 1.3 备选方案评估：为什么选“函数内局部 Range SSA → 纯只读跨函数分析 → 延后接口重建”

对话中评估了三种思路：

1. **仅把现有分析拆成 Analysis Pass + 改写 Pass（靠 preserve 映射更新分析结果）**：
   - 行不通。读窄化的核心价值就是改变 `MayUseEntry` 并把变窄效应沿调用图连锁传播到所有 caller 的 `LiveOut` 和 `ReturnEntryMask`，它必然让旧分析失效，不是局部映射能 preserve 的。
   - 若把窄化挪到 Summary 和签名重写之后，则退化为已有的 `InstCombine + BDCE + interface-pruning`；一旦前期假入口读退化成寄存器读（`range_entry`），后续 `interface-pruning` 无法将其清除。
2. **把 Range SSA 构建直接拓展到跨函数**：
   - 复杂度过高、耦合过重。跨函数边界并非普通 CFG PHI，还受外部 ABI、变参、未知外部推断、间接调用、地址被取、默认模式“拒绝中段位段形参”等规则约束；全局切分区间会在调用图上引发位段碎片化爆炸，且递归 SCC 上的按需建 PHI 极难维护。
3. **两阶段解耦：先做函数内局部 Range SSA + 标准局部优化，再做跨函数纯只读 SSA 级分析，最后做延后接口重建（选定目标架构）**：
   - 彻底把**“函数内寄存器消除”**（局部、与签名无关、100% 语义等价）和**“跨函数接口推断与重建”**（全局、纯只读分析、策略集中）正交拆开；
   - 让 LLVM 成熟的 `InstCombine + BDCE + DCE` 替代 `PreSummaryPeephole` 里大量脆弱的手写寄存器级补丁、`Summary` 里的两层交替不动点以及 `FunctionBuilder` 里重复的 demanded-bits 逻辑；
   - 整个跨函数分析变为严格只读：结构效应只跑一遍，跨函数位级活跃性 / 被观察位单调不动点只跑一遍，彻底消灭“分析中途改 IR + 重跑”。

---

## 二、目标架构设计

### 2.1 整体流水线总览

```text
ELF 机器码 -> Sleigh p-code -> PcodeToLLVM
  -> 加载外部原型 & 截断已知 noreturn 调用
  -> 前置栈/变参处理：
       NativeStackFrameRewrite（RSP/RBP -> alloca）
       NativeStackCanaryCleanup（删栈保护检查）
       canonicalizeRegisterPointerPhiLoads / x87 窗口规整
       NativeVarArgRewrite（变参序言 -> llvm.va_start）
       forwardNativeSpillReloads（帧内 spill/reload 前向转发，含 callee-saved 保存恢复）
  -------------------------------------------------------------------------
  -> [阶段 1] NativeLocalRegisterSSA（函数内局部 Range SSA，不依赖函数签名）
       * 把所有函数内寄存器 load/store/partial_read/partial_write 消除为普通 SSA + PHI
       * 仅在函数边界（入口、调用点、返回点）保留显式符号边界节点
       * 局部区间组合/拆解直接降低为标准 LLVM 位运算（x86-64 低 32 位写显式 zext i32->i64）
  -> [阶段 1b] 标准函数内优化（InstCombine + BDCE + DCE + SimplifyCFG）
       * 自动消除：死标志位、局部死写、常量分支、窄化子场景 A & B、零扩展冗余
  -------------------------------------------------------------------------
  -> [阶段 2] NativeRegisterSummaryAnalysis（跨函数纯只读 Analysis，绝不改 IR）
       * Pass 1（存在未知外部 / vararg 调用时）：
           直接从 call_in 的 SSA 值读取来源分类 -> inferExternalCallShapes
           + noreturn 闭包截断（仅结构性截断不可达代码，不影响前序局部 SSA 不变量）
       * Pass 2a（自底向上 SCC 结构效应，只跑一遍）：
           计算 MayBeDefined / MayBeEntry / NoReturn（不依赖读宽度，永不重算）
       * Pass 2b（跨函数统一位级被观察位 / 活跃性单调不动点，只跑一遍）：
           从可观察 sink 与 ABI 根出发，沿函数内 SSA 边 + 跨函数调用边单调 |= 收敛
           -> 直接产出精确的 EntryDemanded（按位）与 LiveOut（按位）
           [自动覆盖：窄化子场景 C、不可观察死读过滤、ReturnEntryMask 闭合]
  -------------------------------------------------------------------------
  -> [阶段 3] NativeRegisterInterfaceRewrite（延后接口签名重建）
       * 依据只读分析结果 + ABI/默认/sound 规则确定最终 SignatureShape
       * 将符号边界节点直接替换为真实形参 / 调用实参 / 调用返回值 / ret 值
       * 未被接口承载的边界按"接口值 > 寄存器读 > notdec.unknown"落成寄存器读
       * 折叠手写 va_arg（foldManualVaArgSequences）
  -------------------------------------------------------------------------
  -> [阶段 4] 后置清理与终态裁剪（不依赖 Summary Analysis）
       * InstCombine + SimplifyCFG + 残余栈帧/canary 清理
       * NativeRegisterFinalCleanup
       * InstCombine + BDCE
       * interface-pruning（外层收敛）
  -> .ll / .bc
```

### 2.2 核心 IR 表示：符号边界节点（Symbolic Boundary Nodes）

**定义**：符号边界节点是指在函数内局部 Range SSA 完成之后、函数接口签名尚未确定之前，用来在 IR 中显式表示跨函数寄存器值交互的专用 intrinsic 调用（不读写全局内存，或仅带最小必要副作用标注，防止局部优化误删未决边界）。

规划 4 个最小化的边界 helper（命名对齐现有 `include/notdec-bin2llvm/intrinsics/NativeRegister*.h` 风格，新建 `NativeRegisterBoundary.h`）：

1. **入口值**：`%v = call iW @notdec.reg.entry.iW(ptr @REG)`
   - 含义：函数入口时寄存器 `@REG` 的完整初始值（全宽 `iW`，例如 `i64`、`i512`、`i80`、`i1`；入口块按需生成，每个被读到的寄存器最多 1 条）。
   - 属性：`readnone` / `willreturn`（纯值节点，无副作用；若最终无使用点，标准 DCE 直接删掉）。
   - 为什么按整寄存器宽 `iW` 表示入口值？
     - 避免不同基本块的不同窄读造出多个互相割裂的入口符号节点；函数内需要某子位段时直接用标准 `trunc` / `lshr + trunc` 从 `%v` 切片。
     - 局部 `BDCE` 立即就能知道 `%v` 的哪几位被观察，不会引入不透明 helper 阻断 LLVM 优化！

2. **调用点入/出状态**：在每个可分析的真实调用 `call @callee(...)` 处：
   - **调用前快照（仅对可能逃逸给该调用的寄存器）**：
     `%tok = call token @notdec.reg.call_in(ptr @REG, iW %pre_val)`（或用 bundle / 带 `call` 锚定的只读观测 intrinsic，绑定在 `call` 紧前方）
   - **调用后状态（仅对调用后实际还会被读到、且非 ABI `Unaffected` 的寄存器）**：
     `%post = call iW @notdec.reg.call_out.iW(ptr @REG, iW %pre_val)`（紧贴在 `call` 后，并与该 `call` 关联，保留 `%pre_val` 作为入参！）
   - **关键设计考量**：
     - **为什么 `call_out` 带着 `%pre_val`？**
       1. 对内部 callee，若阶段 2a 证明 `callee` 的某位段 `MayBeDefined = 0`（从不改写），那么 `%post` 在该位段上**直接等价于 `%pre_val`**！跨函数分析可以直接穿透 `%post` 沿着 `%pre_val` 传播被观察位；阶段 3 重写时未写位直接取 `%pre_val`，不需要重新建 SSA 或查旧 `CurrentDef`。
       2. 对 `MayBeDefined = 1 && MayBeEntry = 1`（混合位），在阶段 2b 的跨函数不动点里，`%post` 自动按 `MayBeDefined` 路由给 callee 的 `ret_out`，而在 callee 内部 `ret_out` 的 PHI 里又会流回 callee 的 `entry`，形成完全闭合的数据流。
     - **为什么不让局部 `InstCombine`/`BDCE` 误删 `call_in` 的实参准备？**
       - 在阶段 1b（局部优化）期间，`call_in` 带有 `inaccessiblememonly`（或 `nosync` 非 `readnone`）副作用标记，保证调用前的寄存器实参计算不会被局部 DCE 删掉；
       - 同时，**调用前同一寄存器的早先被覆盖写**已经在局部 Range SSA 中被覆盖掉、没有连到 `call_in`，所以局部 DCE 仍然能 100% 删掉所有死写和死标志位！
       - 注意对 `call_in` 的粒度：并非每个 `call` 都要为全部 50+ 寄存器发 `call_in`——
         - 已知外部函数：只为原型中 `Inputs` 列表的寄存器发 `call_in`；
         - 未知外部 / 间接 / 内部 vararg 调用：只为 ABI 输入候选槽（`ExternalEvidenceSlots`）且当前有本地或入口值的寄存器发 `call_in`；
         - 内部直接调用：仅为**该寄存器在当前函数内有非入口本地写或入口透传、且属于可能传参/值承载寄存器**发 `call_in`（标志位若非外部观察可按需省略，或仅在 callee 存在入口读时保留——见 §2.4 细节）。

3. **出口值（每个 `ret` 前）**：
   - `call void @notdec.reg.exit.iW(ptr @REG, iW %exit_val)`
   - **关键剪枝（避免膨胀 IR）**：
     - 若某寄存器在函数内**从未被写过**（`%exit_val` 字面上就是 `notdec.reg.entry(@REG)`，或者该函数根本没碰过 `@REG`），**完全不需要发 `reg.exit`**！没有 `reg.exit` 的寄存器隐式代表 `MayBeDefined = 0, MayBeEntry = 1`（纯透传）。
     - 特别地，对于 `push rbx; ...; pop rbx` 这类 callee-saved 保存恢复，只要 `forwardNativeSpillReloads` 在局部 Range SSA 之前把栈槽读写转发掉，`pop rbx` 恢复出来的 `%exit_val` 字面上就是 `notdec.reg.entry(@RBX)`，直接识别为纯透传，连 `reg.exit` 都不用发！

### 2.3 阶段 1 细节：函数内局部 Range SSA（`NativeLocalRegisterSSA`）

1. **输入与不变量**：
   - 输入：已完成 `NativeStackFrameRewrite`、`NativeStackCanaryCleanup`、`canonicalizeRegisterPointerPhiLoads`、`canonicalizeX87WindowAccesses`、`NativeVarArgRewrite`、`forwardNativeSpillReloads` 的模块。
   - 忽略列表：沿用现有 `IgnoredRegisters`（含 `RSP` 等栈指针）、`isAbiBoundaryZeroRegister`（`DF` 在入口和调用后直接用常量 `i1 0` / `i8 0` 代替，不生成任何边界节点）。
2. **区间切分与值表达**：
   - 复用现有 Braun 风格按需 Range SSA（从 `FunctionBuilderRanges.cpp` / `FunctionBuilderSsa.cpp` 抽取纯粹的**函数内**逻辑，剥离所有 `SignatureRewriteState`、`SummaryFacts`、`ClobberPlaceholder`）。
   - **关键变化——用标准 LLVM 整数位运算替代不透明的 `notdec.reg.extract`/`insert`**：
     - 现有 `FunctionBuilder` 用 `notdec.reg.extract`/`insert` 包装位段拼装，导致 LLVM 标准 `InstCombine` / `BDCE` 看不透位运算语义（必须等到 `NativeRegisterFinalCleanup` 展开后才能跑 `BDCE`）。
     - 在阶段 1 中，局部 Range SSA 读写区间直接在函数内展开为标准 LLVM 指令（`trunc`、`zext`、`lshr`、`shl`、`and`、`or`），特别是：
       - **x86-64 低 32 位 GPR 写**（`isX64Low32GprWrite`）：直接生成 `zext i32 %val to i64` 作为整 64 位寄存器的新 `CurrentDef`！从此 `[32:64)` 恒为常量 0 的语义被直接编码进标准 SSA，后续任何 pass 都无需特判 `isX64Low32GprWrite`。
       - **读局部区间**：如果 `CurrentDef` 是整块覆盖值，直接 `trunc` / `lshr + trunc`；跨多段拼接用 `zext + shl + or disjoint`。
     - 唯一例外：>64 位的宽向量寄存器（`ZMM0..ZMM31`）与 `ST0`/`ST1`（80 位 x87 窗口）可以保持分段 `CurrentDef`（例如按 64/128 位 lane 切分），避免生成 512 位巨型位运算掩码拖慢 `InstCombine`。
3. **局部优化（阶段 1b）**：
   - 对每个函数运行标准 LLVM 函数级管线：`InstCombine` + `BDCE` + `SimplifyCFG` + `ADCE`/`DCE`（注意禁用把未定义行为激进折叠成 `unreachable` 的危险配置，保持现有 `runPostRewriteInstCombine` 的安全配置）。
   - **立竿见影的效果**：
     - 死标志位计算链：没有连到 `br`/`select`/`call_in`/`reg.exit`，普通 DCE 一键清空；
     - 窄化子场景 A（纯 SSA 宽读）和子场景 B（经局部寄存器中转的宽读，如 GCC 32 位算 8 位 switch 下标、字节自增自减、寄存器搬移）：`InstCombine + BDCE` 自动发现高位是死位，并把对 `notdec.reg.entry` 的截断直接下推；
     - 常量前递 + 不可达分支折叠（如 `repz cmpsb`）、`setcc + 宽位运算`、`movzbl` 零扩展冗余：全部由 `InstCombine + BDCE` 通用完成。

### 2.4 阶段 2 细节：纯只读跨函数分析（`NativeRegisterSummaryAnalysis`）

阶段 2 **绝对不修改任何 IR 指令**（唯一的例外是 Pass 1 与 Pass 2 之间已有的 `noreturn` 不可达后继截断，属于独立的 CFG 规范化步骤，不改变前序 SSA 不变量）。

#### Pass 2.0：未知外部 / vararg 调用点证据采集（仅第一遍）
- 遍历模块中所有未知外部、已知 vararg、内部 vararg 和间接调用点；
- 对于每个候选寄存器槽（`ExternalEvidenceSlots`），直接取该调用点对应 `notdec.reg.call_in(@REG, %pre)` 中的 `%pre`（栈槽仍复用 `NativeStackAddressAnalysis` 追踪最近 store）：
  - `%pre` 是 `notdec.reg.entry(@REG)` → `ForwardedEntry`；
  - `%pre` 是 `notdec.reg.entry(@Other)` → `LocalDefinition` 且 `ExplicitCopy = true, ForwardedEntryLike = true`；
  - `%pre` 是 `notdec.reg.call_out(...)` → `CallClobber`；
  - `%pre` 是其他计算/常量 → `LocalDefinition`（通过 `hasFloatWriteMetadata` 或指令浮点类型判 `FloatLocal`）；
  - `%pre` 是多来源 `PHI` → `Mixed`；
  - `ConsumedLocal` 直接通过检查 `%pre` 的 SSA `users()` 是否包含 devirtualization 地址比较即可判定（不再需要块内手工倒扫！）。
- 输出 `NativeExternalCallsiteShapeMap`，完全复用现有 `inferExternalCallShapes`（`RegisterExternalShapes.cpp`）。

#### Pass 2a：自底向上 SCC 结构效应（只跑一遍，永不重算）
- 仅计算每个内部函数每个寄存器的**写侧结构事实**：`MayBeDefined`（按位）、`MayBeEntry`（按位）、`NoReturn`（以及用于保存恢复兜底的栈槽检查，针对 frame 逃逸未能被 `forwardNativeSpillReloads` 转发的少数函数）。
- **初值**：有函数体的函数按 identity（`MayBeDefined = 0, MayBeEntry = 全 1`）预置，确保自递归/互递归 SCC 收敛到最小不动点（沿用已有修复）。
- **在 SSA 边界 IR 上的计算极其简单且精确**：
  - 若函数内没有 `@REG` 的 `notdec.reg.exit`：`MayBeDefined = 0, MayBeEntry = 全 1`。
  - 若有 `notdec.reg.exit(@REG, %v)`：对 `%v` 做简单的按位来源分析（只需沿 `PHI`/`select`/`or`/`and`/`zext`/`shl`/`call_out` 向上追踪到 `notdec.reg.entry(@REG)`，利用 `KnownBits` 区分“哪些位仍是原 `entry(@REG)` 的对应位、哪些位被改写过”）：
    - 某位在所有出口路径上仍是 `entry(@REG)` 的同位 → `MayBeDefined = 0, MayBeEntry = 1`；
    - 某位在某条路径上不是 `entry(@REG)` → `MayBeDefined = 1`；
    - 某位在所有出口路径上都不是 `entry(@REG)` → `MayBeEntry = 0`；
    - 遇到 `call_out(c, @REG, %pre)` 时，按 callee 的 `FunctionEffect` 组合：
      - `post.MayBeEntry = callee.MayBeEntry & pre.MayBeEntry`
      - `post.MayBeDefined = (callee.MayBeEntry & pre.MayBeDefined) | callee.MayBeDefined`
- **关键性质**：`MayBeDefined` 与 `MayBeEntry` 完全不依赖读宽度，一旦算完就是**最终真值**，后续绝不需要重算。

#### Pass 2b：跨函数统一位级被观察位 / 活跃性单调不动点（只跑一遍）
这一步把原先分散的“值层 `computeDemandedBits` ↔ 寄存器层 `liveBeforeBlock` 两层迭代 + `applyPartialWidthNarrowing` + 第二遍 `runTopDownLiveness` + `computeUsedInputs`”**统一为单次单调工作队列不动点**！

1. **状态域**（有限格，初值全 0，只做按位 `|=`，单调递增保证有限步收敛到精确最小不动点）：
   - `Demanded[llvm::Value *]`：每个 SSA 值的被观察位掩码；
   - `LiveOut[Function *][GlobalVariable *]`：函数退出后外部/caller 还会观察的寄存器位；
   - `EntryDemanded[Function *][GlobalVariable *]`：函数入口处**真正被可观察消费**的寄存器位（即 `Demanded[entry_node]`，它直接取代旧版被死读和宽读污染的 `MayUseEntry`！）。
2. **初始观察值（初始入队）**：
   - **函数内可观察 sink**：非寄存器内存 `store` 的值与地址链（地址链满宽，保持现有 `initializeAddressObservation` 规则）、`br`/`switch` 条件、已有非 void `ret` 操作数；
   - **外部 / 间接调用实参**：
     - 已知外部 / 已推断外部调用：对应 `call_in(@REG, %pre)` 按外部形参槽位宽入队 `%pre`；
     - 无法推断的外部/间接调用：按策略（默认 `NoInputs` 或 `AbiInputs`）入队；
   - **ABI 根函数出口**：无内部 caller（或导出/地址被取）的函数按 `initializeAbiReturnLive` 将 ABI 主返回寄存器（如 `RAX`）加入 `LiveOut` 并入队对应的 `reg.exit` 值；
   - **`sound` 模式（`InitializeAllWrittenLive`）**：将内部函数所有 `<= 64` 位 scalar 寄存器的 `MayBeDefined` 位作为 `LiveOut` 初始值入队（与现有 `Arch2.md` §10.2 完全一致）。
3. **传播规则（全为单调 `|=`）**：
   - **函数内 SSA 边**：沿普通 LLVM 指令反向传播被观察位（直接复用 `computeDemandedBits` 已经验证完善的转移函数：`Trunc`/`ZExt`/`SExt`/`BitCast`/`Freeze`/`PHI`/`Select`/`ICmp`/`FCmp`/`And`/`Or`/`Xor`/`Shl`/`LShr`/`AShr`/`Add`/`Sub`/`Mul`/`UDiv`/`SDiv`/`URem`/`SRem` 等）。
     - **注意**：因为函数内寄存器已全部 SSA 化，这里**没有任何“寄存器写反馈墙”**，一次反向传播直接贯通全函数！
   - **规则 1（`call_out`：caller → callee `LiveOut` + 未写位透传）**：
     - 当 `Demanded[%post]`（其中 `%post = call_out(c, @R, %pre)`，调用内部函数 `G`）新增位 `Δ`：
       - 若 `G` 是 `NoReturn`：忽略（不可达）；
       - `Δ_def = Δ & MayBeDefined(G, R)`：并入 `LiveOut[G][R]`，并将 `Δ_def` 入队 `G` 中所有 `reg.exit(@R, %exit_val)` 的 `%exit_val`！
       - `Δ_thru = Δ & ~MayBeDefined(G, R)`（`G` 从未改写过的位）：直接把 `Δ_thru` 传给 `%pre`！
       - **关于混合位（`ReturnEntryMask = LiveOut[G][R] & MayBeEntry(G, R) & MayBeDefined(G, R)`）**：
         - `Δ_def` 进入 `G` 的 `%exit_val` 后，在 `G` 内部沿未写路径自然回流到 `G` 的 `entry(@R)`，从而在 `EntryDemanded[G][R]` 中自动点亮 `ReturnEntryMask`！
         - **策略对齐点（重要细节）**：当 `G` 有多个调用点 `c1`、`c2`，只有 `c1` 在调用后观察 `@R` 时：
           - 若希望严格镜像当前 `applyCallLiveness` 的克制策略（不对 `c2` 强行追讨仅来自 `ReturnEntryMask` 的透传位，除非 `c2` 自己调用后也要它），可以在不动点中把 `EntryDemanded` 拆成两个位掩码区分来源：
             - `RealUseEntry[G][R]`：由 `G` 内部真实计算/sink/外部实参引起的入口被观察位 → **传播给所有调用点 `c`** 的 `call_in`；
             - `ReturnEntry[G][R]`：仅由 `G` 自身 `reg.exit` 未写路径回流引起的入口位 → 仅传播给**调用后确实观察对应位**的调用点 `c`（即 `ReturnEntry[G][R] & Demanded[call_out(c, @R)]`）！
           - 两者都在有限格上单调递增，完全保持一遍收敛，且与当前默认模式在 `hexx64` 上验证过的克制策略 100% 一致！
   - **规则 2（`entry`：callee → caller `call_in`）**：
     - 当 `G` 的 `RealUseEntry[G][R]` 新增位 `Δ`：对所有调用 `G` 的调用点 `c`，将 `Δ` 入队 `call_in(c, @R, %pre)` 的 `%pre`！
     - 当 `G` 的 `ReturnEntry[G][R]` 新增位 `Δ`：对所有调用 `G` 且 `Demanded[call_out(c, @R)] & Δ != 0` 的调用点 `c`，将交集位入队 `call_in(c, @R, %pre)` 的 `%pre`！
     - 当 `G` 是 `hasAddressTaken()`（接口不可改）：对其 ABI 输入寄存器保守保留。
4. **自然解决的所有历史痛点**：
   - **窄化子场景 C 自动解决**：`f` 读 32 位 `entry(@RDI)` 算完从 `reg.exit(@RAX)` 返回，所有 caller 只观察 `AL` → `LiveOut[f][RAX] = 0xFF` → 反向传过 `f` 的 SSA 图后 `EntryDemanded[f][RDI]` 自动只有 `0xFF`（8 位）！
   - **不可观察死读（原 `computeUsedInputs`）按位粒度彻底解决**：没被任何可观察 sink 或活跃出口拉到的读，其 `Demanded` 恒为 0，永远不会污染 `EntryDemanded`！
   - **彻底无需改写 IR，彻底无需重跑 `runBottomUp()` 或第二遍 `runTopDownLiveness()`！**

### 2.5 阶段 3 细节：延后接口签名重建（`NativeRegisterInterfaceRewrite`）

1. **签名确定（复用现有规则）**：
   - 将阶段 2 的只读结果（`MayBeDefined`、`MayBeEntry`、`EntryDemanded = RealUseEntry | ReturnEntry`、`LiveOut`、`ReturnEntry`）打包成 `FunctionSummaryFacts`（接口数据结构几乎无需大改！），直接喂给现有的 `buildInitialSignatureShapes`（`RegisterSignatureSlots.cpp`）、`propagateTailCallStackParams`、`collectForwarderTargets`、`refineIndirectCallsiteParamShapes`、`refineInternalStackParamShapes`、`addLiveExternalReturns`、`propagateIndirectTailCallReturns`、`propagateForwarderReturns`。
   - 保持默认模式（要求从 bit 0 开始、拒绝中段位段形参/返回槽、未知边界保寄存器读）与 `sound` 模式两套策略完全不变。
2. **边界节点替换（极简重写，不再需要第二遍 Range SSA！）**：
   - **入口 `notdec.reg.entry(@R)`**：
     - 若签名有对应形参槽（如 `i8` 覆盖 `[0:8)`）：
       - 仅被观察 `[0:8)` 时，直接用 `zext i8 %arg to iW` 替换 `entry(@R)`（后续 `InstCombine/BDCE` 会把多余的 `zext`/`trunc` 折掉）；
       - 若除了形参槽外，IR 中还残余了对未被形参承载的中段位段（例如默认模式拒绝的 `[8:32)`）的真实使用：用形参拼上对未被承载位段的**寄存器读**（`notdec.partial_read(@R, off)`），严格遵守“接口值 > 寄存器读 > `notdec.unknown`”。
     - 若签名无该寄存器形参但入口节点仍有使用：直接替换为对应活跃位段的**寄存器读**（`partial_read` / `load @R`）。
   - **调用前 `notdec.reg.call_in(c, @R, %pre)`**：
     - 签名需要该寄存器实参槽：从 `%pre` 按槽位 `[off, off+w)` 提取（`trunc`/`lshr+trunc`/`bitcast`）作为新 `call` 的实参；
     - 完成后删除所有 `notdec.reg.call_in` 锚点。
   - **调用后 `notdec.reg.call_out(c, @R, %pre)`**：
     - 对 `MayBeDefined = 0` 的未写位：直接取 `%pre`；
     - 对在 `shape.Returns` 中被返回槽承载的位：直接取新 `call` 返回值（`extractvalue` + 必要位拼接）；
     - 对既被 callee 改写又未被返回槽承载（如未知外部/间接调用后的非 ABI 槽、默认模式拒绝的中段返回槽）：按表示准则在 `call` 紧后方生成**寄存器读**（`partial_read` / `load @R`），绝不静默落 `poison` 或过早落 `notdec.unknown`。
   - **出口 `notdec.reg.exit(@R, %val)`**：
     - 签名有返回槽：从 `%val` 按返回槽位提取并填入 `ret`（多返回槽组装为 `insertvalue` 结构体）；
     - 删除所有 `notdec.reg.exit` 锚点。
3. **阶段 4（后置清理 + `interface-pruning`）**：
   - 不依赖阶段 2 的分析结果。
   - 运行 `InstCombine + SimplifyCFG`、残余栈帧/canary 清理、`NativeRegisterFinalCleanup`、`InstCombine + BDCE`、`interface-pruning` 收口。

---

## 三、关键边界条件与工程坑点清单

落地时以下 6 个边界必须显式处理，不能遗漏：

1. **Callee-saved 保存恢复（`push`/`pop`）与帧逃逸兜底**
   - 大多数函数的 `push rbx; ...; pop rbx` 会先经过 `NativeStackFrameRewrite`（转为 `notdec_stack.native` alloca）+ `forwardNativeSpillReloads`（直接将 reload 替换为保存的值）。
   - **注意执行顺序**：目前 `forwardNativeSpillReloads` 在 `NativeRegisterElimination.cpp` 内部跑在 `NativeRegisterSummary` 之前；但在它的眼里 `push rbx` 存进去的是一个 `load @RBX`。如果 `forwardNativeSpillReloads` 在 `NativeLocalRegisterSSA` 之前跑完，`pop rbx` 写回 `@RBX` 的就是同一个 `load @RBX`，进 `NativeLocalRegisterSSA` 后两者天然合并成同一个 `notdec.reg.entry(@RBX)`，出口即自动判为纯透传！
   - **帧逃逸兜底**：对于 `frameObjectEscapes(F) == true` 的少数函数，`forwardNativeSpillReloads` 会保守跳过；此时需保留现有 `RegisterSummaryFlow` 的 `StackSlots` + `stackAdjustmentSlots` 识别逻辑（仅对帧逃逸函数启用），防止 `push`/`pop` 把 callee-saved 寄存器误判为 `MayBeDefined` 或 `EntryDemanded`。

2. **栈参数（Stack Arguments）与间接调用**
   - 栈参数不走寄存器全局变量，仍依赖 `NativeStackAddressAnalysis`（`appendInternalStackParams`、`collectSignatureCallArgs(/*stackSlotsOnly=*/true)`、`refineInternalStackParamShapes`）。
   - `NativeLocalRegisterSSA` 不会破坏 `RSP`/`RBP`（它们在 `IgnoredRegisters` 中，或已经由 `NativeStackFrameRewrite` 转为 `alloca`），现有栈参数识别逻辑可直接复用。

3. **未知外部函数返回槽推断（`addLiveExternalReturns`）**
   - 现有流程靠 `FunctionBuilder` 收集“未知外部调用后 ABI 输出寄存器（`RAX`/`XMM0`/`ST0`）被实际读取”的证据。
   - 在新架构下更干净：直接检查该未知外部调用的 `notdec.reg.call_out(c, @RAX/@XMM0/@ST0, %pre)` 在阶段 2b 中是否 `Demanded[%post] != 0`（被真实可观察地读取）即可！

4. **变参函数（`NativeVarArgRewrite` 与 `foldManualVaArgSequences`）**
   - `NativeVarArgRewrite` 仍在阶段 1 之前运行（识别序言保存区为 `llvm.va_start` 并挂 `!notdec.vararg`）。
   - `foldManualVaArgSequences` 仍在阶段 3 签名重写完成之后运行。

5. **向量寄存器（`ZMM` 512 位）与 `x87`（`ST0`/`ST1` 80 位）**
   - 局部 Range SSA 对 `<= 64` 位 GPR/标志位展开为标准整数位运算让 `InstCombine`/`BDCE` 全速工作；
   - 对 `ZMM`（512 位）建议在局部 SSA 阶段保留 64/128 位 lane 粒度（或只展开被访问到的低 lane，高位用独立段），避免生成 512 位 `and/or/shl` 导致 `InstCombine` 退化；
   - `ST0`/`ST1` 保持 `x86_fp80` / `i80` 窗口语义，不参与普通整数位窄化。

6. **阶段 1b 优化的安全性与性能控制**
   - 阶段 1b 的 `InstCombine + BDCE + DCE` 面向整个模块的所有函数；大二进制（如 `hexx64`）上要监控编译耗时，只跑必要轮次（1 轮 `InstCombine + BDCE + SimplifyCFG`），避免引入多余的 GVN/Loop 优化开销。
   - 严禁在未确认语义的占位上引入 `poison`/`undef`/`freeze(poison)`（遵循 `Arch2.md` §8 硬性准则）。

---

## 四、分阶段实施与代码改动映射

| 阶段 | 涉及主要文件 | 核心改动内容 | 验证与验收标准 |
|---|---|---|---|
| **Phase 0**<br>止血与基线 | `include/notdec-bin2llvm/passes/register/NativeRegisterElimination.h`<br>`lib/core/NativePipelineSpec.cpp`<br>`lib/passes/register/RegisterSummaryRewrite.cpp` | 将 `NarrowDeclaredWriteWidth` 默认改 `false`（或移除 Mode B 分支），补充 x86-64 低 32 位零扩展被高 32 位观察的单元测试；使用 `DEBUG.md` §2.1.1 保存 `fortune` 和 `hexx64` 的快照与指标基线。 | 单元测试通过；`fortune`（x86_64/i386）与 `hexx64` 对比基线无语义退化、无明显指标恶化。 |
| **Phase 1**<br>局部 Range SSA | 新增：<br>`include/notdec-bin2llvm/intrinsics/NativeRegisterBoundary.h`<br>`lib/intrinsics/NativeRegisterBoundary.cpp`<br>`include/notdec-bin2llvm/passes/register/NativeLocalRegisterSSA.h`<br>`lib/passes/register/NativeLocalRegisterSSA.cpp`<br>修改：`lib/core/NativePipeline.cpp` / `NativePipelineSpec.h` | 实现 `notdec.reg.entry` / `call_in` / `call_out` / `exit` intrinsic；从 `FunctionBuilderRanges`/`FunctionBuilderSsa` 抽取纯函数内 Range SSA（低 32 位写显式 `zext i32->i64`、局部区间展开为标准位运算）；接入标准 `InstCombine + BDCE + DCE`；注册为独立 pipeline stage（可配合 `--stop-stage` / `--start-stage` 单独调试）。 | 1. 阶段 1 输出 IR 通过 LLVM 22 `llvm-as` & `opt -passes=verify`；<br>2. 手工抽查 `fortune` 与 GCC 典型模式（switch 下标、字节自增、死标志位、callee-saved `push`/`pop`），确认语义与原汇编一致且局部寄存器读写已消除。 |
| **Phase 2**<br>纯只读跨函数分析 | 重构：<br>`include/notdec-bin2llvm/passes/register/NativeRegisterSummary.h`<br>`lib/passes/register/RegisterSummaryCore.cpp`<br>`lib/passes/register/RegisterSummaryFlow.cpp`<br>`lib/passes/register/RegisterSummarySignature.cpp`<br>`lib/passes/register/RegisterSummarySupport.cpp` | 实现面向符号边界 IR 的只读分析：<br>1. 基于 `call_in` SSA 来源采集外部调用点证据；<br>2. 单遍自底向上结构效应（`MayBeDefined`/`MayBeEntry`/`NoReturn`）；<br>3. 单遍单调跨函数位级被观察位 / 活跃性不动点（区分 `RealUseEntry` 与 `ReturnEntry`，直接产出精确 `EntryDemanded` 与 `LiveOut`）。<br>彻底删除 `applyPartialWidthNarrowing`、`WidthPlans`、`UseDemandedBitsLayer`。 | 1. 分析全程**零 IR 修改**（断言 IR 未变更）；<br>2. 自底向上与跨函数活跃性各只执行 1 遍；<br>3. 对比旧版 `NativeRegisterSummary` 的 `MayBeDefined`/`MayBeEntry`/`EntryDemanded`/`LiveOut` 差异，确认窄化子场景 A/B/C 与死读过滤均正确收敛。 |
| **Phase 3**<br>延后接口重建 | 重构：<br>`lib/passes/register/NativeRegisterElimination.cpp`<br>`lib/passes/register/RegisterSignatureRewrite.cpp`<br>`lib/passes/register/FunctionBuilder*.cpp` | 基于 Phase 2 只读结果构建 `SignatureShape`；将 `entry`/`call_in`/`call_out`/`exit` 直接替换为形参/实参/返回值/寄存器读；将 `post-rewrite cleanup` 拆为不依赖 Summary 的独立清理步骤；支持默认模式与 `sound` 模式。 | 1. 全量跑通 `fortune`（i386/x86_64）与 `Bench2`（`hexx64` 等）；<br>2. 对比 Phase 0 基线：检查寄存器读、`notdec.unknown`、形参/返回槽数、IR 体积、编译耗时；<br>3. 人工核对关键函数最终 IR 语义与源码一致。 |
| **Phase 4**<br>清理历史补丁 | `lib/passes/register/NativeRegisterPreSummaryPeephole.cpp`<br>`lib/passes/register/RegisterSummaryRewrite.cpp`<br>`lib/passes/register/FunctionBuilderCore.cpp` | 清理已废弃的 `RegisterSummaryRewrite` 窄化代码、`FunctionBuilder` 中重复的 SSA 与 `computeDemandedBitMap`/`rewriteZeroDemandedStoreOperands`；逐项消融验证并精简 `NativeRegisterPreSummaryPeephole` 中已被局部 SSA + BDCE 覆盖的补丁；同步更新 `Arch2.md`。 | 消融对比 `fortune` 与 `hexx64` 无指标回退；代码量显著精简；所有单元与回归测试全绿。 |

---

## 五、后续实现日志

> 后续按 Phase 0 → Phase 4 实施时，直接在本文件下方追加实现记录与对比数据，不再单开新的 plan 文件。

---

## 六、复核结论（2026-12-01，实施前）

> 结论：**规划的核心判断成立，按该架构实施**；但有 6 处需要在实施时修正/补全，
> 其中 §1.2 Case 3 的"真实语义 bug"论证不成立，Phase 0 的默认关闭理由要改成
> "分析只读 + 事实不被改写污染"。

### 6.1 为什么核心判断成立（对照代码）

1. **`Analyzer::run()` 的夹心结构确实存在**（`RegisterSummaryCore.cpp:36-77`）：
   `runBottomUp → 两层 liveness → applyPartialWidthNarrowing（改 IR） → 若改动
   runBottomUp → 再跑 liveness`。窄化把 IR 当分析中间暂存区，分析结束后 IR
   已经被改过一次，`Effects` 与活跃性结果都依赖"这次改动"，所以只能重解。
2. **值层 demanded bits 只服务窄化**（`RegisterSummaryInternal.h:267-281` 与
   `RegisterSummaryRewrite.cpp:451-461`）：最终 facts 走的是
   `UseDemandedBitsLayer=false` 的纯寄存器层路径。也就是说，删掉窄化就能同时
   删掉值层与重解，不损失接口判定所需的事实——这正是"分析只读、只跑一遍"的
   依据。
3. **窄化的三类真实价值都可以在别处表达**：
   - 子场景 A/B（函数内宽读的死高位、经局部寄存器中转的宽读）本质上是函数内
     SSA 的值链问题；现在之所以做不了，是因为 `@RCX` 这类中转还没 SSA 化
     （`NativeRegisterPreSummaryPeephole::narrowObservedReads` 只是它的局部
     模式匹配），以及 `notdec.reg.extract/insert` 对 InstCombine/BDCE 不透明
     （`NativeRegisterValueRange.cpp` 只加了 readnone 属性，语义不可见）。
   - 子场景 C（返回宽度由所有 caller 收窄）只需要"跨函数 live-out ∩ 值层
     被观察位"，不需要改 IR：把它做成纯只读的 demanded-bits 不动点即可直接
     得到 `EntryDemanded`。
   - 写侧（B/B'）本来就是"把没人观察的高位截掉"，SSA 化后由 BDCE 完成；没有
     理由在 summary 里改声明宽度。
4. **局部 SSA 先行确实能简化跨函数分析**：寄存器读写 SSA 化后，`MayBeEntry`/
   `MayBeDefined` 可以从 exit 节点的按位来源一次性解出（计划 §2.4 Pass 2a），
   而 demanded/liveness 变成一条沿 SSACFG + 调用边的单调 `|=` 不动点，不需要
   寄存器层与值层交替。这个简化在现有代码里也能验证：`applyCallLiveness` 的
   双向边、`ReturnEntryMask` 闭合规则都可以一一映射到 SSA 边上的规则。
5. **延后接口重建是可行的**：`shapeForInternalFunction`/`RegisterSignatureSlots`
   只消费按寄存器/位段的 mask 事实（`MayUseEntryMask`、`MayBeEntryMask`、
   `LiveOutMask`），不消费 IR 形态；Phase 2 产出的 `EntryDemanded`/`LiveOut`
   可以直接喂进去。真正依赖 IR 形态的是 `FunctionBuilder` 的两遍重写
   （entry read → arg、占位 → 返回值），而边界节点让这一步变成纯替换。

### 6.2 需要修正/补全的点

1. **Case 3 的"真实语义 bug"不成立（重要）**。提升层把 x64 低 32 位写展开成
   **两条** `partial_write`（`PcodeLowererCore.cpp::expandZeroExtensionRegisterWrites`）：
   `partial_write.i64.i32(@RAX, low, 0)` + `partial_write.i64.i32(@RAX, 0, 32)`。
   Mode B 的 `observedWrites` 对低 32 位写用 `[0:32)` 掩码、`exitInValue` 截断到
   `WriteWidth`，只会让 `target ≤ 32`；`[32:64)` 由伴随的零写负责。`[8:32)` 只要
   被任何读/LiveOut 观察就会进 `observedInValue`/`exitInValue`，因此 Mode B 只在
   "确实没人观察"的位上收窄。真正的危害是计划自己列的第 2 条：改窄后
   `MayBeDefined` 变小、`MayBeEntry` 在原本被清零的高位上复活，把假入口读喂回
   effect/接口分析（以及窄化结果反过来改变分析输入这件事本身）。Phase 0 仍然
   默认关闭 Mode B，但理由与回归测试的断言都要按"声明宽度不再被改写 + 零扩展
   语义保留"来写，不能声称抓到了一个可复现的语义 bug。
2. **frame-escape 兜底必须在 local SSA 内部**（计划 §3.1 语焉不详）。寄存器
   global 被 local SSA 消除之后，分析 pass 已经看不到 `push`/`pop` 形态，
   `RegisterSummaryFlow` 的 `StackSlots`/`stackAdjustmentSlots` 逻辑无法在
   Phase 2 复用。应当明确：callee-saved 的保存/恢复识别、栈对齐槽、"透传"
   判定都在 `NativeLocalRegisterSSA` 内完成（前置 `forwardNativeSpillReloads`
   处理大多数函数，帧逃逸函数在 local SSA 里走保守路径，输出显式的
   save/restore 或 entry 直连）。Phase 2 只消费归一化后的边界 IR。
3. **`call_in`/`call_out` 必须惰性生成**。若每个调用点对每个 caller-saved
   寄存器都发一条，hexx64 量级会凭空多出几十万条 helper。建议：
   - `call_out` 用 pending 边界标记，读路径真正需要时才在调用后物化；
   - `call_in` 只为"该 evidence 槽在调用点有非纯入口本地值"生成；未生成时的
     语义固定为 `ForwardedEntry`（当前值就是入口值/未定义），这样
     `inferExternalCallShapes` 不会把"没发 call_in"误当成 Unknown/Mixed。
4. **结构效应的 join 与 call_out 组合公式要写死**：多返回路径 join 是按位
   `|=`（may 事实），`call_out` 组合沿用现有
   `post.MayBeEntry = callee.MayBeEntry & pre.MayBeEntry`、
   `post.MayBeDefined = callee.MayBeDefined | (callee.MayBeEntry & pre.MayBeDefined)`。
   计划 §2.4 只给了单条规则，没有写 join，容易在实现里误写成 `&`。
5. **低 32 位写在局部 SSA 里要落成"整寄存器定义"**：不能只写 `[0:32)` 这个
   range，必须同时把 `[32:64)` 定义成常量 0（计划写的 `zext i32 -> i64` 正确，
   实现时用 `writeCoveredValue({global,0,64}, zext)` 或等价方式），否则后续
   `[32:64)` 的读会拼到旧值。
6. **实施顺序改为"双路径 + 可回放"**：
   - 新路径实现为独立 stage：`local-register-ssa` →（可选的
     `boundary-materialize` 回放）→ 旧 `register-elimination`，用于 **A/B 验证
     Phase 1**：local SSA 把边界节点再物化回 `load/store + summary_clobber`
     形态后，旧路径的产物应当与基线一致（这是 Phase 1 "100% 语义等价"的最强
     检查）。
   - Phase 2 的只读分析与 Phase 3 的接口重写各自独立成 stage，等 fortune/
     Bench2 与旧路径一致后再切默认、删旧代码（Phase 4）。
   - 这样每一步都有可回退的配置，而不是一次性替换整条 RE。

### 6.3 Phase 0 实施记录（2026-12-01）

- `NarrowDeclaredWriteWidth` 默认改为 `false`
  （`NativePipelineSpec.h`、`NativeRegisterElimination.h`）；
  `NativeRegisterSummaryOptions::NarrowDeclaredWriteWidth` 本来就是 `false`。
  配置项保留，便于做 B/B' 的 A/B 对比。
- 新增回归 `testX64Low32WriteKeepsZeroExtension`（`tests/native_register_core_test.cpp`）：
  (1) 函数内只观察 AL、调用者忽略 RAX 的低 32 位写者——B 模式会在这里把声明宽度
  收窄成 `.i64.i8`，默认关闭后必须看不到；(2) 调用者调用后 64 位读 RAX——
  断言返回链由 `zext i32 -> i64` 承载、没有残留寄存器读。该测试在 Mode B 打开时
  会因 `.i64.i8` 出现而失败（已验证），在默认关闭下通过。
- 已知问题（与本次改动无关，HEAD 上就失败）：
  `testMixedCallBoundaryAttributesUnknownToCallee`（`call_effect_mixed` 归因
  丢失）。已在 `git stash` 的干净 HEAD 上复现，Phase 2 重写该路径时一并处理。
- 基线（hexx64，HEAD，`--all-confirmed --gtirb /tmp/hexx64/hexx64.gtirb`，
  `--dump-stages /tmp/phase0-base-snap`）：低估口径见下节实测表。

### 6.4 实施中发现的规划缺口与修正（2026-12-01）

1. **"call-clobbered 出口"没有表示**（计划 §2.2.3 / §2.4 Pass 2a 的漏洞）。
   计划说"函数内从未被写过的寄存器不发 `reg.exit`，隐式 `MayBeDefined=0,
   MayBeEntry=1`"，但 `call G` 之后直接 `ret` 的函数，出口寄存器值其实是
   `G` 的出口值（或调用前值），不是入口值。若因此不发出口锚点，分析会把
   "被调用改写过"的位当成纯透传，调用者拿到错误的值。
   修正：`exit` 锚点按 `MayBeDefined` 位生成——只要函数内（含被调函数）可能
   改写该位，就在 ret 上解析当前 SSA 值并生成锚点；只有"纯入口值"的 range
   才省略。`call_out` 的链会按需物化（见下），因此出口锚点的代价是每个 ret
   × 可能被改写的 range，而不是每次调用。
2. **eager `call_out` 会爆炸**。按"每个调用点 × 每个可能被写的 range 立刻生成"
   实现后，hexx64 实测 **1,782,187 条 call_out + 2,914,007 个 phi、IR 490 MB**
   （阶段耗时 89 s，RSS 3.5 GB）。这验证了计划 §2.2 的担心：边界节点必须
   **惰性物化**。修正后的实现：调用点只为每个 range 记录一条"待物化调用链"
   （`PreAtStart` + `Calls`），真正的 `notdec.reg.call_out` 只在有人读该 range
   （或出口锚点解析它）时按链顺序生成；本地写会清空该 range 的链。同一份
   fortune 上 call_out 3456 → 1881、phi 7973 → 3376、IR 1.12 MB → 0.75 MB。
3. **调用前的块入口值不能用 `readRangeEntry` 在 transfer 内部递归**。
   它会对同块的前驱调用 `readRangeExit`，把本块的前向 transfer 位置推到调用
   之后，随后生成的 `call_out` 会拿到更晚的值（实测 fortune 上 verifier 报
   "Instruction does not dominate all uses"）。修正：用
   `localBlockEntryValue()`——入口块走 `entryRangeInput`，非入口块用
   `ensureRangePhi` 建块首占位 phi，由 `finalizePendingPhis` 在 transfer 之外
   补入边。
4. **"分析在前、SSA 在后"的顺序要调整**（计划 §2.1 的阶段 1 → 阶段 2）。
   局部 SSA 需要知道"callee 是否可能写这个 range"来生成 `call_out`（否则只能
   对全部 caller-saved 无差别生成，退化回第 2 条的爆炸）。因此实施顺序改为：
   **(a) 只读的写侧 effect 预分析（现有 `runBottomUp`，`RunTopDownLiveness=false`）
   → (b) 局部 Range SSA（消费 (a) 的 `MayBeDefined` 做边界裁剪）
   → (c) 只读的 demanded/liveness 分析（在边界 IR 上跑单一不动点）
   → (d) 接口重建**。
   (a) 仍然是"只跑一遍、永不重算"；它不消费读宽度做接口决策，接口宽度由
   (c) 的 `EntryDemanded` 决定。这样也避免重写已经验证过的前向 effect 分析。
5. **局部 SSA 的出口表示先用 `notdec.reg.exit` 锚点，不再保留寄存器 store**。
   实现里 `addExitLiveRegisters` 在局部模式下不再把 `MayBeDefined` 位当作出口
   活跃，`transferCallLiveness` 也不再因为调用可能读寄存器而保活；所有残余
   store/partial_write 在 liveness 里判死删除，出口状态完全由 `exit` 锚点承载
   （fortune/hexx64 上 remaining_loads/stores 均为 0/0）。

### 6.5 Phase 1 实施记录：`local-register-ssa` stage（2026-12-01）

实现（新增/修改）：

- `include/notdec-bin2llvm/intrinsics/NativeRegisterBoundary.h` +
  `lib/intrinsics/NativeRegisterBoundary.cpp`：四类边界节点
  `notdec.reg.entry/call_in/call_out/exit`（`(ptr @REG, i64 bitOffset[, iW value])`，
  宽度在名字里）。`entry/call_out` 是 readnone+willreturn（可 DCE、可被
  InstCombine 沿切片优化）；`call_in/exit` 是 `inaccessiblemem readwrite`
  锚点（只与同类锚点排序，不挡普通优化）。
- `FunctionBuilder` 新增 `LocalBoundary` 模式（构造参数）：
  - 入口读 → 整宽 `notdec.reg.entry`（每寄存器一个），区间读用标准位运算切；
  - 调用点 → 惰性 `call_out` 链（只对 may-write 的 range 记录，读/出口才物化）；
  - 出口 → `notdec.reg.exit` 锚点（按 `MayBeDefined` 位，纯入口值省略）；
  - 区间拼装/拆解改为标准 `trunc/zext/shl/lshr/and/or`（`UseStandardBitOps`），
    不再生成不透明的 `notdec.reg.extract/insert`；
  - 不做签名相关步骤（实参槽、返回绑定、demanded-bits 下毒）；
  - 结束后跑 InstCombine + BDCE + InstCombine + SimplifyCFG。
- 新 stage `local-register-ssa`（`--list-stages` 可见，`--config` 可选），
  新 pass 文件 `NativeLocalRegisterSSA.cpp`（内部先跑只读写侧 summary 拿
  `MayBeDefined`，再逐函数构建局部 SSA）。
- 新测试 `tests/native_register_boundary_test.cpp`（边界节点语义/属性/解析）
  与 `tests/native_register_localssa_test.cpp`（call_out 边界、出口锚点、
  标准位运算零扩展）。

验证（`--config` 只跑 `instcombine, stack-frame-rewrite, local-register-ssa,
instcombine(bdce)`，LLVM 22 verify）：

| 输入 | 函数 | loads_replaced | phis | call_out | exit | entry | 残余 load/store/partial | IR 文本 | verify |
|---|---|---:|---:|---:|---:|---:|---|---:|---|
| fortune x86_64 | 17 | 940 | 3,376 | 1,873 | 321 | 179 | 0/0/0/0 | 0.75 MB（处理前 0.78 MB） | ok |
| fortune i386 | 57 | 1,440 | 1,423 | 478 | 309 | 191 | 6/13/0/0 | — | ok |
| hexx64（预分析+局部 SSA+instcombine） | 6,187 | 283,212 | 见下 | 见下 | 226,372 | 102,863 | 2/0/0/0 | 见下 | ok |

hexx64（惰性链 + 同寄存器 call_out 出口省略）：call_out 753k、exit 164k、
entry 103k、phi 创建 1.48M（InstCombine/DCE 后剩 438k）、IR 272 MB、72 s、
RSS 1.8 GB、verify ok、残余 load/store = 2/0。eager 版本对照：1.78M call_out、
2.91M phi、IR 490 MB、89 s。
第二轮（补上 call_in 证据 + 块尾扫描，未开 `use_live_out_facts`）：call_out
1.02M、call_in 246k、exit 164k、entry 121k、phi 创建 1.90M、IR 373 MB。
出口锚点几乎不随 LiveOut 剪枝下降（fortune 上 321→10），说明主要成本是
"调用后值链"，后续 Phase 2 的 demanded 分析要负责把这些链按需裁掉。

已知限制（下一步）：
- `call_in` 还没生成（外部/间接调用点的证据采集要等 Phase 2 的
  `inferExternalCallShapes` 接入）。
- x87（`ST0`/`ST1`）单元在局部 SSA 里被跳过（保持原寄存器访问）。
- 还没有"边界 → 原寄存器表示"的回放 pass；Phase 1 的语义等价验证
  （局部 SSA → 回放 → 旧 RE → 与基线对比）是下一步的验收门槛。
- 出口锚点的省略条件必须限定为"同一寄存器的 call_out"：`%rax = 调用后的
  %rdi` 这种跨寄存器拷贝是本地计算，出口锚点不能省（否则值丢失）。已按此
  实现并在单测里固定。

### 6.6 Phase 1 收口：call_in 证据、回放 A/B 与发现的 bug（2026-12-01 第二轮）

**新增实现**

- `notdec.reg.call_in` 证据锚点（局部 SSA 的调用边界里生成，值 = 调用前那一刻的
  SSA 值）：
  - 已知外部原型：只为其 `Inputs`/`VarArgInputs` 寄存器槽生成；
  - 内部函数：按 callee facts 的 `MayUseEntryMask` 逐 range 生成（这些位是
    **真实寄存器实参**，不生成就会把值丢掉）；
  - 未知外部 / 间接 / 内部变参：按 `unknownExternalEvidenceSlots` 的 ABI 候选槽
    生成。
  - 调用前值来自 `localRangeValueAtCall`：本块当前 def → 待物化调用链 → 块首
    phi / 入口节点。
  - **剪枝 1**：值本身是"同寄存器 call_out 派生"（CallClobber/Mixed）的，不在
    生成点生成证据（避免 loop 里外部调用把每个 ABI 输入槽的链都拉出来）。
  - **剪枝 2**：证据是在前向 transfer 里生成的，那时 loop header 的块入口 phi
    还没补全；`pruneClobberDerivedCallEvidence` 在 `finalizePendingPhis` 之后
    再判一次，删掉补全后才发现是 clobber 派生的证据锚点。
- **块尾扫描**（关键 bug 修复）：读是 demand-driven 的，`rewriteLoads` 只把
  块 transfer 到最后一次读；块尾的调用（如 `perror(); store 1,@RDI; exit()`）
  之前根本没被访问，于是 `call_in`/调用后链/`exit` 都漏掉，存进寄存器的常量
  实参会被当死值删掉。新增 `sweepLocalCallBoundaries()`：读解析完后把每个块
  transfer 到终止符；证据锚点按 (call, range) 去重，调用链按 call 去重。
- 出口锚点剪枝选项 `use_live_out_facts`（pre-pass 多跑一遍只读 top-down
  liveness，锚点只保留 `LiveOut ∩ MayBeDefined`）。**仅用于 Phase 1 的回放 A/B
  验证**；目标架构里这个判断由 Phase 2 的只读 demanded/liveness 分析给出。

**回放验证（`boundary-materialize`）**

新增 `NativeRegisterBoundaryMaterialize` 与 stage `boundary-materialize`：
`entry → 寄存器读`、`call_in → 调用前寄存器写`（纯入口值跳过）、
`call_out → 调用后寄存器读`、`exit → ret 前寄存器写`。A/B 配置：
`[instcombine, stack-frame-rewrite, (local-register-ssa, boundary-materialize,)
register-elimination, instcombine, post-rewrite-peephole, final-cleanup,
instcombine, interface-pruning, instcombine, erase-dead-helpers]`。

fortune x86_64 结果（同一份输入、LLVM 22 verify 均通过）：

| 指标 | 基线（旧 RE 直接跑） | 回放（局部 SSA→回放→旧 RE） |
|---|---:|---:|
| 指令数 | 3,421 | 3,792 |
| 残余寄存器读 local | 0 | 2 |
| 残余 clobber 占位 | 0 | 48 |
| IR 文本 | 211 KB | 233 KB |
| 关键函数 `FUN_27a0` | `perror(%0); exit(1)` | **完全相同** |

48 个残余占位全部在 `main`：`getopt` 之后的 RSI/RDI clobber 状态被回放成
调用前 store，旧 RE 没有返回通道→落占位。根因是**旧流水线对"调用后未知值"
采取乐观回退**（`readSlotValueBefore` 的 entryFallback 直接用 main 的入口
参数 argv），而局部 SSA 忠实建模 ABI clobber（走 `call_out`）。这是 Phase 2/3
要显式决定的策略点，不是局部 SSA 的语义错误；回放路径下这些占位仍然是
"寄存器读"一档（表示准则允许），且 IR verify 通过。

回放过程中修掉两个**旧 builder 的潜在 bug**（对生产路径也是修复）：
1. `readSlotValueBefore` 在参数值是一个 PHI 时，把 cast 插到该 phi 的
   `getNextNode()`，即可能夹在 phi 之间 → `PHI nodes not grouped at top of
   basic block`。改为插在块首非 phi 指令之前。
2. 同一位置的 float arg bitcast 问题同理（同一处修复覆盖）。

### 6.7 Phase 2 实施记录：只读 demanded/liveness 分析（2026-12-01 第三轮）

实现 `NativeRegisterDemandAnalysis.h` + `NativeRegisterDemandAnalysis.cpp` +
stage `register-demand-analysis`（`--list-stages` 可见）：

- **输入**：Phase 1 的边界 IR + Phase 1 pre-pass 写到
  `!notdec.register.summary` 的结构效应事实（MayBeDefined/MayBeEntry/
  MayUseEntry/NoReturn）。边界 IR 里已经没有寄存器读写可以扫描，所以事实必须
  由 metadata 携带（`NativeLocalRegisterSSA` 现在默认 `AttachFactsMetadata`，
  pre-pass 用 `AttachMetadata=true` 跑）。
- **单调 worklist**（按位 `|=`，只跑一遍）：
  - 种子：函数内 sink（store 值/地址链、br/switch 条件、分析调用的实参、非 void
    ret）、ABI 根（无内部 caller 的函数的第一个 ABI 输出槽）、sound 模式下的
    carrier-first（所有 MayBeDefined 当 LiveOut）。
  - 值层反向传播：`trunc/zext/sext/bitcast/freeze/phi/select/icmp/fcmp/and/or/
    xor/shl/lshr/ashr/add/sub/mul/div/rem` 按位映射；没有逐位映射的指令把操作数
    按满宽保守需求；load/GEP/inttoptr 走地址链满宽。
  - `entry`：需求 → `EntryDemanded[F][寄存器] |= bits`；
  - `call_in`：需求 → 调用前值（pre）；外部/未知 callee 的 call_in 值本身是
    sink（按满宽种子）。
  - `call_out`：按 callee 的 `MayBeDefined` 拆成"被写位 → callee LiveOut（并
    把需求喂到 callee 的 exit 值）"+"through 位 → pre"；外部/间接 callee 的
    ABI 输出位记 `ExternalReturn`（调用返回值承载），其余位记 `BoundaryRead`。
  - `exit`：需求从 `LiveOut` 来；exit 值被喂需求。
  - callee 的 `EntryDemanded` 增量反向驱动**所有调用点**的 call_in pre 值；
    某个调用点没有 call_in 覆盖的位记 `MissingEntry`（Phase 3 落该调用点的
    寄存器读）。
- **只读自检**：分析前后统计指令数/命名元数据数，不一致时 stage 直接报错
  （`ir_unchanged`）。
- 产出：每函数 × 寄存器的 `EntryDemanded / LiveOut / ReturnEntry(=EntryDemanded
  ∩ MayBeEntry ∩ MayBeDefined) / BoundaryRead / ExternalReturn`，以及按调用点
  的 `ExternalReturn` / `MissingEntry` 事实，供 Phase 3 直接消费。

实测：

| 输入 | 函数 | 需求值 | call_out 边 | 外部边界读位 | 缺失入口通道位 | 只读 | 耗时/RSS |
|---|---:|---:|---:|---:|---:|---|---|
| fortune x86_64 | 17 | 4,674 | 201 | 128 | 600 | true | <1s |
| hexx64（修正后） | 6,187 | 1,163,224 | 1,099,571 | 19,112 | 62,586 | true | 66s / 2.25 GB |

单测 `native_register_demand_test`（跨函数入口需求/返回活跃性、死入口读不产生
需求、外部调用后 ABI 输出走调用返回值而非边界读）全绿。

hexx64 的 shape 推导：6,187 个函数、13,994 个形参、4,399 个返回槽
（旧 pipeline 同阶段的口径待 Phase 3 切换时再对比）。

**实施中修正的一个设计错误**：Phase 1 曾经把"同一寄存器的纯 call_out"出口
锚点省略掉（认为 effect 事实足够）。但 call_out 的 pre 操作数里带着被调函数
没写的 through 位，省略锚点后这些位会随死值删除而**真正丢失**，Phase 2 只能
落寄存器读（而寄存器全局里并没有这个值）。已恢复：exit 锚点覆盖所有
MayBeDefined 位（只有纯入口值省略）。代价是 hexx64 的 exit 锚点 164k→234k、
call_out 1.02M→1.20M、IR 373→400 MB；这是"边界 IR 自描述"的必要成本，后续
由 Phase 3 的接口重建统一收掉。

已知限制（Phase 3 处理）：
- `MissingEntry` 位（hexx64 约 32.6 万位）没有 call_in 通道：Phase 3 在调用点
  落寄存器读（与旧流水线 `call_effect_read` 一档）；
- `ExternalReturn` 现在按函数/调用点记录，还没有把"哪个调用返回值"和返回槽
  字段一一绑定；
- 逐调用点的 `ReturnEntry` 精化（区分 RealUse vs ReturnEntry 的传播路径）暂用
  旧公式 `EntryDemanded ∩ MayBeEntry ∩ MayBeDefined` 近似。

### 6.8 Phase 2 修正与 shape 验证（2026-12-01 第三轮续）

第一版 demand 分析有三个实际错误，都在 fortune 上暴露并修掉：

1. **入口需求必须与 `MayUseEntry` 求交**。局部 SSA 把 callee-saved 的保存
   （`store entry(RBX) -> 栈槽`）变回普通 store，store 是内存 sink，entry 值
   于是被"观察"；但前向 effect 分析本来就把保存/恢复识别成存储值、不算语义
   读（`MayUseEntry=0`）。需求 ⊆ 实际读 ⊆ MayUseEntry，所以
   `EntryDemanded &= MayUseEntryMask` 是语义上有依据的过滤，不是启发式。
   效果：fortune 的接口形参 66 → 17（旧 pipeline 同条件 19），
   RBX/RBP/R12-R15 的假形参全部消失。
2. **同一调用点的多条 boundary 节点要跨过彼此找真实调用**。一个调用点按
   range 生成多条 call_in/call_out，它们是连续的：只有第一条紧贴调用。原来
   `owningCall` 只看 `prev/next` 一条，导致大量 call_out 被判成"无 owner"、
   按外部 callee 处理（`LiveOut` 传不上去、返回槽全丢）。修成跳过同类
   boundary 调用再判定后，fortune 的 call_out 边 201 → 2156，shape 的返回
   从 2 个恢复到 8 个。
3. **寄存器坐标转换顺序**：`bits` 是节点宽度，`bits.shl(offset)` 在节点宽度
   内左移会把位丢光；必须 `bits.zext(寄存器宽度).shl(offset)`。修掉后
   FUN_3eb0 的 RAX LiveOut 从 0xFF 恢复成 0xFFFFFFFF。

**shape 交叉验证**（fortune，和旧 pipeline 同输入、同条件；旧值取"停在
interface-pruning 之前"的旧 pipeline 产物）：

| 指标 | 旧 pipeline（pre-prune） | 新 demand shape |
|---|---:|---:|
| 有接口的函数 | 12 | 17（含旧 pipeline 已折叠/删除的 thunk） |
| 形参总数 | 19 | 19 |
| 返回槽函数数 | 5 | 9（多出 4 个 thunk/dtor 的 ABI 根返回，interface-pruning 可裁） |

关键函数逐个一致：`FUN_3470 (RDI,RSI,RDX,RCX,R8,R9) -> i32`、
`FUN_3eb0 (RDI,RSI) -> i32`、`FUN_27a0 (RDI,RAX) -> void`、
`FUN_2000 () -> i64`、`main (RDI,RSI) -> void`（旧 pipeline：
`main(i32, i64)`；我们的 RDI 只观察到低 32 位，宽度更精确）。

`native_register_demand_test` 增加 shape 断言（callee 的 shape 必须是
`(RDI) -> RAX`）。

### 6.9 Phase 3 v1：延后接口重建（2026-12-01 第四轮）

新 pass `NativeRegisterInterfaceRewrite` + stage `register-interface-rewrite`
（`--list-stages` 可见）。它自己跑一遍 Phase 2 只读分析，然后：

1. `buildDemandSignatureShapes` 用需求事实按现有 shape 规则推出接口；
2. 内部函数换 `Function` 对象、搬函数体（`createReplacementFunction` +
   `splice`）、附 `!notdec.register.params/returns`；
3. `entry` → 形参切片；`exit` → 返回槽（按 block 收集 exit 值拼装，缺位用
   覆盖该寄存器的形参，再退寄存器读）；内部调用的 `call_in` → 实参、
   `call_out` → 调用返回值切片（被调函数没写的 through 位用 pre，写了但没
   返回槽的位退寄存器读）；
4. 已知原型的外部函数（`defaultNativeExternalPrototypes` + `--external-prototypes`
   JSON，非变参、无栈槽）换带类型的声明，调用点按原型传参/取返回值；
   变参/未知/间接调用保持原寄存器接口：`call_in` 在调用前落寄存器写、
   `call_out` 在调用后落寄存器读；
5. 地址被取走的函数、变参函数不改类型（保持原寄存器接口），保证函数指针
   使用不被破坏；
6. 收尾：InstCombine+BDCE+InstCombine+SimplifyCFG，删残留边界声明。

**不能跑 GlobalDCE**：库（hexx64）里函数可能全是 internal linkage、只被
`!notdec.relocation.function_pointer` 等元数据引用，IR 里没有根，GlobalDCE
会把模块删空（实测 hexx64 输出 0 个函数）。只跑 `StripDeadPrototypes`。

实测（新路径 = instcombine → stack-frame-rewrite → local-register-ssa →
register-interface-rewrite）：

| 输入 | 函数 | 重写 | 调用重写 | 边界节点残留 | verify |
|---|---:|---:|---:|---:|---|
| fortune x86_64 | 17 | 15 | 234 | 0 | OK |
| fortune i386 | 57 | 44 | 90 | 0 | OK |
| hexx64 | 6,187 | 5,683 | 31,816 | 0 | OK |

fortune x86_64 的接口和旧 pipeline（停在 interface-pruning 前）逐项一致：
12 个函数、19 个形参；`main(i32,i64)`、`FUN_3470(i32,i64,i64,i64,i64,i64)->i32`、
`FUN_3eb0(i64,i32)->i32`、`FUN_27a0(i64,i64)->void` 全部对上。
已知外部调用已经类型化（`exit(i64 1)`、`malloc(i64 ...)` 等）。

**残留差距**（下一轮）：
- 变参/未知/间接调用还是寄存器接口：fortune 剩 2,329 条寄存器读、hexx64 剩
  869,839 条（主要是调用后 clobber 读）。下一步用 `call_in` 证据给未知外部
  callee 推 shape（变参固定参数 + ABI 输入），把 ABI 输出位的 `call_out` 换成
  调用返回值。
- 地址被取走的函数（fortune 的 `FUN_2000`）没改类型，旧 pipeline 会给它
  `() -> i64`；需要函数指针调用点的签名协商。
- `interface-pruning` 不能直接接在这个 pass 后面：它看到"形参被 store 回
  寄存器全局"（外部调用实参物化）会 abort（`live value uses a dropped
  argument`）。当前需求 shape 本身已经很精确，先不接；后续要么让 pruning
  理解寄存器写，要么在 shape 阶段做使用闭包裁剪。
- 还没切默认 pipeline（等外部调用类型化 + pruning 收口）。

### 6.10 Phase 3 补丁：地址被取走的函数 + 寄存器接口 thunk（2026-12-01 第四轮续）

上一版对 `hasAddressTaken()` 的函数直接跳过（坚持"改类型会破坏函数指针"），
结果 fortune 的 `FUN_3470`（被取地址）保持寄存器接口，留下 668 条寄存器读；
旧 pipeline 对它是 `(RDI,RSI,RDX,RCX,R8,R9) -> i32`。实际上 LLVM 是不透明
指针：改函数签名不会破坏 `ptrtoint`/`store ptr` 这类地址使用，只有**间接
调用点**的签名协商需要处理。

改法：
- 地址被取走的函数照常重建类型（直接调用点按新签名重写）；
- 旧 Function 对象留一个**寄存器接口 thunk**：入口按 shape 的参数槽读寄存器
  → 调新函数 → 按返回槽把结果写回寄存器 → `ret void`。函数指针调用点仍走
  寄存器约定，语义不变；
- 变参函数仍然跳过（固定参数/变参尾还没接）。

效果（fortune x86_64）：17 个原函数 + 12 个 thunk = 30 个函数；`FUN_3470`
变成 `(i32,i64,i64,i64,i64,i64) -> i32`、`FUN_2000` 变成 `() -> i64`
（和旧 pipeline 完全一致）；verify OK。i386 verify OK。

**新的主要残留**：寄存器读 2,329 → 2,357（局部 SSA 的 x87/ZMM 窗口 + 未类型化
外部调用的调用后 clobber 读 + `missing_args` 281）。读最多的 `FUN_3470`
(940) 内部全是对 `fprintf`/`perror` 这类变参外部调用的 call_in/call_out
物化：变参原型被跳过 → 所有 clobber 位都落寄存器读。下一轮的核心是把
**变参外部调用**和**未知外部 callee** 用 `call_in` 证据类型化：
- 已知变参原型：固定参数按原型传，尾部按 ABI 输入顺序把 `call_in` 值作为
  `...` 实参传（整数 i64、浮点 double），ABI 输出位的 `call_out` 取调用返回值；
- 未知外部 callee：按各调用点 `call_in` 前缀推 arity（min/max），min==max
  时定型为 i64 参数 + ABI 输出返回，min!=max 时按"固定 min + 每点尾巴"建模；
- 这样 ABI 输出寄存器的 clobber 读会变成调用返回值，剩下的才是真正的
  调用后 clobber（应尽量少）。

### 6.11 外部调用类型化 + 读取清理（2026-12-01 第四轮续）

在 §6.10 的基础上补了两块，目标是让"调用后 clobber 读"只剩真正被观察的位：

1. **变参原型不再跳过**：`shapeForKnownExternal` 给出固定参数（如
   `__fprintf_chk(i64,i64,i64,...)`），调用点把没被固定形参消费的 `call_in`
   证据按 ABI 顺序作为 `...` 实参传下去（整数 → i64，浮点 → double/float），
   受原型的 `MaxArgs` 限制。
2. **未知外部 callee 的 shape 推断**：对没有原型的声明，逐调用点统计
   `call_in` 的连续 ABI 输入前缀（整数寄存器序列、浮点寄存器序列分别计），
   取各点最大值作为参数个数；任一调用点后出现 RAX（或 XMM0）的 `call_out`
   就加一个整数（或浮点）返回槽。生成的 shape 走已有的"换带类型声明 +
   重写调用点"路径。已知原型但 shape 为空（原型只写了 void 返回）的声明也
   交给这套推断补返回槽（例如 `__ctype_b_loc() -> i64`）。
3. **`partial_read` 声明补 `memory(none)` + `nounwind` + `willreturn`**：lifter
   建出来的声明没有任何属性，InstCombine/BDCE 不会删没人用的读；补上之后
   接口重建后没人观察的 clobber 读会被 DCE 掉。

效果（fortune）：

| 输入 | 寄存器读 | 说明 |
|---|---:|---|
| x86_64（§6.10） | 2,329 | 全部 call_out 无条件物化 |
| x86_64（本节） | **704** | 未观察的 clobber 读被 DCE；剩下的是活代码真正读的位 |
| i386 | **0** | 未观察的 clobber 读全部消失 |

verify 全部通过。hexx64 结果见下（跑完补）。这也说明 §6.10 里 940 条读的
大头不是"外部调用没类型化"，而是**无条件物化**：接口重建必须用 Phase 2 的
观察位来裁 call_out/call_in 的物化，否则会把死读写进最终 IR。

剩余读的语义：都是活代码在外部调用后真正读到的非 ABI 输出位（x87/ZMM 窗口、
被调用者保留寄存器等），和旧 pipeline 的乐观假设（认为调用点读到的值一定
来自 ABI 返回值）不同；这是"忠实建模"和"少读"的取舍，符合表示准则里
"寄存器读 > unknown"的优先级。

hexx64（同一条新路径，快照 `002-register-elimination-before.bc`）：6,187 个原
函数 + 4,220 个地址取用 thunk = 10,407 个函数，55,645 个调用重写，0 个残留
边界节点；寄存器读 881,752 → **367,159**、写 120,276；IR 234 → 172 MB；
LLVM 22 verify 通过。缺失入口通道 324,835 位落成调用点寄存器读（见 §6.9 的
限制；下一步用实测的 `MissingEntry` 证据决定哪些应该反向扩形参）。

### 6.12 Phase 3 收尾：默认路径切换 + 证据扫描 bug（2026-12-01 第五轮）

**切默认**：`defaultNativeConfig` 现在是
`instcombine → stack-frame-rewrite → local-register-ssa → register-interface-rewrite
→ instcombine → function-pointer-promotion → post-rewrite-peephole → final-cleanup
→ instcombine → erase-dead-helpers`。旧的 `register-elimination` 仍可用
`--config` 显式选择，fixture 回归仍跑旧路径（旧的 0 残留门槛保留）。

**核心 bug（这一轮最大的发现）**：一个调用点按 range 生成的多条 call_in/call_out
在插入后会被"实参计算指令"（trunc/lshr/and…）与调用隔开。原来的证据收集只看
紧邻的一条（`getPrevNode`/`getNextNode` 遇到非 boundary 调用就停），于是
**整个调用点的实参/返回值通道全部丢失**：Phase 3 只能落寄存器读。
- 修法：向前/向后扫到"上一个/下一个真正的调用"为止，跳过普通指令和上一调用
  的同类边界节点（`callInsBefore`/`callOutsAfter`；Phase 2 的 `owningCall` 也
  同样修）。
- fortune x86_64：寄存器读 427 → **99**、寄存器写 622 → **1**；
  `call i32 @FUN_3470(i32 %…, i64 %…, i64 0, i64 41112, i64 41104, i64 0)`
  与旧 pipeline 的实参**逐字一致**。

**其他修正**：
- 内部 callee 的实参通道不再因为"调用前值是 clobber 派生"被剪掉
  （证据分类和实参传递是两件事）。
- 未知外部 callee 的 arity 推断改用"本地定义"证据：入口值/形参（Entry/
  Argument）和调用后残留（CallOut）都不算实参。`__gmon_start__` 恢复成
  `()`（和旧 pipeline 一致）。
- thunk 和它的目标函数都打 `!notdec.register.thunk`，`interface-pruning`
  跳过它们；否则 pruning 会把 thunk 写回寄存器的返回值裁掉
  （`storing unsized types`）。

**现状对比**（新默认 vs 旧 fixture 路径）：

| 输入 | 函数 | 形参 | 寄存器读 | 寄存器写 | verify |
|---|---:|---:|---:|---:|---|
| fortune x86_64（新） | 13 | 19 | 99 | 1 | OK |
| fortune x86_64（旧） | 12 | 18 | 0 | 0 | OK |
| fortune i386（新） | 30 | 27 | 83 | — | OK |
| hexx64（新，快照 000 起跑） | 10,407 | — | 147,709 | 12,962 | OK（108 s） |

**没接 interface-pruning**：除了 thunk 的 store 问题（已用元数据跳过），它还有
`live value uses a dropped argument`——把"形参只被 store 回寄存器"当成不可用
参数后，materializer 拒绝替换。旧 fixture 路径仍然跑 pruning 且回归全绿。
剩下的 99 条读主要是：`FUN_27a0` 这类 callee 的 RAX 形参只被用于保存到栈槽
（pruning 会把它裁掉）、以及 callee-saved 入口值被存进逃逸的 native frame。
下一步：给新路径做等价于 pruning 的"使用闭包裁剪"（在 shape 阶段直接按
LiveIn/返回值使用闭包裁形参，而不是在 IR 上裁剪），然后更新 fixture 门槛。

### 6.13 thunk 判定修正 + interface-pruning 在新 IR 上的实验（2026-12-01 第五轮续）

- thunk 判定从 `!function->use_empty()` 改成"**非直接调用**的地址使用"：直接
  调用点在 `rewriteInternalCalls` 里会被改写，不需要 thunk。原来会给一批只有
  直接调用者的函数也建 thunk，并把它们标成 `!notdec.register.thunk`，导致
  pruning 整块跳过、拿不到任何裁剪效果。
- 给 `InterfacePruning` 加了两个**只对带 `!notdec.register.thunk` 的函数生效**
  的规则：justify 阶段跳过、materialization 阶段强制保留全部形参/返回槽。
  旧路径不会设置这个元数据，行为不变（fortune 双架构 fixture 回归仍全绿）。

**实验**：把 interface-pruning 接到新路径后面（`/tmp/nd-prune.json`）能跑通
两轮：19 → 15 形参、4 个形参被裁、verify OK、寄存器读 99 → 70。但裁掉的 4 个
形参里有 `main` 的 RDI 这类**旧 pipeline 会保留**的参数，pruning 把它们的
使用替换成入口寄存器读（`main` 里冒出 `load @RDI`），属于"裁过头"。
原因：pruning 的观察点集合是按旧 IR 的约定调的（寄存器写不算观察点、栈槽
使用闭包），而新 IR 里形参的第一用途经常是"存回 native frame"。

**结论**：pruning 暂不接进默认路径（默认路径 fortune 99 读 / 1 写，旧路径
0/0）。下一步二选一：
1. 在 Phase 2 里做**使用闭包（useful closure）**：不从"所有 store"播种，而是
   先算"哪些内存/返回值真正可观察"，把只喂给死栈槽的值排除（等价于 pruning
   的 Justifier，但在只读分析里做，接口自然就窄）；
2. 在接口重建后加一个**死保存/恢复消除**：如果某入口值只被存进本地栈槽、
   且该栈槽的 load 只再写回同一寄存器（或根本没人读），整条链删掉。
两条都能把 fortune 的 99 条读压下去；优先 1（架构上把"观察点"定义对，而不是
事后擦屁股）。

### 6.15 外部复核（/tmp/bugs.md）的核查与修复（2026-12-01 第七轮，暂停交接点）

外部复核列出的问题逐条核实后的结论：**基本都成立**，其中 Bug 1/2/3/4/5/6
都在代码里确认并修掉；少数建议（复用 `inferExternalCallShapes`、使用闭包
播种）同意但还没做。

已修：
1. **入口/实参/返回的位段一律改成区间求交**（`assembleRange`）：窄形参
   （main 的 `i32 %RDI.arg`）以前因为入口节点是整宽 64 位而完全接不上
   （0 个使用点、入口退化成 `load @RDI`），现在是 `%RDI.arg` 87 个使用点；
   比槽宽的 call_in/exit、非零偏移子段、跨段读取也一起修好。
2. **through 位按掩码复用 pre**：不再只认从 bit 0 连续的段；
   `and pre, throughMask` 整段并进返回值/调用后值。
3. **`partial_read` 从 readnone 改成 `argMemOnly(Ref)`**：readnone 会让
   InstCombine/EarlyCSE 跨 store/调用 CSE 或上提寄存器读。
4. **`call_out` 从 readnone 改成 `inaccessibleMemOnly(Ref)`**：它是"调用后
   寄存器状态"的读，必须和 call_in/真实调用构成排序屏障，否则会被 CSE/移动。
5. **ReturnEntry 闭合**：入口被观察位的允许集合改为
   `MayUseEntry | (LiveOut ∩ MayBeEntry ∩ MayBeDefined)`，`addLiveOut` 增量
   回喂入口；`ReturnEntryMask` 公式改成 `LiveOut ∩ MayBeEntry ∩ MayBeDefined`
   （原来写成了 EntryDemanded ∩ …）。
6. **未知外部实参推断的证据分类**：只沿 cast/freeze/phi/select/常量位运算
   传递"来自入口"；load/GEP/算术/调用返回值都算本地定义。另修了
   `addUnitRanges` 的 `return`→`continue`（低位段没读会连带丢高位段的实参
   通道），以及 `isInternalArgumentChannel` 不跳过普通指令（和
   `callInsBefore` 同步）。
7. **已知原型的外部 callee 也补返回槽**：`getopt` 这类原型只有参数没有返回
   类型，用调用点 RAX/XMM0 的 call_out 证据补 `i64` 返回，避免整片调用后
   寄存器读。
8. 小坑：`seedCarrierFirst` 跳过 >64 位向量（sound 模式不再为 ZMM 播种）、
   重复注册 loop analysis、形参 fallback 误计 `FallbackRegisterReads`
   （重构后自然消失）。

新增前置规整（`NativeLocalRegisterSSA` 的 `RunPreNormalization`）：栈 canary
清理、寄存器指针 PHI load 规整、x87 窗口规整。变参序言恢复
（`runNativeVarArgRewrite` + 立即把函数重类型化成变参）也接上了，但**默认
关闭**（`EnableVarArgRecovery=false`）：打开后 hexx64 在 ~120s 处堆损坏
（`corrupted size vs. prev_size`），尚未定位；关闭时 hexx64 全流程 verify
通过。

**当前指标**（新默认路径）：

| 输入 | 函数 | 形参 | 寄存器读 | 寄存器写 | verify |
|---|---:|---:|---:|---:|---|
| fortune x86_64 | 13 | 18 | **31**（99→31） | 1 | OK |
| fortune i386 | 30 | 23 | **45**（83→45） | 11 | OK |
| hexx64（快照 000 起跑，118s） | 6,390 | — | 227,519 | 11,336 | OK |

hexx64 的读里 119k 是整寄存器 `load`、101k 是 gap_read，几乎全是
**ZMM0-7**：局部 SSA/接口重建还没有把 x87/SSE 窗口读成"被观察位"再决定
是否落读（旧 pipeline 靠 summary 的 x87 规则 + canonicalize 收掉）。这是
下一阶段最大的单点。

**遗留问题清单（交接）**：
- hexx64 的 ZMM 窗口读（227k 读的主体）：要么在局部 SSA 把 x87/SSE 窗口
  访问按窗口规则 SSA 化，要么在 Phase 2 对窗口读做"被观察位"过滤；需要先
  读 `logs/20260919-01-native-vararg-recovery-plan.md` 和
  `NativeX87Window` 相关代码。
- `EnableVarArgRecovery` 打开后的 hexx64 堆损坏：怀疑在
  `retypeVarArgFunctions`（替换 Function + 改调用点）或 vararg 改写与
  function-pointer-promotion 的交互；先跑单 stage 快照复现。
- `interface-pruning` 现在在新 IR 上 0 unused params、可安全运行，但默认
  路径没接（测量为无收益）；旧 fixture 路径仍用它。
- 复用 `inferExternalCallShapes`（复核建议 3）：新路径手写的 arity/返回推断
  在 hexx64 C++ 上仍偏保守，旧代码里的证据规则更全。
- 使用闭包播种（复核建议 4）：把"未逃逸帧槽 store 不直接当观察点"做进
  Phase 2，替代事后 `eraseDeadNativeFrameSaves`。
- 术语：新代码里的 `seed` / 中文"需求"要按 `Terms.md` 改成
  `initialize...` / "被观察位"。
- fortune 的 fixture 回归仍跑旧 `register-elimination` 路径（0 残留门槛）；
  新路径目前 31/45 读，等 ZMM/x87 收口后再切 fixture。

### 6.16 变参堆损坏的根因与修复（2026-12-01 第七轮续，ASAN + gdb）

**根因**：`retypeVarArgFunctions` 里给"非调用使用点"做替换时用了
`user->replaceUsesOfWith(old, newFunction)`。旧函数可能被 `ConstantExpr`
（`ptrtoint @F`）、全局初始化器或 `llvm.used` 聚合常量引用；这些是
**uniqued 常量**，`User::replaceUsesOfWith` 直接改操作数、不会重建常量，破坏
了 context 的常量 uniquing map。表现是运行结束时 `LLVMContext` 析构里对
56 字节对象的重复释放（非 ASAN 下是 `corrupted size vs. prev_size in
fastbins`），只有在"有变参函数且被常量引用"的大模块上才触发（hexx64）；
小规模抽取（37 个变参函数 + 441 个调用者）不含这种引用，复现不出来。

**修法**：直接调用点用 `CallBase::setCalledFunction`（同步 call 的
FunctionType），其余所有使用点统一走 `Value::replaceAllUsesWith`——它会分派到
`Constant::handleOperandChange`，正确重建/替换 uniqued 常量。修完后：

- 全量 hexx64 默认路径（变参恢复打开）：exit 0，LLVM 22 verify 通过；
- ASAN 复跑同一 case（`001-stack-frame-rewrite-after.bc` + 变参恢复）不再报
  重复释放；
- 变参恢复改为**默认打开**（`NativeLocalRegisterSSAConfig.EnableVarArgRecovery
  = true`，stage 选项 `enable_vararg_recovery` 可关）。

**gdb 的作用**（本轮把 `kernel.yama.ptrace_scope` 设为 0，可直接 attach）：
- 12 分钟"跑不完"的 ASAN 进程 attach 上去，栈是
  `operator new -> __sanitizer::BufferedStackTrace::UnwindSlow`，调用来自
  `std::map<GlobalVariable*, Cell>` 的 `_M_copy`——说明慢在 **ASAN 每次分配
  都做完整的 libgcc 栈回溯**（我当时设了 `fast_unwind_on_malloc=0`），不是
  某个 pass 卡住。默认 fast unwind 下同样的 ASAN 跑约 5 分钟。
- 正常构建的阶段耗时（`NOTDEC_TIMING=1`，hexx64 快照 000 全量 116 s）：
  pipeline 112.7 s，其中 local-register-ssa 62 s（summary 22 s、builder
  31.5 s、simplification 6.6 s），write-module 0.9 s；其余约 50 s 是
  instcombine + stack-frame-rewrite + interface-rewrite + 收尾。

**当前指标**（默认路径，变参恢复打开）：

| 输入 | 函数 | 形参 | 寄存器读 | 写 | verify |
|---|---:|---:|---:|---:|---|
| fortune x86_64 | 13 | 18 | 31 | 1 | OK |
| fortune i386 | 30 | 23 | 45 | 11 | OK |
| hexx64 | 6,390 | — | 196,352 | 11,442 | OK |

hexx64 寄存器读从 227,519 降到 196,352（变参保存区只覆盖 37 个真变参函数；
剩余大头仍是 ZMM/x87 窗口读，见 §6.15 的遗留清单）。**注意**：`--timing`
只测了阶段；ASAN 慢是配置问题，不要再用 `fast_unwind_on_malloc=0` 跑大模块。

### 6.17 Phase 3 收尾第一轮：callee-saved 保存/恢复前向（2026-12-01 第八轮）

**问题**：fortune x86_64 的 31 条寄存器读里 20 条是 callee-saved
（RBX/RBP/R12-R15）的入口 gap read：prologue 把入口值存进 native frame，
epilogue 再 load 回来写回寄存器。旧路径的 RE 把这对保存/恢复当透明，产物
0 读；新路径的局部 SSA 把它建成 `entry 读 → store → load → exit`，于是入口
值被当成"真被读"。

**修法**：`NativeSpillReloadForward` 增加可选的**跨块**保存/恢复前向
（`forwardCrossBlockSaves`，只在新的 `local-register-ssa` 打开，旧
`register-elimination` 保持原行为）：

- 同一 native-frame 槽只有一个 store、且该 store 支配全部 load 时，把 load
  直接换成 store 的值（SSA 值/入口读）；保存/恢复对整对消失；
- 所有 load 前向完后，没有读者的保存 store 一并删除；入口读随之变死，被
  后续 DCE 收掉；
- 帧逃逸分析补上 `ptrtoint/inttoptr/trunc/zext/or 常量` 链（lifter 的
  `ptrtoint(gep) → trunc → zext → or` 段地址模型），否则 fortune 整个函数被
  判为逃逸、什么都做不了。

同时把接口重建的 `eraseDeadNativeFrameSaves` 改为：不算死 load、忽略
`use_empty()` 的恢复 load、按槽循环到不动点。

**指标**（默认路径，变参恢复打开）：

| 输入 | 函数 | 形参 | 寄存器读 | 写 | verify |
|---|---:|---:|---:|---:|---|
| fortune x86_64 | 13 | 16 | **14**（原 31） | 1 | OK |
| fortune i386 | 30 | 19 | **31**（原 45） | 15 | OK |
| hexx64 | 6,390 | — | **183,458**（原 196,352） | 14,331 | OK |

回归：ctest 27/28（仅既存 `notdec.register_elimination.core` 失败）；fortune
x86_64/i386 旧路径 fixture 回归都通过。

**剩余 fortune 读**：4 条 RAX clobber read、若干 FS_OFFSET 段基址读、
RDI/RDX 的窄 gap read、1 个 thunk；下一步先处理段基址（TLS 基址不是函数
输入，应该落成模块级 pinned 值而不是入口读）和 RAX 的 call-clobber 位。

### 6.18 Phase 3 收尾第二轮：canary 清理与 x64 低 32 位写（2026-12-01 第九轮）

**x86_64 canary**：`NativeStackCanaryCleanup` 原来要求 icmp 只被分支使用；
lifter 常把比较结果同时 `zext → store @ZF`、分支直接用 icmp，导致
`conditionUseChainIsPrivate` 拒绝。现在允许"分支 + 私有 ZF store"这一形态，
清理时把 flag store 一起删掉。fortune x64 4 个 canary 检查全部识别
（`checks_removed=4`），`FS_OFFSET` 入口读随之消失。

**i386 canary**：glibc 把 fail 内联成 `__stack_chk_fail_local`（保存/恢复
EBX 后再 fail），fail 块里 `call helper; br common.ret`，helper 的函数体也不是
"每块只含 fail setup"。现在：
- `functionOnlyCallsStackCheckFail` 放宽：函数里有直呼 `__stack_chk_fail`
  且所有 ret 都在该调用之后（fail 之前的 ret 不可达）即算 fail-only；
- fail 调用后的 `ret` / 无条件 `br`（lifter 的 common.ret 归并）视为不可达。
fortune i386 `checks_removed=7`，`GS_OFFSET` 入口读消失。

**x64 低 32 位写**：`FunctionBuilder::transferRangeInstruction` 处理
`partial_write.i64.i32(@R, 0)` 时按 x86-64 语义把它当**整宽零扩展写**
（写 EAX/EDI 清零高 32 位），不再从入口值保留高位；与 summary 的
`isX64Low32GprWrite` 规则一致。

**入口位过滤**：`addEntryDemanded` 的允许集合补上 `wanted & ~MayBeDefined`
（本函数从未写过的位只能是入口值）。

**指标**（默认路径，变参恢复打开）：

| 输入 | 函数 | 形参 | 寄存器读 | 写 | verify |
|---|---:|---:|---:|---:|---|
| fortune x86_64 | 13 | 16 | **7**（本轮 31 → 14 → 7） | 1 | OK |
| fortune i386 | 29 | 19 | **25**（本轮 45 → 31 → 25） | 9 | OK |
| hexx64 | 6,390 | — | **181,145**（本轮 196,352 起） | **3,414**（原 11,442~14,331） | OK |

回归：ctest 27/28（仅既存 core 失败）；fortune x86_64/i386 旧路径 fixture 回归
均通过。

**fortune x64 剩余 7 读**：4 条是 `main` 里 RAX 的 call-clobber 位（call_out
保留位），3 条是 RDI/RDX/R8 在"partial write 之后另一条路径仍用入口值"的
地址计算（summary 的 MayUseEntry 在 x64 低 32 位写规则下把入口值判死）。
下一步：把 call_out 的保留位也按"未被观察则填 0"处理，并修 summary 的
join（写路径与未写路径汇合时 MayBeEntry 不应丢）。

### 6.19 fortune x64 剩余 7 读的归因（2026-12-01 第十轮）

**4 条 `RAX.clobber_read`（main）**：lifter 把 `movsxd rax, eax`（32 位除法
idiom 里的符号扩展）建模成了"低 32 位 partial write + 高位从 RAX 读"：IR 里
是 `or(zext low32, shl(zext clobber_high, 32))`，随后整 64 位被
`sext i64 → i128` 送进 `srem i128, 100`。`srem` 需要全部 128 位，于是高位
clobber 读被保留。语义上原始指令的高位是符号扩展，不是 RAX 旧值——这是
**lifter 的 `movsxd` 还原缺失**，不是 demand 层的精度问题；在寄存器层做任何
"把高位换成符号扩展"的折叠都不是等价变换（`sext` 的最低位 63 会变）。

**3 条入口读（RDI/RDX/R8）**：partial write 之后、另一条路径仍用入口值
（地址计算），summary 在 x64 低 32 位写规则下把入口值判死（MayUseEntry=0），
但 builder 的 SSA 在该路径上确实需要入口值。需要在 summary 的 join 点保留
`MayBeEntry`（写路径与未写路径汇合时入口值仍可能到达），属于 flow 精度问题。

**结论**：这两类都不是"再加一个 filter 放宽"能 sound 解决的；下一步要么在
lifter 侧补 `movsxd`/`Int_SEXT` 还原（推荐，见 `docs/MatchingCompiler.md` 的
idiom 流程），要么在 summary 的 merge 语义上做定点修正。在此之前 fortune
x86_64 的 7 读（旧路径 0）作为已知差距记录在案，不为了凑数做不 sound 的删读。

**Phase 4 前置条件**：`applyPartialWidthNarrowing`/`WidthPlans`/
`UseDemandedBitsLayer` 仍被旧 `register-elimination` 路径和 fortune fixture
使用；要等新路径接管 fixture、指标对齐后才能删，不能先删。

---

## 七、实现深度审计与 `dsh` 分解工单规划（2026-12-01 23:25）

> 本节基于 `HEAD`（`24d3f90`）及最新产物（`/tmp/r2-hexx.ll`、`/tmp/r2-x86_64.ll`、`/tmp/r2-i386.ll`，对照旧基线 `/tmp/ab-fortune-baseline.ll`）的逐指令与源码审计，拆解为可逐个委派给 `dsh` 执行的独立工单。

### 7.1 实测审计结论（纠正 §6.15 与 §6.19 的两处关键误判）

当前新默认路径相对旧 `register-elimination` 的退化非常严重（`hexx64` 寄存器读 **181,145 vs 旧 ~2,744**、写 **3,414 vs 旧 0**；`fortune x86_64` 读 **7 vs 旧 0** 且存在语义错误；`fortune i386` 读 **25** / 写 **9**）。逐项审计 IR 后的真实根因如下：

1. **`hexx64` 181,145 条寄存器读的真正罪魁祸首（占 96% = 173,936 条）不是“ZMM/x87 窗口读”，而是 `inferUnknownExternalShapes()` 严重错误推断了 531 个外部声明**：
   - `NativeRegisterInterfaceRewrite.cpp`（L551–L618）的 `inferUnknownExternalShapes()` 对所有调用点取 **`std::max`**，且缺少 `FloatLocal`（`float_write` 元数据）、`ConsumedLocal`、`CallerInput`、栈边界等经过验证的规则；
   - 同时 `callOutsAfter` **不检查 `Demand` 是否非零**，也不跳过已知原型（如 `memset`/`memcpy`/`perror`/`putc`），把 **531 个外部声明**错推成了多达 **14 个参数（6 GPR + 8 ZMM）+ `{ i64, double }` 返回值**！
   - 典型铁证（直接取自 `/tmp/r2-hexx.ll` 与 `/tmp/r2-x86_64.ll`）：
     - `@qfree`（实为 1 参 void）被推成 `declare { i64, double } @qfree(i64 x6, double x8)`，每个普通调用点凭空补出 13 条 `arg.gap_read`（仅 `arg.gap_read` 就占 **71,890 次 load + ~95k 次 ZMM0..7 `partial_read`**，`entry.gap_read` 占 **13,469 次**）；
     - `@memset` / `@memcpy` / `@memmove` / `@__gmon_start__` / `@__cxa_atexit` / `@_ZdlPv` / `@putc` 全部被强行挂上 `{ i64, double }` 返回；`fortune x64` 里 `@perror` 甚至变成了 `call double @perror(i64 ...)`！
   - 此外 `valueIsLocalDefinition`（L529–L541）对所有带常量操作数的 `BinaryOperator`（包括 `add %entry, 8`）都按“来自入口”判 `false`，与注释不符。

2. **`fortune x86_64` `main` 的 4 条 `RAX.clobber_read` 是真实的语义错误（不是 §6.19 所称“lifter 缺 `movsxd`”）**：
   - 对照 `/tmp/ab-fortune-baseline.ll`（L648–L664）与 `/tmp/r2-x86_64.ll`（L683–L710）：
     - `bb_2caa` 中已经存在 `%102 = call i64 @random()`，但 `%102` **完全无人使用（死值）**；
     - 4 条 `RAX.clobber_read`（`[0:8), [8:16), [16:32), [32:64)` = 全部 64 位）出现在后继块 `bb_2cc4` 里，直接给 `sext i64 -> i128; srem 100` 喂了未绑定的 `@RAX` 垃圾读！
   - **根因**：`materializeLocalCallChain` 把 4 条 `notdec.reg.call_out` 插在了 `bb_2caa` 的 `call @random()` 之后；但 `call_out` 是 `inaccessibleMemOnly(Ref)`（只读），`bb_2caa` 末尾分支前没有 `inaccessiblemem` 写，于是 `NativeLocalRegisterSSA` 末尾的 `InstCombinePass` 合法地把这 4 条 `call_out` **下沉到了后继块 `bb_2cc4`**！随后 `NativeRegisterInterfaceRewrite::callOutsAfter()` 只扫 `bb_2caa` 同块指令，彻底漏掉这 4 条 `call_out`！
   - **影响面极大**：在 `hexx64`（6,390 函数）里，凡是“调用返回值仅在单侧分支使用”的代码都会触发同样下沉并静默丢失返回值。

3. **`fortune x86_64` 3 条 `entry.gap_read`（`FUN_3eb0` 丢 `RDI`、`FUN_4750` 丢 `RDX`、`FUN_3470` 丢 `R8`）是真实的形参丢失 bug（不是 §6.19 所称“summary join 丢 `MayBeEntry`”）**：
   - 旧基线：`FUN_3eb0(i64, i32)`、`FUN_3470(i32, i64 x5)`；新路径：`FUN_3eb0(i32)`（丢了 `RDI`）、`FUN_3470(i32, i64 x4)`（丢了 `R8`）！
   - **根因**：`NativeLocalRegisterSSA` 在 `runNativeRegisterSummary` 之前启用了 `forwardCrossBlockSaves = true`，把 caller-saved 寄存器的序言栈保存/跨块恢复（`store (load @RDI), [frame]` → 跨调用/覆盖后 `load [frame]`）前向替换为直接引用入口 `load @RDI` 并删掉了保存 `store`；
   - 而 `RegisterSummaryFlow` 对 `pureEntryValue` 的入口 `load @RDI` 不当场记 `MayUseEntry`，只放进 `ValueOrigins` 等到消费指令调 `markEntryValueRead` → `readRegister(state, Base, mask)`；等到跨块消费点时 `@RDI` 早已被中途指令/调用覆盖（`cell.MayBeEntry == 0`），`readRegister` 计算 `MayUseEntry |= mask & 0 = 0`！
   - 随后 `NativeRegisterDemandAnalysis::addEntryDemanded` 用错误的 `MayUseEntryMask (= 0)` 过滤，把真实形参清零并退化成 `entry.gap_read`！该 bug 在 `hexx64` 上同样会大量错杀跨调用存活的 caller-saved 形参。

4. **`hexx64` 3,109 条非 thunk `store @REG` 来自未类型化的间接调用**：
   - 例如 `FUN_e4610`（L8510–L8520）在间接调用前把全部 14 个 ABI `call_in`（包括未触碰的 `R8.entry.gap_read`、`R9.entry.gap_read`、`ZMM0..7.entry_part`）落成了 `store (load @REG), @REG`；
   - 原因是新路径尚未接入间接调用输入/返回推断，且对“未触碰入口透传的 `call_in`”盲目物化了无意义的自读写。

5. **`fortune i386` 25 读 / 9 写的构成**：
   - **15 条 `%ESP.entry.gap_read`**：i386 栈参数 `[ESP+4]`/`[ESP+8]` 尚未接入新接口重建，且缺少后置 `NativeStackFrameCleanup`，同时 `LocalBoundary` 在 `rewriteLoads` 仍把 `@ESP` 建成了 `notdec.reg.entry(@ESP)`；
   - **8 条 `@EBX` store + 若干 `EBX.entry.gap_read`**：i386 PIC thunk（`FUN_1740` / `__x86.get_pc_thunk.bx`）相关寄存器流。

---

### 7.2 委派 `dsh` 执行的分解工单清单

每个工单严格遵循 `DSH-AGENT.md` §6 的五段式结构，按**“先修语义正确性 → 再斩断 96% 寄存器读源头 → 再清间接调用与 i386 → 最后收口与清理”**顺序串行推进；每完成一个工单由主 agent 复核 `git diff`、LLVM 22 `verify` 与指标后再派发下一工单。

- [x] **工单 T1（P0 语义修复）：`call_in`/`call_out` 显式调用点绑定，消灭跨块下沉丢返回值**（2026-12-02 已由 `dsh` 实现并通过编排者审计）
  - **实测结果**：
    - `call` / `call_in` / `call_out` 绑定显式 `callsiteId`（`!notdec.callsite` + 索引表 + `DominatorTree` 支配性校验，并在 `finalize()` 清理临时元数据）；同时修补外部声明类型与 shape 相同（未重建 `NewFunctions`）时漏走 `rewriteCallOuts` 的路径；
    - `ctest` 6/6 全绿（`boundary`/`localssa`/`demand`/`interface`/`fortune_x86_64`/`fortune_i386`），新增跨块下沉回归测试；
    - `fortune x86_64`（新默认路径）LLVM 22 verify 通过：`reads` **7 → 3**（仅剩 T2 的 `R8`/`RDI`/`RDX` 三条 `entry.gap_read`），`main` `bb_2cc4` 的 4 条 `RAX.clobber_read` 彻底消失，`%102 = call i64 @random()` 直接流入 `sext i64 -> i128; srem 100`。
  - **目标**：彻底修复 `InstCombine` 跨块下沉 `call_out` 导致 `fortune x86_64` `main` 丢失 `random()` 返回值（4 条 `RAX.clobber_read`）及 `hexx64` 潜在静默丢返回值问题。
  - **范围**：只改 `include/notdec-bin2llvm/intrinsics/NativeRegisterBoundary.h`、`lib/intrinsics/NativeRegisterBoundary.cpp`、`lib/passes/register/FunctionBuilderSsa.cpp`、`lib/passes/register/NativeRegisterDemandAnalysis.cpp`、`lib/passes/register/NativeRegisterInterfaceRewrite.cpp` 及相关单测（`tests/native_register_boundary_test.cpp`、`tests/native_register_interface_test.cpp`）；不改旧 `register-elimination` 行为；不 `git push`。
  - **做法**：
    1. 在 `FunctionBuilder` 生成 `call_in` / `call_out` 时，为每个可分析调用点分配唯一单调 `uint64_t callsiteId`，在真实 `call`、对应 `call_in`、对应 `call_out` 上挂同一 `!notdec.callsite !{i64 id}` 元数据（或在 `call_in`/`call_out` 增加显式 `i64 callsiteId` 常量参数 + `call` 挂元数据，确保 `InstCombine` 既不剥离也不跨调用点 CSE 两个不同 `call` 的 `call_out`）；
    2. `NativeRegisterDemandAnalysis` 与 `NativeRegisterInterfaceRewrite` 通过 `callsiteId -> CallBase*` 索引表替代脆弱的前后指令链表扫描（`owningCall`/`callInsBefore`/`callOutsAfter`），支持 `call_out` 已被下沉到被调用点支配的后继块时仍正确绑定到 `newCall`（因为 `newCall` 支配下沉后的 `call_out`）；
    3. 补充单测覆盖“`call` 返回值仅在后继分支块使用，经 `InstCombine` 下沉 `call_out` 后仍正确替换为 `%call` 而非 `clobber_read`”。
  - **验收**：
    - `ninja -C build native_register_boundary_test native_register_demand_test native_register_interface_test notdec-native-llvm` 退出 0，三个单测全绿；
    - 跑 `fortune x86_64`（新默认路径）并经 `/sn640/NotDec/llvm-22.1.0.obj/bin/llvm-as` + `opt -passes=verify` 退出 0；
    - `main` 中 `bb_2cc4` 不再出现 `RAX.clobber_read`，`%random` 返回值直接流向 `sext i64 -> i128; srem 100`；`fortune x86_64` 寄存器读从 7 降到 `<= 3`。
  - **汇报**：改动文件、构建与测试命令及退出码、`fortune x86_64` 变更前后指标与 `main` `bb_2cc4` IR 片段。

- [x] **工单 T2（P0 语义修复）：修复 `RegisterSummaryFlow::markEntryValueRead` 错杀跨调用存活的入口形参**（2026-12-02 已由 `dsh` 实现并通过编排者审计）
  - **实测结果**：
    - `lib/passes/register/RegisterSummaryRewrite.cpp` 中 `markEntryValueRead` 直接置位 `cellFor(state, origin->Base).MayUseEntry |= mask`，不再被消费点已被中途写/调用清零的 `MayBeEntry` 拦截；新增单测 `testPrologueReloadAfterClobberKeepsEntryParam`（反向验证通过）；
    - `fortune x86_64`（新默认路径）LLVM 22 verify 通过：`reads` **3 → 1**，`FUN_3eb0` 恢复为 `i32(i64 %RDI.arg, i32 %RSI.arg)`，`FUN_3470` 恢复为 `i32(i32, i64 x5)`，与旧基线完全一致；
    - 剩余唯一 1 条读经反汇编确认为 `FUN_4750` 调 `open(path, 0)` 时 `appendVarArgTails` 把未触碰入口 `RDX` 误传成第 3 变参（归入工单 T3 一并解决）。
  - **目标**：修复 `forwardCrossBlockSaves` + `RegisterSummaryFlow::markEntryValueRead` 导致的形参丢失，恢复 `fortune x86_64` 中 `FUN_3eb0(i64, i32)`、`FUN_3470(6 参)`、`FUN_4750` 正确签名，消除全部 3 条 `entry.gap_read`。
  - **范围**：只改 `lib/passes/register/RegisterSummaryRewrite.cpp`（`markEntryValueRead`）、`lib/passes/stack/NativeSpillReloadForward.cpp`（如需核对 caller-saved 转发）、`tests/native_register_core_test.cpp` 与 `tests/native_register_interface_test.cpp`；不 `git push`。
  - **做法**：
    1. 检查 `RegisterSummaryRewrite.cpp` L72–L83 `markEntryValueRead`：`ValueOrigin{Base, Offset==0, Mask}` 已经证明该 SSA 值是在函数入口（`MayBeEntry` 全 1 时）加载的原始入口值；当它被非恢复指令消费时，不应再按消费点当下（可能已被中途写/调用清零的）`cell.MayBeEntry` 过滤，而应直接置位 `cellFor(state, origin->Base).MayUseEntry |= mask`（注意保留 `store` 写回同寄存器走 `restoreRegister` 而不走 `markEntryValueRead` 的既有分支，确保 callee-saved 保存/恢复不被误计）；
    2. 复查 `NativeRegisterDemandAnalysis::addEntryDemanded` 是否还有多余的过严过滤（如 `~MayBeDefined` 补丁在修完本 bug 后是否仍需保留）；
    3. 补充单测：函数序言将 `RDI` 存进栈帧 → 覆盖 `RDI` 或调用其他函数 → 跨块重载栈帧并作为地址/数据使用，断言 `MayUseEntry` 包含 `RDI` 且最终签名包含 `i64 %RDI.arg`、无 `RDI.entry.gap_read`。
  - **验收**：
    - `ninja -C build native_register_interface_test notdec-native-llvm` 与单测全绿；
    - 跑 `fortune x86_64`（新默认路径）+ LLVM 22 verify 退出 0：`FUN_3eb0` 恢复 `(i64, i32) -> i32`，`FUN_3470` 恢复 6 形参，寄存器读降到 **0**（或仅剩必要的地址取用 thunk 读），与旧基线签名逐项一致；
    - 旧路径 `fortune` fixture 回归保持全绿。
  - **汇报**：改动文件、测试退出码、`fortune x86_64` 签名与读写数量对照表。

- [x] **工单 T3（P0 最大指标收益）：复用 `inferExternalCallShapes` + 被观察位驱动的外部返回槽推断，砍掉 `hexx64` 96% 寄存器读**（2026-12-02 已由 `dsh` 分 T3/T3b 实现并通过编排者审计）
  - **实测结果**：
    - `NativeLocalRegisterSSA` 复用已有前向 summary 一次跑出 `inferExternalCallShapes` 并传给 `LocalBoundary` 与 `NativeRegisterInterfaceRewrite`；返回槽改为只认 `Demand` 真正观察到的 `call_out` 并走互斥 `addConservativeUnknownReturnSlots`；同时修补 `SimplifyCFG` 克隆基本块导致重复 `!notdec.callsite` ID 的多候选消歧 bug（按同块/支配关系精确匹配）；
    - `fortune x86_64`（新默认路径）LLVM 22 verify 通过：**`reads=0`**（1 → 0），`perror(i64) -> void`、`open(i64, i64, ...) -> i64`、`putc(i64, i64) -> void`；
    - `hexx64`（正确快照 `001-stack-frame-rewrite-after.bc`）LLVM 22 verify 通过：**寄存器读 `181,145 → 7,448`（-95.9%）**，`external` 读 **`173,936 → 397`（-99.8%）**，IR 体积 `100.8 MB → 74.1 MB`，`@memset`/`@memcpy` 恢复为 `(i64,i64,i64)->i64`，0 个 `{ i64, double }` 声明；
    - 残余定位：剩余 14,314 次写中 **13,981 次（97.7%）** 以及剩余读中的大部分（~3,136 `ZMM0..7` + ~2,000 `RAX.clobber_read`）均来自未类型化间接调用（归入 T4）。
  - **目标**：彻底替换 `NativeRegisterInterfaceRewrite` 里有严重缺陷的简化版 `inferUnknownExternalShapes`，消除 531 个被错推成 14 参 / `{i64, double}` 返回的外部声明，将 `hexx64` 寄存器读从 ~181k 压回与旧路径同量级（数千级）。
  - **范围**：只改 `lib/passes/register/NativeRegisterInterfaceRewrite.cpp`、`lib/passes/register/NativeRegisterDemandAnalysis.h/.cpp`、`lib/passes/register/RegisterExternalShapes.cpp`（只做必要的公开接口复用，不破坏旧路径）及 `tests/native_register_interface_test.cpp`；不 `git push`。
  - **做法**：
    1. **参数推断**：在 Phase 2/3 中从边界 IR 的 `call_in`（配合栈地址分析）构造标准 `NativeRegisterExternalCallsite` 证据，**直接复用 `inferExternalCallShapes`**（完整保留 `LocalDefinition` / `FloatLocal` / `ForwardedEntryLike` / `CallerInput` / `ExplicitCopy` / `ConsumedLocal` / 栈初始化边界 / 跨调用点保守交集等规则）；同时修正 `valueIsLocalDefinition` 中 `add/sub/mul` 常量操作数被误判为入口值的问题；
    2. **返回槽推断**：
       - **绝不覆盖已知原型**（`prototype != nullptr && (prototype->TypedReturn || !prototype->ReturnSlots.empty() || 显式 void 返回)`，如 `perror`/`memset`/`memcpy` 不允许再被强加 `double` 返回）；仅对无返回说明的外部声明按证据补返回槽；
       - 返回证据**必须只看 `NativeRegisterDemandAnalysis` 中实际被观察（`Demand` 非零）的 `call_out`**（或 `CallsiteFacts[call].ExternalReturn` 非零），绝不无条件扫描所有未观察 `call_out`；
       - 严格遵循 `Arch2.md` §6 的**互斥保守规则**：整型返回（仅主输出 `RAX`，排除 `RDX`）与浮点返回（`XMM0` / `ST0`）互斥，绝不给未知外部函数生成 `{ i64, double }` 双返回；
    3. 补充单测覆盖：多调用点外部函数（一点有脏 `RSI..ZMM7`、一点仅设 `RDI`）必须推成 1 参而非 14 参；已知 `void` 原型（如 `perror`）不补 `double` 返回；仅未观察 `call_out` 不产生返回槽。
  - **验收**：
    - 单测全绿；
    - 使用 `/tmp/phase0-base-snap/000-instcombine-after.bc`（按 `DEBUG.md` §2.1.1，从快照起跑避免重 lift！）跑新默认路径 + LLVM 22 verify + `--register-read-audit`：
      - `@qfree` 恢复为 1 参 void、`@memset` / `@memcpy` / `@perror` / `@putc` / `@__gmon_start__` 不再出现 `{ i64, double }` 返回；
      - `hexx64` 寄存器读从 `181,145` 大幅下降（目标 `< 15,000`，并记录 `sinks` 分类明细供下一工单定位）。
  - **汇报**：改动文件、单测结果、`hexx64` 快照前后对比表（含 `--register-read-audit` 全量摘要、耗时、verify 退出码）以及 `fortune x86_64` 检查。

- [x] **工单 T4（P1 消除 3k+ `store @REG`）：间接调用推断 + 取消寄存器接口 thunk + 禁止无意义入口透传写回**（2026-12-02 已由 `dsh` 实现并通过编排者审计）
  - **实测结果**：
    - `NativeLocalRegisterSSA` 复用 `inferIndirectCallInputs`（并通过 `!notdec.indirect_inputs` 交接，空列表显式表示 0 参，不再退回全 14 个 ABI `LocalEvidenceSlots`）；`NativeRegisterInterfaceRewrite` 对间接调用重建 `SignatureShape`（含尾调用继承 caller ABI 返回槽）并类型化重写，同时对地址被取走的函数移除 `buildRegisterThunk` / `!notdec.register.thunk`，改用直接调用点换 callee + `Value::replaceAllUsesWith` 保持与类型化间接调用一致的 ABI 约定；补充 `FactIndexByName` 避免函数对象替换后 `rewriteCallOuts` 找不到内部 callee 的 `MayBeDefined`；对剩余未重写 `call_in` 增加 `valueIsSameRegisterEntryRead` 跳过自读写回；
    - `ctest` 6/6 全绿（含新增 4 个间接调用与地址取用回归测试）；
    - **`fortune x86_64`**（新默认路径）LLVM 22 verify 通过：**`reads=0`、`reg_stores=0`、`partial_writes=0`、`unknowns=0`、`thunks=0`**（IR 280.6 KB）；
    - **`hexx64`**（正确快照 `001-stack-frame-rewrite-after.bc`）LLVM 22 verify 通过（耗时 94.15s）：
      - 寄存器读 **`7,448 → 1,740`**（较初始 `181,145` 下降 **99.04%**）；
      - 寄存器写 **`14,314`（3,414 `store` + 10,900 `partial_write`）→ `118`（16 `store` + 102 `partial_write`，-99.18%）**；
      - `unknowns=0`、`thunks=0`，IR 体积 `74.1 MB → 68.2 MB`；
      - `FUN_e4610` `bb_e4617` 间接尾调用已类型化为 `%7 = tail call i64 %6()` 直接流入返回 PHI，14 条垃圾 `store @REG` 彻底消除（剩余 `ZMM0..7` 来自 `bb_e462b` 调内部 vararg 函数 `@FUN_4e530`，属 `vararg=609` 分类）。
    - **审计附带发现（纳入 T5 一并解决）**：`fortune i386` 上带栈参数的已知原型外部函数（如 `malloc`/`strlen`/`strcmp`）因 T3 中 `buildKnownExternalShape` 跳过栈参且 `inferUnknownExternalShapes` 跳过 `hasKnownPrototype`，变成了 `declare void @malloc()` 产生 118 条 `EAX.clobber_read`（总读 144），将在 T5 接入 i386 栈参数时彻底解决。
  - **目标**：消除 `hexx64` 中未类型化间接调用产生的 3,109 条 `store @REG`（如 `FUN_e4610` 中 14 条 `store (load @REG), @REG`），并清理未使用的 thunk。
  - **范围**：`lib/passes/register/NativeRegisterInterfaceRewrite.cpp`、`lib/passes/register/NativeRegisterDemandAnalysis.cpp`、`tests/native_register_interface_test.cpp`；不 `git push`。
  - **做法**：
    1. 未类型化调用点物化剩余 `call_in` 时：若 `call_in` 的值就是同寄存器的未改动入口值（`entry(@SAME_REG)`），跳过 `store @REG`（不要读入口再原样写回同一寄存器！），避免凭空把 14 个寄存器全部拉进 `entry.gap_read` + `store`；
    2. 对间接调用点复用 `inferIndirectCallInputs` / `refineIndirectCallsiteParamShapes` / `propagateIndirectTailCallReturns` 逻辑，按证据类型化间接调用实参与返回值，减少回退到寄存器读写；
    3. 同步核查 `propagateForwarderReturns`（跳板尾调用返回槽）是否已接入新路径。
  - **验收**：
    - 单测全绿；
    - `hexx64` 快照（`/tmp/phase0-base-snap/000-instcombine-after.bc`）+ LLVM 22 verify 通过：`store @REG` 从 `3,414` 大幅下降，`--register-read-audit` 中 `indirect` 与 `entry.gap_read` 同步下降；`FUN_e4610` 抽查语义正确。
  - **汇报**：改动文件、`hexx64` 读写前后对比表、`FUN_e4610` 改后 IR 片段。

- [x] **工单 T5（P1 i386 栈参数 + 误删传出栈实参修复 + Phase 2 未逃逸帧槽使用闭包）**（2026-12-02 已由 `dsh` 实现并通过编排者审计）
  - **实测结果**：
    - 修复两处静默删除传出栈实参的严重语义 bug：
      1. `NativeSpillReloadForward.cpp` 改为只删除确实发生过跨块前向替换的 `forwardedSaveStores`，同时修复同块前向循环被错嵌在 `if (forwardCrossBlockSaves)` 内的历史 bug（`native_spill_reload_forward_test` 恢复通过）；
      2. 移除 `InterfaceRewriter::run()` 开头在调用点读取栈实参前执行的前置 `eraseDeadNativeFrameSaves`，改为 Phase 2 未逃逸 `notdec_stack.native` 使用闭包传播（仅由被观察 `load` 或调用点传出栈实参槽反向观察 store value）；
    - `FunctionBuilderSignature::entryRangeInput` 对 `IgnoredRegisters`（`ESP`/`RSP`）保留普通整宽 `load @ESP/@RSP` 并切片，三个产物 `notdec.reg.entry(@ESP/@RSP)` 均为 0；
    - `NativeRegisterInterfaceRewrite` 移除已知/未知外部 shape 的 `shapeHasStackSlot` 跳过，接入内部函数栈参数（`appendInternalStackParams` + 调用点连续前缀精化 + 函数体入口 `[ESP+off]` 替换 + 调用点帧槽提取），并在 `finalize()` 接入后置 `runNativeStackFrameCleanup` + 晚期 `runNativeStackCanaryCleanup`；
    - `ctest` 7/7 全绿（`native_spill_reload_forward`、`boundary`、`localssa`、`demand`、`interface`、`fortune_x86_64`、`fortune_i386`）；
    - **`fortune i386`**（新默认路径）LLVM 22 verify 通过：
      - `reads` **`144 → 19`**（与旧路径 `18`/`20` 持平，`entry=19, range_entry=0, post_call=0, placeholders=0, unobserved=0`），`reg_stores` **`9 → 0`**，`partial_writes=0`、`unknowns=0`（IR 280.9 KB → 261.0 KB）；
      - `@malloc(i32)->i32`、`@strlen(i32)->i32`、`@fwrite(i32,i32,i32,i32)->void`、`@exit(i32)->void`、`@FUN_1490(i32 %EBX.arg)`（完整保留 `fwrite` 4 实参与 `exit(1)`）、`@FUN_1d10(i32 %EBX.arg, i32 %"stack+4.arg", i32 %"stack+8.arg")` 全部恢复；
    - **`fortune x86_64`**（新默认路径）LLVM 22 verify 通过：**`reads=0`、`reg_stores=0`、`partial_writes=0`、`unknowns=0`、`thunks=0`**，全部 12 函数签名与 T4 逐字一致；
    - **`hexx64`**（正确快照 `001-stack-frame-rewrite-after.bc`）LLVM 22 verify 通过：
      - 寄存器读 **`1,740 → 1,626`**（较初始 `181,145` 下降 **99.10%**），`unobserved` **`5 → 0`**，`RSP` **`120 → 30`（-75%）**；
      - `reg_stores` `16 → 14`、`partial_writes` `102 → 62`、`unknowns=0`、`thunks=0`。
    - **审计附带发现（纳入 T6 收紧）**：`NativeRegisterDemandAnalysis.cpp` 中 `nativeFrameObjectEscapes` 沿用了未追踪 `ptrtoint`/`add` 派生值的浅层检查，若局部帧通过 `ptrtoint -> add -> call_in` 传给被调函数可能漏判逃逸；将在 T6 改为完整 worklist 逃逸追踪并补单测。
  - **目标**：解决 `fortune i386` 的 15 条 `ESP.entry.gap_read`（栈参数 + `NativeStackFrameCleanup`）与残余 `EBX` 读写，并把 `NativeRegisterDemandAnalysis` 的未逃逸 `notdec_stack.native` 帧槽升级为使用闭包传播（替代事后 `eraseDeadNativeFrameSaves`）。
  - **范围**：`lib/passes/register/NativeLocalRegisterSSA.cpp`、`lib/passes/register/NativeRegisterDemandAnalysis.cpp`、`lib/passes/register/NativeRegisterInterfaceRewrite.cpp`、`tests/`；不 `git push`。
  - **做法**：
    1. 检查 `LocalBoundary` 下 `@ESP` / `@RSP` 为何仍生成 `notdec.reg.entry(@ESP)`，确保栈指针在 `rewriteLoads` 遵守 `IgnoredRegisters`；
    2. 在 `NativeRegisterInterfaceRewrite` 接入栈参数识别与重写（复用 `appendInternalStackParams`、`refineInternalStackParamShapes`）并在收尾调用 `runNativeStackFrameCleanup`；
    3. 在 `NativeRegisterDemandAnalysis` 中区分“逃逸内存 `store`（初始观察值）”与“未逃逸 `notdec_stack.native` 帧槽 `store`（仅当同偏移有被观察 `load` 时才传播被观察位）”。
  - **验收**：
    - `fortune i386` 与 `fortune x86_64`（新默认路径）+ LLVM 22 verify 全通过，寄存器读/写显著下降（目标对齐旧路径 0 残留门槛）；
    - `hexx64` 快照回归 verify 通过且指标不回退。
  - **汇报**：改动文件、`fortune x86_64/i386` 与 `hexx64` 指标对照表。

- [x] **工单 T6（P2 收口）：逃逸漏洞修补 + 术语规范化 + 全量 `ctest` + 新旧路径同条件评测 + `Arch2.md` 更新**（2026-12-02 已由 `dsh` 实现并通过编排者审计）
  - **实测结果**：
    - **逃逸漏洞修补**：`lib/passes/register/NativeRegisterDemandAnalysis.cpp` 将 `nativeFrameObjectEscapes` 改为完整 worklist 逃逸追踪（沿 `bitcast`/`addrspacecast`/GEP/`ptrtoint`/`inttoptr`/`zext`/`trunc`/常量 `add`/`sub`/`or` 走到叶子，仅 `load`/`store` 指针操作数和 `native_frame.keep` 允许，传给 `call_in`/普通调用/返回值等一律判逃逸）；新增 `testPtrToIntDerivedFrameEscape` 红转绿；
    - **术语规范化**：5 个私有 `seed*` 全部改名 `initialize*`（`initializeObservations`/`initializeAddressChain`/`initializeAbiReturnLive`/`initializeCarrierFirst`/`initializeOutgoingStackArguments`），8 个新头文件/源文件与 `Arch2.md` 新增章节 `grep -rn 'seed\|Seed\|需求\|裸读'` 均为 **0 行**；
    - **全量 `ctest`**：**27/28 通过**，唯一失败为既有 `#12 notdec.register_elimination.core`（与本轮无关）；
    - **`Arch2.md`**：末尾新增第 11 节《三阶段寄存器消除架构（local SSA → 被观察位分析 → 接口重建）》；
    - **6 组同条件新旧路径横向评测**（全部通过 LLVM 22 `llvm-as` + `opt -passes=verify`，`hexx64` 同起自快照 `/tmp/phase0-base-snap/001-stack-frame-rewrite-after.bc`，`thunks` 均为 0）：

      | 输入 | 路径 | 墙钟 s | reads（entry/range/post/place） | unobserved | reg_stores | partial_writes | unknowns | IR | defs | params | verify |
      |---|---|---:|---|---:|---:|---:|---:|---:|---:|---:|---|
      | fortune x86_64 | 旧 `register-elimination` | 0.63 | 0 (0/0/0/0) | 0 | 0 | 0 | 0 | 291.8 KiB | 13 | 19 | OK |
      | fortune x86_64 | 新默认三阶段 | **0.53** | **0 (0/0/0/0)** | 0 | **0** | **0** | **0** | **280.2 KiB** | 13 | **18** | OK |
      | fortune i386 | 旧 `register-elimination` | 0.65 | 20 (17/0/0/3) | 0 | 0 | 0 | 0 | 264.8 KiB | 34 | 46 | OK |
      | fortune i386 | 新默认三阶段 | **0.60** | **20 (20/0/0/0)** | 0 | **0** | **0** | **0** | **264.6 KiB** | 34 | **38** | OK |
      | hexx64 | 旧 `register-elimination` | 179.91 | 601 (343/179/61/18) | 0 | 6 | 0 | 19 | 73.74 MiB | 6187 | 13747 | OK |
      | hexx64 | 新默认三阶段 | **99.60** | **1567 (1044/523/0/0)** | **0** | 14 | 57 | **0** | **69.85 MiB** | 6187 | **13435** | OK |

    - **总体演进汇总（T1–T6）**：
      - `fortune x86_64`：7 读 / 1 写 → **0 读 / 0 写 / 0 unknown / 0 thunk**，速度比旧路径快 **15.9%**，IR 更小、形参更精炼；
      - `fortune i386`：144 读 / 9 写（且原静默丢失 `fwrite`/`exit` 栈参）→ **20 读（0 placeholder）/ 0 写 / 0 unknown**，速度比旧路径快 **7.7%**，完整恢复 cdecl 外部/内部栈参数；
      - `hexx64`：181,145 读 / 14,314 写（100.8 MB）→ **1,567 读（-99.14%，`post_call=0`/`placeholders=0`/`unobserved=0`）/ 71 写（-99.50%）/ 0 unknown / 0 thunk（69.85 MiB）**，耗时 **99.60s** 比旧路径（179.91s）快 **44.6%**，形参比旧路径少 312 个。
    - **Phase 4 结论**：已具备进入 Phase 4 的全部正确性与性能条件；建议在物理删除旧 `register-elimination` 窄化代码之前，优先收窄 `hexx64` 残余读中占比最大的 ZMM 整宽 gap read（472 条，仅取低 64 位，主要来自内部 vararg 调用）与 57 条 `partial_write`，使新路径在寄存器读绝对值上也全面追平甚至优于旧路径后再删旧码。
  - **目标**：按 `Terms.md` 清理新代码里的旧术语（`Demand`/`seed`/中文“需求”），跑全量 `ctest`、对比新旧路径 `fortune` 双架构与 `hexx64` 指标及耗时，若新路径全面追平或优于旧路径，更新 fixture 与 `Arch2.md`。
  - **范围**：新引入的 `lib/passes/register/Native*`、`include/notdec-bin2llvm/passes/register/Native*`、`Arch2.md`、测试文件；不 `git push`。
  - **做法**：
    1. 在 `fortune x86_64/i386` 和 `hexx64` 上用相同快照对比“新路径（不开 vs 开 `interface-pruning`）”与“旧 `register-elimination` 路径”的全维度指标（寄存器读、`notdec.unknown`、形参/返回槽数、IR 体积、耗时）；
    2. 按 `Terms.md` 统一命名（`seed` → `initialize...`，中文“需求” → “被观察位 / 活跃性”）；
    3. 跑 `ctest` 确认全绿（并单独记录 `testMixedCallBoundaryAttributesUnknownToCallee` 状态）。
  - **验收**：全量对照表落入本 plan 文档；所有验证通过 LLVM 22 verify。
  - **汇报**：完整新旧路径指标对比表、遗留项清单与是否具备进入 Phase 4 删除旧窄化代码的结论。


---

## 八、Phase 4 前置收口：`hexx64` 1,567 读 / 71 写深度根因审计与 `dsh` 工单规划（2026-12-02）

> 本节基于 `HEAD`（`9528370`）下 `/tmp/t6-hexx-new.ll`（1,567 读 / 14 `reg_stores` / 57 `partial_writes` / 0 `unknown`）与 `/tmp/t6-hexx-old.ll`（601 读 / 6 `reg_stores` / 0 `partial_writes` / 19 `unknown`）的 `--register-read-audit` 全量对照、单函数 IR 语义抽查与源码审计，定位全部根因并拆解为独立单目标工单 **T7–T11**，逐单交由 `dsh` 执行并由编排者二次审计。

### 8.1 `--register-read-audit` 对比与 6 大根因定位

新旧路径对照（`hexx64`，同起自 `/tmp/phase0-base-snap/001-stack-frame-rewrite-after.bc`）：

- **新三阶段**：`reads=1567 (entry=1044, range_entry=523, post_call=0, placeholders=0, unobserved=0)`，`reg_stores=14`，`partial_writes=57`，`unknowns=0`
  - `sinks`: `vararg=606` (旧 37), `control=519` (旧 65), `abi_return=157` (旧 97), `address=123` (旧 129), `external=108` (旧 13), `store=89` (旧 308), `indirect=41` (旧 19), `intrinsic=29` (旧 13)
  - `units`: `ZMM0..7` 各 59 (**472** vs 旧 **0**), `RDX=367` (旧 37), `RAX=195` (旧 91), `RCX=155` (旧 24), `R8=69` (旧 17), `R9=61` (旧 5), `RDI=61` (旧 9), `RSI=38` (旧 26), `FS_OFFSET=79`, `RSP=30`；而 callee-saved 寄存器新路径已大幅优于旧路径（`RBX 12 vs 85`、`RBP 5 vs 76`、`R12..15 19 vs 124`）。

逐例溯源与源码审计确认的全部根因如下：

1. **【P0 严重静默语义 BUG】`NativeSpillReloadForward.cpp` 浅层逃逸检查放过 `ptrtoint`，且 `forwardCrossBlockSaves` 无条件跨调用前向转发常量写**：
   - **铁证**：`FUN_2a3840` 中 `store i64 0, ptr %notdec_stack.native` → `call @get_func_ranges(%notdec_stack.native.int210, ...)`（往帧槽写出结构体）→ `load i64, ptr %notdec_stack.native` 传给 `qfree` 并计算返回值；新路径将其错误折叠为 `call @qfree(i64 0)`，吞掉后续整个分支逻辑并把 `FUN_2a3840` 变成 `void`，导致调用者 `FUN_2a3910` 出现 `%RAX.clobber_read`。`FUN_4adb0` 中 `call @tag_remove(%notdec_stack.native.int88, ...)` 后的读也被同样折叠成 `qfree(0)` 并吞掉 `select`！
   - **源码根因**：`lib/passes/stack/NativeSpillReloadForward.cpp` L55–L105 `frameObjectEscapes()` 见到 `PtrToIntInst` 直接 `continue`（未沿 worklist 追踪 `ptrtoint -> store @RDI` 逃逸），且 L248–L327 `forwardCrossBlockSaves` 未限定只转发 `isRegisterValue` 保存、也未按字节区间 `[offset, offset+size)` 检查重叠写。

2. **【P0 语义 + 437 条读大头】位级 `EntryDemanded`/`LiveOut` 与 `RegisterSignatureSlots` 接口槽映射错配**：
   - **铁证 A（437 条高 32 位 `arg.gap_read`，`FUN_ea2b0`=290、`FUN_e9dc0`=83、`FUN_168250`=19）**：`FUN_e9dc0` 在 `!notdec.register.summary` 中 `MayUseEntryMask[RCX] = 0xFFFFFFFF`（仅 32 位），体内执行 `and i32 %0, 1` 与 `and i32 %0, 8`，Phase 2 算出稀疏位掩码（如 `0x09`，bit 1–2 为 0）；`RegisterSignatureSlots.cpp` L140–L177 `integerSlotForSingleLiveRange` 遇空洞返回 `std::nullopt`，L605 回退到**整寄存器 64 位 `i64 %RCX.arg`**（超过 `MayUseEntryMask = 0xFFFFFFFF`），而 Phase 1 只发了 `[0:32)` 的 `call_in`，导致全部 437 个调用点的高 32 位退化为 `partial_read.i64.i32(@RDX/@RCX, 32)`（语义上把清零的高 32 位读成了垃圾寄存器高位！）。
   - **铁证 B（数十个函数形参被错杀，`FUN_17d300`/`FUN_2d4d40`/`FUN_de660`/`FUN_f3790`/`FUN_2d36f0` 错变 0 参）**：函数做高位 flag 掩码测试（如 `flags & 0x600` / `flags & 0xF0` / `flags & 0xC000`），原始 `MayUseEntryMask` 从 bit 0 起（`0xFFFFFFFF`），但 Phase 2 位级 `EntryDemanded` 的 `countr_zero() != 0`，被 `RegisterSignatureSlots.cpp` L578 误判为中段假读并直接丢弃形参！
   - **铁证 C（非自然奇宽形参）**：`FUN_9b440` 生成 `i63 %RSI.arg` + `partial_read.i64.i1(@RSI, 63)`。
   - **统一修法**：区分“原始结构效应 `rawMayUseEntryMask` 是否含 bit 0”（仅当原始 `MayUseEntryMask` 不含 bit 0 才判中段假读），对从 bit 0 起（或 `rawMayUseEntryMask` 含 bit 0）的标量整数参数/返回槽，按有效最高位 `activeBits()` 向上包络至自然 ABI 宽度 `{8, 16, 32, 64}`（`<= registerBits`；保持 `sound=true` 中段槽行为不变）。

3. **【P0/P1 最大读数源头：`vararg=606` vs 旧 `37`，含 `ZMM0..7` 472 条】内部 vararg 调用点未接入 `InternalVarArg` 窄化证据与 `SseVarArgCount`**：
   - **铁证**：`FUN_e4610` 调 `FUN_4e530`、`FUN_2f5d00` 调 `FUN_2ad560` 等 59 处调用点，旧路径经 `FunctionBuilderSignature.cpp::appendNarrowedInternalVarArgSlots`（复用 `localDefinitionPrefix` + `AL` 的 `SseVarArgCount`）仅传实际准备的实参（0 条 `ZMM`）；新路径 `FunctionBuilderSsa.cpp` L1221–L1251 让所有 `isNativeVarArgFunction(*callee)` 落进 `else`，盲发全部 14 个 ABI `LocalEvidenceSlots`（含未触碰的 `ZMM0..7` 和 `R8`/`R9`），且 `NativeRegisterInterfaceRewrite.cpp` L1882 `appendVarArgTails` 对内部 vararg 不做本地定义过滤，在 59 处调用点各塞入 8 个 `load i512 @ZMM0..7`（472 条）+ ~134 条 GPR 读。

4. **【P0 全部 71 条写残留 + `external=108` vs 旧 `13`】`NativeLocalRegisterSSA` 中 `preSummary` 跑在外部/间接推断之前，透传入口参数的函数 `MayUseEntry=0`**：
   - **铁证 A（100% 全部 14 `reg_stores` + 57 `partial_writes` 来自 `@FUN_4acf0`）**：`FUN_4acf0` 直接将入口 `RDI`/`RSI` 透传给未知外部 `@qvfprintf`；因 `preSummary` 跑在 `inferExternalCallShapes` 之前（`NativeLocalRegisterSSA.cpp` L259 vs L269），`preSummary` 不知 `qvfprintf(i64,i64,i64)`，记 `FUN_4acf0` 的 `MayUseEntry[RDI/RSI] = 0`，Phase 2 `addEntryDemanded` 将其过滤掉，导致 `FUN_4acf0` 签名退化为 `void (...)`，全部 5 个调用者（`FUN_4adb0`/`FUN_166c00`/`FUN_16e4d0`/`FUN_2abeb0`/`FUN_2e4fa0`）全部把 `call_in` 落成寄存器写！
   - **铁证 B（`external=108`）**：`FUN_798c0`/`FUN_a01d0`/`FUN_c7bf0` 等数十个 C++ deleting destructor thunk 透传 `RDI` 给未知外部 `@_ZdlPvm(i64, i64)`，因同样原因全部丢失 `%RDI.arg` 变成 0 参函数 + `load @RDI`。
   - **修法**：在 `NativeLocalRegisterSSA.cpp` 完成 `inferExternalCallShapes` + `inferIndirectCallInputs` 更新 `externalShapes`/`externalCallsiteShapes` 后，用纯自底向上只读配置（`RunTopDownLiveness=false, CollectExternalCallsiteEvidence=false, NarrowPartialAccesses=false`，并将推断出的外部/间接输入传入）刷新 `facts` 与 `!notdec.register.summary`，保证内部 callee 和其直接调用点双侧闭合。

5. **【P1 137 条 `RAX.arg.gap_read`】`ReturnEntryMask` 在 `rawMayUseEntry == 0` 时单边造 `%RAX.arg`，调用点缺 `call_in(@RAX)` 违反边界闭合准则**：
   - **铁证**：`FUN_64890`（65 处调用点）、`FUN_64800`（21 处）、`FUN_94710`（16 处）等 47 个函数体内从未作为输入读过 `RAX`（`rawMayUseEntry[RAX] == 0`），仅因某条分支未写 `RAX` 且被无 caller 根函数尾调用而获得 `ReturnEntryMask[RAX]`；Phase 2 将其写入 `EntryDemanded` 并在 `synthesizeDemandFacts` 中置 `MayUseEntry = true` 绕过了旧路径 `RegisterSignatureSlots.cpp` L515 的门控，而 Phase 1 未给调用点发 `call_in(@RAX)`，导致单边扩形参将 1 条函数内读放大成 **137 条调用点 `%RAX.arg.gap_read`**！
   - **修法**：遵循 `AGENTS.md` 硬性准则（边界两侧闭合，禁止单边扩形参）并对齐旧路径 `RegisterSignatureSlots.cpp` L515：在 `NativeRegisterDemandAnalysis::addLiveOut` / `addEntryDemanded` 中，仅当该寄存器在原始 `MayUseEntryMask` 中非零（或所有调用点均已建 `call_in` 通道）时，才通过 `ReturnEntryMask` 扩展入口形参；未建调用点通道的纯 `ReturnEntry` 寄存器不凭空制造假 `%RAX.arg` 形参。

---

### 8.2 委派 `dsh` 执行的分解工单清单（T7–T11）

- [x] **工单 T7（P0 语义修复）：`NativeSpillReloadForward` 完整 worklist 逃逸追踪 + `forwardCrossBlockSaves` 加固**（2026-12-02 已由 `dsh` 实现、编排者审计并提交 `56b0e94`）
  - **实测结果**：
    - `lib/passes/stack/NativeSpillReloadForward.cpp` 升级为完整 worklist `frameEscapes()`（与 `NativeRegisterDemandAnalysis` 同步），同时加固 `forwardCrossBlockSaves`（仅允许 `isRegisterValue` 保存、按字节区间 `[Begin, End)` 检查重叠 store 与重叠 load）；`tests/native_spill_reload_forward_test.cpp` 新增 4 项回归用例并全绿；
    - `fortune x86_64`（新默认路径）LLVM 22 verify 通过：`reads=0`、`reg_stores=0`（0.57s）；
    - `hexx64`（正确快照 `001-stack-frame-rewrite-after.bc`）LLVM 22 verify 通过（97.23s）：**寄存器读 `1,567 → 1,203`（-364，-23.2%）**、`range_entry` **`523 → 144`（-379）**、`RDX` `367 → 71`、`RCX` `155 → 68`、`control` `519 → 143`；`FUN_ea2b0`/`FUN_e9dc0`/`FUN_9b440` 签名同步恢复；`FUN_4adb0` 与 `FUN_2a3840` 的 `qfree` 实参恢复为从栈帧读取的真实值（不再是 `qfree(0)`）；
    - **审计附带定位到新 P0 语义 BUG（纳入 T8 一并修复）**：`FUN_2a3840` 仍退化为 `void`（导致 `FUN_2a3910` `bb_2a3a88` 出现 `RAX.clobber_read`）的真实根因是 **`NativeRegisterDemandAnalysis.cpp` L1404–L1409 对 `Add`/`Sub`/`Mul` 漏了低位进位传播**——`(%ret + 4095) & -4096` 把 `bits = 0xFFFFFFFFFFFFF000` 直接透传过 `add`，未置位低 12 位进位位，导致 `FUN_2a3840` 的 `LiveOut[RAX]` 满足 `countr_zero() == 12 != 0` 并被 `RegisterSignatureSlots.cpp` L664 丢弃整个返回值！

- [x] **工单 T8（P0 语义 + 读数大头）：修复 `Add/Sub/Mul` 进位被观察位传播 + 自然宽度包络与真实中段读区分**（2026-12-02 已由 `dsh` 实现、编排者审计并提交 `2776713`）
  - **实测结果**：
    - `NativeRegisterDemandAnalysis.cpp` 修复 `Add`/`Sub`/`Mul` 进位被观察位传播（`getLowBitsSet(width, bits.getActiveBits())`），并在 `SummaryRegisterFact` 保留原始 `RawMayUseEntryMask`；`RegisterSignatureSlots.cpp` 实现从 bit 0 起标量整数槽的 `naturalAbiEnvelope`（`{8, 16, 32, 64}`），并用原始结构效应区分真实中段假读与 `and` 高位掩码测试；新增 5 项单测全绿（含负向验证）；
    - `fortune x86_64`：`reads=0`、`reg_stores=0`（0.57s，LLVM 22 verify 通过）；
    - `hexx64`（正确快照 `001-stack-frame-rewrite-after.bc`）LLVM 22 verify 通过（98.79s）：**寄存器读 `1,203 → 1,116`（较 T6 `1,567` 已降 -451）**、`range_entry` **`144 → 83`**（低于旧路径 179）、`control` **`143 → 60`**（低于旧路径 65）、`RDX` `71 → 50`、`RCX` `68 → 49`；
    - 抽查 IR：`FUN_2a3840` 完整恢复 `i64` 返回值与 `qfree(%unique_df00_845)`，`FUN_2a3910` `bb_2a3a88` 消除 `%RAX.clobber_read` 直接使用 `%25 = call i64 @FUN_2a3840(...)`；`FUN_168250` 恢复 `i8 %RDX.arg`；`FUN_17d300(i8)`/`FUN_2d4d40(i8)`/`FUN_de660(i16)`/`FUN_f3790(i16)` 全部恢复 `RDI` 形参。

- [x] **工单 T9（P0/P1 最大读数源头）：内部 vararg 调用点接入 `InternalVarArg` 窄化证据与 `SseVarArgCount`**（2026-12-02 已由 `dsh` 实现、编排者审计并提交 `aa79b02`）
  - **实测结果**：
    - `NativeLocalRegisterSSA.cpp` 在 `FunctionBuilder` 改 IR 前预计算全部 `InternalVarArg` 调用点的 `SseVarArgCount`（`AL`）；`FunctionBuilderSsa.cpp` 拆分内部 vararg 的固定前缀实参通道（免 clobber 过滤）与 `...` 尾参通道（整数走 `localDefinitionPrefix`、浮点按 `SseVarArgCount` 取真实位宽槽，`AL=0` 时 0 个 ZMM）；`NativeRegisterDemandAnalysis.cpp` 将内部 vararg `...` 尾槽 `call_in` 纳入初始观察值；`NativeRegisterInterfaceRewrite.cpp` 将 `appendVarArgTails` 改为按寄存器分组拼装单实参（修复分段 GPR 被拆成双 i64 变参的 bug）；新增 2 项回归单测全绿；
    - `fortune x86_64`：`reads=0`（0.56s）；`fortune i386`：`reads=19`（0.61s），均通过 LLVM 22 verify；
    - **`hexx64`（正确快照 `001-stack-frame-rewrite-after.bc`）LLVM 22 verify 通过（95.36s）**：
      - **寄存器读 `1,116 → 474`（-642，全面低于旧路径 601！）**、`range_entry` **`83 → 45`**（旧路径 179）、**`vararg` 读 `597 → 0`**（旧路径 37）、**`ZMM0..7` `472 → 0`**、`R9` `54 → 3`、`R8` `60 → 16`、`RCX` `49 → 20`；
      - `FUN_e4610` → `call i64 (i64, i64, ...) @FUN_4e530(i64 %RSI.arg, i64 3456860, i64 %RDX.vararg.wide)`、`FUN_2f5d00` → `call i64 (i64, i32, ...) @FUN_2ad560(i64 %unique_df00_8, i32 106, i64 %RDX.arg, i64 %RCX.vararg.wide)`，无任何垃圾 ZMM/R8/R9 实参。

- [x] **工单 T10（双 worktree 零冲突并行 + 轻量验收）：外部/间接推断后刷新 bottom-up `MayUseEntry`（T10a，`45e3a38`）+ 禁止 `ReturnEntryMask` 单边扩 `%RAX.arg`（T10b，`211bbac`）**（2026-12-02 双路并行实现、审计并 rebase 线性合流）
  - **实测结果（合流后 `211bbac` 里程碑验证）**：
    - `T10a`（主 worktree，12 分钟）：`NativeLocalRegisterSSA.cpp` 在外部/间接推断完成后轻量刷新一遍纯自底向上只读 `runNativeRegisterSummary`（同时覆盖外部与间接 `ExternalCallsiteShapes`），新增 2 项单测全绿；
    - `T10b`（副 worktree，18 分钟，零冲突 rebase 合流）：`NativeRegisterDemandAnalysis.cpp` 新增 `closedReturnEntryBits()`，在 `RawMayUseEntryMask == 0` 或任一内部调用点缺少 `call_in` 覆盖时禁止单边扩形参，去掉 `addEntryDemanded` 绕过闸门的 `live & canBeEntry` 兜底，并将 `synthesizeDemandFacts` 的 `ReturnEntryMask` 收口为 `entry & mayEntry & defined`；新增 2 项单测全绿；
    - **`fortune x86_64`**（新默认三阶段，0.58s，LLVM 22 verify 通过）：`reads=0, reg_stores=0, partial_writes=0, unknowns=0`；
    - **`fortune i386`**（新默认三阶段，0.63s，LLVM 22 verify 通过）：`reads=19 (entry=19, range_entry=0, post_call=0, placeholders=0, unobserved=0), reg_stores=0, partial_writes=0, unknowns=0`；
    - **`hexx64`**（同快照 `/tmp/phase0-base-snap/001-stack-frame-rewrite-after.bc`，LLVM 22 verify 通过，同时缓存最新阶段快照于 `/tmp/t10-hexx-snap/`）：
      - **寄存器读：`474 → 306`（较 T6 `1,567` 降 80.5%，较旧单体路径 `601` 直接砍半 -49.1%！）**，`entry=266, range_entry=40, post_call=0, placeholders=0, unobserved=0`；
      - **`reg_stores`: `14 → 0`**、**`partial_writes`: `57 → 0`**、**`notdec.unknown`: `0`**（旧路径 19）、**`vararg`: `0`**（旧路径 37）、**`ZMM0..7`: `0`**；
      - `sinks`：`abi_return=59` (旧 97)、`control=60` (旧 65)、`external=7` (旧 13)、`indirect=19` (旧 19)、`store=120` (旧 308)、`address=127` (旧 129)；扣除 73 条 `FS_OFFSET` 与 30 条 `RSP` 后仅剩 203 条读；
      - 关键函数签名全部恢复正常：`FUN_4acf0(i64 %RDI.arg, i64 %RSI.arg, ...)`、`FUN_4adb0(i64, i64)`、`FUN_798c0(i64)`、`FUN_64800(i64 %RSI.arg)`、`FUN_64890(i64 %RSI.arg)`、`FUN_94710(i64 %RSI.arg)`。
    - **里程碑结论**：新默认三阶段架构已在正确性、寄存器读、寄存器写、unknown、耗时与 `fortune` 双架构全维度超越旧单体路径，正式启动 **Phase 4 清理（T11a + T11b 双 worktree 并行）**。

- [x] **工单 T11（Phase 4 正式清理，双 worktree 零冲突并行）**（2026-12-02 已由 `dsh` 双路并行完成、编排者审计并 rebase 线性合流 `06f84ad` → `9e66843`）
  - **实测结果**：
    - `T11a`（主 worktree，12 分钟，`06f84ad`）：物理删除 `applyPartialWidthNarrowing`、`WidthPlans`、`PartialWidthPlan`、`UseDemandedBitsLayer`、`NarrowPartialAccesses` / `NarrowPartialWriteValues` / `NarrowDeclaredWriteWidth` 选项、双遍 `runBottomUp`/`runTopDownLiveness` 及旧窄化单测，13 个文件净删 **1,008 行**（`+39/-1047`），全仓 grep 0 命中；
    - `T11b`（副 worktree，8 分钟，`9e66843`）：`tests/fixtures/native/fortune-{x86_64,i386}.pipeline.json` 切换到新默认三阶段路径，`Arch2.md` §9/§10.1 移除旧单体架构对照并更新为当前三阶段实测基线（`Terms.md` 检查 0 违规）；
    - **合流终态验收**：
      - `ctest` 核心回归 **9/9 全绿**（`realworld_fortune_x86_64` 0.67s、`realworld_fortune_i386` 0.74s、`native_pipeline_config`、`native_spill_reload_forward`、`native_register_summary.fixpoint`、`audit`、`boundary`、`localssa`、`residue_audit`）；
      - `hexx64` 纯净增量快照（`/tmp/phase0-base-snap/001-stack-frame-rewrite-after.bc` + `--start-stage local-register-ssa`）：墙钟 **113.15s**，LLVM 22 `llvm-as` + `opt -passes=verify` 通过，**`reads=306` (`entry=266, range_entry=40, post_call=0, placeholders=0, unobserved=0`)、`reg_stores=0`、`partial_writes=0`、`unknowns=0`、`vararg=0`、`ZMM=0`**，与 T10 逐项一致。
    - **遗留小项记录**：`local-register-ssa` / `register-interface-rewrite` 的 `external_prototypes` 相对路径当前按 CWD 解析而非 config 文件目录（不影响默认内置原型表与测试退出码，后续可一并对齐）；`RegisterSummarySupport.cpp` 中已无调用点的 `computeDemandedBits()` 以及 Bench2（`memcached`/`vsftpd`/`libuv`）扩大回归留作下一轮跟进。
