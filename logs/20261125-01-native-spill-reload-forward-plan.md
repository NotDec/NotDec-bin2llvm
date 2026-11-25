# native spill/reload 识别与简化计划

## 用户原始 prompt

> 对，必须要专门识别Spill和reload的情况，识别出来之后就可以做简化处理了，和我们当前的逻辑融合的部分，应该不会逻辑太复杂吧

## 结论

不会太复杂，前提是把它放在 **register summary 之前** 做成一次 IR 简化，而不是塞进
`State::StackSlots`/`canTrackSavedEntryRegister` 的“寄存器保存”模型。

关键区分（已从 LLVM 源码确认）：

- **callee-saved（CSR）**：PEI + X86FrameLowering 生成 prologue/epilogue 的
  `push/pop` 或 frame-slot save/restore。SysV x64 的 CSR 是
  `{RBX, RBP, R12, R13, R14, R15}`，R9 不在其中。
- **caller-saved**：正常函数不会在 prologue 保存它。跨调用还活着的值是
  **寄存器分配器 spill 到固定栈槽**，调用后 reload 到某个寄存器（不一定是原寄
  存器）。这是值级 spill，不是寄存器保存。
- 只有 `preserve_most` / `preserve_all` / `X86_INTR` / `RegCall` 等特殊 CC 才会把
  caller-saved 加入 CSR 列表；hexx64 没有这些属性。

因此 `FUN_16afc0` 里的

```asm
mov [rsp+0x18],r9
call qvector_reserve@plt
mov r9,[rsp+0x18]
```

是 **R9 当前值的 spill/reload**，不是“保存 R9 寄存器”。后续读 R9 的来源是这个
spill 槽的值，不是 callee post-state。把它当 caller-saved 寄存器保存去扩
`StackSlots` 会绕远路。

## 识别模式

只考虑编译器会生成的正常模式：

1. **callee-saved CSR**
   - `push REG` / `pop REG`；
   - `mov [rsp+off], REG` / `mov REG, [rsp+off]`（frame slot）；
   - shrink-wrapping 时 save/restore 点可能在函数中部。
2. **caller-saved spill/reload**
   - `store V, [slot]`（slot 是固定栈槽）；
   - 中间可能有 call；
   - `load T, [slot]`；
   - `T` 被写回寄存器或直接使用。
   - 关键：槽里是 **值 V**，不是“寄存器 REG 的入口值”。
3. **排除**：
   - outgoing stack argument slot（store 给 call 当栈实参，callee 会读）；
   - 地址被取/传给未知调用的 slot；
   - volatile/atomic/partial-width 的 slot（第一版先只做 full-slot）。

## 变换

在 `runNativeStackFrameRewrite` 之后、`NativeRegisterSummary` 之前，做一次
**固定栈槽 store-to-load forwarding**：

```text
store V, slot
... call ...
%T = load slot        ->  用 V 替换 %T
store %T, @REG        ->  store V, @REG
```

效果：

- post-call 的 `partial_read @R9` / `load @R9` 消失；
- `store V, @REG` 的 origin 由 V 决定：如果 V 是入口 R9，就是 Entry；如果是本地
  值，就是 Local；如果是上一次调用结果，就是对应来源。这样 summary 的
  `MayNonEntry`/`ExitDemand` 不会再凭空造 R9 返回槽；
- save 点的 `load @R9` 仍可能保留，但它是 **调用前** 的读，由现有 entry/param/
  返回槽逻辑处理，不再是 caller-saved post-state。

第一版只做同一支配范围内、同一 slot、中间无 store/可能写该 slot 的调用；跨块用
支配树 + 简单 alias 检查扩展。

## 与当前逻辑的融合

- 复用 `StackSlotKey` / `fixedStackSlot` / `NativeStackAddressAnalysis` 的槽位
  归一化（`RegisterSummaryRewrite.cpp:144`）。
- 复用 ABI stack input 信息排除 outgoing argument slot
  （`callsiteStackSlot` / `StackSlotOrigins` 已经区分 call-arg evidence）。
- 复用 `native_frame.keep` 的位置，但把它当 marker 而不是真实 escape；其他把
  alloca/GEP 传给未知调用的 use 才阻止 forwarding。
- `State::StackSlots` / `canTrackSavedEntryRegister` / `restoreRegister` **不动**：
  它们继续只服务 callee-saved CSR；caller-saved spill 不再走寄存器保存模型。
- summary / builder 不需要新 API；它们看到的是已经简化后的 IR。
- `NativeStackFrameCleanup` 后续会清掉变死的 spill store/load，不需要新逻辑。

## 复杂度与风险

主要工作量不在“和寄存器消除融合”，而在**槽位判定**：

1. 槽位身份跨 call/栈调整：复用 `StackSlotKey`，不要自己按 RSP 原始偏移算。
2. outgoing argument vs spill：用 ABI stack input 排除；不能只看“call 前有 store”。
3. escape：`native_frame.keep` 是整帧 marker；只对“常量 GEP、只在本函数 load/store、
   没传给其他调用”的 slot 放行。
4. 多路径/多次写同一 slot：第一版要求 store 支配 load 且中间无同 slot store；
   不满足就跳过。
5. 部分宽度：第一版只做整槽 i64 store/load；partial 留后面。
6. 归因：forward 后 metadata 保留在 V 上，不要给新值挂 `call_effect_read`。

## 验证

- 单测：构造 `store V, slot; call; load slot; store @R9`，确认 reload 被 V 替换、
  `partial_read @R9` 不产生。
- `FUN_16afc0`：R9 后续读消失、R9 返回槽消失、返回值回到 RAX。
- hexx64：寄存器读应下降（after_call 类），unknown 不升，verify ok。
- fortune x86_64/i386 / ctest 20/20。
- 性能：只在 summary 前多一遍局部 IR 扫描，避免每函数复杂 alias 分析。

## 实施顺序

1. 写独立的 `forwardSpillReloads(module, abi/stack info)`，先在单函数内做
   full-slot、同支配、无 escape 的 forwarding。
2. 接入 `runNativeRegisterEliminationImpl`，位置在
   `runNativeStackFrameRewrite` 之后、`runNativeRegisterSummary` 之前。
3. 用 `NOTDEC_TRACE_SPILL` 统计识别/跳过原因。
4. 验证 `FUN_16afc0` 和 hexx64，再扩跨块/partial。

## 方案对比：IR spill/reload 转发 vs. call 标记 preserving R9

### call 标记（不推荐作为主方案）

给调用点挂 `!notdec.preserve.r9`，让 summary/builder 认为这次 call 保留 R9。

问题：

- **call 本身不保存 R9**。保存/恢复是调用点周围的显式 load/store；marker 是对周围代
  码的假设，不是 call 的属性。
- restore 可能是条件路径、可能 reload 到**不同寄存器**（spill slot 是值，不是寄存
  器）；marker 会把这些情况判错。
- 没有 call 的 spill/reload（纯寄存器压力）覆盖不到。
- 不会消除 IR 里的 stack 往返；`MayNonEntry`/`ExitDemand`/返回槽仍可能错，需要再
  加 exit 侧特判。
- metadata 是假设，后续 CFG 变换/内联/复制 call 后可能失效。

### IR spill/reload 转发（推荐）

识别 `store V, slot` + `load slot`，把 load 替换成 V。

优点：

- 证明式：只依赖实际 store-to-load 链，不假设 call 语义。
- 覆盖同寄存器/不同寄存器 reload、无 call 的 spill、callee-saved save 的值转发。
- 直接消除 stack 往返，summary/builder 看到的是普通 SSA 值。
- 修 provenance：store back 到 @REG 的值来源变成 V，而不是 Local/CallClobber。

补充：store back 的 origin 是 Entry 时，summary 的 store 处理不能只
`writeRegister`（会把 MayNonEntry 置 true），应走 `restoreRegister`/恢复
`MayEntry` 的路径，否则 R9 的返回槽仍可能被建出来。这是一个小的 store-handler
修改，不需要扩展 `StackSlots`。

结论：主方案用 IR forwarding；call 标记最多作为诊断 metadata，不作为 source of
truth。

## 实现结果（2026-11-25）

实现文件：

- `include/notdec-bin2llvm/passes/stack/NativeSpillReloadForward.h`
- `lib/passes/stack/NativeSpillReloadForward.cpp`
- `tests/native_spill_reload_forward_test.cpp`
- `NativeRegisterElimination.cpp`：`runNativeStackFrameRewrite` 之后、
  `NativeRegisterSummary` 之前调用；`EnableRewrite` 时才改 IR。

第一版范围：

- 只处理 `notdec_stack.native` 帧内（`NativeFrame`）的固定槽；
- 同基本块；
- store 的值必须是寄存器值（`load @REG` / `notdec.partial_read.*` /
  `!notdec.register.access`）；
- load 必须被 `store` 回寄存器 global（reload）；
- 帧对象逃逸（除 `native_frame.keep` 外传给 callee、作为值存内存、返回）时整个函数跳过；
- 类型必须完全一致；volatile/atomic 跳过。

效果：

- `ctest` 21/21（新增 `notdec.native_spill_reload_forward`）。
- fortune x86_64：0 寄存器读、0 unknown、verify ok。
- hexx64：
  - 寄存器读 5,166 → **5,128**（local 4,680 + boundary 448），−38；
  - unknown 21，verify ok；
  - IR 指令 1,052,397 → 1,043,213。
- `FUN_16afc0` 的 `qvector_reserve` save/restore 已转发（trace 中
  `unique_df00_83121 -> unique_6b00_83107`），这条链上的 post-call R9 读消失。

## 未解决：R9 返回槽仍在

`FUN_16afc0` 仍返回 `i24`，`!notdec.register.returns` 仍是 R9 bit 8..24。
原因不是这次 save/restore，而是其它路径的 post-call R9 值：

- `bb_16bfae` 的 `%R9.range_summary_ssa315` phi 一方面来自 entry R9，另一方面来自
  `bb_16c220` 的 `%R9.call_read2699/2698`（另一个 `qvector_reserve` 调用后的
  R9，无 save/restore）。
- 该 clobber/return 值进入 R9 返回槽，调用者再读 R9，形成 `ExitDemand`。
- 这说明返回槽判据仍需要“出口值是否有定义”的 provenance：`MayNonEntry &&
  ExitDemand` 会把纯 CallClobber 的位也建返回槽。这是下一步，不应由 spill
  forward 单独解决。

## 后续

1. 返回槽判据：区分 Local/Entry 定义与 CallClobber；只有确实有定义的出口位才建
   返回槽（至少不能只由 clobber placeholder 支撑）。
2. 跨基本块 spill/reload：第一版只做同块；如果 hexx 剩余 after_call 读里有跨块
   spill，再用支配树扩展。
3. 如果返回槽判据修好，再评估 R9 返回槽和 after_call 读的最终下降。
