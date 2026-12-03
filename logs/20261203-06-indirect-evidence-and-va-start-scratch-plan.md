# 20261203-06 间接调用实参通道保留与 `va_start` 临时寄存器清理

## 用户原始 Prompt

> 继续按照之前的方式推进试试修复剩下的问题吧
>
> （承接 2026-12-03 首轮分析：先追根因、每次修复单独建规划文件到 `logs/`、交由 `dsh` 在双 worktree 并行实施，分级验收后再统一跑全量里程碑。）

---

## 1. 问题根因

本计划同时解决 Phase 1（`local-register-ssa`）中两个独立的、正交的小根因：

### 根因 A：`FUN_161400:%RDX.arg.gap_read`（纯静态与 hints 均残留，且导致间接调用丢失真实第 3 实参）
- 在 `FUN_161400` 的 `bb_161620` 中，间接调用 `call void %188()` 已带有 `!notdec.indirect_inputs = !{!"inputs=R,RDI,,0,0,0,0,64,0;R,RSI,,0,0,0,0,64,0;R,RDX,,0,0,0,0,64,0"}`。
- 调用前指令为 `movzx edx, dl`（`%DL = partial_read(RDX, 0); %187 = zext i8 %DL to i32; partial_write(RDX, %187, 0); partial_write(RDX, 0, 32)`）。
- 经追踪，前驱块 `bb_1615c6` 中编译器用 32 位 `or edx, eax; xor edx, 1` 计算布尔值，虽然低 8 位 `DL` 纯属本地计算，但高 24 位夹带了更早调用 `@FUN_156ed0` 的 `RDX.call_out`，因此 `isCallClobberDerived(%187, @RDX)` 返回 `true`。
- 计划 3（`ea24e23`）已在 `pruneClobberDerivedCallEvidence` 中为 `!notdec.indirect_inputs` 通道放行了 `isIndirectArgumentChannel`，但**遗漏了 `FunctionBuilder::emitLocalCallEvidence`**（[FunctionBuilderSsa.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/register/FunctionBuilderSsa.cpp#L1512-L1524)）：
  ```cpp
  if (!internalArgumentChannel && !externalFixedArgumentChannel &&
      isCallClobberDerived(value, unit->Global)) {
    continue;
  }
  ```
- 导致 `RDX[0:32)` 在 `emitLocalCallEvidence` 阶段就被直接丢弃（只发了 `RDX[32:64) = 0`），Phase 3 建第 3 实参时找不到低 32 位 `call_in`，只能落 `%RDX.arg.gap_read` 并向间接调用传递错误值。
- 实际上，进入 `else if (indirectInputs != nullptr)` 分支时，`wanted` 完全由 `*indirectInputs` 填充（每个槽都是已确认要物化的间接调用实参），必须与 `pruneClobberDerivedCallEvidence` 一致免于 `isCallClobberDerived` 过滤；发齐 `call_in` 后，下游被观察位与 `InstCombine` 会自动消掉无用的 `RDX[8:32)` 仅保留真实 `zext i8 %DL to i32`。

### 根因 B：`FUN_2ad560:%RSP.entry`（纯静态下残留，原本需要 `--semantic-hints` 手工覆盖间接调用点）
- `FUN_2ad560` 是标准 SysV 变参函数（含完整 GP + XMM 保存区），在 `bb_2ad5e8` 内联展开 `va_start(ap)` 后立即做间接调用 `call void %30(rdi, rsi, &va_list)`：
  ```llvm
  %RSP66 = load i64, ptr @RSP
  %unique_6b00_886 = add i64 %RSP66, 240        ; lea rcx, [rsp+240] (overflow_arg_area = RSP.entry + 8)
  store i64 %unique_6b00_886, ptr @RCX          ; 仅作 va_start 临时寄存器中转
  ...
  store i32 16, ptr %notdec_stack.native.ptr156 ; va_list.gp_offset
  store i32 48, ptr %notdec_stack.native.ptr157 ; va_list.fp_offset
  store i64 %unique_6b00_886, ptr %notdec_stack.native.ptr158 ; va_list.overflow_arg_area
  call void %30()
  ```
- `NativeVarArgRewrite::applyPlan`（[NativeVarArgRewrite.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/vararg/NativeVarArgRewrite.cpp#L957-L978)）在计划 4（`679209a`）中仅对 `window.IntegerOnly` 收集了 `deadOverflowValues` 并调用 `eraseDeadValueChain`，既未覆盖标准 SysV `va_start` 窗口，也未清理伴随 `overflow_arg_area` 产生的**同块临时寄存器写入** `store i64 %unique_6b00_886, ptr @RCX`。
- 该残留的 `store @RCX` 在 `call void %30()` 之前从未被任何指令读取，却让 `collectIndirectCallInputs` 误把 `RCX = RSP.entry + 8` 推断成第 4 个实参，从而把 `%RSP.entry` 拉进了最终 IR。
- C/C++ 源码不可能把 `va_list.overflow_arg_area`（调用者栈帧地址 `RSP.entry + 8`）作为用户实参传给回调；该 `store @RCX` 是 `va_start` 序言自身的编译产物，应随 `overflow_arg_area` 字段 store 一并清理。

---

## 2. 修复方案

修改文件（严格限定 4 个文件）：
- [FunctionBuilderSsa.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/register/FunctionBuilderSsa.cpp)
- [NativeVarArgRewrite.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/vararg/NativeVarArgRewrite.cpp)
- [native_register_localssa_test.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/tests/native_register_localssa_test.cpp)
- [native_register_vararg_test.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/tests/native_register_vararg_test.cpp)

### 步骤 2.1：`FunctionBuilder::emitLocalCallEvidence` 豁免间接调用实参通道
- 在 [FunctionBuilderSsa.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/register/FunctionBuilderSsa.cpp#L1512-L1524) 中，添加：
  ```cpp
  bool indirectArgumentChannel = indirectInputs != nullptr;
  if (!internalArgumentChannel && !externalFixedArgumentChannel &&
      !indirectArgumentChannel &&
      isCallClobberDerived(value, unit->Global)) {
    continue;
  }
  ```
- 保证当调用点已解析出 `indirectInputs` 时，`emitLocalCallEvidence` 与 `pruneClobberDerivedCallEvidence` 对间接调用实参通道的保留策略完全一致。

### 步骤 2.2：`NativeVarArgRewrite::applyPlan` 清理所有 `va_start` 的 `overflow_arg_area` 临时寄存器写入与死地址链
- 在 [NativeVarArgRewrite.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/vararg/NativeVarArgRewrite.cpp#L957-L978) 中：
  1. 去掉 `if (window.IntegerOnly)` 的窄限制：对**所有** `VaListWindow` 的 `window.FieldStores`，只要 `frameSlot(storeInst->getPointerOperand())` 的偏移等于 `window.GpOffset + 8`（即 `overflow_arg_area` 字段），都收集 `(storeInst->getParent(), storeInst->getValueOperand())` 到 `deadOverflowValues`。
  2. 新增保守安全检查 `eraseDeadOverflowScratchRegStores(llvm::BasicBlock *block, llvm::Value *overflowValue)`：
     - 收集 `overflowValue` 的所有同块 `StoreInst *regStore` 用户，满足：
       - `regStore->getValueOperand() == overflowValue` 且非 volatile/atomic；
       - `regStore->getPointerOperand()` 指向带有 `!notdec.register` metadata 的全局寄存器 `@REG`；
       - `@REG` 为 x86-64 caller-saved 临时整型寄存器（`RAX`、`RCX`、`RDX`、`RSI`、`RDI`、`R8`、`R9`、`R10`、`R11`；排除 `RSP`/`RBP` 及 callee-saved 寄存器）。
     - 判定 `regStore` 是否安全可删（`overflowScratchStoreIsDeadAfter(*regStore, *regGlobal)`）：
       - 沿着 `regStore` 之后做有界正向扫描（先扫同块后续指令，再按需做有界 CFG BFS，上限 256 块）：
         - 遇到读取 `regGlobal` 的 `LoadInst` 或 `notdec.partial_read`（显式读取）：返回 `false`（保守保留！）；
         - 遇到全宽覆盖写入 `regGlobal` 的 `StoreInst`：该路径终止（安全）；
         - 遇到普通外部/间接/内部 `CallBase`（非 `notdec.*`/`llvm.*` 辅助调用）：因为 `@REG` 是 caller-saved 临时寄存器且其值仅为内部 `va_start` 的 `overflow_arg_area`，不可能作为合法实参或跨调用保留，该路径终止（安全）；
         - 遇到 `ReturnInst`：若 `@REG` 不是 `RAX`，该路径终止（安全）；若为 `RAX`，保守返回 `false`；
         - BFS 超限时保守返回 `false`。
     - 安全时删除 `regStore`。
  3. 随后对每个 `overflowValue` 调用 `eraseDeadValueChain(overflowValue)`，彻底回收 `add %RSP, frame_size` 与 `load @RSP`。

### 步骤 2.3：补充单测与轻量验收
- 在 `tests/native_register_localssa_test.cpp` 增加单测：构造间接调用点（`!notdec.indirect_inputs` 包含 `RDX`），其 `RDX[0:32)` 在前驱块经过 `or i32` 混入一次先前调用的 `RDX.call_out` 高 24 位后在调用前做了 `zext i8 (trunc i32 to i8) to i32`，验证 `emitLocalCallEvidence` 保留 `RDX[0:32)` 的 `notdec.reg.call_in`（不产生丢失通道）。
- 在 `tests/native_register_vararg_test.cpp` 增加 2 个单测：
  1. 完整 SysV `va_start` 窗口通过 `lea rcx, [rsp+N]; store @RCX; store [va_list+8]` 后直接做间接调用 `call %fp()`，验证 `runNativeVarArgRewrite` 删除 `store @RCX`、死 `add %RSP, N` 和 `load @RSP`；
  2. 负例：若 `@RCX` 在 `store @RCX` 后被显式 `load @RCX` 读取，验证保守保留 `store @RCX`。
- 增量编译并只运行 `native_register_localssa_test` 与 `native_register_vararg_test`（秒级）。

---

## 3. 验收标准

- `native_register_localssa_test`、`native_register_vararg_test` 全部通过。
- 编排者微样本验证：`FUN_161400` 0 条 `%RDX.arg.gap_read` 且间接调用传入真实计算值；`FUN_2ad560` 在纯静态下 0 条 `%RSP.entry` 且间接调用只带 3 个真实实参 `(RDI, RSI, &va_list)`。
- 不引入任何新 warning 或既有单测回归。

---

## 4. 实测与验收记录

- **实现提交**：`4a47e43`（主 worktree `dsh` 实施并经 diff 审计直接提交 `main`）。
- **单测验收**：
  - `native_register_localssa_test`（含新增 `testIndirectInputLowBitsSurviveCallInClobberFilter`）与 `native_register_vararg_test`（含完整 SysV `va_start` `@RCX` 中转清理正例与显式读取负例）全绿通过；其余 4 个相关单测二进制全绿通过。
- **`fortune` 双架构回归**（LLVM 22 `llvm-as` + `opt -passes=verify` 全过）：
  - `fortune x86_64`：`WALL=0.58s`，`reads=0`，`unknowns=0`；
  - `fortune i386`：`WALL=0.64s`，`reads=11`，`unknowns=0`。
- **`hexx64.so` 全量里程碑验收**（合流后 `36118d3`，6,187 函数，LLVM 22 `llvm-as` + `opt -passes=verify` 全过）：
  - `FUN_161400` 彻底消除 `%RDX.arg.gap_read`，且 `bb_161620` 的间接调用恢复真实计算的第 3 实参 `zext i8 %RDX.range_summary_ssa81 to i64`；全量 `hexx64.so` 纯静态与 hints 下 **`sinks.indirect=0`**。
  - `FUN_2ad560` 在**纯静态**下彻底消除 `%RSP.entry`，间接调用自动恢复精确 3 实参 `call i64 %2(i64 %unique_df00_880, i64 %RSI.arg.wide, i64 %notdec_stack.native.int)`，不再需要 `--semantic-hints` 中的 `callsites` 手工覆盖。
  - 纯静态总计：`WALL=108.10s`，`reads=51`（较 `58` 再降 `7`），`unknown=0`, `poison=0`；
  - `--semantic-hints` v3（已删除 `FUN_2ad560` `callsites` 与 `FUN_28e570/590/5b0/5d0` `functions` 覆盖）：`WALL=106.07s`，`reads=5`（4 条 `.cold` EH landing pad `RSP.entry` + 1 条 `FUN_cf5c0` 结构体填充 `RDX.entry.gap_read`），`unknown=0`, `poison=0`, `unobserved=0`。
