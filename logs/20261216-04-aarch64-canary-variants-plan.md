# AArch64 剩余 `@__stack_chk_guard` / `@__stack_chk_fail` 变体清理与外部原型补齐计划

## 用户原始 Prompt
> 阅读上面的，近期引入ARM和PE支持的进展。看看怎么进一步推进修复问题。依次选择问题分析并修复吧，参考workflow/Reviewer.md，只需要规划，具体执行交给dsh

## 1. 归属判定与根因分析

- **归属**：静态分析算法（已有 `NativeStackCanaryCleanup` pass 与 `NativeExternalPrototype` 表补齐，不增减 `Arch2.md` 分析阶段）。
- **现象**：AArch64 coreutils O1 全量 106 样本中，初版 `isGlobalStackCanaryLoad` 清零了 24 个样本，仍有 82/106 样本残留 `call @__stack_chk_fail()`（如 `du` 30 处、`expr` 26 处、`date` `FUN_6d18`/`FUN_dac8` 等）。
- **三处精确根因**（通过 `date` `FUN_6d18` 的 `001-stack-frame-rewrite-after.ll` 实测定位）：
  1. **`conditionUseChainIsPrivate` / `zfConditionTrueMeansCanaryEqual` 不支持 AArch64 双标志投影 `@tmpZR` + `@ZR`**（`lib/passes/stack/NativeStackCanaryCleanup.cpp:811, 832-875`）：
     - AArch64 `subs x2, x2, x1` 提升为 `%81 = icmp eq i64 %slot, %guard` -> `%82 = zext i1 %81 to i8` -> `store i8 %82, ptr @tmpZR` **和** `store i8 %82, ptr @ZR`，同时 `br i1 %81, label %ok, label %fail`。
     - 现有 `conditionUseChainIsPrivate` 要求 `zext` 只有一个用户（`!hasOnlyUser(*zext, *flagStore)`），遇到 `@tmpZR` + `@ZR` 双 store 直接拒绝！同时 `zfConditionTrueMeansCanaryEqual` 仅认 `"ZF"`，不认 `"ZR"` / `"tmpZR"`。
  2. **`storeIsFailCallSetup` 拒绝向寄存器全局（如 AArch64 `@x30`）写入调用准备值**（`lib/passes/stack/NativeStackCanaryCleanup.cpp:943-959, 1014-1026`）：
     - fail 块在 `call void @__stack_chk_fail()` 之前常有 `store i64 <retaddr>, ptr @x30`（带 `!notdec.register`），被 `pointerIsFailCallSetupValue` 对 `GlobalVariable` 的 `continue` 拒绝。
  3. **`valueDependsOnLocalAlloca` 拒绝访问 `entry` 块定义的局部栈帧 alloca**（`lib/passes/stack/NativeStackCanaryCleanup.cpp:961-988`）：
     - AArch64 GCC shrink-wrapping 在冷路径 `bb_fail` 调用 `@__stack_chk_fail()` 前会向 `%notdec_stack.native` 的 GEP 存 callee-saved 寄存器（如 `stp x21, x22, [sp, #64]`）。
     - 由于 `%notdec_stack.native` 和 `%notdec_stack.native.ptr*` 定义在 `entry` 块而非 `bb_fail`，`inst->getParent() != &block` 直接返回 `false`。
  4. **常见 0-arg glibc 外部原型缺失**（`lib/abi/NativeExternalPrototype.cpp`）：
     - `__ctype_get_mb_cur_max`（`size_t __ctype_get_mb_cur_max(void)`）缺失，导致调用点把前序 `@__stack_chk_guard` 地址计算所在的 `x0` 误当成外部实参。

## 2. 精确修改规格

### 允许修改的文件白名单
1. `lib/passes/stack/NativeStackCanaryCleanup.cpp`
2. `lib/abi/NativeExternalPrototype.cpp`
3. `tests/native_register_stack_test.cpp`

### 详细修改点

1. **`lib/passes/stack/NativeStackCanaryCleanup.cpp`**：
   - 新增辅助函数 `isZeroFlagRegisterName(llvm::StringRef name)`：返回 `name == "ZF" || name == "ZR" || name == "tmpZR"`，以及 `storeWritesZeroFlag(const llvm::StoreInst &store)`。
   - 在 `CanaryConditionMatch`（line 61）中将单一 `FlagStore` 扩展为 `llvm::SmallVector<llvm::StoreInst *, 2> FlagStores`（或保留兼容性并收集所有私有零标志 store），并在清理条件链时一并删除所有 `FlagStores`。
   - `zfConditionTrueMeansCanaryEqual`（~line 811）：支持 `storeWritesZeroFlag(*store)`（检查 `ZF`/`ZR`/`tmpZR`），同时在加载标志寄存器侧支持 `loadReadsRegister(*flagLoad, "ZF") || loadReadsRegister(*flagLoad, "ZR") || loadReadsRegister(*flagLoad, "tmpZR")`。
   - `conditionUseChainIsPrivate`（~line 848-875）：当 `condition == &equalCmp` 时，允许 `equalCmp` 的用户为 `branch` 加上一个 `zext`（其**全部**用户均为向零标志寄存器 `ZF`/`ZR`/`tmpZR` 的非 volatile/atomic `store`），并收集所有这些 `store` 到 `FlagStores`。
   - `storeIsFailCallSetup`（~line 1014）：
     - 允许向任意非 volatile/atomic 的寄存器全局变量（`GlobalVariable` 且 `hasMetadata("notdec.register")`）写入（因为 `blockOnlyCallsStackCheckFail` 随后即进入 `noreturn` 的 `__stack_chk_fail`，写寄存器不会产生可观测内存副作用）；
     - 放宽 `valueDependsOnLocalAlloca`（~line 961）：允许沿 `GEP` / `CastInst` / `BinaryOperator` 追溯到**同函数内任意基本块**（不仅是 `&block`，特别是 `entry` 块）的 `AllocaInst`，前提是所有中间指令属于同一 `Function` 且不跨 `load`/内存。
   - 保持严格 soundness：绝不放行向任意外部全局内存（非 `notdec.register`）或未知指针的 `store`，也不放行 fail 块内的其他普通函数调用。

2. **`lib/abi/NativeExternalPrototype.cpp`**：
   - 补充 `size_t __ctype_get_mb_cur_max(void)`（0 参数，返回 64-bit / 指针宽无符号整数，参考同文件其他 0-arg 函数如 `getpid`/`__errno_location` 的写法）。

3. **`tests/native_register_stack_test.cpp`**：
   - 新增 AArch64 `@__stack_chk_guard` 变体单测：
     1. 正例：`subs` 双零标志存储（`@tmpZR` + `@ZR`）+ fail 块内写 `@x30` 与 `entry` 块 `%notdec_stack.native` GEP 保存 `x21/x22` 后调 `@__stack_chk_fail()`，确认 canary 检查与 fail 块被完整清理；
     2. 负例：fail 块在调 `@__stack_chk_fail()` 前向非寄存器全局变量 `@external_flag` 写入（有真实外部副作用），确认保守跳过不清理。

## 3. 轻量验收标准

1. `ninja -C build native_register_stack_test notdec-native-llvm` 编译 0 错误；
2. `./build/bin/native_register_stack_test` 全部 PASS；
3. 对 AArch64 `date`（`/sn640/NotDec-bin2llvm-Bench/binaries/coreutils/gcc13-aarch64/O1/date`）与 `du`（`.../O1/du`）运行 `notdec-native-llvm --all-confirmed`，通过 LLVM 22 `llvm-as` + `opt -passes=verify`，核对残余 `call .*@__stack_chk_fail` 计数大幅下降（`date` `FUN_6d18` 清零）；
4. x86_64 `fortune` 回归 0 reads / 0 unknown / verify OK。

## 4. 实施与验收结果（2026-12-16）

- **改动文件**：
  - `lib/passes/stack/NativeStackCanaryCleanup.cpp`（+145 / -39）：支持 `ZF`/`ZR`/`tmpZR` 零标志及多目标 `FlagStores` 私有链清理；`storeIsFailCallSetup` 允许 fail 块内向带 `!notdec.register` 元数据的寄存器全局写入并显式拦截非寄存器全局变量写入；`valueDependsOnLocalAlloca` 放宽为允许追溯同函数内任意基本块（含 `entry` 块）的 `AllocaInst`。
  - `lib/abi/NativeExternalPrototype.cpp`（+2）：新增 `size_t __ctype_get_mb_cur_max(void)` 0-arg 原型。
  - `tests/native_register_stack_test.cpp`（+187 / -1）：新增 `testAArch64DualZeroFlagCanaryVariantIsRemoved`（正例）与 `testAArch64CanaryFailBlockExternalGlobalStoreIsKept`（负例），并修正受既有提交 `15e467a` 影响的 `testPlannerSplitsRegisterForLiveMask` 位段偏移。
- **二次审计与独立复验**：
  - `./build/bin/native_register_stack_test`：89/89 PASS（exit 0）；
  - AArch64 `date`：LLVM 22 verify OK，`call .*@__stack_chk_fail` 降至 **0**（`FUN_6d18` 等完全清零，尾声化简为直接 `ret i64 %phi`）；
  - AArch64 `du`：LLVM 22 verify OK，`call .*@__stack_chk_fail` 从 **30 → 6**（-80%；剩余 6 处为通过两级 GOT 间接地址加载 canary，保守跳过）；
  - x86_64 `fortune` 回归：LLVM 22 verify OK，`0 reads / 0 unknown`。
