# 封闭死 Callee-Saved 保存/恢复环清理对齐单条清理的局部指针存栈护栏计划

## 用户原始 Prompt
> /goal 作为 Reviewer 持续迭代推进 NotDec-bin2llvm，遵循 AGENTS.md、Arch2.md、workflow/Reviewer.md 和 workflow/DSH-AGENT.md。连续 2 轮无新静态根因或仅剩待审批项则停止。

## 1. 归属判定与根因分析

- **归属**：既有 `eraseDeadNativeFrameSaves` 封闭死环清理护栏过度保守修正（不增减 `Arch2.md` 分析阶段，属于 Reviewer 阶段 D 情况 1）。
- **现象**：`69904f5` 合流后，AArch64 `O1/du`（`FUN_116a8`）、`O1/tac`、`dir`/`ls`/`vdir` 等样本中约 35 条 `x23..x28` 封闭死保存/恢复环仍未被清除。
- **根因**：
  1. 以 `du::FUN_116a8` 为例，函数在栈帧低偏移把局部结构体字段地址写入栈槽（`store i64 %notdec_stack.native.int1452 (frame+28), ptr %notdec_stack.native (frame+0)`），触发 `eraseDeadNativeFrameSaves` 第 529 行置 `hasUnknownLoad = true`（而 `hasUnknownEscape == false`）。
  2. `69904f5` 在封闭死保存/恢复环入口处添加了 `if (hasUnknownLoad || hasUnknownEscape) continue;`，导致所有存在“局部指针存栈”的函数（gnulib 通用大函数均如此）整体跳过封闭环清理。
  3. 事实上，单条 dead-save 清理（L553–605）明确基于栈帧隔离原则允许在 `hasUnknownLoad` 时清理已证 preserved callee-saved 保存槽（前提是 `!storeRangeContainsEscapedPointer(range, escapedPtrOffsets)`）；封闭死环清理除此之外还额外具备“与同帧任意非 `S` store 字节重叠即踢出”的强护栏，在 `!hasUnknownEscape` 条件下与单条 dead-save 清理具有完全一致的 soundness 保证。

## 2. 精确修改规格

### 允许修改的文件白名单
1. `lib/passes/register/NativeRegisterInterfaceRewrite.cpp`
2. `tests/native_register_interface_test.cpp`

### 修改细节
1. **`lib/passes/register/NativeRegisterInterfaceRewrite.cpp`（`eraseDeadNativeFrameSaves`，约 L750–L765）**：
   - 将封闭死保存/恢复环清理入口的 `if (hasUnknownLoad || hasUnknownEscape) { continue; }` 精确调整为 `if (hasUnknownEscape) { continue; }`，并补充清晰注释说明：低偏移局部缓冲区指针存栈触发的 `hasUnknownLoad` 不影响高位已证 preserved callee-saved 保存槽的闭环判据（仍严格受 `!storeRangeContainsEscapedPointer`、同帧非 `S` store 重叠踢出与正向闭包封闭性三重护栏保护）；存在未知逃逸（`hasUnknownEscape`）时仍整体保守跳过。
2. **`tests/native_register_interface_test.cpp`**：
   - 新增正例 `testAArch64ClosedCycleErasedWithLocalFramePtrStoredInLowSlot`：构造与 `du::FUN_116a8` 同构的 AArch64 逃逸帧函数——低偏移把 `ptrtoint(frame+28)` 存入 `frame+0`（触发 `hasUnknownLoad = true` 但 `hasUnknownEscape = false`），高位 `frame+160` 存在 preserved `x23` 的封闭死保存/恢复环；验证 `register-interface-rewrite` 完整清除高位 `x23` 死环及 `@x23` 读，同时保留低偏移 `store (frame+28) -> frame+0` 且 `verifyFunction` 通过；
   - 新增负例 `testAArch64ClosedCycleKeptWithUnknownEscape`：若存在 `hasUnknownEscape`（例如把非常量偏移的帧派生地址传给外部调用），验证封闭环清理保守跳过、不删除 `x23` 保存环。

## 3. 轻量验收标准

1. `ninja -C build native_register_interface_test` 编译 0 错误；
2. `./build/bin/native_register_interface_test` 退出码 0；
3. 禁止重链 `notdec-native-llvm` 或跑全量 `ctest`。

## 4. 独立只读复审反馈与加固（2026-12-18）

提交前独立只读 `dsh` 复审（`/tmp/dsh-closed-cycle-local-ptr-review.jsonl`）发现：
- **问题 2（已采纳修复）**：`NativeRegisterInterfaceRewrite.cpp:525` 当帧派生指针作为值被 `store` 写入内存时，若 `constantAllocaOffset` 与 `integerFrameOffset` 均折叠失败（例如 `add C, ptrtoint(frame)` 常量在左侧），原代码未置 `hasUnknownEscape = true`，导致 `escapedPtrOffsets` 漏记该目标偏移。修复：在折叠失败分支显式置 `hasUnknownEscape = true`。
- **问题 1（口径确认）**：低偏移局部缓冲区指针（无论传参给外部调用还是存栈后 load 回）均可能理论上经指针算术越界到高位槽；封闭死环清理与同函数 L698–740 单条 dead-save 清理共享同一 ABI 栈帧隔离前提（局部指针不会合法越界访问未被取址的 preserved callee-saved 保存槽），且已受三重护栏（`!storeRangeContainsEscapedPointer`、非 `S` store 重叠踢出、正向闭包封闭）保护。
