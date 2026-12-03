# 栈 canary 孤儿清理提速、非指针逃逸修复与栈地址分析加速规划（2026-12-03）

## 0. 用户原始 prompt

> 阅读Arch2.md，充分理解代码。当前架构已经改进成了新的三阶段模式，旧的链路已经清理掉了。
> 当前在hexx64.so上还剩下一点寄存器访问没有消除掉，继续找问题分析，然后看看怎么修复合适。之前修复的都是代码自身的问题，如果还存在这种问题的话，就继续找到原因修复。对于这最后一点寄存器访问，还可能是有一些语义信息从外界之中恢复不出来。
> 我们的项目本身就是希望它能够和 AI 交互，其实也就是提供一些命令行的人工接口，去输入一些代码自身的语义信息。比如说函数、外部函数的参数数量、调用约定，以及变参函数的每个调用点的具体参数量等。从这个角度可以去分析一下hexx64里面的二进制语义，然后针对这种分析不出来的情况，可以输入一些信息进去。
> 最新的日志logs/20261202-08-native-semantic-hints-cli-and-3stage-wiring-plan.md底部提到了，hexx64 墙钟耗时从 ~126s 增至 ~252s（集中在 local-register-ssa），主要来自 captureCallsiteStackPointerOffsets
> 在未简化前对超大函数（如 6 万行 FUN_2b3900）额外跑了一遍 NativeStackAddressAnalysis，这个也看看怎么降低耗时。
>
> 找hexx64.so上残留的根源问题再分析思考怎么解决。因为一个问题可以会导致对某个寄存器的需求透传出去，导致大量其他的寄存器读。所以不能随便找到一个寄存器读就开始分析，大概率分析不到根因，注意要使用AGENTS.md里面介绍的RegisterReadProvenance的--register-read-audit --register-read-trace功能。其次，当前时间比较紧迫，因此需要加快迭代的速度，参考AGENTS.md里面的分级验收和多worktree并行。
> logs/20261201-01-local-ssa-deferred-interface-plan.md 里面很多的修复都挤在一起，不要这样，这次开始每次修复都创建新的单独的log文件。
> 只需要分析问题并规划怎么修复，不要实际去做，而是将规划的修复步骤分解，写个独立的规划文件到log/下，再交由dsh去执行。阅读DSH-AGENT.md了解dsh的用法。

## 1. 根因实测与定位

### 1.1 墙钟耗时暴涨（~126s → ~252s）的真正根因（`NOTDEC_TIMING=1` 实测）

用 `llvm-extract -func=FUN_2b3900` 从 `/tmp/phase0-base-snap/001-stack-frame-rewrite-after.bc` 抽取超大函数 `FUN_2b3900`（103,264 行、25,098 条 `store`、仅 6 处 `FS_OFFSET`）并打开 `NOTDEC_TIMING=1` 实测 `local-register-ssa`：

```text
[timing] local-register-ssa noreturn-truncation: 0.00 s
[timing] local-register-ssa canary-cleanup:      44.34 s   <-- 真正热点！
[timing] local-register-ssa canonicalize:         0.00 s
[timing] local-register-ssa vararg-rewrite:       0.02 s   <-- 含 captureCallsiteStackPointerOffsets
[timing] local-register-ssa spill-forward:        0.00 s
[timing] local-register-ssa summary:              2.84 s
[timing] local-register-ssa builder:              3.10 s
[timing] local-register-ssa simplification:       0.26 s
```

实测推翻了先前“主要耗时在 `captureCallsiteStackPointerOffsets`”的猜测，定位到两个真实性能瓶颈：
1. **主瓶颈（`lib/passes/stack/NativeStackCanaryCleanup.cpp` L1932–1964 + L252–343）**：
   - `eraseOrphanPrologueCanaryStores` 遍历函数内全部 25,098 条 `store` 指令，凡 `value` 是 `LoadInst` 都反向调用 `findTlsCanaryAddress(*tlsLoad)`；
   - `integerOffsetFromTlsBase` 在每一层递归都重新分配全新的 `std::set<llvm::Value *> baseVisiting` 与 `std::map<llvm::Value *, bool> baseCache` 来调 `valueIsTlsBase`，在大 PHI 图上退化为平方/指数级开销；
   - 且 `runNativeStackCanaryCleanup` 在 Phase 1 与 Phase 3 各跑一遍，叠加全模块 6,187 个函数直接制造了 **~130 秒**的额外耗时。
2. **次瓶颈（`include/notdec-bin2llvm/passes/stack/NativeStackAddress.h` L101–102 + `lib/passes/stack/NativeStackAddress.cpp` L232–266）**：
   - `NativeStackAddressAnalysis` 用 `std::map<const llvm::Instruction *, StackPointerState> Before` 与 `std::map<const llvm::BasicBlock *, StackPointerState> BlockOut`；
   - `build()` 采用朴素全块遍历（非 RPO worklist），且每轮迭代对函数内全部指令都做红黑树 `Before[&instruction] = state` 插入，收敛后再清空并全量重插。优化后不仅加速 `captureCallsiteStackPointerOffsets`，还惠及 `NativeStackFrame`、`NativeRegisterSummary`、`NativeRegisterDemandAnalysis`、`NativeRegisterInterfaceRewrite`。

### 1.2 `hexx64.so` 最后 1 条 `FS_OFFSET` 残留读根因（`FUN_32f150`）

在 `w5-hexx-hints.ll` 中，全模块 6,187 个函数仅剩 **1 条 `FS_OFFSET` 读**（`FUN_32f150:%FS_OFFSET.entry.gap_read`）：
- `FUN_32f150` 在 `bb_32f1c0` 与 `bb_32f1d8` 两处保存 TLS canary 到 `notdec_stack.native+136`（`ptr1625`）与 `notdec_stack.native+120`（`ptr1627`）；
- Phase 1 已删掉两处 `__stack_chk_fail` 尾声检查，Phase 3 的 `NativeStackFrameCleanup` 将这两个 `[RBP-40]`/`[RBP-56]` 槽位规整为 `notdec_stack.native+136`/`+120`，且全函数无任何 load 读取这两个槽，全部 `ptrtoint` 偏移为 `+64`/`+80`/`+96`/`+112`（均不重叠 `+120`/`+136`）；
- 但 `NativeStackCanaryCleanup.cpp` L1852–1860 & L1902 `orphanCanaryStoreIsSafe` 对 `call @FUN_8a5b0(..., i64 %notdec_stack.native.int1631, ...)` 的整型实参调用 `pointerEscapesSlot(operand)` 时，因 `operand` 是 `i64`（`PtrToIntInst`）而非 `ptr`，`nativeFrameConstantOffset(operand)` 返回 `nullopt`，随后退回 `pointerDerivesFromAlloca(operand, &frame)` 直接返回 `true`，把偏移 `+64` 的 `ptrtoint` 误判为逃逸了 `+120`/`+136` 槽位，导致孤儿 canary store 未被删除！

## 2. 修复方案

### 2.1 `lib/passes/stack/NativeStackCanaryCleanup.cpp`
1. **顺向寻找孤儿 canary store（L1932–1964 `eraseOrphanPrologueCanaryStores`）**：
   - 先做一遍极轻量的 `LoadInst` 扫描，收集函数内所有满足 `loadReadsRegister(*load, "FS_OFFSET") || loadReadsRegister(*load, "GS_OFFSET")` 的 TLS 基底 load（无则直接 `return`，O(N) 指针检查，亚毫秒级）；
   - 从这 1–2 个 TLS 基底 load 顺向沿有限深度的 def-use 边（`Add`/`Sub`/`ZExt`/`PHI`/`IntToPtr`/`BitCast`/`LoadInst`）收集候选 TLS canary `LoadInst`，再只检查以这些候选 `LoadInst` 为 value 操作数的 `StoreInst`（并先做 O(1) 的 `nativeFrameConstantOffset` 与 `size == 4 || size == 8` 检查，再调 `findTlsCanaryAddress(*tlsLoad)` 复核偏移 exact match）；
   - 将 `integerOffsetFromTlsBase`（L252–343）与 `valueIsTlsBase`（L197–250）的容器改为 `llvm::SmallPtrSet` / `llvm::DenseMap`，并在一次 `findTlsCanaryIntegerAddress` 调用内共享 `baseCache`（避免每层递归重造 `baseCache`）。
2. **修复 `orphanCanaryStoreIsSafe` 的 `PtrToInt` 常量偏移误判（L1841–1926）**：
   - 新增 helper `nativeFrameIntegerConstantOffset(llvm::Value *value, const llvm::DataLayout &layout)`：当 `value` 为 `PtrToIntInst`（或对其做常量 `Add`/`Sub` / `ZExt`）时，展开得到 `(AllocaInst*, int64_t offset)`；
   - 在 `pointerEscapesSlot`（L1852）中，指针走 `nativeFrameConstantOffset`，整型走 `nativeFrameIntegerConstantOffset`；只要能确定精确 `(alloca, offset)`，即按 `alloca == &frame && slotContainsAddress(offset)` 判断是否命中当前 canary 槽，仅在偏移无法静态确定时才保守退回 `pointerDerivesFromAlloca`。

### 2.2 `include/notdec-bin2llvm/passes/stack/NativeStackAddress.h` & `lib/passes/stack/NativeStackAddress.cpp`
1. 将 `Before` 与 `BlockOut` 从 `std::map` 替换为 `llvm::DenseMap`（保留外部 API 签名与返回语义 100% 不变）；
2. 在 `build()` 中：
   - 使用 `llvm::ReversePostOrderTraversal<llvm::Function *>` 排序基本块，并用 RPO 顺序 + `worklist` / `inQueue`（只把 `BlockOut` 发生变化的块的后继入队，受 `maxVisits` 保护防病态图死循环），避免每轮重扫全函数；
   - 在不动点迭代过程中，仅对 `isStackPointerLoad(inst)` 记录 `Before[&inst]`（因为 `transfer()` 仅在 SP store 时调 `addressForInteger`，而后者仅对 SP load 查 `stackPointerBefore`）；
   - 收敛后的最终遍中，保留对每个指令填充 `Before`（或按 `DenseMap` 一次性预 `reserve` 指令数填充），确保 `stackPointerBefore(anyInst)` 对所有现有调用方 100% 行为等价且零红黑树分配。

## 3. 分解实施步骤（Wave 1，交由 `dsh` 在副 worktree `/sn640/NotDec-bin2llvm2` 执行）

- **范围**：仅允许修改 `lib/passes/stack/NativeStackCanaryCleanup.cpp`、`include/notdec-bin2llvm/passes/stack/NativeStackAddress.h`、`lib/passes/stack/NativeStackAddress.cpp`、`tests/native_register_stack_test.cpp`；禁止修改 `logs/`、禁止 `git commit`/`git push`、禁止重链 `notdec-native-llvm`、禁止跑全量 `ctest`。
- **步骤**：
  1. 阅读 `lib/passes/stack/NativeStackCanaryCleanup.cpp` L197–405 与 L1790–1992，按 §2.1 完成顺向孤儿 canary 清理、共享 `baseCache` 与 `pointerEscapesSlot` 整型常量偏移展开；
  2. 阅读 `include/notdec-bin2llvm/passes/stack/NativeStackAddress.h` 与 `lib/passes/stack/NativeStackAddress.cpp` L194–325，按 §2.2 替换为 `DenseMap` + RPO worklist；
  3. 在 `tests/native_register_stack_test.cpp` 新增 2 项回归单测：
     - 含 `ptrtoint(gep %notdec_stack.native, 64)` 传参给外部调用的函数，其 `+120`/`+136` 处的孤儿 TLS canary store 应被安全清除且不误删活跃帧访问；
     - 多块 CFG + 回边下的 `NativeStackAddressAnalysis` 仍给出完全一致的 `stackPointerBefore`（含不一致汇合返回 `nullopt`）；
  4. 轻量验收：
     - `ninja -C build native_register_stack_test native_stack_pad_slot_test && build/bin/native_register_stack_test && build/bin/native_stack_pad_slot_test` 退出码 0。

## 4. 实测与验收记录

### 4.1 实施提交
- **`c06d98f`**（副 worktree `dsh` 执行，审计后线性 rebase 快进合流）：
  - `lib/passes/stack/NativeStackCanaryCleanup.cpp`：`eraseOrphanPrologueCanaryStores` 改为从 `FS_OFFSET`/`GS_OFFSET` 基底 load 顺向沿 def-use 边寻找候选 TLS canary load 与 store；`valueIsTlsBase` / `integerOffsetFromTlsBase` 改用 `SmallPtrSet`/`DenseMap` 并共享 `baseCache`；新增 `nativeFrameIntegerConstantOffset` 修复 `orphanCanaryStoreIsSafe` 对 `i64 ptrtoint` 常量偏移的误判；
  - `include/notdec-bin2llvm/passes/stack/NativeStackAddress.h` & `lib/passes/stack/NativeStackAddress.cpp`：`Before`/`BlockOut` 改为 `llvm::DenseMap`，`build()` 改为 `ReversePostOrderTraversal` + worklist（迭代期只写 SP load 的 `Before`，收敛后预 `reserve` 单遍填完）；
  - `tests/native_register_stack_test.cpp`：新增 `testPtrToIntFrameOffsetDoesNotBlockOrphanCanaryCleanup` 与 `testStackAddressAnalysisHandlesLoopAndConflictingJoin`。

### 4.2 验收与性能对比（合流 `679209a`，LLVM 22 `llvm-as` + `opt -passes=verify` 通过）
- **单测**：`native_register_stack_test`、`native_stack_pad_slot_test` 全部通过；
- **`FUN_2b3900` 单函数热点实测（`NOTDEC_TIMING=1`）**：
  - `local-register-ssa canary-cleanup`：**`44.34 s` → `0.02 s`**（**2,217× 加速**）；
  - `FUN_2b3900` `local-register-ssa` 总耗时：**`50.56 s` → `6.38 s`**；
- **`hexx64.so` 全模块墙钟耗时（6,187 函数，`/tmp/phase0-base-snap/001-stack-frame-rewrite-after.bc` `--start-stage local-register-ssa`）**：
  - 纯静态模式：**`256.83 s` → `108.92 s`**（`local-register-ssa canary-cleanup` 全模块仅 `1.34 s`，比 Plan 6 前的 `113.15 s` 基线还快 4.2 s！）；
  - `--semantic-hints` 模式：**`251.74 s` → `104.89 s`**（**2.40× 加速**）；
- **遗留观察**：`FUN_32f150` 的 1 条 `FS_OFFSET` 在 `runNativeStackCanaryCleanup` 执行时，帧偏移 `ptrtoint` 经位拼接尚未被后置 `instcombine` 折回单一 `ptrtoint`，导致仍保守保留；留待后续在 `instcombine` 之后补跑或穿透 bit-reassembly 展开即可归零。
