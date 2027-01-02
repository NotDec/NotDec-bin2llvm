# 静态分析与寄存器消除架构（bin2llvm）

## 1. 目标与核心问题

反编译前端将机器码经 Ghidra Sleigh p-code 提升为 LLVM IR 时，CPU 寄存器以 **LLVM 全局变量**（`@RAX`、`@RSP`、`@XMM0`、`@ST0` 等）表示，重叠子寄存器访问通过 `notdec.partial_read` / `notdec.partial_write` intrinsic 表达。若直接保留全局寄存器读写，函数边界隐式藏在全局状态中，既看不出参数与返回值，也阻碍后续分析与优化。

**寄存器消除**的目标是将全局寄存器访存还原为标准 LLVM SSA 值、函数参数与返回值，使产物恢复正常、语义等价的 LLVM IR。

术语规范见 [Terms.md](Terms.md)。本文只描述现行架构与设计准则。

---

## 2. 完整流水线总览

```text
ELF / PE 机器码
  -> Phase 0: 装载与地址分辨（NativeLinkedImage + NativeAddressResolver）
      模拟 PT_LOAD 装载、.bss 补零、PT_GNU_RELRO、动态重定位、PLT/GOT
      投影唯一地址分辨表（RELRO 槽标 IsRelroImmutable）
  -> 前端提升（Sleigh p-code -> PcodeToLLVM）
      子寄存器读写展开为 notdec.partial_read / notdec.partial_write
      x87 ST0/ST1 窗口展开；同块内重复寄存器读 CSE
  -> instcombine (early_cse=false)
  -> stack-frame-rewrite（NativeStackFrameRewrite + NativeStackPadSlot）
      可证明为本地栈帧的 RSP/RBP 访问转为 notdec_stack.native alloca
      复用与 NativeVarArgRewrite 统一的只读 pre-frame SysV 变参检测与精确栈实参上界证明（ExactUpperBound），识别并清理栈对齐补位槽（含序言对齐补位扫描严格截断于非 push `@RSP` 写/非寄存器 push/内存写/原子/调用及传出实参区反向撤销防御、经不可恢复中止类 noreturn 支路的 callee-saved 死 pop 回收与前向优先双向槽可达性判定）
      与 register/ 共享只读基础模块 NativeFrameUtils（本地帧 alloca 分类、`native_frame.keep` 与寄存器全局识别/命名/元数据匹配权威判定、常量帧偏移与仿射整数表达式分解、溢出安全字节区间重叠、Phase 1–3 原生/DRAP 对齐帧调用点栈形参偏移映射、函数级单地址空间线性快检与迭代式跨 AS 表达式检验含 GEP 全下标遍历、帧逃逸与安全低区、无损位重组剥离）
  -> Phase 1: local-register-ssa（NativeLocalRegisterSSA）
      1. 外部与内部 noreturn 传递闭包不动点截断（truncateKnownAndDerivedNoReturnCalls）
      2. 栈 canary 清理；寄存器指针 PHI、x87 窗口、浮点控制寄存器（fpcr/fpsr/MXCSR）规整
      3. 变参序言恢复（NativeVarArgRewrite + 重类型化变参函数）与 spill/reload 跨块前向
      4. 毫秒级粗粒度 Mod/Ref 预扫（computeQuickRegisterPreScan）
      5. 逐函数按位区间构建局部 range SSA + 符号边界（entry / exit / call_in / call_out + !notdec.callsite）
      6. 局部 SSA 调用点证据提取（collectLocalSsaExternalCallsiteEvidence）-> 未知外部/间接形状推断
         -> 两阶段候选 call_in 裁剪（外部/间接 + 内部 vararg 固定前缀）
      7. 局部 LLVM 化简（InstCombine + BDCE + InstCombine + SimplifyCFG）
      8. 稀疏 SCC 结构效应与出口来源摘要求解（NativeLocalSsaEffectSummary -> !notdec.register.summary）
  -> Phase 2 & 3: register-interface-rewrite（NativeRegisterInterfaceRewrite）
      1. 只读跨函数被观察位与双向活跃性分析（NativeRegisterDemandAnalysis）
         - 显式双级硬度（Hard / Soft）单调传播 + ABI-First 分层通道（Tier 1 / Tier 2）
         - 未逃逸帧槽使用闭包与逃逸追踪 + 非 ABI caller-saved 条件入口局部阻断
      2. 内部/外部/间接函数签名 shape 构建与内部栈参数前缀精化
      3. 延后接口重建：重建函数对象（地址取用直接 RAUW，无 thunk）、重写调用点与函数体
      4. 局部化简 <-> 后置 sound 死接口裁剪（NativeDeadInterfaceElimination，!Options.Sound）
         -> 后置栈帧与晚期 canary 清理 -> 死帧保存清理 -> 临时 metadata 与死原型清理
  -> instcombine (early_cse=true)
  -> function-pointer-promotion
  -> post-rewrite-peephole
  -> jumptable-switch-index
  -> rodata-materialize
  -> final-cleanup（NativeRegisterFinalCleanup）
  -> instcombine (early_cse=true, bdce=true)
  -> erase-dead-helpers
  -> .ll / .bc
```

默认 pipeline 在 `register-interface-rewrite` 内部直接运行只读的 `NativeRegisterDemandAnalysis`；独立 `register-demand-analysis` stage 保留用于快照检查、单 stage 复现与诊断导出。Pass 顺序与参数统一通过 `--config <pipeline.json>` 控制（`--print-config` 导出默认配置、`--list-stages` 查询 stage 与参数）。

---

## 3. 核心架构：三阶段延后接口重建

寄存器消除解耦为三个阶段：**局部 range SSA 与结构效应摘要** → **只读跨函数活跃性分析** → **延后接口重建与后置裁剪**。

### 3.1 Phase 1：`NativeLocalRegisterSSA`（局部 range SSA + 证据推断 + Rich 效应摘要）

核心思想是**先建函数内按位区间的 SSA 值图并交给 LLVM 做局部化简，再在已化简的稀疏 SSA 值图上求解模块级结构效应摘要**，避免在原始未化简 CFG 上拷贝全量块状态。

1. **前置结构规范化**：
   - **传递 `noreturn` 截断**（`truncateKnownAndDerivedNoReturnCalls`）：不动点迭代截断外部已知 `noreturn`、条件非零状态 `noreturn`（如 `error(1, ...)`）、调用点 hint 以及失去全部可达 `ReturnInst` 的内部函数调用后继为 `unreachable` 并删除不可达块，防止死路径污染 callee-saved 保留性与出口值。
   - **栈 canary、变参序言、spill/reload 与向量寄存器访存规整**：先清理 `__stack_chk_fail` 死检查，规整寄存器指针 PHI 与 x87 窗口；恢复变参序言寄存器保存区为 `llvm.va_start` 并重类型化变参函数；在消除 `@RSP` 之前记录调用点 `!notdec.callsite_sp_offset`（区分普通 1 元组原生帧偏移 `!{i64 off}` 与 `NativeStackFrame` 标记的 2 元组 DRAP 对齐帧偏移 `!{i64 off, !"aligned"}`，对齐帧调用点保留既有偏移且不纳入 `dynamicSpCallsites`）；对固定栈槽执行 `forwardNativeSpillReloads`（仅删除确实完成跨块前向且无剩余 reader 的保存 `store`，绝不触碰传出栈实参槽）；随后通过 `canonicalizeVectorRegisterAccesses` 将寄存器全局（含纯寄存器指针 PHI/select，拒绝混合 RAM/寄存器指针）上的等宽 `FixedVectorType` 访存位精确规整为整宽整数访存 + `bitcast`（清除 `!range`/`!fpmath` 等类型相关 metadata），使 MMX/SIMD 等宽向量读写完整进入局部 range SSA。
   - **硬件浮点控制/状态寄存器（无条件规整）**：`canonicalizeFloatingPointControlRegisters` 在 `collectRegisterUnits` 后立即把 AArch64 `fpcr`/`fpsr` 与 x86/x86_64 `MXCSR` 的全部访存改写为 `notdec.sysreg.read.<reg>()`（`memory(inaccessiblemem: read)`）与 `notdec.sysreg.write.<reg>(iN)`（`memory(inaccessiblemem: write)`），并将其从寄存器单元移除，使线程级浮点环境既可随死读消除又保持跨调用序，绝不进入函数参数/返回值通道。
   - **特殊 ABI 寄存器**：`DF` 标志在函数入口与调用返回后按 ABI 恒为 0（`isAbiBoundaryZeroRegister`），不在调用图传播活跃性；x87 `ST0`/`ST1` 窗口展开为 80 位寄存器全局（`ST2`..`ST7` 保留在辅助库中），直接复用通用静态分析链路。

2. **按位区间局部 range SSA 与符号边界**：
   - 先执行毫秒级粗粒度 Mod/Ref 预扫（`computeQuickRegisterPreScan`），再逐函数运行 `FunctionBuilder` 将寄存器全局变量读写按精确 bit 区间（如 `RAX[0:32]`、`RAX[32:32]`、`ZMM0[0:64]`）转为 SSA 值与 PHI；`RSP`/`ESP` 等 `IgnoredRegisters` 保留普通整宽读以维持可分析栈坐标。
   - 跨函数值流此时不改任何函数签名，统一用四类符号边界节点配 `!notdec.callsite` 唯一 ID 表达：

     ```text
     entry   : %v    = call iW @notdec.reg.entry.iW(ptr @REG, i64 bitOffset)
     call_in :         call void @notdec.reg.call_in.iW(ptr @REG, i64 bitOffset, iW %pre, i64 callsiteId)
     call_out: %post = call iW @notdec.reg.call_out.iW(ptr @REG, i64 bitOffset, iW %pre, i64 callsiteId)
     exit    :         call void @notdec.reg.exit.iW(ptr @REG, i64 bitOffset, iW %val)
     ```

3. **未知外部、vararg 与间接调用证据推断**：
   - 在局部 SSA 边界图上（`NativeQuickPreScanAndEvidence`）配合 pre-SSA 轻量写标记（`!notdec.register.float_write` / `!notdec.register.explicit_copy` / `!notdec.register.consumed_local`）对候选寄存器与栈槽按来源分类：`Entry`（仅当存在真实非候选消费或固定外部实参消费时标 `CallerInput`）、`Local`、`FloatLocal`（区分真浮点写与 `movq` 整数打包）、`CallClobber`、`Mixed`。
   - **间接调用目标与跨间隙守卫消费识别**：对于间接调用（`call %reg`），直接作为 `call.getCalledOperand()` 消费的目标函数指针寄存器（如 `mov rdx, %fn; call rdx` 中的 `RDX`）、位于 `slot0` 与调用目标之间的中间 vtable/type-slot 指针加载，以及在同函数另一分支作为间接调用目标且在支配 `icmp` 中与地址比对的去虚化寄存器，统一记为 `ConsumedLocal`。当高编号槽之前存在未触碰非输入入口间隙（`ForwardedEntry && !CallerInput && !ExplicitCopy`）时，进一步阻断三类跨间隙误架桥：（a）所有入边均由 `icmp eq/ne 0` 守卫的死零 PHI（恒开，仅剥离保零 cast，不剥 `TruncInst`）；（b）默认模式（`!Options.Sound`）下由 `LoadInst` 支撑、在调用前仅被支配条件分支守卫消费且无逃逸的局部定值（适配 pre-InstCombine 位重组树、Sleigh 标志 intrinsic 及 CFG 不相交兄弟分支）；（c）默认模式（`!Options.Sound`）下，高编号浮点槽前存在未触碰 `!CallerInput && !ExplicitCopy && !ConsumedLocal` 浮点入口间隙、且所有非零段（跳过零扩展常量段，向上仅剥离非常量/非 `notdec.reg.*` 边界的 `BitCast`/`Freeze` 或标量 ≤64 位字节对齐 `Trunc`/`LShr`）已被支配该调用（同块 `comesBefore` 或可达跨块 `DomTree::dominates`）的非 volatile/atomic `store` 写入 `notdec_stack.native*` 本地栈帧时，记为 `ConsumedLocal` 阻断跨间隙架桥（无间隙跨调用 spill 真实浮点实参不受影响）。
   - **有界多级 type-slot / vtable 派发识别**（`matchBoundedVcallReceiverLoad`）：支持 2–4 层常量偏移解引用链（覆盖 C++ 2 层 vtable 与 CPython 3–4 层 `obj->ob_type(+8)->tp_as_*->slot`），严格排除 1 层结构体成员回调（`loadDepth == 1`），并强制验证 receiver 之前所有 ABI 槽均具真实实参证据。
   - 推断完成 `inferExternalCallShapes` 与 `inferIndirectCallInputs`（通过 `!notdec.external_inputs` / `!notdec.indirect_inputs` 交接，空列表显式表示 0 参；当间接调用点匹配到携带有效 8 字节倍数 `stack_arg_bytes` 且无显式 `params` 整表覆盖的 `NativeCallsiteHint` 时，经 `filterIndirectStackSlotsByStackArgBytes` 按 ABI 最小 `StackInputsInOrder` 偏移统一裁剪超出 `[baseOffset, baseOffset + stack_arg_bytes)` 的栈输入槽）后，两阶段裁剪未入选候选 `call_in`（先裁外部/间接，再对内部 vararg 目标闭包跑作用域受限的 `AbiInputsOnly` 效应求解裁剪内部 vararg 候选），随后运行 LLVM `InstCombine + BDCE + InstCombine + SimplifyCFG`。

4. **稀疏 SCC 结构效应与出口来源摘要（`NativeLocalSsaEffectSummary`）**：
   - 在已化简的局部 SSA 值图上按 CallGraph SCC 单调求解（含确定性步数/轮次收敛预算与保守回退），写入 `!notdec.register.summary`：
     - **`MayUseEntry`**：入口值在被改写前是否可能被读到（向上暴露使用，参数候选；`select` 两臂不同时计入消费）。
     - **`MayBeDefined`**：出口处可能已被本函数或其 callee 改写过的位（may-def）；补集为**直通位（through bits）**，表示调用后保留调用前值。callee-saved 保存/恢复通过非逃逸帧槽反向 worklist 与非重叠位重组 `Or`（`knownZeroBits`）识别；对经 `--semantic-hints` 声明且通过 fail-closed 冲突与非法寄存器检查的不透明调用点（间接调用或外部/未提升汇编声明，严禁覆盖已定义内部函数）`preserves` 槽，Phase 1 固化临时 `!notdec.callsite_preserves_hint` 并在效应摘要与 `MayUseEntry`/出口来源求解中统一并入直通位（`MayBeDefined = 0`）。
     - **`MayBeEntry`**：某条到达出口的路径上该位仍是入口值（补集为 must-def）。
     - **Rich 出口来源事实**（`populateLocalSsaExitOriginFacts`）：同一 SCC 引擎同步计算三类单调出口性质并持久化到摘要——`ExitOnlyNonAbiClobberOrEntry`（非 ABI 寄存器出口仅来自外部 clobber 或入口透传）、`ExitOnlyNonFloatClobberOrEntry`（浮点 ABI 输出寄存器出口仅来自已知非浮点外部 clobber 或入口透传）与 `ExitOnlySecondaryIntClobberOrEntry`（次级整型 ABI 输出如 x86_64 `RDX` / AArch64 `x1` 出口仅来自已知不写次级整型输出的外部 clobber 或入口透传）。

---

### 3.2 Phase 2：`NativeRegisterDemandAnalysis`（只读被观察位分析与双向活跃性传播）

模块按职责拆分为四个内聚单元：`RegisterDemandFrame.cpp`（帧逃逸与栈实参）、`RegisterDemandExitSources.cpp`（出口来源与条件入口阻断）、`RegisterDemandPropagation.cpp`（双级硬度单调传播引擎与 PHI 守卫剪枝）、`NativeRegisterDemandAnalysis.cpp`（摘要读取、对外入口与 shape 构建），共用内部头 `RegisterDemandInternal.h`。

1. **初始观察值与未逃逸帧槽使用闭包**：
   - 从逃逸内存 `store`、分支/switch 条件、`ret`、调用实参、`llvm.memcpy`/`memset`/`memmove` 及 `notdec.sysreg.write.*` 副作用实参、以及**无内部 caller 的根函数**的主 ABI 输出寄存器注入初始观察值：
     - 主整型输出（`RAX`/`x0`）优先；`RegisterDemandExitSources` 将已知 `void`/`noreturn` 以及仅在浮点/向量通道返回的外部原型（如 `cos`/`sin`/`pow`/`hypot`/`fmax` 或不含该整型单元的显式 `ReturnSlots`）统一识别为对主整型输出寄存器的非返回 clobber，抑制假整型返回；
     - **互斥回退至主浮点输出（`ZMM0`/`v0`，不覆盖 x87 `ST0`）**：在默认模式（`!Options.Sound`）的非变参根函数上，当主整型返回未被注入活跃性（整型输出为空或被抑制）时，若主浮点输出满足低 32 位 must-def（`MayBeEntry == 0`）、`!ExitOnlyNonFloatClobberOrEntry`、所有 bit-0 出口为严格 32/64 位标量宽度、且追溯出口值不含未知/非浮点外部 clobber 并存在未消费的正向标量浮点来源（排除 `void` 函数的 `cos()` 存表/`sqrt()` 经 `fmul` 存 RAM/`xorps` 128 位清零），按实际有效位宽注入 32 位（`float`）或 64 位（`double`）主浮点返回活跃性（`floatSlotForLiveMask` 仅在返回槽构造时允许 AArch64 128 位 `q0`/`z0`/`v0` 按 ≤64 位观察掩码收口，参数槽保持原宽）。若被内部调用者忽略返回值的导出函数需强制保留主返回值，通过 `--semantic-hints` 声明。
   - 对 `notdec_stack.native` 本地帧槽做完整 worklist 逃逸追踪；确认未逃逸帧槽的 `store` 不作为无条件初始观察值，仅当同帧存在被观察的重叠 `load` 或该槽属于后续调用点（含经 `!notdec.indirect_inputs` 保留的间接调用栈实参以及 DRAP `notdec_stack.aligned` 对齐帧上的直接/内部变参传出栈实参，通过 `expectedFrame` 严格隔离双帧混叠）传出栈实参时才反向拉入使用闭包（其中原生尾调用 `jmp` 不压返回地址，栈形参偏移按 `StackOffset` 直接映射到调用点 SP 而不减 `Abi.StackShift`），从分析阶段排除 callee-saved 死保存。

2. **显式双级硬度（Hard / Soft）与 ABI-First 分层通道**：
   - 传播引擎显式携带 `bool hard` 区分两级单调来源——**强观察（Hard）**来自直接内存写、控制流、已知原型确定实参、根函数 ABI 返回等真实语义消费；**弱观察（Soft）**来自间接调用、未知外部/vararg 尾参、`ReturnEntry` 反灌或非 ABI 扩展出口；独立维护 `HardEntryDemanded` / `HardLiveOut` 防止 Soft 观察经边界往返洗白为 Hard。
   - **标准 ABI 通道（Tier 1）**：ABI 输出寄存器及罕见改写的 `Unaffected` 寄存器按 `LiveOut ∩ MayBeDefined` 建返回槽；其中浮点 ABI 输出槽以 $O(1)$ 读取 Rich Summary 的 `ExitOnlyNonFloatClobberOrEntry` 拦截纯非浮点 clobber/入口伪返回，并对 Soft-only 观察附加混合路径护栏；次级整型 ABI 输出槽（x86_64 `RDX` / AArch64 `x1`）在默认模式（`!Options.Sound`）下以对称的 `ExitOnlySecondaryIntClobberOrEntry` 拦截纯 clobber/入口透传伪返回，保留真实 128-bit 结构体返回。
   - **非 ABI 扩展通道（Tier 2）**：非 ABI caller-saved 临时寄存器（如 x86_64 `RCX`/`RSI`/`RDI`/`R8`..`R11`）仅在同时满足 **Hard 观察 + callee must-def（`MayBeEntry == 0`）+ `!ExitOnlyNonAbiClobberOrEntry`** 时允许升格为自定义返回槽；其余位走局部阻断落边界寄存器读。

3. **非 ABI 条件路径入口局部阻断（`shouldContainConditionalNonAbiEntry`）**：
   - 默认模式下，对可改接口的内部非变参函数中的纯非 ABI caller-saved 临时寄存器（不在 `Abi.Inputs`/`Outputs`/`Unaffected`/`InternalReturnRegisters` 中，如 x86_64 `R10`/`R11`、AArch64 `x9`..`x15`），以纯只读障碍块/障碍边 BFS 检查其 `entry` 节点是否在所有到达 `ReturnInst` 的路径上必被观察。
   - 若存在绕过所有观察点（如仅经条件 `PHI` 单臂或 `select` 单臂消费）到达 `ret` 的路径，则阻断其进入 `EntryDemanded`（不建形参、不向 caller 传播 `call_in`），仅记录 `EntryObserved` 供 Phase 3 就地物化为局部寄存器读，斩断由路径相关性缺失导致的跨函数寄存器扩散。

4. **单调双向不动点与边界闭合**：
   - 沿 SSA def-use 链按位反向传播被观察位（所有位掩码只做 `|=`，配确定性步数上限保护）。
   - 在调用边界：`call_out` 的被观察位按 callee `MayBeDefined` 路由到 callee `LiveOut`，未改写位（直通位 `throughBits`，含不透明调用点经 `--semantic-hints` / `!notdec.callsite_preserves_hint` 注入的 `preserves` 位）直接回流到调用前值 `pre`；callee 返回槽中的混合位 `ReturnEntryMask = LiveOut ∩ MayBeEntry ∩ MayBeDefined`（经边界闭合判据确认所有调用点均有 `call_in` 覆盖后）并入 callee 入口形参并经 `call_in` 传回 caller。
   - 内部函数入口形参最终以 `(EntryDemanded ∩ MayUseEntry) | ReturnEntryMask` 为准。

---

### 3.3 Phase 3：`NativeRegisterInterfaceRewrite`（延后接口重建与后置死接口裁剪）

模块拆分为 `RegisterInterfaceRewriteInternal.h`、`RegisterInterfaceCallRewrite.cpp`、`RegisterInterfaceBodyRewrite.cpp`、`RegisterInterfaceCleanup.cpp` 与入口 `NativeRegisterInterfaceRewrite.cpp`：

1. **函数与调用点统一类型化**：
   - 内部函数按 shape 重建签名；地址被取走的函数直接经 `Value::replaceAllUsesWith` 替换为类型化函数（无寄存器接口 thunk）。
   - 已知原型外部函数（含栈参数）、未知外部函数（复用 `inferExternalCallShapes` 固定前缀与互斥返回槽：整型 `RAX` 与浮点 `XMM0`/`ST0` 互斥，绝不覆写已知原型）、以及间接调用（复用 `!notdec.indirect_inputs` 并与 Phase 1/2 同步按 `filterIndirectStackSlotsByStackArgBytes` 落实 `stack_arg_bytes`、观察返回槽与间接尾调用继承 caller ABI 返回槽）全部统一类型化重写；不透明调用点若携带经验证的 `preserves` 直通掩码（含 0 参空形状声明调用），在 `rewriteCallOuts` 中按 `throughMask` 直接拼接调用前值 `pre`。
   - 内部栈参数通过 `appendInternalStackParams` 与调用点连续可读前缀精化打通：调用点按 `!notdec.callsite_sp_offset` 的原生/对齐帧标识选择目标帧（`notdec_stack.native` 或 DRAP `notdec_stack.aligned`，严格核对 `Base == expectedFrame` 防止双帧混叠）并由 `NativeStackAddressAnalysis` 读取传出栈实参槽（`addressForInteger` 采用活跃递归栈 + DAG 缓存 + 256 步 fail-closed 预算并在摘要栈指针之前优先统一所有非自环入边同地址的 `PHINode`；原生尾调用 `jmp` 不减 `Abi.StackShift`，避免就地覆写入参栈槽时错位丢为 `0`），函数体将 `[ESP_entry + offset]` 替换为栈形参 `Argument*`（若某栈形参槽因后续块更宽尾调用传出 `store` 被标为 `unsafe`，仍对无前驱入口块内严格早于一切可能写内存屏障的前置同槽 `load` 做 sound 替换，防止 DAE 误裁栈形参前缀）；在尾调用成功替换后，按完整字节区间覆盖、无同槽读/别名（使用 `nativeByteRangesOverlap`，兼容经最多 4 跳无环无条件分支链抵达 `common.ret` 返回块，并允许其间仅读本地 `notdec_stack.native` 固定偏移帧槽且经 `NativeFrameUtils` 地址空间守卫验证的 callee-saved 恢复 load 穿过）与无入口 SP 逃逸（放行同地址 `EntryStackPointer` `PHINode` 及任意相对入口 SP 常量偏移的 `isEpilogueFlagOpUser` + `traceEpilogueFlagChain` 死标志链，含 `<= 8` 位标量整型 `PHINode` 汇合）的 sound 护栏清理已被消费的入口栈槽传出 `store`。
2. **后置 sound 死接口裁剪（`NativeDeadInterfaceElimination`）**：
   - 重写并局部化简后（默认 `!Options.Sound` 模式），运行纯 LLVM IR 级不动点 DRFE/DAE（与 `InstCombine + BDCE + SimplifyCFG` 交替迭代，上限 8 轮）：仅针对接口可改的内部非变参直接调用函数，通过全局最小不动点结构体返回字段活跃性分析（穿透 `phi`/`select`/`insertvalue` 转发链消除自递归与互递归死返回字段环；非单索引 `extractvalue` 用户含直接 `ret %call` 保持保守全活）删除全模块无外部观察者的结构体多返回死字段，并删除函数体内 `use_empty` 的死形参（保留普通单标量返回类型不裁为 `void`，以维持逐函数语义等价），同步按新索引重排 `!notdec.register.returns` 与 `!notdec.register.params` 元数据。
3. **收尾清理**：
   - 运行后置 `runNativeStackFrameCleanup`（含 DRAP AVX 对齐帧序言只写不读 `[RSP_entry + 0]` 返回地址保存槽及死加载链清理，以及基于 `NativeFrameUtils` 的严格零逃逸 `notdec_stack.native`/`notdec_stack.aligned` 逻辑栈对象分区与 `PromoteMemToReg` 提升——支持同地址空间 `ptrtoint + const add/sub + inttoptr` 往返且继承 `max(allocaAlign, accessAlign)`，逃逸帧严格不拆）、晚期 `runNativeStackCanaryCleanup`（统一经 `resolveFrameConstantOffset` 支持 `-fstack-clash-protection` 探测循环出口指针及 `inttoptr(add/sub*(intPhi))` 整数 PHI 形态，严格执行基于 `NativeFrameUtils::functionUsesOnlyAddressSpace` 与迭代式 `valueExpressionStaysInAddressSpace` 的地址空间一致检验、32 位有符号回绕保护与 `PHI`/`Select` 逃逸保守拦截；在移除经完整未掩码校验的 `__stack_chk_fail` 检查时，按严格单前驱/无改写/正向弹栈/caller-saved 活跃性护栏同步清理 GCC `-Os` / 冷块尾声用 1 字节 `pop <scratch>` 弹出已校验 canary 槽的虚弹栈写，保留 `@RSP` 调整并通过带槽身份证明的函数级临时交接元数据 `!notdec.canary.check_removed` 在 Phase 1 确已移除检查的函数中 sound 清理残余序言 canary 保存）与死帧保存清理，移除临时 `!notdec.callsite` / `!notdec.callsite_preserves_hint` / `!notdec.external_inputs` / `!notdec.indirect_inputs` / `!notdec.canary.check_removed` 元数据与死原型声明（不运行 `GlobalDCE`，避免库模块因仅剩元数据引用被删空）。

---

## 4. 寄存器值的表示准则（硬性）

1. **值来源优先级：接口值 > 寄存器读 > `notdec.unknown`**
   - 接口值（形参 / 返回槽 / 调用点实参）承载正常跨函数数据流；寄存器读（`load @REG` / `notdec.partial_read`）保留“寄存器、位段、位置”信息；`notdec.unknown.*` 丢失来源身份。未知值宁可保留在局部寄存器读，也不应过早退化为 `notdec.unknown`。
2. **禁用 `poison` / `undef` / `freeze(poison)` 表示未知寄存器值**
   - LLVM 优化可将 `poison` 细化为任意具体值（如 `freeze(poison)` 折为 0），静默破坏语义并丢失 `!notdec.unknown.source` 归因。凡需表达“寄存器值未知”一律使用 `notdec.unknown.*` + `!notdec.unknown.source`。
3. **边界两侧位闭合**
   - 返回槽只覆盖 `LiveOut ∩ MayBeDefined`（直通位走调用者本地值流）；混合位 `ReturnEntryMask` 同步闭合到 callee 入口形参与调用点 `call_in`，避免单边扩张制造调用点 unknown 或衍生寄存器读。

---

## 5. 默认模式与 Sound 模式

| 维度 | 默认模式（`sound = false`） | Sound 模式（`sound = true`，对照上界） |
|---|---|---|
| 槽位起点 | 参数与返回槽必须从 bit 0 开始；中段被观察位留局部寄存器读 | 允许中段位段（`iN@offset`）建形参 |
| 返回槽策略 | ABI-First 分层通道（Tier 1 常规观察 + 浮点/次级整型 `ExitOnly*ClobberOrEntry` 护栏；Tier 2 需 Hard + Must-Def + 非纯 clobber） | `InitializeAllWrittenLive`：全部标量 `MayBeDefined` 注入 `LiveOut`（>64 位向量除外），关闭次级整型护栏 |
| 条件非 ABI 入口 | Phase 2 只读阻断非必观察的非 ABI caller-saved 入口读 | 不阻断 |
| 后置死接口裁剪 | 开启 `NativeDeadInterfaceElimination` | 关闭（写 `!notdec.sound` 跳过裁剪） |
| 外部/间接参数 | 按调用点证据推断（`Local` 前缀 + vararg 尾参 + 目标/vcall 链/去虚化 `ConsumedLocal` + 跨间隙死零 PHI、`LoadInst` 支撑纯分支守卫与跨浮点间隙本地栈溢出 `FloatLocal` 阻断 + 多级 type-slot） | 关闭 `LoadInst` 支撑跨间隙分支守卫与跨浮点间隙本地栈溢出 `FloatLocal` 阻断，其余同默认模式 |

---

## 6. 实测基线与验证手段

验证工具链：
- `/sn640/NotDec/llvm-22.1.0.obj/bin/llvm-as` + `opt -passes=verify`：IR 合法性校验；
- `notdec-native-llvm <out.ll> --register-read-audit [--register-read-trace FN:%VAL]`：按终结 sink 与寄存器单位全局归类残留读并追踪跨函数 witness 路径；
- `NOTDEC_DEMAND_DUMP=<FN>`：导出单函数 Phase 2 的 `MayBeDefined`/`MayBeEntry`/`MayUseEntry`/`EntryDemanded`/`LiveOut`/`ReturnEntry` 掩码；
- Alive2 `native-sem-equiv-verify.py`：逐函数语义等价验证。

**最新实测基线（2027-01-02，全部产物经 LLVM 22 `llvm-as` + `opt -passes=verify` 通过）**：

| 基准套件 | 提交 | 校验规模 | 残留寄存器读（audit） | unobserved | unknown | 备注 |
|---|---|---|---:|---:|---:|---|
| `fortune` x86_64 | `2cb048e` | 1/1 verify OK | **0** | 0 | 0 | 全量端到端 |
| `fortune` i386 | `5afeb72` | 1/1 verify OK | **26** | 0 | 0 | `EBX=21, EDI=1, ESP=4` |
| `gcc13` coreutils | `30673cc` | **428/428** verify OK | **718** | **0** | 4 | full clean，`runs/latest`；`0-read=378/428`、`poison=0` |
| `clang22` coreutils `sem-equiv` | `8484695` | **428/428** verify OK（28,226 函数） | **291** | 2 | **0** | `20270102-8484695-clang22-all428-lift`：428/428 verify OK、`unknown=0`；相对 `7e9e788`（全量 Alive2 基线），415 件严格 alpha 等价、9 件（`cksum`/`sum`/`dir`/`ls`/`vdir`）源于 `3bd5f6a` VTable/字符串常量物化，仅 4 件（`O0/O2/O3/Os stat`）因 Phase 2 补齐间接调用栈实参观察修复了 `print_it` 第 5 实参 `%R8.arg` 误丢为 `0` 的语义缺陷；对 4 件 `stat` 独立复跑 Alive2（`20270102-8484695-clang22-stat4-sem-equiv`），`EQ=149 / NEQ=7 / TO=96 / ERR=13 / SKIP=141` 与基线逐项一致，**`0` 例 `EQ→NEQ` 回归** |
| `gcc13-aarch64` O1 | `9e3ccea` | **106/106** verify OK | **30** | **0** | 0 | full clean，`poison=0` |
| `msvc2022-x64` PE | `9e3ccea` | **165/165** verify OK | **6** | **0** | 0 | full clean，`poison=0` |
| `bench2-large` 全套 18 件（纯静态 + 全套 Sound Agent 闭环） | `df7d58c` / `8484695` | **18/18** verify OK | **591 → 195**（`-67.0%`；`8484695` 纯静态 `libavcodec 170→167`、`wolfssl 27→17`，纯静态与 Agent 两侧 `FS_OFFSET = 0`） | **2** | 0 | `runs/latest-bench2large`（`20261230-df7d58c-bench2large-all18`）：`8484695` 新增 DRAP `notdec_stack.aligned` 传出栈实参跨 Phase 1–3 传播（纯静态恢复 `libavcodec` `FUN_1c4ac0`/`FUN_5860b0`/`FUN_59a3a0` `-3` 读与 `wolfssl` `FUN_5f550` `-1` 读）及间接调用 `stack_arg_bytes` Phase 1–3 统一消费；叠加库级原型（`prototypes/ffmpeg.json` 69 项含 `avpriv_float_dsp_alloc` + `registry.json`）、sound `preserves`、`abi_return_root` 溯源、`--refine` 增量精化与 `check_hints_soundness --strict-soundness` 全套门禁及 stripped `objdump -d` 逐条二次审计后，**13/13 非零二进制**达成 **18/18 verify OK、`unmatched_hints=0`、`soundness_warnings=0`、`unknown=0`**，纯静态与 Agent 两侧全套 **`FS_OFFSET = 0`** 100% 清零，100% Sound 总残留读 **`591 → 195`（`-396` / `-67.0%`）**：`libavcodec 190→74`、`libavfilter 138→21`、`libavformat 89→19`、`libswscale 34→12`、`libavutil 18→11`、`libswresample 2→0`、`vim 48→19`、`wolfssl 28→16`、`python 18→12`、`tmux 17→8`、`libuv 4→1`、`php-ffi 3→0`、`memcached 2→2` |
| `hexx64.so` | `9e3ccea` | 1/1 verify OK（7,487 函数） | **2,762** | **0** | 0 | 含 1,300 个无调用者 `_Unwind_Resume` C++ EH landing pad（2,268 条合法父帧读）；`poison=0` |

## 7. 已知边界

- **未知外部 `long double` 返回启发式**：调用后同时读 `XMM0` 与 `ST0` 的未知 `long double` 外部函数可能误选 `XMM0`；外部 libm `long double` 原型（`sqrtl`/`round`）、`complex long double` 及多 `long double` 结构体返回暂未完整建表。
- **独立 C++ EH landing pad**：无显式调用者的 `_Unwind_Resume` 异常清理块作为独立函数被提升时，其对父帧 callee-saved 寄存器的入口读属于 ABI 边界事实，保留为局部寄存器读。
