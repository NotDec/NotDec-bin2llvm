# 20261203-05 `NativeStackCanaryCleanup` 帧指针配对保存匹配与位拼接穿透

## 用户原始 Prompt

> 继续按照之前的方式推进试试修复剩下的问题吧
>
> （承接 2026-12-03 首轮分析：先追根因、每次修复单独建规划文件到 `logs/`、交由 `dsh` 在双 worktree 并行实施，分级验收后再统一跑全量里程碑。）

---

## 1. 问题根因（`hexx64.so` 唯一残留的 `FS_OFFSET` 寄存器读）

全量 `hexx64.so`（6,187 函数）在纯静态与 `--semantic-hints` v2 下都仅余 1 条 `FS_OFFSET` 寄存器读：

- `FUN_32f150:%FS_OFFSET.entry.gap_read = load i64, ptr @FS_OFFSET`

对照 `001-stack-frame-rewrite-after.bc`、`000-local-register-ssa-after.ll` 和 `001-register-interface-rewrite-after.ll` 实测确认，这是一个 **两层叠加的 `NativeStackCanaryCleanup` 缺陷**：

1. **第一层（Phase 1 `eraseStackCanaryChecks` → `findSavedCanaryStore`）**：
   - `FUN_32f150` 是 GCC shrink-wrapping 生成的双路径/多序言函数，包含两对完整的栈 canary 保护：
     - 路径 1（`bb_32f1c0`）：序言 `store i64 %canary1, ptr (inttoptr (%RBP107 - 40))`（`L+1269`）→ 尾声同块 `load i64, ptr (inttoptr (%RBP155 - 40))`（`L+1358`）→ `xor` `fs:0x28` → `bb_329f2b (@__stack_chk_fail)`。
     - 路径 2（`bb_32f1d8` → `bb_32ef9e`）：序言 `store i64 %canary2, ptr (inttoptr (%RBP234 - 56))`（`L+1438`）→ 尾声 `load i64, ptr (inttoptr (%RBP506 - 56))`（`L+540`）→ `xor` `fs:0x28` → `bb_32f12e (@__stack_chk_fail)`。
   - 在 Phase 1（`local-register-ssa` 提升 `@RBP` 之前），`eraseStackCanaryChecks` 成功识别并删掉了两处尾声校验与 `@__stack_chk_fail`，但 `findSavedCanaryStore`（[NativeStackCanaryCleanup.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/stack/NativeStackCanaryCleanup.cpp#L1179-L1212)）仅调用 `samePointerValue(store->getPointerOperand(), savedLoad.getPointerOperand())`，要求两条地址表达式结构完全同构（相同的 SSA `LoadInst*`）。
   - 由于序言与尾声各做了一次 `load i64, ptr @RBP`（`%RBP107` vs `%RBP155`、`%RBP234` vs `%RBP506`），`samePointerValue` 返回 `false`，导致两处序言 canary store 未随校验一起删掉，遗留为孤儿 canary store。
   - 经核查，`FUN_32f150` 在两处序言 canary store 到各自尾声校验 load 之间的所有路径上均**无任何 `@RBP` 写入**（`@RBP` 只在各分支序言写入、各分支尾声校验之后才 `pop rbp`）。

2. **第二层（Phase 3 `eraseOrphanPrologueCanaryStores` → `nativeFrameIntegerConstantOffset`）**：
   - Phase 3 在 post-rewrite `instcombine` 之前再次执行 `runNativeStackCanaryCleanup`。此时 `[RBP - 40]` 与 `[RBP - 56]` 已被重写为 `notdec_stack.native` 偏移 136 与 120，但同函数中其他不重叠的帧指针整数（偏移 64 与 80，传给 `FUN_8a5b0`/`FUN_dfd90`）在局部 range SSA 拼接后仍形如：
     ```llvm
     %lo = trunc i64 %int996 to i32
     %hi = trunc i64 (lshr i64 %int996, 32) to i32
     %re = or i64 (shl i64 (zext i32 %hi to i64), 32), (zext i32 %lo to i64)
     ```
   - `nativeFrameIntegerConstantOffset`（[NativeStackCanaryCleanup.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/stack/NativeStackCanaryCleanup.cpp#L1808-L1852)）遇到 `Or` 直接返回 `std::nullopt`，回落到 `pointerDerivesFromAlloca` 后把不重叠的偏移 64/80 误判为逃逸偏移 136/120，导致孤儿 canary store 在 Phase 3 也无法清理。

---

## 2. 修复方案

修改文件（严格限定 2 个文件）：
- [NativeStackCanaryCleanup.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/stack/NativeStackCanaryCleanup.cpp)
- [native_register_stack_test.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/tests/native_register_stack_test.cpp)

### 步骤 2.1：`findSavedCanaryStore` 支持帧指针相对地址跨 `load @RBP` 匹配
- 新增辅助函数 `framePointerRegisterOffset(llvm::Value *pointer)`：
  - 通过 `intToPtrIntegerOperand(pointer)` 取出整数地址；
  - 沿 `Add`/`Sub` 常量偏移追溯，解析为 `(llvm::GlobalVariable *frameReg, int64_t offset)`，要求 `frameReg` 是栈帧指针寄存器（`RBP` / `EBP` / `BP`，且 `offset < 0` 或任意匹配相同常量偏移）。
- 新增辅助函数 `registerUnmodifiedBetween(llvm::StoreInst &store, llvm::LoadInst &savedLoad, const llvm::GlobalVariable &regGlobal)`：
  - 前提：`dominators.dominates(&store, &savedLoad)`。
  - 若同基本块：顺序扫描 `std::next(store.getIterator())` 到 `&savedLoad` 之前，若出现写入 `regGlobal` 的 `StoreInst` 或 `notdec.partial_write`（指向 `regGlobal`），返回 `false`；其余（包括普通 `CallBase`，因为 `RBP`/`EBP`/`BP` 为 callee-saved）放行。
  - 若跨基本块：从 `savedLoad.getParent()` 反向 CFG BFS 到 `store.getParent()`（预算上限如 512 块，超限保守返回 `false`）：
    - 在 `savedLoad.getParent()` 检查开头到 `&savedLoad` 之前；
    - 在 `store.getParent()` 检查 `std::next(store.getIterator())` 到块尾；
    - 在严格位于中间的基本块检查全部指令（若中间块无前驱且不是 `store.getParent()` 则保守返回 `false`）；
    - 任一被检指令若为写 `regGlobal` 的 `StoreInst` 或 `notdec.partial_write`（指向 `regGlobal`），返回 `false`。
- 在 `findSavedCanaryStore(llvm::LoadInst &savedLoad)` 中：
  - 若 `samePointerValue(...)` 为真，保持原有行为；
  - 否则，若 `savedLoad` 与候选 `store` 的指针均匹配 `framePointerRegisterOffset`、拥有相同的 `(frameReg, offset)`、`dominators.dominates(store, &savedLoad)` 且 `registerUnmodifiedBetween(*store, savedLoad, *frameReg)` 为真，也视为匹配（仍保留 `if (match != nullptr) return nullptr;` 唯一性要求）。

### 步骤 2.2：`nativeFrameIntegerConstantOffset` 穿透无损位段拼接
- 新增辅助函数 `peelLosslessBitReassembly(llvm::Value *value)`：
  - 识别 `Or(lhs, rhs)`（含 `or disjoint`），其两个操作数（不区分左右顺序）分别满足：
    - 低位段：`ZExt(Trunc(X))`，将宽度 `W` 的整数 `X` 截断到 `K` 位（`0 < K < W`）再零扩展回 `W` 位；
    - 高位段：`Shl(ZExt(Trunc(LShr(X, K))), K)`（同样支持 `Shl(ZExt(LShr(X, K)), K)` 若无 `Trunc`，或等价的 `And(X, ~lowMask)` + `ZExt(Trunc(X))` 形式），且底层的 `X` 是同一个 `llvm::Value *`、两段拼接恰好覆盖 `[0, W)`（高位段 `Trunc` 宽度 `>= W - K`）。
  - 满足时返回 `X`，否则返回 `nullptr`。
- 在 `nativeFrameIntegerConstantOffset` 的 `switch (op->getOpcode())` 中：
  - 对 `llvm::Instruction::Or`，若 `peelLosslessBitReassembly(value)` 返回非空 `X`，令 `value = X; continue;`；否则仍返回 `std::nullopt`（保守回落）。

### 步骤 2.3：补充单测与轻量验收
- 在 `tests/native_register_stack_test.cpp` 增加 2 个单测：
  1. **跨不同 `load @RBP` 的多序言/分支 canary 配对清理**：构造与 `FUN_32f150` 同构的双分支 `[RBP - 40]` 与 `[RBP - 56]` canary 保护（每条分支分别 `load @RBP`），验证 `runNativeStackCanaryCleanup` 同时消除两处校验与两处序言 canary store 以及所有 `load @FS_OFFSET`；同时构造负例（中间改写了 `@RBP`），验证此时保守保留序言 store。
  2. **位拼接帧地址下的孤儿 canary store 清理**：构造孤儿 canary store 写入 `notdec_stack.native + 136`，同时函数把 `notdec_stack.native + 64` 经 `ptrtoint` + 32/32 位拼接（`or (shl (zext (trunc (lshr x, 32))), 32), (zext (trunc x))`）传给外部函数调用，验证 `runNativeStackCanaryCleanup` 能识别真实偏移 64 不重叠 136 并安全清理孤儿 canary store 与 `load @FS_OFFSET`；同时验证偏移 136 自身经位拼接逃逸时保守保留。
- 增量编译并运行 `native_register_stack_test`（秒级）；切勿全量跑 `ctest` 或全量 `hexx64`。

---

## 3. 验收标准

- `native_register_stack_test` 全部通过（含新增 2 个测试）。
- 编排者微样本验证（`/tmp/diag-rem5.ll`）：`FUN_32f150` 在 `local-register-ssa` 后 0 条 `@FS_OFFSET` 访问，全量 `hexx64.so` 上 `FS_OFFSET=0`。
- 不引入任何新 warning 或既有单测回归。

---

## 4. 实测与验收记录

- **实现提交**：`36118d3`（副 worktree `dsh` 实施、审计后 rebase + ff-merge 入 `main`）。
- **单测验收**：
  - `native_register_stack_test`（含新增 `testStackCanarySavedStoreMatchesAcrossFramePointerLoads`、`testBitReassembledFrameAddressKeepsOrphanCanaryCleanup`）全绿通过；其余 5 个寄存器/栈单测二进制全绿通过。
- **`fortune` 双架构回归**（LLVM 22 `llvm-as` + `opt -passes=verify` 全过）：
  - `fortune x86_64`：`WALL=0.58s`，`reads=0`，`unknowns=0`；
  - `fortune i386`：`WALL=0.64s`，`reads=11`，`unknowns=0`。
- **`hexx64.so` 全量里程碑验收**（6,187 函数，`/tmp/phase0-base-snap/001-stack-frame-rewrite-after.bc` `--start-stage local-register-ssa`，LLVM 22 `llvm-as` + `opt -passes=verify` 全过）：
  - `FUN_32f150` 两处 shrink-wrapped canary（`[RBP-40]` 与 `[RBP-56]`）序言保存与尾声校验均在 Phase 1 同步消除；
  - 全量 `hexx64.so` 纯静态与 `--semantic-hints` v3 下 **`FS_OFFSET=0`**（由 `1 → 0`），无任何新残留。
  - 纯静态总计：`WALL=108.10s`，`reads=51 (30 entry / 21 range_entry)`（较 `679209a` 的 `58` 再降 `7`），`unknown=0`, `poison=0`, `unobserved=0`；
  - `--semantic-hints` v3 总计：`WALL=106.07s`，`reads=5 (4 entry / 1 range_entry)`（较 `679209a` 的 `7` 再降 `2`），`unknown=0`, `poison=0`, `unobserved=0`。
