# AArch64 AAPCS64 变参序言与 `va_list` 恢复计划

## 用户原始 Prompt
> 阅读上面的，近期引入ARM和PE支持的进展。看看怎么进一步推进修复问题。依次选择问题分析并修复吧，参考workflow/Reviewer.md，只需要规划，具体执行交给dsh

## 1. 归属判定与根因分析

- **归属**：静态分析算法（已有 `NativeVarArgRewrite` pass 扩展，不增减 `Arch2.md` 分析阶段）。
- **影响范围**：在 AArch64 coreutils O1 全量 106 样本（`20261215-aarch64-all106-t3`，4,836 条残留读）中，AAPCS64 变参序言未识别是**最大头根因**（约占 **~3,500+ / 72%+**）：
  - `echo`（仅剩 2 读：`sp=1, x7=1`）：共同终结 sink 为 `FUN_5558`（`version_etc`，`fixed_gp=4, fixed_fp=0`）；
  - `date`（1,062 读，Top 1）与 `touch`（1,060 读，Top 2）：根源为 `FUN_75fc`（`dbg_printf`，`fixed_gp=1, fixed_fp=0`），向上游放大出 800+ 条 `x3..x7` 衍生读；
  - `dd`、`seq`、`stty`、`printf` 等同理。
- **AAPCS64 编译器序言形态**（已对照 `echo` `FUN_5558` 与 `date` `FUN_75fc` 的 `001-stack-frame-rewrite-after.ll` 实测确认）：
  1. **GP 保存区**：在入口块将 `x_{fixed_gp}..x7`（8B `load i64, ptr @x<i>`）连续存入 `notdec_stack.native` 的 `[gp_top - (8 - fixed_gp)*8 .. gp_top)`（通常 `gp_top == frameSize`）；
  2. **VR 保存区**：在入口块将 `q_{fixed_fp}..q7`（16B `notdec.partial_read.i256.i128(ptr @z<i>, 0)` 或 `load i128`）连续存入 `notdec_stack.native` 的 `[vr_top - (8 - fixed_fp)*16 .. vr_top)`（通常 `vr_top == gp_save_start` 或紧邻帧槽）；
  3. **32 字节 `struct __va_list` 初始化**（位于 `notdec_stack.native` 偏移 `va_off` 处，5 个字段 store）：
     - `va_off + 0` (`i64`)：`__stack` = `sp_entry`（或 `sp_entry + fixed_stack_bytes`，经 `NativeStackAddressAnalysis` 解析为 `EntryStackPointer` 且 `Offset >= 0`）；
     - `va_off + 8` (`i64`)：`__gr_top` = `gp_top`（经 `NativeStackAddressAnalysis` 解析为 `EntryStackPointer + 0` 当 `gp_top == frameSize`，或 `ptrtoint(frame + gp_top)`）；
     - `va_off + 16` (`i64`)：`__vr_top` = `vr_top`（`ptrtoint(frame + vr_top)` 或 `EntryStackPointer + 0` 当 `vr_top == frameSize`）；
     - `va_off + 24` (`i32`)：`__gr_offs` = `-8 * (8 - fixed_gp)`（取值 `{-64, -56, ..., -8, 0}`）；
     - `va_off + 28` (`i32`)：`__vr_offs` = `-16 * (8 - fixed_fp)`（取值 `{-128, -112, ..., -16, 0}`）。
  4. 后续按值拷贝 `va_list`（如 `ldp q0, q1, [va_list]; stp q0, q1, [arg]`）或传指针给 `vfprintf`/`version_etc_va` **保持不动**：替换为 `call void @llvm.va_start.p0(ptr %va_list_ptr)` 后语义 100% 精确等价。

## 2. 精确修改规格

### 允许修改的文件白名单
1. `include/notdec-bin2llvm/abi/NativeAbi.h`
2. `lib/abi/NativeAbi.cpp`
3. `lib/passes/vararg/NativeVarArgRewrite.cpp`
4. `tests/native_register_vararg_test.cpp`

### 详细设计（遵循 `docs/MatchingCompiler.md`）

1. **`include/notdec-bin2llvm/abi/NativeAbi.h` & `lib/abi/NativeAbi.cpp`**：
   - 新增 `bool isAArch64Abi(const NativeAbiSpec &abi);`（参考 `isX86_64SysVAbi` / `isX86_64Win64Abi` 实现：检查 `StackPointer == "sp"` 且 `IntegerInputs` 含 `x0..x7` 或 `Triple`/`Architecture` 匹配 AArch64）。

2. **`lib/passes/vararg/NativeVarArgRewrite.cpp` — AArch64 AAPCS64 变参序言分支**：
   - 在 `runNativeVarArgRewrite` 中增加 `isAArch64Abi(*abi)` 分派到 `analyzeAArch64Function` / `applyAArch64Plan`。
   - **`analyzeAArch64Function(llvm::Function &function)`**：
     - 寄存器顺序：`AArch64GpArgOrder = {"x0","x1","x2","x3","x4","x5","x6","x7"}`、`AArch64FloatArgOrder = {"z0","z1","z2","z3","z4","z5","z6","z7"}`。
     - 找到主帧 alloca（`notdec_stack.native`，拿到 `frameSize`）并用 `analyzeNativeStackAddresses(function)` 解析地址。
     - 收集入口块（首个非 helper `call` 之前）向 `frame` 常量偏移的 GP 保存（`store i64 <load @x<i>>`）与 VR 保存（`store i128 <partial_read.i256.i128(@z<i>, 0)>`）。
     - 在函数内寻找满足 5 字段布局的 32B `va_list` 窗口（同一基本块内对 `frame + va_off + {0, 8, 16, 24, 28}` 的 store，其中 `+24` 为常量 `i32` `grOffs ∈ {-64..0}` 且是 8 的倍数、`+28` 为常量 `i32` `vrOffs ∈ {-128..0}` 且是 16 的倍数）：
       - 推导出 `fixed_gp = 8 + grOffs / 8`、`fixed_fp = 8 + vrOffs / 16`（允许同一 `va_list` 多次初始化，按窗口收集；要求至少有一个保存区非空，即 `fixed_gp < 8 || fixed_fp < 8`）；
       - 校验 `+0` (`__stack`) 经 `NativeStackAddressAnalysis` 解析为 `EntryStackPointer` 且 `Offset >= 0`（或通过帧指针等价 `frame + frameSize`）；
       - 若 `fixed_gp < 8`：校验入口块连续保存了 `x_{fixed_gp}..x7`（间隔 8B），其顶端 `gp_top = last_gp_off + 8` 与 `+8` (`__gr_top`) 一致（`frame + gp_top`，或当 `gp_top == frameSize` 时 `EntryStackPointer + 0`）；
       - 若 `fixed_fp < 8`：校验入口块连续保存了 `z_{fixed_fp}..z7`（间隔 16B），其顶端 `vr_top = last_vr_off + 16` 与 `+16` (`__vr_top`) 一致（`frame + vr_top`，或当 `vr_top == frameSize` 时 `EntryStackPointer + 0`）；
       - **Soundness 护栏**：函数内（除 `va_list` 自身访问外）不能有对 GP/VR 保存区偏移的直接静态 `load`（避免误判手工写栈槽，如果存在内联手写 `va_arg` 读保存区暂保守跳过）。
   - **`applyAArch64Plan(AArch64FunctionPlan &plan, ...)`**：
     1. 删除 GP 保存区 `x_{fixed_gp}..x7` 与 VR 保存区 `z_{fixed_fp}..z7` 的保存 `store` 及死 `load`/`partial_read` 链；
     2. 对每个 `va_list` 初始化窗口：在最早的字段 store 之前插入 `call void @llvm.va_start.p0(ptr %va_list_ptr)`（`%va_list_ptr` 为 `frame + va_off`）；
     3. 删除该窗口的 5 条字段 store，并用类似 `eraseDeadOverflowScratchRegStores` + `eraseDeadValueChain` 清理 `+0`/`+8`/`+16` 对应的死中转寄存器 store（如 `store i64 %sp, ptr @x4`）与死 `@sp` 读，消除残留 `@sp` 读；
     4. 挂 `!notdec.vararg` 元数据（`fixed_gp=...`, `fixed_fp=...`, `save_area=...`, `va_list=...`, `saved=...`, `source=aarch64_aapcs64_pattern`）。

3. **`tests/native_register_vararg_test.cpp`**：
   - 新增 AArch64 AAPCS64 正例单测：
     - `version_etc` 形态（`fixed_gp=4, fixed_fp=0`，保存 `x4..x7` + `q0..q7`，`__stack`/`__gr_top` 为 `%sp`，`__vr_top` 为 `frame+224`，`__gr_offs=-32`, `__vr_offs=-128`，随后 `ldp`/`stp` 按值拷贝）；
     - `dbg_printf` 形态（`fixed_gp=1, fixed_fp=0`，保存 `x1..x7` + `q0..q7`，`__stack`/`__gr_top` 为 `add %sp_curr, 304`）；
   - 新增 AArch64 负例单测：
     - 缺少 `x7` 保存（不连续）或 `__gr_offs` 与保存区不匹配，确认保守跳过不改写。

## 3. 轻量验收标准

1. `ninja -C build native_register_vararg_test notdec-native-llvm` 编译 0 错误；
2. `./build/bin/native_register_vararg_test` 全部 PASS；
3. 对 AArch64 `echo`（`/sn640/NotDec-bin2llvm-Bench/binaries/coreutils/gcc13-aarch64/O1/echo`）与 `date`（`.../O1/date`）运行 `notdec-native-llvm --all-confirmed`，验证 LLVM 22 `llvm-as` + `opt -passes=verify` 全部通过，且：
   - `echo` 残留读从 2 降至 **0**（`FUN_5558` 重写为 4 固定参 + `...` + `llvm.va_start`）；
   - `date` 残留读从 1,062 大幅暴跌（`FUN_75fc` `dbg_printf` 重写为 1 固定参 + `...` + `llvm.va_start`）；
4. x86_64 Linux `fortune` 回归 0 reads / 0 unknown / verify OK。

## 4. 实施与验收结果（2026-12-16）

- **改动文件**：
  - `include/notdec-bin2llvm/abi/NativeAbi.h`、`lib/abi/NativeAbi.cpp`（+20）：新增 `isAArch64Abi(const NativeAbiSpec &)`（检查 `sp` 栈指针与 `x0..x7` 整数输入）。
  - `lib/passes/vararg/NativeVarArgRewrite.cpp`（+709 / -1）：新增 AArch64 AAPCS64 变参序言匹配与改写（`analyzeAArch64Function` / `applyAArch64Plan`，识别入口 GP/VR 连续保存区与 32B `va_list` 五字段窗口，支持 `%sp` / `add %sp_curr, frameSize` / `ptrtoint(frame+top)` 三种顶端表示，插 `llvm.va_start.p0` 并清理死中转寄存器 store 与死 `@sp` 读，挂 `!notdec.vararg` 元数据）。
  - `tests/native_register_vararg_test.cpp`（+536）：新增 4 个 AArch64 正/负例单测（`version_etc` 形态、`dbg_printf` 形态、不连续保存区、 `__gr_offs` 失配）。
- **二次审计与独立复验**：
  - `./build/bin/native_register_vararg_test`：65/65 PASS（exit 0）；
  - AArch64 `echo`：LLVM 22 verify OK，`reads 2 → 0`（`FUN_5558` 重写为 `(i64 %x0.arg, i64 %x1.arg, i64 %x2.arg, i64 %x3.arg, ...)` + `llvm.va_start.p0`）；
  - AArch64 `date`：LLVM 22 verify OK，`reads 1,062 → 1`（-99.91%！`FUN_75fc` `dbg_printf` 重写为 `(i64 %x0.arg, ...)` + `llvm.va_start.p0`）；
  - x86_64 `fortune` 回归：LLVM 22 verify OK，**0 reads / 0 unknown**。
