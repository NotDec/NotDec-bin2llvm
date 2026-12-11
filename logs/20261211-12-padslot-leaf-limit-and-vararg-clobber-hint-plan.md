# 20261211-12 `Os/du` `fp80` 双 push 补位未消根因修复规划（叶函数上限与变参 clobber 提示）

## 原始用户需求

> 继续盘点剩下的即使带上agent了也无法消除的寄存器是什么问题，然后作为Reviewer修复试试吧
> 对，继续依次推进吧

---

## 1. 归属判定与精确根因（`gcc13/Os/du`，3 读 → 0）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave7-gcc13-all107-6fee5c4/cases/gcc13/Os/du`（此前 Agent 耗时 556s 仍 `3 -> 3` 零收益）。
- **归属判定**：**静态分析算法 + 语义覆盖接口消费缺失**（工具未把 `CallsiteHints.VarArgIntArgs` 接入 `externalCallClobbersWithoutReading`，且纯叶内部函数扫描上限过小）。
- **架构影响**：不增减 `Arch2.md` 分析阶段，仅修复 `NativeStackPadSlot.cpp`，符合 `workflow/Reviewer.md` 阶段 D 情况 1。

### 根因拆解

在 `gcc13/Os/du` 的 `FUN_67e7`（`bb_6a19`）中，GCC `-Os` 用两条 `push %rsi` 代替 `sub $16, %rsp` 为 `long double`（`x86_fp80`）分配 16 字节栈槽，随后 `fstpt (%rsp)` 覆写低 10 字节，在 `call FUN_6052` + `fstpt (%rsp)` + `call __sprintf_chk` + `call strlen` 后以 `pop %rdi; pop %r8` 回收 16 字节。

`NativeStackPadSlot.cpp` 中的 `identifyFp80DoublePushPads()`（行 3780–4010）已成功识别该形态并进入 `verifyReclaim` → `isDeadPadReclaim(pop %r8)` → `isRegisterDeadAfter(store @R8, "R8")`，但因以下两处原因在 `0x6a7b -> 0x6a90` 分支上保守失败：

1. **纯叶内部函数指令上限过小（`lib/passes/stack/NativeStackPadSlot.cpp:3263-3300`）**：
   - `0x6aaf` 调用纯叶内部函数 `FUN_6052`（0 个非 helper 调用、0 处读取 `@R8`），但因 x87 提升 IR 共 419 条指令，触碰 `isLeafInternalWithoutRegisterRead` 硬编码的 `count > 64` 上限而返回 `false`。
   - **修复**：将上限放宽至 `1024`，并在 `PadSlotEliminator` 内按 `(const llvm::Function *, std::string)` 缓存判定结果，避免重复扫描。
2. **`externalCallClobbersWithoutReading` 未消费 `CallsiteHints.VarArgIntArgs`（`lib/passes/stack/NativeStackPadSlot.cpp:526-550, 3247-3250`）**：
   - `0x6ad0` 调用变参外部函数 `__sprintf_chk`（固定 4 GP 实参 `RDI/RSI/RDX/RCX`，格式串 `"%.0Lf"` 不消耗任何 GP 变参，即 `vararg_int_args = 0`）。
   - `externalCallClobbersWithoutReadingInfo` 见 `proto->VarArg` 即直接返回 `false`，未检查 `Options.CallsiteHints` 是否已显式给出该调用点的 `VarArgIntArgs`。
   - **Sound 修复**：在 `PadSlotEliminator::externalCallClobbersWithoutReading(call, reg)` 中，若静态表判定返回 `false`，检查 `findCallsiteHintForPad(call, Options.CallsiteHints)`：
     - 仅当 `isStandardExternalClobberCall(call)`、`hint != nullptr && hint->VarArgIntArgs.has_value()`、查得外部原型 `proto != nullptr && proto->VarArg && proto->ParamSlots.empty()` 且调用约定为 `""`/`"sysv"`/`"cdecl"`；
     - **绝不放行 `RAX`**（SysV x86-64 变参调用必须读 `AL` 作为 XMM 实参计数）；
     - 计算 `fixedGP`（与 `hintedCallsiteStackBytes` 同口径：有 `TypedParams` 且长度等于 `FixedArgs` 时仅当全部为可分类基础类型计数 GP；无 `TypedParams` 时按 `proto->FixedArgs` 计）；
     - 仅当 `gpArgIndex(reg) >= 0` 且 `fixedGP + *hint->VarArgIntArgs <= static_cast<uint64_t>(argIndex)` 时返回 `true`（证明该 caller-saved GP 寄存器不在本次变参调用读取的实参槽内，必被 clobber 而不被读）。

---

## 2. 工单 T1 规格（委派 `dsh` 执行）

- **工作目录**：`$WT`（`worktrees/NotDec-bin2llvm1`，分支 `fix/padslot-leaf-limit-and-vararg-clobber-hint`）
- **白名单文件**：
  - `lib/passes/stack/NativeStackPadSlot.cpp`（重点行 255–325、525–555、3245–3305、5380–5410）
  - `tests/native_stack_pad_slot_test.cpp`
- **单元测试规格**：
  1. **正例 1**：超过 64 条指令（如 ~100 条）的无非 helper 调用、不读 `@R8` 的纯叶内部函数，位于 `pop %r8` 之后、外部 clobber 调用之前 → `isRegisterDeadAfter` 成功穿透并消除补位/fp80 push；
  2. **正例 2**：变参外部调用 `__sprintf_chk` 位于 `pop %r8` 之后，且提供 `CallsiteHint(vararg_int_args=0)` → `R8`（第 5 个 GP 槽 `argIndex=4 >= 4+0`）判定为 clobber-without-read，补位/fp80 push 成功消除；
  3. **负例 1**：同正例 2，但 `CallsiteHint(vararg_int_args=1)`（`4+1=5 > argIndex=4`，`R8` 被读！）→ 保守拒绝，绝不误删；
  4. **负例 2**：同正例 2，但回收目标是 `pop %rax`（即使 `vararg_int_args=0`，SysV 变参调用仍读 `AL`！）→ 保守拒绝，绝不误删。
- **轻量验收**：
  1. `ninja -C build native_stack_pad_slot_test && ./build/bin/native_stack_pad_slot_test`（exit 0）；
  2. `ninja -C build notdec-native-llvm`；
  3. 对 `gcc13/Os/du` 用临时 hints `/tmp/t1-du-hints.json`（仅在 `FUN_67e7` `bb_6a90` `__sprintf_chk` 填 `"vararg_int_args": 0`）从 `000-instcombine-after.bc` 以 `--start-stage stack-frame-rewrite` 增量重跑至 `/tmp/t1-du-out/`，验证 `reads=3 -> 0` 且 LLVM 22 `llvm-as` + `opt -passes=verify` 通过！

---

## 3. 执行与二次审计验收记录（2026-12-11）

- **改动文件**：
  - `lib/passes/stack/NativeStackPadSlot.cpp`（+77/-4）：
    1. `isLeafInternalWithoutRegisterRead` 上限 `64 -> 1024`，并按 `(const llvm::Function *, std::string)` 缓存在 `FunctionProcessor::LeafWithoutRegReadCache`；
    2. `externalCallClobbersWithoutReading` 支持消费 `Options.CallsiteHints` 的 `VarArgIntArgs`：仅在标准外部调用、非 `RAX`、SysV/cdecl 变参原型、`fixedGP + *hint->VarArgIntArgs <= argIndex` 时返回 `true`。
  - `tests/native_stack_pad_slot_test.cpp`（+143）：新增 4 个单元测试（102 指令纯叶穿透正例、`__sprintf_chk` `vararg_int_args=0` 放行 `R8` 正例、`vararg_int_args=1` 拒绝 `R8` 负例、`pop %rax` 拒绝负例）。
- **Reviewer 独立复测结果**：
  - `native_stack_pad_slot_test`：PASS（exit 0）；
  - `gcc13/Os/du`（`000-instcombine-after.bc` + `--start-stage stack-frame-rewrite` + 单条 hint `FUN_67e7`/`bb_6a90`/`__sprintf_chk`/`vararg_int_args=0`）：`reads=3 -> 0`，`unmatched_hints=0`，LLVM 22 `llvm-as` + `opt -passes=verify` 通过。
