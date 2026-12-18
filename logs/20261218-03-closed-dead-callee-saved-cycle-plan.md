# 逃逸帧 Preserved Callee-Saved 封闭死保存/恢复环清理计划

## 用户原始 Prompt
> 1. 当前的bin2llvm方面接下来怎么继续推进，看看当前还存在什么问题
> 2. 作为Reviewer，都推进试试吧，让dsh去执行

## 1. 归属判定与根因分析

- **归属**：既有 `eraseDeadNativeFrameSaves` 死代码清理算法完善（不增减 `Arch2.md` 分析阶段，属于 Reviewer 阶段 D 情况 1）。
- **现象**：在 `8d0524b` 的 AArch64 `O1/du` 实测中，`z8`/`z9` 已全部清零，但 `FUN_116a8` 仍残留 `x23`/`x24`/`x26`（全量 106 样本中共 ~39 条 `x23..x28` 读）。
- **根因**（以 `FUN_116a8` 的 `x23` 与 `notdec_stack.native + 160` 为例）：
  1. 函数入口 `store i64 %x23.entry.gap_read, ptr %notdec_stack.native.ptr1429`；
  2. 多条路径 `load i64, ptr %notdec_stack.native.ptr1429` 经 `phi`（`%x23.coalesced_ssa*`）汇合后再 `store` 写回 `ptr1429`；
  3. 槽位 `[160, 168)` 的全部 8 条 `load` **没有任何外部观测者**（不流向 `ret`/`call`/`icmp`/分支/其他槽位 `store`），全部封闭在 `load -> phi -> store(ptr1429)` 的纯保存/恢复环内；
  4. `lib/passes/register/NativeRegisterInterfaceRewrite.cpp:580-590` 的 `eraseDeadNativeFrameSaves` 仅做逐条判断 `if (overlaps(range, loadRanges)) continue;`，环中每条 `store` 都看到环里的 `load`，每条 `load` 又被环里的 `phi -> store` 引用（`!load->use_empty()`），彼此互锁，导致整条死环无法清除。

## 2. 精确修改规格

### 允许修改的文件白名单
1. `lib/passes/register/NativeRegisterInterfaceRewrite.cpp`
2. `tests/native_register_interface_test.cpp`

### 修改细节

#### 2.1 `lib/passes/register/NativeRegisterInterfaceRewrite.cpp`（`eraseDeadNativeFrameSaves`，约 L360–L720）
1. 在收集 `frame` 使用的循环中，将 `loadRanges` 扩展为同时保留 `llvm::LoadInst *`（例如 `std::vector<std::pair<llvm::LoadInst *, std::pair<int64_t, uint64_t>>> frameLoads;`），仍跳过 `load->use_empty()`；
2. 保留原有的逐条非读死保存清理循环（处理 `!read` 的 `store`）；
3. 当 `preserved != nullptr` 时，在每个 `frame` 上执行**封闭死 preserved 保存/恢复环清理（单调缩小不动点）**：
   - **候选集合 `S`**：收集该 `frame` 上尚未被删的 `store`，满足：
     - `!store->isVolatile() && !store->isAtomic()`；
     - `!storeRangeContainsEscapedPointer(range, escapedPtrOffsets)`；
     - `provePreservedCalleeSavedSaveGlobal(store->getValueOperand(), matchLeaf, collectFrameReachingStoresForLoad) != nullptr`（复用现有共享单调反向 Worklist）。
   - **单调缩小不动点（直到 `S` 不再缩小）**：
     - 判定某条 `load` 是否完全封闭在 `S` 内（`loadClosedInStoreSet(load, S)`）：从 `load` 出发沿正向 `users()` 做 BFS/worklist（带 `visited` 集合防环）：
       - 仅允许穿过纯值传输指令：`PHINode`、`SelectInst`、`TruncInst`、`ZExtInst`、`BinaryOperator`（`Or`/`And`/`Shl`/`LShr`），继续把它们的 `users()` 入队；
       - 若 `user` 是 `StoreInst *st`：仅当 `st->getValueOperand() == current`、`st->getPointerOperand() != current` 且 `S.count(st) != 0` 时允许（不需再展开 `st`）；
       - 若遇到**任何其他使用者**（如 `ReturnInst`、`CallBase`、`ICmpInst`、`BranchInst`、`SwitchInst`、不在 `S` 中的 `StoreInst`、指针/地址运算等），立即返回 `false`（该 `load` 被外部观测）。
     - 遍历当前 `S` 中的每个 `(store, range)`：检查所有与 `range` 字节重叠的 `frameLoads` 中的 `load`（忽略已被删或 `use_empty()` 的 `load`），只要存在任意一条重叠 `load` 不满足 `loadClosedInStoreSet(load, S)`，就将该 `store` 从 `S` 中移除。
   - **原子清理最终留在 `S` 中的死环**：
     - 若最终 `S` 非空：
       1. 收集所有与 `S` 中任意 `store` 重叠的 `frameLoads` 以及从它们出发在正向闭包内遇到的全部纯值传输指令（PHI/Select/Trunc/ZExt/Or/And/Shl/LShr）作为待清理候选 `cycleInsts`；
       2. 对 `S` 中每条 `store`：记录 `storedValue = store->getValueOperand()`，`forgetStore(store)` 并 `store->eraseFromParent()`；
       3. 先将 `cycleInsts` 中仍存在的指令全部 `replaceAllUsesWith(llvm::PoisonValue::get(inst->getType()))`（仅对已被证明封闭在 `S` 内的死环指令，绝不影响外部任何值）并从父块 `eraseFromParent()`；
       4. 对记录的 `storedValue` 调用 `llvm::RecursivelyDeleteTriviallyDeadInstructions(storedValue)`；
       5. 更新 `erased += S.size(); changed = true;`。
   - **健全性护栏**：
     - 若某条 `store` 写入非 preserved 值、或槽位被 `escapedPtrOffsets` 取址，它不会进入 `S`；若环内任一 `load` 流向 `S` 之外的任何指令（含 `ret`/`call`/非 `S` `store`），单调缩小不动点会踢出对应的 `store` 并逐轮传播，绝不误删真实活跃数据流。

#### 2.2 `tests/native_register_interface_test.cpp`
- **正例**：`testAArch64ClosedPreservedSaveRestoreCycleErased` — 逃逸帧保存 preserved `x23` 到偏移 `160`，循环块内多次 `load` 偏移 `160` 经 `phi` 再写回偏移 `160`（无任何外部观测者）；验证 `register-interface-rewrite` 彻底清除整个保存/恢复环（3 条 `store`、全部 `load`、死 `phi` 及 `@x23` 入口读），最终 IR 无 `@x23` 残留读且 `verifyFunction` 通过。
- **负例**：`testAArch64ObservedSaveRestoreCycleKept` — 相同保存/恢复环，但环内某个 `phi` 或 `load` 的值被传给外部调用（或 `ret`）；验证单调缩小不动点保守踢出该保存链，不误删 `store` 且 `verifyFunction` 通过。

## 3. 轻量验收标准

1. `ninja -C build native_register_interface_test` 编译 0 错误；
2. `./build/bin/native_register_interface_test` 全部退出 0；
3. 禁止重链 `notdec-native-llvm` 或跑全量 `ctest`。

## 4. 独立只读复审发现与纠偏规格（2026-12-18）

提交前独立只读 `dsh` 复审（`/tmp/dsh-closed-cycle-review.jsonl`）检出 2 个 soundness 护栏与 1 个测试覆盖缺口：
1. **未知 load / 未知逃逸护栏**：在封闭环清理入口增加 `if (hasUnknownLoad || hasUnknownEscape) continue;`（不影响 `FUN_116a8` 等仅存在常量偏移 `escapedPtrOffsets` 逃逸的真实案例，彻底堵死未知偏移访问误删风险）。
2. **与非 `S` store 重叠护栏**：在单调缩小不动点循环 `while (candidateChanged)` 中，若 `S` 中某条 `(store, range)` 与同一 `frame` 上任意不在 `S` 中的 `(otherStore, otherRange)` 字节重叠，必须将 `store` 从 `S` 踢出并置 `candidateChanged = true`（彻底堵死部分重叠的 escaped/volatile/非 preserved store 语义破坏反例）。
3. **测试断言与边界补强**：
   - 加强 `testAArch64ObservedSaveRestoreCycleKept`：校验全部 3 条 `store`、2 条 `load` 及 `phi` 均保留，且外部调用实参非 `poison`；
   - 新增负例 `testAArch64OverlappingEscapedStorePreventsCycleErase`：构造 `[160, 168)` 命中 `escapedPtrOffsets=160`（不在 `S` 中）而 `[164, 168)` 重叠保存 preserved 寄存器的场景，验证 `[164, 168)` 被单调不动点踢出、不误删。

## 5. 实施、复审纠偏与验收结果（2026-12-18）

- **改动文件**：
  - `lib/passes/register/NativeRegisterInterfaceRewrite.cpp`：在 `eraseDeadNativeFrameSaves` 中扩展 `frameLoads`，实现逃逸帧 preserved callee-saved 封闭死保存/恢复环的单调缩小不动点清理，并按独立只读复审反馈补齐 `hasUnknownLoad || hasUnknownEscape` 入口护栏与“与同帧非 `S` store 重叠即踢出”护栏。
  - `tests/native_register_interface_test.cpp`：新增正例 `testAArch64ClosedPreservedSaveRestoreCycleErased`、加强负例 `testAArch64ObservedSaveRestoreCycleKept`（校验全部 3 条 store / 2 条 load / phi 保留且外部实参非 poison）、新增负例 `testAArch64OverlappingEscapedStorePreventsCycleErase`。
- **二次审计与独立复测**：
  - `git diff` 审计通过（无越界文件，全部护栏就位）；
  - `./build/bin/native_register_interface_test` 独立复跑 PASS（exit 0）。
