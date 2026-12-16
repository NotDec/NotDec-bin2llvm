# AArch64 AAPCS64 `tree-stdarg` 收缩保存区变参序言识别计划

## 用户原始 Prompt
> Unobserved 读是什么意思？继续按照同样流程规划并推进吧

## 1. 归属判定与根因分析

- **归属**：静态分析算法（已有 `NativeVarArgRewrite` pass 扩展，不增减 `Arch2.md` 分析阶段）。
- **现象**：AArch64 coreutils O1 Wave 2 剩余 1,667 条读中，`x5=344, x3=324, x4=283`（合计 **951 / 1,667 ≈ 57%**）集中出现在 `rm`/`mv`/`chcon`/`chown`/`chgrp`/`chmod`/`dd`/`du`/`df` 等样本中。
- **精确根因**（通过 `O1/rm` `--register-read-trace 'FUN_81f4:%x5.clobber_read'` 及 `FUN_b050` 快照定位）：
  - `FUN_b050`（`rpl_fcntl` / `openat_safer` 等）经 GCC `-O1` `tree-stdarg.cc`（`pass_stdarg`）优化后，编译器静态证明该函数体：
    1. 永不读取浮点变参：设 `__vr_offs = 0`，完全不保存 `q0..q7`，仅将 `__vr_top` 设为 GP 保存区底端（如 `frame + 96`）；
    2. 最多读取 `N` 个 GP 变参（如 `N = 4`，即 `va_list_gpr_size = 32`）：只保存 `x_{k} .. x_{k + N - 1}`（例如 `x2, x3, x4, x5`，不保存 `x6, x7`！）到 `[gp_top - N*8 .. gp_top)`，并设 `__gr_offs = -N * 8`（`-32`）。
  - 现有 `analyzeAArch64Function`（`lib/passes/vararg/NativeVarArgRewrite.cpp`）硬编码要求 GP 保存区必须以 `x7` 结尾（`startGp = 8 + gr_offs / 8`），且在 `vr_offs == 0` 时可能对 `__vr_top` 做了不必要限制，导致 `FUN_b050` 未被识别。

## 2. 精确修改规格

### 允许修改的文件白名单
1. `lib/passes/vararg/NativeVarArgRewrite.cpp`
2. `tests/native_register_vararg_test.cpp`

### 详细设计（遵循 `docs/MatchingCompiler.md`）

1. **`lib/passes/vararg/NativeVarArgRewrite.cpp`（`analyzeAArch64Function`）**：
   - 计算 `savedGpCount = -grOffs / 8`（`0..8`）和 `savedFpCount = -vrOffs / 16`（`0..8`），保持至少一个非零（`savedGpCount > 0 || savedFpCount > 0`）。
   - **GP 保存区匹配（支持 `tree-stdarg` 收缩）**：
     - 当 `savedGpCount > 0` 时，不再硬编码 `startGp = 8 - savedGpCount`（要求保存到 `x7`）；
     - 改为在入口块 GP 保存集合中寻找长度为 `savedGpCount` 的**严格连续寄存器段** `x_{k} .. x_{k + savedGpCount - 1}`（`0 <= k` 且 `k + savedGpCount <= 8`），满足：
       1. 偏移按 8B 严格递增：`off(x_{k+i}) == gpSaveStart + i * 8`；
       2. 顶端 `gpTop = gpSaveStart + savedGpCount * 8` 与 `va_list + 8`（`__gr_top`）精确匹配（`frame + gpTop` 或当 `gpTop == frameSize` 时 `EntryStackPointer + 0`）；
       3. 若存在唯一匹配段（通常以 `x7` 结尾，或在 `tree-stdarg` 收缩时以 `x_{k + savedGpCount - 1}` 结尾），则 `fixed_gp = k`！
   - **VR 保存区匹配（同样支持 `tree-stdarg` 收缩与 `vr_offs == 0`）**：
     - 当 `savedFpCount == 0`（`vr_offs == 0`）时，不需要任何 VR 保存，`va_list + 16`（`__vr_top`）只要是同帧地址（`frame + off`）或栈地址（`EntryStackPointer + off`）即接受；
     - 当 `savedFpCount > 0` 时，同样支持连续段 `z_{f} .. z_{f + savedFpCount - 1}`（`0 <= f` 且 `f + savedFpCount <= 8`），偏移按 16B 严格递增且顶端 `vrTop` 与 `va_list + 16`（`__vr_top`）精确匹配，`fixed_fp = f`。
   - **Soundness 护栏**：
     - 若有多个候选连续段满足同一 `gpTop`（歧义），保守跳过；
     - 保持原有对 GP/VR 保存区偏移无直接静态 `load` 的检查（注意：`va_list` 结构体自身的 `load` 不在保存区范围内，不受影响）。
     - 确认当 `FUN_b050` 保存区删掉、5 个字段 store 替换为 `llvm.va_start.p0(ptr %va_list_ptr)` 后，函数体后续对 `va_list` 的读（`__gr_offs`/`__gr_top`/`__stack`）均合法且无残余 `@sp` 读。

2. **`tests/native_register_vararg_test.cpp`**：
   - 新增正例：`testAArch64ShrunkStdargSaveAreaIsRewritten`（模拟 `FUN_b050` `rpl_fcntl`：保存 `x2..x5` 至 `[96..120]`、无 VR 保存、`__stack=%sp`、`__gr_top=%sp`、`__vr_top=frame+96`、`__gr_offs=-32`、`__vr_offs=0`，验证重写为 `fixed_gp=2, saved=x2,x3,x4,x5` + `llvm.va_start.p0`）；
   - 新增负例：`testAArch64ShrunkSaveAreaRejectsNonContiguousRegs`（如保存 `x2, x3, x5, x6` 缺 `x4`，确认保守跳过）。

## 3. 轻量验收标准

1. `ninja -C build native_register_vararg_test notdec-native-llvm` 编译 0 错误；
2. `./build/bin/native_register_vararg_test` 全部 PASS；
3. 对 AArch64 `O1/rm` 与 `O1/dd` 运行 `notdec-native-llvm --all-confirmed`，验证 LLVM 22 `llvm-as` + `opt -passes=verify` 全部通过，且：
   - `O1/rm` 残留读从 64 暴跌（`FUN_b050` 重写为 `(i32/i64 %x0, i32/i64 %x1, ...)` + `llvm.va_start.p0`）；
   - `O1/dd` 残留读从 225 大幅下降；
4. x86_64 Linux `fortune` 回归 0 reads / 0 unknown / verify OK。

## 4. 实施与验收结果（2026-12-16）

- **改动文件**：
  - `lib/passes/vararg/NativeVarArgRewrite.cpp`（+148 / -79）：在 `analyzeAArch64Function` 新增 `findAArch64SaveSegmentCandidates`，基于 `savedGpCount = -gr_offs / 8` 与 `savedFpCount = -vr_offs / 16` 查找唯一严格连续、偏移递增且顶端与 `__gr_top`/`__vr_top` 精确匹配的寄存器保存段，支持 GCC `tree-stdarg` 收缩保存区及 `__vr_offs == 0` 无 VR 保存形态，存在歧义时保守跳过。
  - `tests/native_register_vararg_test.cpp`（+184）：新增 `testAArch64ShrunkStdargSaveAreaIsRewritten`（正例）与 `testAArch64ShrunkSaveAreaRejectsNonContiguousRegs`（负例）。
- **二次审计与独立复验**：
  - `./build/bin/native_register_vararg_test`：67/67 PASS（exit 0）；
  - AArch64 `O1/rm`：LLVM 22 verify OK，`reads 64 → 2`（-96.9%，`FUN_b050` 重写为 `(i32 %x0.arg, i64 %x1.arg, ...)` + `llvm.va_start.p0`）；
  - AArch64 `O1/dd`：LLVM 22 verify OK，`reads 225 → 27`（-88.0%）；
  - x86_64 `fortune` 回归：LLVM 22 verify OK，**0 reads / 0 unknown**。
