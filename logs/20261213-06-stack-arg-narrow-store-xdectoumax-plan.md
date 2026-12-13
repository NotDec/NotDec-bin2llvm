# 修复 x86-64 栈实参窄写（如 4B `store i32` 写入 8B 栈实参槽）未命中导致 `xdectoumax`/`xdectoimax` 丢第 7 参的 Bug

- **日期**：2026-12-13
- **Reviewer 分支 / Worktree**：`fix-stack-arg-narrow-store`（`/sn640/NotDec/external/NotDec-bin2llvm/worktrees/NotDec-bin2llvm3`）
- **归属判定**：**静态分析算法 Bug（Phase 2 栈实参观察与 Phase 3 栈实参物化）**（纯 bug 修复，不涉及 `Arch2.md` 分析阶段增减）

## 1. 问题复现与精确根因

在全量 428-case `clang22` 中，`xdectoumax`（27 例）+ `xdectoimax`（13 例）= **40 例**均报 `NEQ (target_more_undefined)`。
抽查 `O0/b2sum/xdectoumax`（`FUN_df90 @ 0xdf90`）：
- 汇编：`xdectoumax` 接收 6 个寄存器参数（`rdi..r9d`），将第 6 参 `%r9d`（`i32`）用 4 字节 `movl %r9d, (%rsp)` 存到 `[%rsp+0]` 作为第 7 个栈实参传给 `xnumtoumax`（`FUN_de40`）。
- `002-local-register-ssa-after.ll` 中清晰存在：
  `store i32 %R9.entry_part, ptr %notdec_stack.native, align 1`（offset=0, size=4），紧接着 `call void @FUN_de40()`。
- 但 `003-register-interface-rewrite-after.ll` 变成了：
  `%0 = call i64 @FUN_de40(i64 %RDI.arg, i64 10, i64 %RSI.arg, i64 %RDX.arg, i64 %RCX.arg, i64 %R8.arg, i64 0)`——第 7 栈实参变成常量 `i64 0`，`%R9.arg` 被完全丢弃！
- 根因：在 x86-64 SysV ABI 下，每个标量栈实参槽都是 8 字节对齐，callee 侧 `CalleeStackParams` 的 `StackSize` 为 8（`i64`），而 caller 传入 `int`/`short`/`char` 时只做 4B/2B/1B 的窄 `store`（`offset == frameOffset, store.Size < slotSize`）。
  - Phase 2（`NativeRegisterDemandAnalysis.cpp` 的 `collectReachingFrameStores` / `initializeOutgoingStackArguments`）与 Phase 3（`NativeRegisterInterfaceRewrite.cpp` 的栈实参回溯/物化处）若要求 `store.Size == slotSize` 精确相等，就会漏掉窄写 `store i32` 并回退为 `0`！

## 2. 允许修改的文件白名单

- `lib/passes/register/NativeRegisterDemandAnalysis.cpp`（参考第 1670 行 `collectReachingFrameStores` 与第 2237 行 `initializeOutgoingStackArguments`）
- `lib/passes/register/NativeRegisterInterfaceRewrite.cpp`（参考第 3150–3210 行、4330–4580 行栈实参匹配与类型适配处）
- `tests/native_register_demand_test.cpp` 与/或 `tests/native_register_interface_test.cpp`（补充正/负例单测）

## 3. 修复原则与 Soundness 护栏

- 仅针对**传出栈实参槽位**（`initializeOutgoingStackArguments` 与 Phase 3 调用点栈实参读取）：当精确同宽（`store.Size == slotSize`）无到达写，但存在从槽位起始偏移 `offset == frameOffset` 开始的合法窄写（`store.Size < slotSize` 且为 1/2/4 字节整数写，且在 `store` 之后到 `call` 之间没有其他覆盖 `[frameOffset, frameOffset + slotSize)` 的写操作）时：
  - Phase 2：将该窄写的 `value` 按满宽入队观察；
  - Phase 3：将该窄写值经 `zext`（到 `slotType`，如 `i32 -> i64`）作为栈实参传入，而不是回退 `0`！
- **不要放宽非栈实参的普通帧加载/转发的精确宽度要求**，避免影响通用内存别名 soundness。

## 4. 验收标准

1. `ninja -C build native_register_demand_test native_register_interface_test` 并运行两个单测二进制全过（exit 0）；
2. `ninja -C build notdec-native-llvm` 编译通过；
3. 在 `/tmp/test-fix-xdectoumax/` 用本 worktree 的 `notdec-native-llvm` 复跑 `O0/b2sum`（复用 `/sn640/NotDec-bin2llvm-Bench/snapshots/coreutils/clang22/O0/b2sum/b2sum.gtirb`），确认：
   - `opt -passes=verify` 退出码 0；
   - `FUN_df90`（`xdectoumax`）完整恢复 6 参（含 `%R9.arg`）并将其作为第 7 实参传给 `@FUN_de40`（不再是 `i64 0`！）；
   - 运行 `./scripts/native-sem-equiv-verify.py` 验证 `O0/b2sum` 中的 `xdectoumax` 由 `NEQ` 转为 **`EQ`**（0 退化）！

## 5. 审计与验收结果

- **精确根因修正**：决定性根因在 `NativeRegisterDemandAnalysis.cpp:1938` 的 `outgoingStackSlots`——对声明型 callee 仅查已知外部原型、漏用 `externalShapeForCall`（`!notdec.external_inputs` 推断形状），导致 `FUN_de40` 第 7 栈实参槽未被枚举，Phase 2 从未入队 `store i32 %R9.entry_part`；Phase 3 同步补齐多到达同起点窄写支持。
- **改动文件**：`NativeRegisterDemandAnalysis.cpp`（+15/-5）、`NativeRegisterInterfaceRewrite.cpp`（+54/-9）、`tests/native_register_demand_test.cpp`（+107）、`tests/native_register_interface_test.cpp`（+178）。
- **独立复跑单测**：`native_register_demand_test` 与 `native_register_interface_test` 均退出码 `0`。
- **代表 case 复跑（`O0/b2sum`）**：
  - `opt -passes=verify` 退出码 `0`，`--register-read-audit` 残留读仍为 `0`；
  - `FUN_df90`（`xdectoumax`）完整恢复 6 参（含 `i32 %R9.arg`）并以 `zext i32 %R9.arg to i64` 传入 `@FUN_de40` 第 7 实参；
  - Alive2 结果：`xdectoumax` 由 `NEQ (target_more_undefined)` 转为 **`EQ (proved_correct)`**，`O0/b2sum` `EQ 35→36`、`NEQ 3→2`（0 退化）。
