# 静态分析与寄存器消除的核心思路

## 结构效应摘要（第 7 代：局部 SSA 单引擎 SCC 求解）

第 7 代架构移除了前置重型 `NativeRegisterSummary` 全量 CFG 数据流（仅保留 `NOTDEC_LEGACY_SUMMARY=1` 作为调试回退）：Phase 1 先跑毫秒级粗粒度函数 Mod/Ref 预扫（`NativeQuickPreScanAndEvidence`），立即构建局部 range SSA 与符号边界并做局部 LLVM 化简，再在**已化简的局部 SSA 值图**上按 CallGraph SCC 直接做零 per-block `State` 拷贝的稀疏结构效应求解（`NativeLocalSsaEffectSummary`），写入 `!notdec.register.summary`：

1. **`MayUseEntry`**：入口值在被改写前是否被读到（向上暴露使用，参数候选）。入口值被读过说明很可能存在参数；反之即使原本有参数，函数内完全不用，也等价于无此参数。
   - 特殊情况：参数在原位置直接透传给其他函数，中间没有任何显式读写；`select`（`cmov`/`csel`）两臂不同时视为真实数据消费。
2. **`MayBeDefined`**：出口处可能已被本函数或其 callee 改写过（may-def）。补集为直通位（through bits），表示函数一定不会改动的位；对调用者而言，被改写过的位不能再假定保留原值（callee-saved 寄存器通过未逃逸帧槽的 worklist 反向求值与非重叠位重组 `Or` 识别单独处理）。
3. **`MayBeEntry`**：某条到达出口的路径上，该位仍是入口值（入口定值可能到达出口；补集为 must-def）。若为 false，说明该位在调用后一定不再是原值。

外部导入函数严格按**调用约定（ABI）**建模被改动与被保留的寄存器：

- **内部函数（有函数体）**：参数和返回值都按“使用线索”判定。参数来自自底向上 `MayUseEntry`（及返回槽透传位 `ReturnEntryMask`）；返回值汇总所有 caller，并遵循 **ABI-First 分层通道**（Tier 1 标准 ABI 通道 + `throughBits` 直通 vs Tier 2 非 ABI 扩展强准入）。
- **外部导入函数**：返回值同样可按调用点后续观察位推断；参数没有函数体，需按调用点的“定义线索”推断（见下节）。

## 未知外部参数、vararg 与间接调用推断

对每个“未知外部 / 已知 vararg 外部 / 间接调用”调用点，直接在局部 SSA 边界图上（`collectLocalSsaExternalCallsiteEvidence`）配合 pre-SSA 轻量写标记（`!notdec.register.float_write` / `!notdec.register.explicit_copy` / `!notdec.register.consumed_local`）与 `!notdec.callsite_sp_offset` 栈实参定位，对每个候选寄存器/栈槽按来源分类：

- **Entry**：入口值透传（不算参数证据；仅当调用者本身对入口值存在真实非候选消费或已知固定外部实参消费时才标 `CallerInput`）
- **Local**：本函数显式写过（参数证据）
- **FloatLocal**：`Local` 中最后一次写为浮点指令的子集（区分 `movsd` 真浮点参数与 `movq` 等整数打包，避免误判假浮点参数）
- **CallClobber**：前一次调用弄脏的（不算）
- **Mixed**：多条路径合并后来源不唯一

在此基础上，`inferExternalCallShapes` 推断未知外部声明的固定前缀与 vararg 尾参，`inferIndirectCallInputs` 为每个间接调用点独立推断寄存器输入槽（空列表显式表示 0 参，不退回采集全部 ABI 槽）。随后执行两阶段 `pruneUnselectedLocalCallIns` 裁剪未入选的外部/间接与内部 vararg 候选 `call_in`（仅保留 `shape.Inputs`，不保留未入选的 `shape.VarArgInputs`），再对已化简 IR 跑最终 SCC 结构效应求解。

## 被观察位分析与跨函数活跃性传播（纯只读双向不动点 + 分层通道）

在局部 range SSA 建好“值图 + 符号边界（`entry` / `exit` / `call_in` / `call_out`）”并完成局部化简与 SCC 效应摘要后，直接在边界 SSA IR 上运行一遍**纯只读**的按位被观察位分析（`NativeRegisterDemandAnalysis`），配合跨函数活跃性传播反推每个函数的接口：

- **初始观察值与使用闭包**：从逃逸内存 `store`、分支/switch 条件、`ret`、调用实参、以及根函数（顶层导出 / 无内部 caller）的 ABI 输出寄存器注入初始观察值。对未逃逸的 `notdec_stack.native` 本地帧槽，其 `store` 默认不作为初始观察值，仅当同帧存在被观察的重叠 `load` 或该槽是后续调用点的传出栈实参时，才反向观察最近到达的 `store` 值（避免 callee-saved 序言保存拉出假形参）。
- **ABI-First 分层通道与强/弱观察分级（Hard / Soft）**：活跃性传播区分两级单调来源——**Hard**（直接内存写、控制流、已知确定实参、根函数 ABI 返回等真实消费）与 **Soft**（间接调用、未知外部/vararg 尾参、`ReturnEntry` 反灌、Tier 2 非 ABI 出口），并独立维护 `HardEntryDemanded` / `HardLiveOut` 杜绝 Soft 观察洗白为 Hard。默认模式下：
  - **Tier 1（标准 ABI 通道）**：ABI 输出寄存器与罕见改写的 `Unaffected` 寄存器按 `LiveOut ∩ MayBeDefined` 建返回槽；其中浮点 ABI 输出槽增加纯 clobber/入口来源护栏（`exitFloatRegisterHasOnlyNonFloatClobberOrEntrySources`）与 Soft-only 混合路径护栏；
  - **Tier 2（非 ABI 扩展通道）**：非 ABI caller-saved 临时寄存器（`RCX`/`RSI`/`RDI`/`R8`..`R11` 等）必须同时满足**强观察（Hard）+ Callee Must-Def（`MayBeEntry == 0`）+ 非纯 clobber/入口护栏**才允许升格为自定义返回槽；否则走局部阻断（containment），斩断全调用图死返回槽雪崩。
- **单调双向不动点**：沿 SSA def-use 链按位反向传播被观察位（所有位掩码只做 `|=`）。在调用边界上：`call_out` 的被观察位按 callee 的 `MayBeDefined` 路由到 callee 的 `exit` 值（写回 callee 的 `LiveOut`），未改写位（直通位 `throughBits`）直接回流到 `pre`；外部/未知/间接 callee 的 ABI 输出位记入调用点返回观察集合，非输出位落边界寄存器读。同时将 callee 返回槽中可能仍是入口值的混合位 `ReturnEntryMask = LiveOut ∩ MayBeEntry ∩ MayBeDefined` 反馈到 callee 入口，再经调用点 `call_in` 传回 caller，保证边界两侧闭合。
- **入口形参与后置死接口裁剪（DRFE / DAE）**：内部函数入口形参以 `(EntryDemanded ∩ MayUseEntry) | ReturnEntryMask` 为准。在 `NativeRegisterInterfaceRewrite::finalize()` 尾部局部化简后（默认 `!Options.Sound` 模式），追加纯 LLVM IR 级不动点裁剪（`NativeDeadInterfaceElimination`），100% 编译器级 sound 地剔除结构体多返回中无调用点 `extractvalue` 的死字段与 `use_empty` 死形参（保留普通单标量返回类型不裁为 `void`）。

---

# 寄存器消除的架构演进（bin2llvm）

## 0. 背景与术语

反编译流程：机器码 → Ghidra Sleigh p-code → LLVM IR → `.ll` / `.bc`。

最早期，寄存器被直接表示为 **LLVM 全局变量**（`@RAX`、`@RSP` 等），指令读写寄存器即对全局变量的 `load`/`store`。这种表示有两个明显缺陷：

- 函数间通过全局内存隐式通信，看不出参数和返回值；
- IR 充满全局 `load`/`store`，阻碍后续优化与分析。

**寄存器消除**的目标是把寄存器读写还原为普通 SSA 值、函数参数和返回值，让 IR 恢复正常程序形态。

术语（完整规范见 `Terms.md`）：

- **寄存器**：CPU 内部高速存储（`RAX`、`RSP`、`XMM0`、`ST0` 等）。
- **SSA / PHI**：每个变量只赋值一次的表示形式；多分支汇合处用 `PHI` 合并不同路径的值。
- **调用约定（ABI）**：规定参数/返回值寄存器、caller-saved（调用可能改写）与 callee-saved（被调用方必须保存/恢复）的规则。
- **clobber**：一次调用改写（弄脏）了某个寄存器。
- **部分读写**：只读写寄存器的一部分位段（如写 `EAX`、读 `AL` 或写 `XMM` 低 lane）。
- **栈指针 / 帧指针**：`RSP`/`ESP` 指向当前栈顶，`RBP`/`EBP` 常用于定位栈帧局部变量。
- **intrinsic**：编译器/分析器特殊识别的内建函数调用。
- **标志寄存器 / x87**：标志位记录运算状态（`ZF`/`CF`/`DF` 等）；x87 是由 `ST0`..`ST7` 组成的旧式浮点寄存器栈。
- **延后接口重建**：先在函数内建立值图并用符号边界节点表示跨函数值流，再基于纯只读被观察位分析统一确定并重建函数接口。

## 1. 第 0 代：起点——寄存器全是全局变量

```text
机器码 -> Sleigh p-code -> PcodeToLLVM
    寄存器 = 全局变量（@RAX、@RSP、@XMM0 ...）
    读写寄存器 = load / store 全局变量
```

提升层（`RegisterStorage`）将重叠寄存器（`RAX`/`EAX`/`AX`/`AL`）合并到同一个全局变量，用位切片处理子寄存器读写，解决了“如何表示到 LLVM IR”。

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

将顺序反过来：**先做模块级静态分析算出函数边界，再建 SSA**：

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
- `NativeRegisterSummary` 在数据流中跟踪“入口 `RSP` + 常量偏移”的固定栈槽，识别 callee-saved 的 `push`/`pop` 保存恢复及栈对齐槽，防止机械保存动作被误判为读取入口参数。

**暴露的问题**：SSA 构建与函数签名重写强耦合，拆成独立 pass 会导致状态失配并重新暴露大量死 `store`。

## 4. 第 3 代：签名重写并入 `NativeRegisterElimination`

去掉独立的签名重写 pass，将 SSA 构建、签名重写、返回绑定与死代码清理统一编排在 `NativeRegisterElimination` 内，并确立**返回信息唯一由签名决定**的原则：

```text
NativeRegisterSummary
  -> NativeRegisterElimination
      1. 逐函数构建 SSA：调用点统一生成“调用后状态”占位，并收集
         “调用后 ABI 输出寄存器被实际读取”的证据（不在此阶段硬区分 return/clobber）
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

方案将粒度从“整寄存器”细化为“寄存器的 bit 区间（range）”：

- **提升层**：部分读写统一展开为 `notdec.partial_read` / `notdec.partial_write` intrinsic；
- **分析与 SSA**：`NativeRegisterSummary` 的效应/活跃性和 `NativeRegisterElimination` 的 SSA 变量均按 bit 区间维护，`RAX[0:32]`、`RAX[32:32]`、`ZMM0[0:64]` 各自拥有独立的 SSA 值与 PHI，整寄存器访问化为区间的拆分与拼装；
- **前置规整与终态清理**：前置 `canonicalizeRegisterPointerPhiLoads` 将 InstCombine 生成的“PHI 指针的 load”规整回“load 的 PHI”；末尾由 `NativeRegisterFinalCleanup` 统一清理无用寄存器全局与 helper。

## 6. 第 5 代：外部函数签名推断、两遍 summary 与特殊寄存器

外部库函数在 IR 中只有 `declare`，既无函数体也无原型。第 5 代（即旧单体 `register-elimination` 路径）将 summary 拆成两遍，中间插入外部签名推断，并补齐特殊寄存器处理：

- **外部参数推断**：依据调用点前的 `Local`/`FloatLocal`/`Entry`/`CallClobber`/`Mixed` 证据，只统计调用前被本函数显式写入（`Local`）的连续 ABI 参数前缀，排除 `CallClobber` 与已消费的临时值；浮点槽要求 `FloatLocal`（`float_write` 标记），避免把 `movq` 等整数打包误判为浮点参数；vararg 外部函数按各调用点独立推断尾参。
- **未知外部返回槽（保守规则）**：整型返回（`RAX`，排除 `RDX`）与浮点返回（`XMM0` 优先，有 x87 证据时选 `ST0`）互斥；旧 call 若已有非 void 返回类型则作为最高优先级证据，否则退回调用后被实际观察的证据。
- **特殊寄存器处理**：
  - **DF 标志**：ABI 规定函数入口与调用返回后 `DF` 恒为 0。值侧在边界直接定为常量 0，活跃性侧跳过 `DF` 不记录活跃位（`isAbiBoundaryZeroRegister`），避免 `repz cmpsb`/`movs*` 等循环在调用图上扩散无意义的活跃性链。
  - **x87（`ST0`/`ST1` 窗口）**：p-code 提升层将 `ST0`/`ST1` 建模为 80 位寄存器全局并直接展开窗口内运算，深层栈 `ST2`..`ST7` 留在库内（仅保留 push/pop/peek/poke 四个衔接 intrinsic）。由此 `ST0`（SysV `long double` 返回）直接复用与 `RAX`/`XMM0` 相同的静态分析、活跃性传播与签名路径。
  - **硬件浮点控制/状态寄存器（AArch64 `fpcr`/`fpsr`、x86/x86_64 `MXCSR`）**：它们属于线程级浮点环境状态，不是函数参数/返回值，也不进入跨函数寄存器活跃性与接口通道。前端仍以 `i64`（`fpcr`/`fpsr`）或 `i32`（`MXCSR`）寄存器全局表示，`NativeLocalRegisterSSA` 前置规整把所有可分析的读写改写为 `notdec.sysreg.read.<reg>()` 与 `notdec.sysreg.write.<reg>(iN)` intrinsic（`<reg>` 小写）；读带 `memory(inaccessiblemem: read)`、写带 `memory(inaccessiblemem: write)`，均配 `nounwind`/`willreturn`，因此死读可随使用点消除，而写不会被 DCE 误删，读与写及 `fesetround()` 等外部调用之间保持顺序、不会跨调用 CSE。整寄存器读写不做位域特判，原有 `partial_read`/`partial_write` 与位切片自然展开为普通 `lshr`/`trunc`/`and`/`or`/`shl` 值运算（如 `fpcr` bit 11 的 `UFE`、bits `[23:22]` 的 `RMode`）。


## 7. 第 6–7 代：局部 range SSA、单引擎统一与延后接口重建（当前默认三阶段架构）

```text
NativeLocalRegisterSSA          (stage: local-register-ssa; 第 7 代默认单引擎)
  -> NativeRegisterDemandAnalysis   (只读分析，stage: register-demand-analysis; ABI-First 分层通道)
  -> NativeRegisterInterfaceRewrite (stage: register-interface-rewrite; 含后置 DRFE/DAE)
```

默认 pipeline 在 `register-interface-rewrite` 内部直接运行只读的 `NativeRegisterDemandAnalysis`；独立 `register-demand-analysis` stage 保留给快照、诊断和按 stage 复现。第 7 代（2026-12-26 默认开启，保留 `NOTDEC_LEGACY_SUMMARY=1` 调试回退）在保留三阶段外部契约不变的前提下，完成了两项核心底座升级：

- **取消两遍沉重数据流，统一精细分析到已化简局部 SSA**：Phase 1 不再在原始未化简 CFG 上跑拷贝 `StableFlows` 块状态的重型 `NativeRegisterSummary`，改为“毫秒级粗粒度 Mod/Ref 预扫 → 局部 range SSA 构建 → 局部 SSA 调用点证据提取与两阶段候选 `call_in` 裁剪 → LLVM 局部化简 → 零-`State` 局部 SSA SCC 效应摘要求解”。在大二进制（如 `vim`）上将 `local-register-ssa` 耗时压降至 `72.5s`（相对第 6 代初期 `538s` 提速 **7.4×**，且彻底消除 per-block `State` 内存峰值）。
- **ABI-First 分层通道 + 后置 sound DRFE/DAE**：终结“默认全寄存器自由透传”底座——区分直通位（`throughBits`）与非 ABI 扩展返回槽（Tier 2 强准入 + 不洗白 Hard/Soft 观察分级 + 浮点 ABI 输出纯 clobber 护栏），并在接口重建后追加纯 LLVM IR 级不动点死返回字段/死形参裁剪（`NativeDeadInterfaceElimination`），将 `vim` 残留读压降 **-98.61%**（`38,602 → 537`）、`python` 压降 **-82.5%**（`4,849 → 851`，`unobserved` 降 **-98.9%**）。

### 7.1 三阶段职责

1. **`NativeLocalRegisterSSA`（第 7 代单引擎：预扫 + 局部 range SSA + 证据裁剪 + SCC 效应摘要）**
   - 前置规整：截断已知 `noreturn` 调用、栈 canary 清理、寄存器指针 PHI 与 x87 窗口规整、变参序言恢复（含立即重类型化变参函数）、以及 spill/reload 前向（`forwardNativeSpillReloads` 仅删除确实发生过跨块前向替换且无剩余 reader 的保存 `store`，绝不碰调用点传出栈实参槽）；`collectRegisterUnits` 之后、`collectAbiFacts` 之前**无条件**运行 `canonicalizeFloatingPointControlRegisters`，把 `fpcr`/`fpsr`/`MXCSR` 全局上的 `load`/`store`/`notdec.partial_read`/`notdec.partial_write` 改写为 `notdec.sysreg.read/write.*`（不依赖 `RunPreNormalization`），并将对应全局从 `units` 移除、无剩余使用者时删除全局，从源头截断下游寄存器分析。
   - **毫秒级粗粒度预扫（`runQuickRegisterPreScan`）**：单遍线性扫描每个函数的显式寄存器读写与调用图，在毫秒级内产出 `Mod`/`Ref`/`NoReturn` 粗粒度掩码供 `FunctionBuilderSsa` 建局部 SSA，替代旧版重型 `NativeRegisterSummary`。
   - **逐函数构建局部 range SSA + 符号边界 + 轻量 pre-SSA 元数据**：寄存器全局变量读写化为 SSA 值与 PHI；`ESP`/`RSP` 等 `IgnoredRegisters` 保持普通整宽 `load @ESP/@RSP` 并切片（不发 `notdec.reg.entry`），保留可分析的栈指针坐标。同时在 `@RSP` 消除前给调用点挂 `!notdec.callsite_sp_offset`，给 `call_in` 挂轻量写标记（`!notdec.register.float_write` / `!notdec.register.explicit_copy` / `!notdec.register.consumed_local`）。跨函数边界统一用四类符号节点表达（此时不改任何函数签名）：

     ```text
     entry   : %v    = call iW @notdec.reg.entry.iW(ptr @REG, i64 bitOffset)
     call_in :         call void @notdec.reg.call_in.iW(ptr @REG, i64 bitOffset, iW %pre, i64 callsiteId)
     call_out: %post = call iW @notdec.reg.call_out.iW(ptr @REG, i64 bitOffset, iW %pre, i64 callsiteId)
     exit    :         call void @notdec.reg.exit.iW(ptr @REG, i64 bitOffset, iW %val)
     ```

   - **局部 SSA 调用点证据提取与两阶段剪枝（`NativeQuickPreScanAndEvidence`）**：直接在已建好的边界 SSA IR 上提取外部/间接/内部 vararg 调用点证据（`collectLocalSsaExternalCallsiteEvidence`），完成 `inferExternalCallShapes` 与 `inferIndirectCallInputs`（经 `!notdec.external_inputs` / `!notdec.indirect_inputs` 交接，空列表显式表示 0 参）。第一阶段用 `pruneUnselectedLocalCallIns` 仅保留 `shape.Inputs` 与间接选中槽（丢弃未入选的 `shape.VarArgInputs`），再对内部 vararg callee 跑作用域受限的 `AbiInputsOnly` 效应求解以精确剪枝内部 vararg 候选 `call_in`，并消费 `!notdec.vararg_tail_inputs` 补齐 `!notdec.vararg_forwarded_entry`。
   - **显式调用点绑定 + LLVM 局部化简**：每个可分析调用点分配唯一 `callsiteId`，同时以 `!notdec.callsite` 元数据和常量操作数挂在真实 `call` 与其 `call_in` / `call_out` 上。随后运行标准 LLVM `InstCombine + BDCE + InstCombine + SimplifyCFG`：高位死位、零扩展链和未观察的 `entry`/`call_out` 由 LLVM 原生按位优化直接切掉；下游仍能按 `callsiteId` + 同块/支配关系精确归属。
   - **零-`State` 局部 SSA SCC 结构效应求解（`NativeLocalSsaEffectSummary`）**：在已化简的边界 SSA IR 上按 CallGraph SCC 求解每个函数的 `(MayBeDefinedMask, MayBeEntryMask, MayUseEntryMask, NoReturn)` 并写入 `!notdec.register.summary`：反向求值器（`ReverseEvaluator`）与前向使用分析（`ForwardState`）均原生支持非重叠位重组 `Or`（`knownZeroBits`）与非逃逸帧槽 `LoadInst` 环路求值，帧指针 `PtrToInt` 流向纯 callee-saved `call_in` 不误标逃逸，`SelectInst` 两臂不同时计入真实使用。

2. **`NativeRegisterDemandAnalysis`（纯只读的被观察位与活跃性分析 + ABI-First 分层通道）**
   - 直接读取 `!notdec.register.summary` 效应事实，不修改 IR、不重算 summary。
   - 在已由 LLVM 化简过的局部 SSA 值图上做一次单调双向 worklist，维护 `EntryDemanded`、`HardEntryDemanded`、`EntryObserved`、`LiveOut`、`HardLiveOut`、`ReturnEntry`、`BoundaryRead`、`ExternalReturn`，以及逐调用点的被观察位事实与接口 shape。
   - **ABI-First 分层通道与不洗白 Hard/Soft**：间接调用、未知外部/vararg 尾参、`ReturnEntry` 反灌及 Tier 2 出口均记为 Soft 观察；Tier 2 非 ABI caller-saved 寄存器仅在满足 Hard 观察 + callee must-def（`MayBeEntry == 0`）+ 非纯 clobber/入口护栏时升格为自定义返回槽；浮点 ABI 输出槽附加纯 clobber/入口来源护栏与 Soft-only 混合路径护栏。
   - **不可分析调用的副作用实参观察**：`llvm.memcpy`/`memset`/`memmove` 家族执行本身可观察；同理 `notdec.sysreg.write.*` 写入线程级浮点控制/状态寄存器，其非 metadata 值实参在 `initializeObservations` 中以 `enqueueAtUser(*call, arg, fullMaskFor(arg))` 注入初始观察值，确保把入口寄存器（如 `x0`/`RDI`）写入 `fpcr`/`fpsr`/`MXCSR` 的函数（如 `fesetround` 场景）入口形参不会丢失。
   - **未逃逸帧槽使用闭包与完整逃逸追踪**：从函数内所有 `notdec_stack.native` `AllocaInst` 出发做 worklist 追踪，穿透 `bitcast` / `addrspacecast` / GEP（指针操作数）/ `ptrtoint` / `inttoptr` / `zext` / `trunc` / 与常量做 `add`/`sub`/`or`，只接受 `load`/`store` 的指针操作数和 `notdec.register.native_frame.keep` 为终端；凡经 `ptrtoint(frame) + off -> call_in(@REG)`、普通 call、store value、ret、phi、select 等逃逸，整函数退回普通观察点。仅对确认未逃逸的帧槽，其 `store` 才通过“被观察的重叠 `load`”或“调用点传出栈实参槽”反向进入使用闭包。

3. **`NativeRegisterInterfaceRewrite`（延后接口重建、物化与后置 DRFE/DAE）**
   - **内部函数与地址取用一致性**：按 shape 重建函数签名，直接调用点重写 callee；地址被取走的函数不再生成寄存器接口 thunk，直接经 `Value::replaceAllUsesWith` 替换为类型化函数（保持与类型化间接调用相同的 ABI 约定，消除 thunk 及其读写开销）。
   - **外部与间接调用类型化**：已知原型外部函数（含 i386/x86_64 栈参数）、未知外部函数（复用 `inferExternalCallShapes` 固定前缀 + 仅基于被观察 `call_out` 的互斥返回槽，绝不覆盖已知原型）以及间接调用（复用 `!notdec.indirect_inputs` + 观察返回槽 + 间接尾调用继承 caller ABI 返回槽）全部统一类型化重写；剩余未重写 `call_in` 跳过对同寄存器纯入口值的自读写回。
   - **内部与外部栈参数完整打通**：接入 `appendInternalStackParams` 与调用点连续可读前缀精化；调用点通过 `NativeStackAddressAnalysis` 读取传出栈实参槽（在调用点重写完成前绝不删除未读帧槽 `store`），函数体将 `[ESP_entry + offset]` 的入口栈读替换为栈形参 `Argument*`。
   - **后置 sound DRFE/DAE 与收尾清理**：重写完成后先跑 `InstCombine + BDCE + InstCombine + SimplifyCFG`，在默认模式（`!Options.Sound`）下运行 `NativeDeadInterfaceElimination`（与局部简化交替迭代至不动点，上限 8 轮）裁剪结构体多返回中的死字段与 `use_empty` 死形参（保留普通单标量返回类型）；随后运行后置 `runNativeStackFrameCleanup` 与晚期 `runNativeStackCanaryCleanup` 清理死 `@ESP`/`@RSP` 读写与死帧槽保存，最后清理 `!notdec.callsite` / `!notdec.external_inputs` / `!notdec.indirect_inputs` 等临时 metadata 与死原型声明（不跑 `GlobalDCE`，避免库模块因只有元数据引用而被删空）。

### 7.2 当前完整流程

Phase 0（前端；`NativeLoaderLinker` / `NativeLinkedImage` + `NativeAddressResolver`，实际由
`NativeLinkedImage::build` 构建映像、`buildNativeAddressResolver` 投影分辨表）：
在 ELF 解析之后、发现与 lifting 之前，先模拟装载与动态重定位，产出唯一的加载/链接映像
（PT_LOAD 字节含 `.bss` 补零、sections、`PT_GNU_RELRO` 范围、重定位槽、PLT/GOT 入口与
启动钩子），再投影为 `NativeAddressResolver` 地址分辨表（内部/外部函数、PLT 桩、PC thunk、
GOT 与重定位内部函数槽；空范围函数跳过，落入 RELRO 的重定位槽标记 `IsRelroImmutable`）。
后续 p-code lowering 与 `function-pointer-promotion` 只消费这份分辨表及
`!notdec.relocation.function_pointer` 元数据（4-operand 含 RELRO 标记），不再各自重复拼表。

```text
ELF 机器码
  -> Phase 0: NativeLoaderLinker / NativeLinkedImage + NativeAddressResolver
      PT_LOAD/sections/PT_GNU_RELRO/重定位槽/PLT-GOT -> 地址分辨表（RELRO 槽标 IsRelroImmutable）
  -> Sleigh p-code -> PcodeToLLVM
      部分读写展开为 partial_read / partial_write
      x87 ST0/ST1 窗口展开；同块内重复寄存器读 CSE
  -> instcombine (early_cse=false)
  -> stack-frame-rewrite（RSP/RBP -> notdec_stack.native alloca）
  -> local-register-ssa（NativeLocalRegisterSSA，第 7 代默认单引擎）
      1. 截断已知 noreturn 调用；栈 canary 清理；寄存器指针 PHI / x87 / 浮点控制寄存器规整
      2. 变参序言恢复（NativeVarArgRewrite + 重类型化变参函数）
      3. spill/reload 前向（仅删已前向且无 reader 的保存 store）
      4. 毫秒级粗粒度 Mod/Ref 预扫（runQuickRegisterPreScan）
      5. 逐函数局部 range SSA + 符号边界（entry / exit / call_in / call_out + !notdec.callsite）+ 轻量 pre-SSA 标记
      6. 局部 SSA 调用点证据提取（collectLocalSsaExternalCallsiteEvidence）-> inferExternalCallShapes / inferIndirectCallInputs
         -> 两阶段候选 call_in 裁剪（外部/间接 + 内部 vararg 固定前缀）
      7. 局部 InstCombine + BDCE + InstCombine + SimplifyCFG
      8. 零-State 局部 SSA SCC 结构效应求解（NativeLocalSsaEffectSummary -> !notdec.register.summary）
  -> register-interface-rewrite（NativeRegisterInterfaceRewrite）
      1. 内置只读 NativeRegisterDemandAnalysis（ABI-First 分层通道 + 不洗白 Hard/Soft + 双向活跃性 + 未逃逸帧槽使用闭包）
      2. 内部/外部/间接 shape 构建与内部栈参数前缀精化
      3. 重建函数对象（地址取用直接 RAUW，无 thunk）
      4. 重写内部调用、外部调用、间接调用（含寄存器与栈实参提取、call_out 按支配关系接线）
      5. 重写函数体（entry/exit、入口栈参数读替换、区间按位拼装、跳过自读写回）
      6. InstCombine/BDCE/SimplifyCFG <-> 后置 sound DRFE/DAE（NativeDeadInterfaceElimination，!Options.Sound）
         -> 后置 NativeStackFrameCleanup + 晚期 canary 清理 -> 死帧保存清理 -> 清理临时 metadata 与死原型
  -> instcombine (early_cse=true)
  -> function-pointer-promotion
  -> post-rewrite-peephole
  -> final-cleanup（NativeRegisterFinalCleanup）
  -> instcombine (early_cse=true, bdce=true)
  -> erase-dead-helpers
  -> .ll / .bc
```

配套验证手段：

- `/sn640/NotDec/llvm-22.1.0.obj/bin/llvm-as` + `opt -passes=verify`：校验 IR 合法性；
- `notdec-native-llvm <out.ll> --register-read-audit`：统计并归类残留寄存器读（`entry`/`range_entry`/`post_call`/`placeholders`/`unobserved` 与 `sinks`/`units`）；
- `--register-read-trace FN:VAL`：追踪单条残留寄存器读的来源链；
- `fortune`（x86_64/i386）、`hexx64` 及 Bench2 真实二进制回归验证。

## 8. 寄存器值的表示准则

寄存器消除中，寄存器读（`load @REG` / `notdec.partial_read`）与 `notdec.unknown.*` 都应尽量减少；在尚未完全消除时，遵循三条硬性准则：

1. **值来源优先级：接口值 > 寄存器读 > `notdec.unknown`**
   - **接口值**（入口形参 / 返回槽 / 调用点实参）是正常数据流；
   - **寄存器读**保留了“哪个寄存器、哪几位、在何处读取”，后续阶段仍可将其提升为接口值；
   - **`notdec.unknown.*`** 彻底丢失来源身份，只能依赖 `!notdec.unknown.source` 人工排查。
   - 因此未知的寄存器值宁可先退化为寄存器读，也不要过早落成 unknown；终态目标是两者都不出现（寄存器读仅允许留在接口不可改边界和不透明调用出口）。

2. **禁用 `poison` / `undef` / `freeze(poison)` 表示未知**
   - LLVM 允许将 `poison` 细化为任意具体值（如 `freeze(poison)` 会被 InstCombine 折叠为 0），会静默篡改语义并丢失归因。凡表示“寄存器值未知”一律使用 `notdec.unknown.*` + `!notdec.unknown.source`。

3. **边界两侧的位必须闭合（双向活跃性）**
   - **返回侧收窄**：返回槽只覆盖 `LiveOut ∩ MayBeDefined`；callee 从未改写过的位直接由调用者调用前值保留，不塞入返回槽。
   - **入口侧闭合**：返回槽中“某些路径上仍为入口值”的位（`ReturnEntryMask = LiveOut ∩ MayBeEntry ∩ MayBeDefined`）必须并入入口形参（`paramMask = (EntryDemanded ∩ MayUseEntry) | ReturnEntryMask`），否则函数体在未写路径上只能寄存器读（适用于接口可改的内部通用寄存器；浮点返回与变参函数暂不扩展）。
   - **调用点侧闭合**：若只扩入口形参而不要求调用点提供对应位，会把函数内寄存器读转嫁成调用点 unknown。因此在调用边界同步将 callee 入口需要的位反馈回调用点 `call_in`；跨函数活跃性传播随之成为**双向单调 worklist 不动点**（caller → callee 传 `LiveOut`，callee → caller 传入口/透传活跃性），保证接口值在调用边界两侧闭合。

## 9. 已知边界与后续收口项

- **未知外部 `long double` 返回启发式**：调用后同时读 `XMM0` 和 `ST0` 的 `long double` 外部函数可能误选 `XMM0`；外部 libm `long double` 原型（`sqrtl`/`round`）、`complex long double` 返回及多 `long double` 结构体返回押后。

## 10. 接口的两种模式与实测基线

2026-11-25 的实测否定了早期“接口激进、事后裁剪”的方向：全量 `MayBeDefined` 初始活跃位会把返回 struct 撑大，aggregate 整块转发让使用闭包把接口图连成大分量（hexx64 寄存器读 5,737 → 23,689）；“从 clone 里发现残读再注入入口形参”没有 feed 检查（5,719 → 22,057）；事后把已有形参 demote 也是负优化（5,719 → 7,449）。所以接口分两种模式：**默认模式**按被观察位与活跃性建通道；**sound 模式**（`sound = true`，默认关）保留保守载体，只作论文对照。

### 10.1 默认模式（`sound=false`）

1. **槽位起点约束**：参数和返回槽都必须从 bit 0 开始。如果只有 `8..32` 这种中段被观察位，函数体内保留一次寄存器读（`range_entry`，保留寄存器/位段/位置），不构造中段窄形参（如 `i24 R9.arg`）去强迫所有调用点拼凑。
2. **返回槽按活跃性建**：只建 `LiveOut ∩ MayBeDefined`；`MayBeDefined=0` 的位由 caller 保留 pre-call 值，不建返回槽。混合位（`MayBeDefined=1 && MayBeEntry=1`）的入口值由 `ReturnEntryMask = LiveOut ∩ MayBeEntry ∩ MayBeDefined` 并进入口形参。
3. **入口形参按 `(EntryDemanded ∩ MayUseEntry) | ReturnEntryMask` 建**：不做无来源扩张；未逃逸 `notdec_stack.native` 帧槽按使用闭包传播，直接在分析阶段排除死保存。
4. **边界保持寄存器读**：未知外部 / 间接调用后的非 ABI post-state 是信息缺失边界，宁可留寄存器读也不落 `notdec.unknown`（值优先级：接口值 > 寄存器读 > unknown）。
5. **未知外部与间接调用参数按调用点证据推断**（`Local` 前缀 + vararg 尾参，不用“假设读全部 ABI 输入”的保守策略——后者会把 8 个向量参数寄存器也当成输入，hexx64 实测 ZMM 的 `call_effect_mixed` unknown 86,254 条、IR 228 MB）。

**第 7 代默认单引擎全量实测基线（2026-12-26，`c4dc65b`）**：

全部产物经 LLVM 22 `llvm-as` + `opt -passes=verify` 校验通过（退出码 0）。`fortune` / `python` / `vim` 从 `001-stack-frame-rewrite-after.bc` 快照起跑（`--start-stage local-register-ssa`）；`gcc13` / `gcc13-aarch64` / `msvc2022-x64` / `clang22` 为完整端到端 clean 评测：

| 基准套件 | 规模 / 校验 | 残留寄存器读（audit） | unobserved | unknown | 关键对比（vs 旧主线 `main`/`fa11fa5`） |
|---|---|---:|---:|---:|---|
| `fortune` x86_64 | 1/1 verify OK | **0** | 0 | 0 | `local-register-ssa 0.08s`，0 读对齐 |
| `python`（大样本） | 1/1 verify OK | **851** | 42 | 0 | 相对 `main`（4,849 读 / 3,712 unobs）**-82.5% 读 / -98.9% unobs**，`local-ssa 98.03s` |
| `vim`（大样本） | 1/1 verify OK | **537** | 1 | 0 | 相对 `main`（38,602 读）**-98.61%**、相对 `fa11fa5`（58,977 读, 538s）**-99.09% / 7.4× 提速**（`local-ssa 72.49s`） |
| `gcc13` coreutils | **428/428** verify OK | **857** | 0 | 4 | 相对 `main`（1,300 读）**-34.1%**，优于一阶段基线（990 读）-13.4% |
| `msvc2022-x64` | **165/165** verify OK | **6** | 0 | 0 | 相对 `main`（8 读）**-25.0%** |
| `gcc13-aarch64` O1 | **106/106** verify OK | **57** | 0 | 0 | `external=0`、`vararg=0`、`poison=0` |
| `clang22` smoke-14 `sem-equiv` | **56/56** verify OK | **87** | 8 | 0 | Alive2 `EQ=1711`（较一阶段 `+16`）、`TIMEOUT=1621`（`-29`）、**0 例 `EQ→NEQ` 回归**（修复 `Os/expr:c_strcasecmp` 为 `EQ`） |

*历史对照（第 6 代初期，2026-12-02）*：`fortune x86_64` 0 读（0.58s）、`fortune i386` 19 读（0.63s）、`hexx64` 306 读（113.15s，0 unknown，0 vararg/ZMM）。

### 10.2 sound 模式（`sound=true`，论文对照）

目标：不拒绝载体、不裁剪通道，接口只多不少；用接口规模换“值来源显式”。

1. **中段位段也建形参**：去掉“`paramMask` 必须从 bit 0 开始”的限制；能收成单段 range 的用 `iN@offset`，掩码有洞退回整寄存器槽。
2. **carrier-first**：内部函数所有 `MayBeDefined` 的 **scalar** 位先当 `LiveOut`（`InitializeAllWrittenLive`），返回槽/入口形参只多不少。>64 位的向量寄存器例外：512 位整块转发会把每个调用点撑成巨大向量槽（实测 8.6 万条 ZMM unknown、IR 228 MB）。
3. **不裁剪**：写模块标记 `!notdec.sound`，`interface-pruning` 见到直接跳过。
4. 未知外部参数仍按调用点证据推断（同默认模式）。

旧路径对照数据（2026-11-28，`hexx64`，`--start-stage register-elimination`）：默认模式 13,601 形参 / 5,652 返回字段 / 2,744 读 / 23 unknown / 54 MB / 250 s；sound 模式 14,151 形参 / **47,871 返回字段** / **49,204 读** / **30 unknown** / **115 MB** / 214 s（`R9` 活跃性图从 `nodes=1245 sources=10 pass_through=1000` 膨胀到 `nodes=3904 sources=3020 pass_through=68`）。

结论：sound 模式是接口规模的**上界参考**，不是更好的产物；默认模式的启发式正是把它收回来的部分。两者共用同一套效应事实/活跃性框架。
