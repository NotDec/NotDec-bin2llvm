# Summary 静态分析的思路

## 两遍自底向上分析

两遍分析，第一遍只做自底向上，第二遍再做自底向上和自顶向下的完整版。第一遍结束后根据分析结果给出未知外部函数的初始签名。首先在 CallGraph SCC 上自底向上分析，收集每个寄存器按位的三类事实（与调用者无关）：

1. **MayUseEntry**：针对参数寄存器，分析寄存器是否在被写入前读过，即来自函数开头之前就准备好的上下文（参数候选）。入口值被读过说明很可能存在参数；反之即使原本有参数，函数内完全不用，也等价于无此参数。
   - 特殊情况：参数在原位置直接透传给其他函数，中间没有任何显式读写。
2. **MayBeDefined**：针对性识别出当前函数透传，不会改动的寄存器（识别出可能被改动的，剩下的就是一定不会动的）。表示出口处可能已被本函数（或内部调用）改写过。对调用者而言，被改写过的位不能再假定保留原值（callee-saved 寄存器通过保存槽识别单独处理）。
3. **MayBeEntry**：出口处可能仍是入口值。若为 false，说明该位在调用后一定不再是原值。识别出那些为false的，一定被改写的值。

外部导入函数严格按**调用约定（ABI）**建模被改动与被保留的寄存器：

- **内部函数（有函数体）**：参数和返回值都按"使用线索"判定。参数来自自底向上 `MayUseEntry`；返回值需汇总所有 caller，看调用点之后用到了哪些被该函数改写过的位。
- **外部导入函数**：返回值同样可按调用点后续使用推断；参数则没有函数体，需按调用点的"定义线索"推断（见下节）。

第一遍自底向上分析时，未知外部函数按 clobber 处理（不假设其输入），这会漏掉"入口值直接透传给外部函数"的场景（例如 `int f(int x) { g(x); }` 中 `g` 的参数尚未确定时，`f` 无法推出对 `x` 的读取）。因此流程拆成两遍：第一遍收集调用点证据并推断外部函数参数与 vararg 尾参，第二遍带入最终外部签名重跑完整分析。内部调用在第一遍就能直接代入 callee 的 `MayUseEntry`，因此不受影响。

## 未知外部参数与 vararg 处理

对每个"未知外部 / 已知 vararg 外部"调用点，基于第一遍稳定后的正向数据流状态，对每个候选寄存器/栈槽按来源分类：

- **Entry**：入口值透传（不算参数证据）
- **Local**：本函数显式写过（参数证据）
- **FloatLocal**：`Local` 中最后一次写为浮点指令的子集（区分 `movsd` 真浮点参数与 `movq` 等整数打包，避免误判假浮点参数）
- **CallClobber**：前一次调用弄脏的（不算）
- **Mixed**：多条路径合并后来源不唯一

## 活跃性传播（双向不动点）

汇总所有 caller 对 callee 的使用活跃性，反推每个函数的返回值和调用点活跃位：

- **根函数（顶层导出 / 无内部 caller）**：按 ABI 主输出寄存器（如 `RAX`）注入初始 `LiveOut`。
- **LiveOut（返回值判定的关键）**：函数退出时调用者还会使用的寄存器位。多个 caller 的活跃性取并集（部分调用点可能忽略返回值）。`shapeForInternalFunction` 要求 `MayBeDefined && LiveOut`，返回槽按 `LiveOutMask & MayBeDefinedMask` 收窄。
- **函数内计算**：采用"寄存器级按位反向活跃性 + SSA 值级被观察位"两层不动点，把寄存器写的实际观察位反馈给值层，收窄宽读带来的虚假被观察位。
- **跨函数传播**：活跃性在调用边界上是双向的（caller → callee 传 `LiveOut`；callee → caller 传入口与返回透传活跃性），因此以单调 worklist 不动点迭代至收敛。
- **LiveIn**：函数入口处活跃（live-in）的寄存器位。因可能包含部分写（读改写）的保留位，内部函数形参实际以 `MayUseEntryMask`（以及返回槽透传位 `ReturnEntryMask`）为准，不直接使用 `LiveIn`。

---

# 寄存器消除的架构演进（bin2llvm）

## 0. 背景与术语

反编译流程：机器码 → Ghidra Sleigh p-code → LLVM IR → `.ll` / `.bc`。

最早期，寄存器被直接表示为 **LLVM 全局变量**（`@RAX`、`@RSP` 等），指令读写寄存器即对全局变量的 `load`/`store`。这种表示有两个明显缺陷：

- 函数间通过全局内存隐式通信，看不出参数和返回值；
- IR 充满全局 `load`/`store`，阻碍后续优化与分析。

**寄存器消除**的目标是把寄存器读写还原为普通 SSA 值、函数参数和返回值，让 IR 恢复正常程序形态。

术语：

- **寄存器**：CPU 内部高速存储（`RAX`、`RSP`、`XMM0`、`ST0` 等）。
- **SSA / PHI**：每个变量只赋值一次的表示形式；多分支汇合处用 `PHI` 合并不同路径的值。
- **调用约定（ABI）**：规定参数/返回值寄存器、caller-saved（调用可能改写）与 callee-saved（被调用方必须保存/恢复）的规则。
- **clobber**：一次调用改写（弄脏）了某个寄存器。
- **部分读写**：只读写寄存器的一部分位段（如写 `EAX`、读 `AL` 或写 `XMM` 低 lane）。
- **栈指针 / 帧指针**：`RSP` 指向当前栈顶，`RBP` 常用于定位栈帧局部变量。
- **intrinsic**：编译器/分析器特殊识别的内建函数调用。
- **标志寄存器 / x87**：标志位记录运算状态（`ZF`/`CF`/`DF` 等）；x87 是由 `ST0`..`ST7` 组成的旧式浮点寄存器栈。

## 1. 第 0 代：起点——寄存器全是全局变量

```text
机器码 -> Sleigh p-code -> PcodeToLLVM
    寄存器 = 全局变量（@RAX、@RSP、@XMM0 ...）
    读写寄存器 = load / store 全局变量
```

提升层（`RegisterStorage`）将重叠寄存器（`RAX`/`EAX`/`AX`/`AL`）合并到同一个全局变量，用位切片处理子寄存器读写，解决了"如何表示到 LLVM IR"。

**问题**：函数边界隐藏在全局内存操作里，没有参数和返回值，后续分析无从下手。

## 2. 第 1 代：`NativeRegisterSSA`（整寄存器按需 SSA）

引入按需 SSA 构建（参考 *Simple and Efficient SSA Construction*），初步将全局寄存器的 `load`/`store` 转为显式 SSA 值与 `PHI`：

```text
机器码 -> p-code -> PcodeToLLVM
  -> NativeRegisterSSA
      读寄存器：沿 CFG 向前查找最近定义（找不到则视为入口候选值）
      多前驱汇合：插入 PHI
```

**暴露的问题**：

1. 仅支持整寄存器粒度，部分读写（`EAX`、`XMM` lane 等）无法进入 SSA；
2. 函数调用对寄存器的影响缺乏数据流建模；
3. `RSP`/`RBP` 与 callee-saved 保存恢复不能当作普通数据寄存器消除；
4. SSA 本身无法推断哪些寄存器是真实参数或返回值。

## 3. 第 2 代：`NativeRegisterSummary`（静态分析确定函数边界）

将顺序反过来：**先做模块级静态分析算出函数边界，再建 SSA**（静态分析细节见文首）：

```text
机器码 -> p-code -> PcodeToLLVM
  -> 前置栈帧/变参/canary 处理
  -> NativeRegisterSummary
      自底向上 SCC 不动点（MayUseEntry / MayBeEntry / MayBeDefined）
      跨函数活跃性传播（LiveOut）
  -> NativeRegisterElimination
```

**配套前置处理（栈帧与 callee-saved）**：

- `RSP` 承载栈分配、返回地址与栈参数，`RBP` 既可能是帧指针也可能是普通 callee-saved 寄存器，不能一刀切按普通寄存器消除。前置 pass `NativeStackFrameRewrite` 将可证明为本地栈帧的 `RSP` 访问转为 LLVM `alloca`（`RBP` 仅在证明来自 `RSP` 时替换）；`NativeStackCanaryCleanup` 清理 `__stack_chk_fail` 栈保护检查；`NativeVarArgRewrite` 将变参序言的寄存器保存区改写为 `llvm.va_start`。
- `NativeRegisterSummary` 在数据流中跟踪"入口 `RSP` + 常量偏移"的固定栈槽，识别 callee-saved 的 `push`/`pop` 保存恢复及栈对齐槽，防止机械保存动作被误判为读取入口参数。

**暴露的问题**：SSA 构建与函数签名重写强耦合，拆成独立 pass 会导致状态失配并重新暴露大量死 `store`。

## 4. 第 3 代：签名重写并入 `NativeRegisterElimination`

去掉独立的签名重写 pass，将 SSA 构建、签名重写、返回绑定与死代码清理统一编排在 `NativeRegisterElimination` 内，并确立**返回信息唯一由签名决定**的原则：

```text
NativeRegisterSummary
  -> NativeRegisterElimination
      1. 逐函数构建 SSA：调用点统一生成"调用后状态"占位，并收集
         "调用后 ABI 输出寄存器被实际读取"的证据（不在此阶段硬区分 return/clobber）
      2. 确定函数与调用点签名（shape.Returns 唯一决定返回槽）
      3. 重写函数类型、call 实参/返回值（ret 此时先建占位）
      4. post-rewrite cleanup 循环：
           首轮按最终值链收集返回绑定并填入 ret
           多轮 InstCombine + 删死 store，末尾再清残余栈帧/canary
```

关键设计：

- **解耦占位与返回判定**：构建 SSA 时不再提前猜测某个调用后寄存器是返回值还是 clobber，消除鸡生蛋问题；是否为返回槽唯一由签名 `shape.Returns` 决定（内部函数来自静态分析，已知外部函数来自原型，未知外部函数按保守规则推断）。
- **混合 clobber 路径不静默截断**：收集返回绑定时，若返回值的 PHI/计算链同时包含真实来源与 clobber/unknown 来源，保留整条值链与分支并记录 warning；仅当整条链全为 clobber/unknown 时才折叠为单个显式 `notdec.unknown`。

**暴露的问题**：整寄存器粒度仍消不掉部分读写；外部函数缺少原型，签名无法准确推断。

## 5. 第 4 代：按位区间的 range SSA

x86 指令大量只读写寄存器的一部分（写 `EAX` 清零 `RAX` 高 32 位、写 `AL`/`AH` 保留高位、写 `XMM` 低 lane 保留高位）。整寄存器 SSA 会拖入过宽的 PHI（甚至 512 位 `ZMM`），也无法跟踪部分覆盖。

方案将粒度从"整寄存器"细化为"寄存器的 bit 区间（range）"：

- **提升层**：部分读写统一展开为 `notdec.partial_read` / `notdec.partial_write` intrinsic；
- **分析与 SSA**：`NativeRegisterSummary` 的 effect/活跃性和 `NativeRegisterElimination` 的 SSA 变量均按 bit 区间维护，`RAX[0:32]`、`RAX[32:32]`、`ZMM0[0:64]` 各自拥有独立的 SSA 值与 PHI，整寄存器访问化为区间的拆分与拼装；
- **前置规整与终态清理**：前置 `canonicalizeRegisterPointerPhiLoads` 将 InstCombine 生成的"PHI 指针的 load"规整回"load 的 PHI"；末尾由 `NativeRegisterFinalCleanup` 统一清理无用寄存器全局与 helper。

## 6. 第 5 代：外部函数签名推断、两遍 summary 与特殊寄存器

外部库函数在 IR 中只有 `declare`，既无函数体也无原型。为此将 summary 拆为两遍，中间插入外部签名推断：

```text
第一遍 NativeRegisterSummary（仅自底向上 effect + 收集未知外部/vararg 调用点证据）
  -> inferExternalCallShapes（外部参数与 vararg 尾参推断）
  -> 第二遍 NativeRegisterSummary（带入外部签名，跑完整 effect + 双向活跃性 + metadata）
```

- **外部参数推断**：依据调用点前的 `Local`/`FloatLocal`/`Entry`/`CallClobber`/`Mixed` 证据，只统计调用前被本函数显式写入（`Local`）的连续 ABI 参数前缀，排除 `CallClobber` 与已消费的临时值；浮点槽要求 `FloatLocal`（`float_write` 标记），避免把 `movq` 等整数打包误判为浮点参数；vararg 外部函数按各调用点独立推断尾参。
- **未知外部返回槽（保守规则）**：整型返回（`RAX`，排除 `RDX`）与浮点返回（`XMM0` 优先，有 x87 证据时选 `ST0`）互斥；旧 call 若已有非 void 返回类型则作为最高优先级证据，否则退回"调用后状态占位被实际读取（非死值）"的证据。
- **特殊寄存器处理**：
  - **DF 标志**：ABI 规定函数入口与调用返回后 `DF` 恒为 0。值侧在边界直接定为常量 0，活跃性侧跳过 `DF` 不记录Demand（`isAbiBoundaryZeroRegister`），避免 `repz cmpsb`/`movs*` 等循环在调用图上扩散无意义的活跃性链。
  - **x87（`ST0`/`ST1` 窗口）**：p-code 提升层将 `ST0`/`ST1` 建模为 80 位寄存器全局并直接展开窗口内运算，深层栈 `ST2`..`ST7` 留在库内（仅保留 push/pop/peek/poke 四个衔接 intrinsic）。由此 `ST0`（SysV `long double` 返回）直接复用与 `RAX`/`XMM0` 相同的静态分析、活跃性传播与签名路径。

其中第二遍自顶向下分析的步骤如下：

```
runBottomUp()                          // ① effect 自底向上定点
computeUsedInputs()                    // ② 可观察性（目前只做诊断，见下）
UseDemandedBitsLayer = true
runTopDownLiveness()                   // ③ 第一遍活跃性：值层
applyPartialWidthNarrowing()           // ④ 把宽度写回 IR（+ 02 删死写）
if (changed) runBottomUp()             // ⑤ IR 变了，重跑 effect
UseDemandedBitsLayer = false
runTopDownLiveness()                   // ⑥ 第二遍活跃性：寄存器层
computeLivenessOrigins() + 报告         // ⑦
attachMetadata(); buildPublicSummary() // ⑧
```

## 7. 当前完整流程

```text
ELF 机器码
  -> Sleigh p-code -> PcodeToLLVM
      部分读写展开为 partial_read / partial_write
      x87 ST0/ST1 窗口展开
      同块内重复寄存器读 CSE（写/调用/换块失效）
  -> 加载外部原型（内置表 + JSON 覆盖）& 截断已知 noreturn 调用
  -> 前置规整：
      NativeStackFrameRewrite（RSP/RBP -> alloca）
      NativeStackCanaryCleanup（删栈保护检查）
      canonicalizeRegisterPointerPhiLoads / PreSummaryPeephole / x87 窗口规整
      NativeVarArgRewrite（变参序言 -> llvm.va_start）
  -> 第一遍 NativeRegisterSummary
      自底向上 effect + 收集未知外部/vararg 调用点证据（不跑活跃性）
  -> inferExternalCallShapes（外部参数 / vararg 尾参推断）
  -> 第二遍 NativeRegisterSummary
      自底向上 effect -> 双向活跃性不动点（含函数内寄存器/值两层定点）
      -> 可选寄存器感知 DCE -> 写入 metadata
  -> 构建初始签名形状（含间接调用输入推断与尾调用栈参数传播）
  -> 逐函数构建 range SSA（调用点统一占位 + 收集被读证据）
  -> 签名细化与重写
      间接调用/内部栈参数细化、补外部返回值、重写函数与 call 签名、折叠手写 va_arg
  -> post-rewrite cleanup 循环
      首轮按最终值链收集返回绑定填 ret；多轮 InstCombine + 删死 store；再清残余栈帧/canary
  -> NativeRegisterFinalCleanup（删无用全局/helper，统计残留）
  -> InstCombine + BDCE（final-cleanup 把 reg.insert/extract 展开成位运算后，先把
       "只喂给死位"的生产链按位切掉；没有这一步 interface-pruning 会把假依赖当真实消费）
  -> interface-pruning（外层收敛：裁 → 化简+BDCE → 再裁，无删改即停）
  -> .ll / .bc
```

配套验证手段：

- `llvm-as` + `opt -passes=verify`：校验 IR 合法性；
- `native-register-residue-audit.py`：统计残留的寄存器 `load`/`store`；
- `--register-ssa-warning-out`：量化输出残留 helper、未知外部签名与未消除访问；
- fortune（i386/x86_64）、wrk、vsftpd、memcached、libuv 等真实二进制回归验证。

## 8. 寄存器值的表示准则

寄存器消除中，寄存器读（`load @REG` / `notdec.partial_read`）与 `notdec.unknown.*` 都应尽量减少；在尚未完全消除时，遵循三条硬性准则：

1. **值来源优先级：接口值 > 寄存器读 > `notdec.unknown`**
   - **接口值**（入口形参 / 返回槽 / 调用点实参）是正常数据流；
   - **寄存器读**保留了"哪个寄存器、哪几位、在何处读取"，后续阶段仍可将其提升为接口值；
   - **`notdec.unknown.*`** 彻底丢失来源身份，只能依赖 `!notdec.unknown.source` 人工排查。
   - 因此未知的寄存器值宁可先退化为寄存器读，也不要过早落成 unknown；终态目标是两者都不出现（寄存器读仅允许留在接口不可改边界和不透明调用出口）。

2. **禁用 `poison` / `undef` / `freeze(poison)` 表示未知**
   - LLVM 允许将 `poison` 细化为任意具体值（如 `freeze(poison)` 会被 InstCombine 折叠为 0），会静默篡改语义并丢失归因。凡表示"寄存器值未知"一律使用 `notdec.unknown.*` + `!notdec.unknown.source`。

3. **边界两侧的位必须闭合（双向活跃性）**
   - **返回侧收窄**：返回槽只覆盖 `LiveOut ∩ MayBeDefined`；callee 从未改写过的位直接由调用者调用前值保留，不塞入返回槽。
   - **入口侧闭合**：返回槽中"某些路径上仍为入口值"的位（`ReturnEntryMask = LiveOut ∩ MayBeEntry ∩ MayBeDefined`）必须并入入口形参（`paramMask = MayUseEntryMask | ReturnEntryMask`），否则函数体在未写路径上只能寄存器读（适用于接口可改的内部通用寄存器；浮点返回与变参函数暂不扩展）。
   - **调用点侧闭合**：若只扩入口形参而不要求调用点提供对应位，会把函数内寄存器读转嫁成调用点 unknown。因此在 `applyCallLiveness` 中同步将 callee 入口需要的位（`MayUseEntry | (ReturnEntryMask ∩ live)`）加回调用点的 live 位；跨函数活跃性传播也随之成为**双向单调 worklist 不动点**（caller → callee 传 `LiveOut`，callee → caller 传入口/透传活跃性），保证接口值在调用边界两侧闭合。

## 9. 已知边界与押后项

- 未知外部返回推断仍依赖保守启发式：调用后同时读 `XMM0` 和 `ST0` 的 `long double` 外部函数可能误选 `XMM0`（更精确的返回侧后向数据流分析押后）。
- 外部 libm `long double` 原型（`sqrtl`/`round`）、`complex long double` 返回及多 `long double` 结构体返回押后。
- 栈参数绑定（将调用前压栈参数还原为 call 实参）仍在持续收口。

## 10. 接口的两种模式：默认模式与 sound 模式

2026-11-25 的实测否定了早期"接口激进、事后裁剪"的方向：全量 `MayBeDefined` seed 会把返回
struct 撑大，aggregate 整块转发让使用闭包把接口图连成大分量（hexx64 寄存器读 5,737 → 23,689）；
"从 clone 里发现残读再注入入口形参"没有 feed 检查（5,719 → 22,057）；事后把已有形参 demote
也是负优化（5,719 → 7,449）。所以接口分两种模式：**默认模式**按活跃性建通道、后置裁剪；
**sound 模式**（`register-elimination.options.sound = true`，默认关）保留保守载体，只作论文对照。

### 10.1 默认模式（`sound=false`）

1. 参数和返回槽都必须从bit0开始。如果只有8-32bit这种需求，保留作为寄存器读，而不是构建为参数或者返回值。
1. **返回槽按活跃性建**：只建 `LiveOut ∩ MayBeDefined`；`MayBeDefined=0` 的位由 caller
   保留 pre-call 值，不建返回槽。混合位（`MayBeDefined=1 && MayBeEntry=1`）的入口值由
   `ReturnEntryMask = LiveOut ∩ MayBeEntry ∩ MayBeDefined` 并进入口形参。
2. **入口形参按 `MayUseEntry | ReturnEntryMask` 建，不做无来源的扩张**；**中段位段
   （mask 不从 bit 0 开始）不建形参**：这类读是"部分重读局部写过的值 + 死 scratch 位"，
   窄形参（`i24 R9.arg`）会逼所有调用点凑那几位；函数体内保留一次寄存器读
   （`range_entry`，保留寄存器/位/位置），后续还能提成形参/实参。
3. **调用点只管自己真正要的位**：`applyCallLiveness` 把 callee 的 `MayUseEntry` 与
   `ReturnEntryMask ∩ live` 加回调用点的 live，跨函数活跃性因此是双向 worklist 定点。
4. **interface-pruning 只裁发明通道**：sink 只认 ABI 输出槽、ABI 实参、逃逸内存 store、
   branch/switch、resume；address-taken 整块保守；一次全局使用闭包决定签名、一次函数体重建。
   裁剪只改签名、不改函数体内的值图（重建时保留下来的指令会把它需要的 operand 全部拉回来），
   所以"死值"必须先由上游（BDCE/段拆分）清掉，pruning 才能看到干净的消费关系；
   stage 自带外层收敛（`interface-pruning.options.rounds`，默认 2）：裁完跑一轮
   InstCombine+BDCE 再裁，无新增裁剪即停。
5. **边界保持寄存器读**：unknown external / indirect 调用后的非 ABI post-state 是信息缺失
   边界，宁可留寄存器读也不落 `notdec.unknown`（值优先级：接口值 > 寄存器读 > unknown）。
6. **未知外部参数仍按调用点证据推断**（`Local` 前缀 + vararg 尾参），不用"假设读全部 ABI
   输入"的保守策略——后者会把 8 个向量参数寄存器也当成输入，hexx64 实测 ZMM 的
   `call_effect_mixed` unknown 86,254 条、IR 228 MB。

效果（hexx64，2026-11-28，`--start-stage register-elimination` 全量）：13,601 个形参、
5,652 个返回字段（最大 11 参 / 8 返回字段）；寄存器读 2,407 local + 337 boundary；
`notdec.unknown` 23；IR 54 MB；250 s。

### 10.2 sound 模式（`sound=true`，论文对照）

目标：不拒绝载体、不裁剪通道，接口只多不少；用接口规模换"值来源显式"。

1. **中段位段也建形参**：去掉"`paramMask` 必须从 bit 0 开始"的限制；能收成单段 range 的
   用 `iN@offset`，掩码有洞退回整寄存器槽。
2. **carrier-first**：内部函数所有 `MayBeDefined` 的 **scalar** 位先当 `LiveOut`
   （`InitializeAllWrittenLive`），返回槽/入口形参只多不少。>64 位的向量寄存器例外：
   512 位整块转发会把每个调用点撑成巨大向量槽（实测 8.6 万条 ZMM unknown、IR 228 MB）。
3. **不裁剪**：写模块标记 `!notdec.sound`，interface-pruning 见到直接跳过。
4. 未知外部参数仍按调用点证据推断（同默认模式）。

效果（同条件）：14,151 个形参、**47,871 个返回字段**（最大 15）、寄存器读
**40,123 local + 9,081 boundary**、`notdec.unknown` **30**、IR **115 MB**、214 s。
R9 的活跃性图从默认模式的 `nodes=1245 sources=10 pass_through=1000` 变成
`nodes=3904 sources=3020 pass_through=68`：透传链被显式形参"摊开"，代价是接口和 IR。

结论：sound 模式是接口规模的**上界参考**，不是更好的产物；默认模式的启发式正是把它
收回来的部分。两者共用同一套事实/活跃性框架。

## 11. 三阶段寄存器消除架构（local SSA → 被观察位分析 → 接口重建）

2026-12-02 收口后的默认寄存器路径不再是单体 `register-elimination`，而是拆成三个职责固定的阶段：

```text
NativeLocalRegisterSSA
  -> NativeRegisterDemandAnalysis
  -> NativeRegisterInterfaceRewrite
```

CLI stage 名保持不变：`local-register-ssa`、`register-demand-analysis`、`register-interface-rewrite`。默认 pipeline 在 `register-interface-rewrite` 内部调用只读的被观察位分析；独立 stage 保留给快照、诊断和按 stage 重跑。旧 `register-elimination` 只作对照，不再进入默认路径。

### 11.1 阶段职责

1. **`NativeLocalRegisterSSA`（建局部 range SSA 与符号边界）**
   - 前置规整：noreturn 截断、canary 清理、寄存器指针 PHI / x87 窗口规整、变参序言恢复、spill/reload 前向。
   - 先跑一遍 summary 取得结构效应，再逐函数构建按位区间的 SSA；寄存器全局的读写成显式值、PHI 和 `notdec.partial_read` / `notdec.partial_write`。
   - 每个真实调用点拆成 `call_in`（调用前值）与 `call_out`（调用后状态）节点；函数入口/出口生成 `entry` / `exit` 节点。之后跑局部 InstCombine/BDCE/SimplifyCFG，但保留这些边界节点。
   - 产出是“值图 + 符号边界”，接口签名尚未确定。

2. **`NativeRegisterDemandAnalysis`（纯只读的被观察位分析）**
   - 从 `!notdec.register.summary` 读取结构效应事实（`MayBeEntry` / `MayBeDefined` / `MayUseEntry` / `NoReturn`），不修改 IR，也不重算这些事实。
   - 从 store、branch/switch、ret、调用实参与 ABI 根出发，沿 SSA def-use 反向传播按位被观察位，单调 worklist 只做 `|=`。
   - 每个函数 × 寄存器产出 `EntryDemanded`、`EntryObserved`、`LiveOut`、`ReturnEntry`、`BoundaryRead`、`ExternalReturn`；`call_out` 的被观察位按 callee 的 `MayBeDefined` 路由到 callee 的 `exit` 值，外部/未知 callee 的输出位走调用返回值，其余位落边界寄存器读。
   - 同时生成每个调用点的被观察位事实和待重建接口 shape，供第三阶段直接消费。

3. **`NativeRegisterInterfaceRewrite`（接口重建与物化）**
   - 按 shape 创建替换函数，重写内部调用、间接调用和函数体，最后删除旧函数。
   - 接口值优先：能由入口形参 / 返回槽 / 调用点实参承载的位用接口值；承载不了的位才落寄存器读；寄存器读仍保留寄存器、位段和位置。`notdec.unknown` 只作为最后手段。
   - 边界两侧闭合：callee 返回槽里可能仍是入口值的位由入口形参承载；callee 入口需要的位在每个调用点都必须有 range SSA 值、调用者形参或寄存器读答得出来。
   - 未读帧槽的保存只在调用点重写完成后才允许删除，避免把“唯一读者在 callee 的传出栈实参”提前清掉。

### 11.2 边界节点与调用点绑定

四类节点都只是寄存器值流的显式表示，不读写真实内存：

```text
entry   : %v = call iW @notdec.reg.entry.iW(ptr @REG, i64 bitOffset)
call_in :      call void @notdec.reg.call_in.iW(ptr @REG, i64 bitOffset, iW %pre, i64 callsiteId)
call_out: %post = call iW @notdec.reg.call_out.iW(ptr @REG, i64 bitOffset, iW %pre, i64 callsiteId)
exit    :      call void @notdec.reg.exit.iW(ptr @REG, i64 bitOffset, iW %val)
```

- `entry` / `call_out` 是纯值节点，无使用者时可被 DCE；`call_in` / `exit` 是锚点，防止另一侧还要用的值被提前删掉。
- `!notdec.callsite` 元数据和常量 `callsiteId` 同时挂在真实调用与 `call_in` / `call_out` 上。块克隆产生多个同 id 调用时，`call_in` 在本块向后找所属调用，`call_out` 先在本块向前找，再按支配关系解析；无法唯一归属时不绑定，避免跨调用点串值。

### 11.3 值优先级与未逃逸帧槽使用闭包

- **值优先级（硬性）**：接口值（入口形参 / 返回槽 / 调用点实参） > 寄存器读 > `notdec.unknown`。未知值优先保留为寄存器读，因为寄存器读保留了“哪个寄存器、哪几位、在哪个位置”，后续还能提升为接口值。
- **未逃逸帧槽**：`notdec_stack.native` 帧内的 store 默认不是观察点。只有同帧被观察的 load、或该槽是某个可分析调用点的传出栈实参时，最近到达 store 的 value 才进入使用闭包；callee-saved 序言保存因此不会凭空拉出入口形参。
- **逃逸判定必须覆盖整数派生链**：从函数内所有 `notdec_stack.native` alloca 出发做 worklist，允许穿透 `bitcast` / `addrspacecast` / GEP（仅指针操作数）/ `ptrtoint` / `inttoptr` / `zext` / `trunc` / 与常量做 `add` / `sub` / `or`；只接受 load/store 的指针操作数和 `notdec.register.native_frame.keep` 作为终端。store 的 value 操作数、普通 call / `call_in`、ret、phi、select、非常量二元运算等一律判逃逸。函数内任一帧逃逸，该函数的帧槽 store 就回到普通观察点，防止 `ptrtoint(frame) + off -> call_in(@REG)` 这类传给外部 callee 的地址被误判为未逃逸。

### 11.4 与旧 `register-elimination` 的同条件实测

所有产物都用 LLVM 22 `llvm-as` + `opt -passes=verify` 校验，退出码均为 0；时间用 `/usr/bin/time -f '%e'` 计墙钟。fortune 使用同一 ELF；hexx64 新、旧两路都从同一个快照 `/tmp/phase0-base-snap/001-stack-frame-rewrite-after.bc` 起跑，旧路只把默认配置里的 `local-register-ssa` + `register-interface-rewrite` 换成 `register-elimination`，前后 `instcombine` / `function-pointer-promotion` / `post-rewrite-peephole` / `final-cleanup` / `instcombine` / `erase-dead-helpers` 完全相同。

| 输入 | 路径 | wall s | reads（entry/range/post/place） | reg_stores | partial_writes | unknowns | IR | defs | params |
|---|---|---:|---|---:|---:|---:|---:|---:|---:|
| fortune x86_64 | 旧 `register-elimination` | 0.63 | 0 (0/0/0/0) | 0 | 0 | 0 | 291.8 KiB | 13 | 19 |
| fortune x86_64 | 新默认三阶段 | 0.53 | 0 (0/0/0/0) | 0 | 0 | 0 | 280.2 KiB | 13 | 18 |
| fortune i386 | 旧 `register-elimination` | 0.65 | 20 (17/0/0/3) | 0 | 0 | 0 | 264.8 KiB | 34 | 46 |
| fortune i386 | 新默认三阶段 | 0.60 | 20 (20/0/0/0) | 0 | 0 | 0 | 264.6 KiB | 34 | 38 |
| hexx64 | 旧 `register-elimination` | 179.91 | 601 (343/179/61/18) | 6 | 0 | 19 | 73.74 MiB | 6187 | 13747 |
| hexx64 | 新默认三阶段 | 99.60 | 1567 (1044/523/0/0) | 14 | 57 | 0 | 69.85 MiB | 6187 | 13435 |

fortune 旧路使用 fixture 里的外部原型覆盖（含 `recode_new_request`），新默认路使用内置原型表；其余输入和下游 stage 相同。hexx64 两路都没有外部原型覆盖。

读数解释：

- 新路径在 hexx64 上少 19 条 `notdec.unknown`、少 312 个入口形参、IR 小 3.89 MiB、墙钟快 44.6%，并且没有 `post_call` / `placeholder` 读；代价是寄存器读从 601 升到 1567、`partial_writes` 从 0 升到 57、`reg_stores` 从 6 升到 14。
- 多出的读里最大的一项是 8 个 ZMM 各 59 次整宽 `load i512`（共 472 条），实际只取低 64 位；这是接口重建对宽向量 gap read 的当前形态，不是观察不到的死读（`unobserved=0`）。其余增量主要是入口/range_entry 读：旧路用 `post_call` 占位和少量 unknown 换掉的位，新路保留成可继续提升的寄存器读。
- 按“接口值 > 寄存器读 > unknown”的优先级，这些寄存器读比旧路的 unknown 更可恢复；但它们仍是 Phase 4 应继续收窄的对象。

**结论**：新三阶段路径具备作为默认路径进入 Phase 4 的正确性和性能条件（6/6 产物 verify 通过，hexx64 更快更小、unknown 清零、形参更少）。Phase 4 删除旧窄化代码可以启动，但建议把“ZMM 整宽 gap read 收窄为按被观察位的 partial read”和“57 条 partial_write 收口”作为 Phase 4 的第一组任务；若要求寄存器读数量先与旧路持平，则应先完成这两项再删旧码，而不是回退到旧路的 unknown / post_call 占位表示。
