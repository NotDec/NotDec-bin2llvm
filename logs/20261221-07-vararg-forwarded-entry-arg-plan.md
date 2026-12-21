# 外部 vararg 入口转发实参在 Phase 2/3 丢失修复规划（2026-12-21）

## 1. 根因分析（覆盖 `clang22/Os/stat :: out_string` & `out_uint` 2 处 `external_call_ub`）

- 机器码（`Os/stat` `out_string@0x5e5b` / `out_uint@0x5e91`）：函数入口把第 3 个形参 `RDX` 保存到 callee-saved `RBX`（`mov %rdx, %rbx`），调用 `make_format` 后恢复回 `RDX`（`mov %rbx, %rdx`），最后 `jmp __printf_chk@plt`。
- **Phase 1 已正确识别**：`lib/passes/register/RegisterExternalShapes.cpp:938-955`（`acceptsVarArgTail`）接受 `ForwardedEntry && CallerInput`，`FunctionBuilderSsa.cpp:1542-1554` 正确发出了 `call_in RDX = %RDX.entry`（在 `002-local-register-ssa-after.bc` 中完整存在）。
- **Phase 2/3 误滤**：
  1. `lib/passes/register/NativeRegisterDemandAnalysis.cpp:3428-3462`：对已知外部 vararg 函数（`__printf_chk` 固定 2 参 + vararg），Phase 2 `externalShapeForCall` 只返回固定 2 参，随后 `:3448-3455` 用 `isNativeLocalDefinitionValue(boundary->Value, boundary->Global)` 过滤尾参；而 `RegisterSignatureSlots.cpp:1341-1366` 对 `Argument` 和同寄存器 `notdec.reg.entry(@RDX)` 返回 `false`，导致 `%RDX.entry` 不入队 → `EntryDemanded[RDX] = 0` → `out_string`/`out_uint` 丢失第 3 形参。
  2. `lib/passes/register/NativeRegisterInterfaceRewrite.cpp:4011-4017`（`appendVarArgTails` externalCallee 分支）再次用 `isNativeLocalDefinitionValue` 过滤，同样丢弃经 Phase 1 校验通过的同寄存器入口转发实参。

## 2. 修复方案与 Soundness 护栏

本工单属于**纯 C++ bug 修复**（修补 Phase 1→2→3 信息传递断层，不增减 `Arch2.md` 分析阶段）：

1. **Phase 1 透传校验标记（`RegisterExternalShapes.cpp` + `FunctionBuilderSsa.cpp` + `NativeLocalRegisterSSA.cpp`）**：
   - `inferExternalCallShapes(..., bool annotateVarArgTailInputs = false)` 仅在 Phase 1 (`NativeLocalRegisterSSA`) 传入 `true` 时，将逐调用点由 `acceptsVarArgTail` 接受的全部 vararg 尾参槽（覆盖经 callee-saved 转发后在 Phase 1 落为 `LocalDefinition` 或 `ForwardedEntry && CallerInput` 的合法尾参）经临时 `!notdec.vararg_tail_inputs` 交接给 `FunctionBuilder`，后者只为这些已接受尾参槽发出的 `call_in` 挂 `!notdec.vararg_forwarded_entry !{}`，并在 Phase 1 结束、Phase 3 `finalize` 与 `NativeRegisterFinalCleanup` 三处彻底清理临时 metadata（legacy `register-elimination` 路径传 `false`，绝不残留）。
   - **Soundness 护栏**：未触碰的普通入口寄存器（如 `open(path, 0)` 中完全未触碰的 `RDX`）从未进入 Phase 1 的 `acceptsVarArgTail` 尾参集合，因此绝不会带上该 metadata，不会把无关入口寄存器拖成假 vararg！
2. **Phase 2 消费标记（`NativeRegisterDemandAnalysis.cpp:3448-3455`）**：
   - 在已知外部 vararg 调用点的尾参观察循环中，除 `isNativeLocalDefinitionValue(boundary->Value, boundary->Global)` 外，若 `boundary->Call->getMetadata("notdec.vararg_forwarded_entry") != nullptr`，同样允许作为 vararg 尾参入队观察（将 `RDX` 拉入 `EntryDemanded`）。
3. **Phase 3 消费并清理标记（`NativeRegisterInterfaceRewrite.cpp:4011-4017`）**：
   - `appendVarArgTails` 的外部 vararg 分支放行带 `!notdec.vararg_forwarded_entry` 标记的 `call_in`（即使其值经入口形参替换后变成了 `Argument` 或同寄存器 `entry`）；
   - 重写完成后（`call_in` 删除时自然消失，亦确保最终 IR 不残留 `!notdec.vararg_forwarded_entry`）。
4. **单元测试（`tests/native_register_vararg_test.cpp` 或 `tests/native_register_interface_test.cpp`）**：
   - 正例：构造 `mov %rdx, %rbx; call helper; mov %rbx, %rdx; call __printf_chk`（外部已知 vararg + 入口 `RDX` 转发），验证函数签名保留 3 个形参且 `__printf_chk` 传入第 3 实参；
   - 负例：构造 `open(path, 0)` 场景（未触碰 `RDX`，不带 `!notdec.vararg_forwarded_entry`），验证不会把未触碰的 `RDX` 拖成第 3 实参或形参。

## 3. 允许修改文件白名单
- `lib/passes/register/FunctionBuilderSsa.cpp`
- `lib/passes/register/NativeRegisterDemandAnalysis.cpp`
- `lib/passes/register/NativeRegisterInterfaceRewrite.cpp`
- `lib/passes/register/RegisterExternalShapes.cpp` / `lib/passes/register/RegisterEliminationInternal.h`（仅按需）
- `tests/native_register_vararg_test.cpp` / `tests/native_register_interface_test.cpp` / `tests/native_register_demand_test.cpp`

## 4. 验收与复审记录
- **复审修订**：首轮独立复审指出 legacy `register-elimination` 路径会残留 `!notdec.vararg_tail_inputs`；已通过 `annotateVarArgTailInputs = false` 默认参数仅在 Phase 1 挂载，并将两个临时 metadata key 加入 `NativeRegisterFinalCleanup` 兜底表，同时补充三阶段 `open(path, 0)` 负例与 legacy 不残留断言。
- **单元测试**：`native_register_vararg_test`（81/81）、`native_register_demand_test`（93/93）、`native_register_interface_test`（104/104）全部 PASS（退出码 0）。
- **定向语义复验（`clang22/Os/stat`）**：
  - `out_string` (`FUN_5e5b`)：`NEQ (external_call_ub)` → **EQ** (`0.05s`，`/tmp/wt3-stat-verify/sem_equiv/sem_equiv.json`)
  - `out_uint` (`FUN_5e91`)：`NEQ (external_call_ub)` → **EQ** (`0.04s`)
  - 最终 `out.ll` 通过 LLVM 22 `llvm-as` + `opt -passes=verify`，临时 metadata 残留计数为 **0**。
