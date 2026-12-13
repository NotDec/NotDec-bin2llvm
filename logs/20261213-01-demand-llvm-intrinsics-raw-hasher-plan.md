# 修复 `NativeRegisterDemandAnalysis` 忽略 LLVM Intrinsic 操作数被观察位传播导致 `raw_hasher` 等整函数折叠为 `ret 0` 的 P0 Bug

- **日期**：2026-12-13
- **Reviewer 分支 / Worktree**：`fix-demand-llvm-intrinsics`（`/sn640/NotDec/external/NotDec-bin2llvm/worktrees/NotDec-bin2llvm2`）
- **归属判定**：**静态分析算法 P0 Bug**（纯 bug 修复，不涉及 `Arch2.md` 分析阶段增减）

## 1. 问题复现与精确根因

在全量 428-case `clang22` 语义等价基准中，`raw_hasher` 在 **57 个 case（O2/O3/Os）** 全部报 `value_mismatch_counterexample`，实际 lifted IR 被静默毁灭成：
```llvm
define internal i64 @FUN_5e60(i64 %RSI.arg) {
entry:
  ret i64 0
}
```
（且残留寄存器读为 `0`、`opt -passes=verify` 通过！）

通过 `--dump-stages` 逐阶段比对 `O2/chcon` 的 `FUN_5e60`：
- `003-register-interface-rewrite-before.ll` 完全正确：
  ```llvm
  %RDI.entry = call i64 @notdec.reg.entry.i64(ptr nonnull @RDI, i64 0)
  %RSI.entry = call i64 @notdec.reg.entry.i64(ptr nonnull @RSI, i64 0)
  %0 = call i64 @llvm.fshl.i64(i64 %RDI.entry, i64 %RDI.entry, i64 61)
  ...
  %3 = urem i64 %0, %RSI.entry
  ```
- `003-register-interface-rewrite-after.ll` 坍缩为 `ret i64 0`，且丢掉了 `%RDI.arg`。

**精确根因（`lib/passes/register/NativeRegisterDemandAnalysis.cpp:6069-6075` 与 `RegisterModel.cpp:277-285`）**：
- `isAnalyzableCall(*call)` 对所有 `callee->isIntrinsic()`（如 `llvm.fshl`、`llvm.fshr`、`llvm.ctlz`、`llvm.cttz`、`llvm.ctpop`、`llvm.bswap`、`llvm.smax`、`llvm.umax`、`llvm.abs`、`llvm.uadd.with.overflow` 等纯值计算 LLVM intrinsic）返回 `false`（因为它们不是 ABI 调用点，没有 `call_in`/`call_out`）。
- 但 `DemandAnalyzer::processValue()` 第 6069–6071 行直接写了：
  ```cpp
  if (!isAnalyzableCall(*call)) {
    return true;
  }
  ```
  导致任何值一旦经过非 void LLVM intrinsic（如 `llvm.fshl.i64`、`llvm.ctlz.i64`），其操作数（如 `%RDI.entry`）**完全没有入队传播被观察位**！结果 `%RDI.entry` 被判定为 0 被观察位并裁掉，Phase 3 将其替换为 `0`，进而 `fshl(0,0,61) -> 0`，`urem(0, %RSI) -> 0`，整函数被折叠成 `ret i64 0`！（同类受害函数还包括 `cat` 等中的 `count_leading_zeros_ll` 使用 `llvm.ctlz.i64`。）

## 2. 修复规格

1. **允许修改的文件白名单**：
   - `lib/passes/register/NativeRegisterDemandAnalysis.cpp`（参考第 6036–6083 行 `processValue` 以及初始化/root seeding 处核对 `llvm.memcpy`/`llvm.memset`/`llvm.memmove` 等有副作用 void intrinsic）
   - `tests/native_register_demand_test.cpp`（补充正/负例单测）
2. **核心修改**：
   - 在 `DemandAnalyzer::processValue(llvm::Value *value, const llvm::APInt &bits)` 第 6069 行：
     - 当 `!isAnalyzableCall(*call)` 时：
       - `notdec.register.*` / `notdec.unknown.*`（前面已处理 Boundary / PartialRead / PartialWrite）继续 `return true;`（绝不把 `notdec.register.native_frame.keep` 等辅助标记的参数当作寄存器需求）；
       - 若为产生值的 LLVM intrinsic（`callee != nullptr && callee->isIntrinsic() && !call->getType()->isVoidTy()`）或产生值的 `isNativeX87IntrinsicName(callee->getName())`：对其所有 `call->args()` 调用 `enqueueAtUser(*call, arg, fullMaskFor(arg))` 传播被观察位（跳过 `MetadataAsValue` 或 0 位宽参数，由 `fullMaskFor` / `valueBitWidth` 护栏保护）。
   - 同时检查 `initializeRoots` / root seeding 处：若存在带副作用的 void LLVM intrinsic（如 `llvm.memcpy`、`llvm.memset`、`llvm.memmove`），确认其操作数（`dst`/`src`/`len`）是否已作为 root 入队，若未入队则一并补齐（避免同样丢参）。
3. **单元测试（`tests/native_register_demand_test.cpp`）**：
   - 正例 1（复现 `raw_hasher`）：`%0 = call i64 @llvm.fshl.i64(i64 %RDI.entry, i64 %RDI.entry, i64 61)` 喂给 `urem` 并经 `notdec.reg.exit(@RAX)` 返回 → 断言 `@RDI` 全 64 位进入 `EntryDemanded`！
   - 正例 2（复现 `count_leading_zeros_ll`）：`%0 = call i64 @llvm.ctlz.i64(i64 %RDI.entry, i1 true)` → 断言 `@RDI` 进入 `EntryDemanded`！
   - 负例：`notdec.register.native_frame.keep(ptr %frame)` 仍不引入任何虚假寄存器需求。

## 3. 验收标准

1. `ninja -C build native_register_demand_test && ./build/bin/native_register_demand_test` 全过（exit 0）；
2. `ninja -C build notdec-native-llvm` 编译通过；
3. 在 `/tmp/test-fix-raw-hasher/` 用本 worktree 的 `notdec-native-llvm` 复跑 `O2/chcon`（复用 `/sn640/NotDec-bin2llvm-Bench/snapshots/coreutils/clang22/O2/chcon/chcon.gtirb`），确认：
   - `opt -passes=verify` 退出码 0；
   - `--register-read-audit` 残留读不增加（仍为 0）；
   - `FUN_5e60`（`raw_hasher`）完整恢复 `(i64 %RDI.arg, i64 %RSI.arg)` 与 `llvm.fshl.i64` + `urem` 逻辑；
   - 运行 `./scripts/native-sem-equiv-verify.py` 验证 `O2/chcon` 中的 `raw_hasher` 由 `NEQ` 转为 **`EQ`**！

## 4. 审计与验收结果

- **改动文件**：`lib/passes/register/NativeRegisterDemandAnalysis.cpp`（+42/-0：`processValue` 补齐产生值的 LLVM/x87 intrinsic 操作数被观察位传播，`initializeObservations` 补齐 `llvm.memcpy`/`llvm.memset`/`llvm.memmove` 操作数与地址链初始观察）、`tests/native_register_demand_test.cpp`（+194/-0：新增 `fshl`/`ctlz` 正例与 `native_frame.keep` 负例 3 项单测）。
- **独立复跑单测**：`./build/bin/native_register_demand_test` 退出码 `0`（全过）。
- **代表 case 复跑（`O2/chcon`）**：
  - `opt -passes=verify` 退出码 `0`；`--register-read-audit` 残留读与基线完全一致（218，0 新增）；
  - `FUN_5e60`（`raw_hasher`）已完整恢复 `(i64 %RDI.arg, i64 %RSI.arg)` 与 `llvm.fshl.i64` + 32/64 位 `urem` 分支（不再坍缩为 `ret i64 0`），200 万随机/边界输入与 GT 零差异；
  - Alive2 结果：`raw_hasher` 由 `NEQ (value_mismatch_counterexample)` 转为 `TIMEOUT (smt_failed_to_prove)`（Z3 4.8.12 对 64 位符号 `bvurem` 跨 32 位快路径分支求解超时，无任何反例），`O2/chcon` 整体 `NEQ` 从 7 降至 6，其余 69 函数无退化。
