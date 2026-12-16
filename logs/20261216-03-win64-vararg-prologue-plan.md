# Win64 变参 `va_start` 序言识别与调用点配套修复计划

## 用户原始 Prompt
> 阅读上面的，近期引入ARM和PE支持的进展。看看怎么进一步推进修复问题。依次选择问题分析并修复吧，参考workflow/Reviewer.md，只需要规划，具体执行交给dsh

## 1. 归属判定与根因分析

- **归属**：静态分析算法（编译器模式匹配 pass 扩展，不增减 `Arch2.md` 中的分析阶段）。
- **影响范围**：在 `20261216-wave1-msvc2022-x64-all55-520afae`（165 个 MSVC PE）的 1605 条残留寄存器读中，Win64 变参序言未识别直接导致 `R9=621, R8=507, RDX=245, RSP≈195`（合计约 **98.1%**）。
- **根因**：
  1. `lib/passes/vararg/NativeVarArgRewrite.cpp:1564` 仅在 `isX86_64SysVAbi(*abi)` 下运行，对 Win64 PE 直接跳过；
  2. MSVC UCRT `<stdio.h>` 将 `printf`/`fprintf`/`sprintf` 等变参包装编译进 `.exe`：入口块把变参后缀寄存器 `R_k..R_3`（`{RCX, RDX, R8, R9}`，连续到 `R9`）按 8B 步进存入 caller 32B shadow space `[RSP_entry + 8*(k+1) .. +32]`（有时也同时保存固定参数 `R_0..R_{k-1}` 到 `[RSP_entry + 8 .. +8*k]`），并计算 `va_start` 地址 `RSP_entry + 8*(k+1)`（`Od` 存入局部栈槽 `%ap_slot`，`O1/O2` 寄存器化直接传给 `__stdio_common_vfprintf` 等）。
  3. 由于未识别为变参函数，所有 1~3 参调用点均被迫补出未写入的 `RDX/R8/R9` 读，且函数内固定参数的 shadow 槽及 `va_start` 地址计算保留了 `@RSP` 读。
  4. 下游两处 Win64 变参调用点配套缺失：
     - `lib/passes/register/NativeRegisterDemandAnalysis.cpp:2277` `firstVarArgOverflowStackOffset` 默认起点为 `Abi.StackShift`（8），Win64 应跳过 32B shadow space（起点 `Abi.StackShift + 32 = 40`）；
     - `lib/passes/register/NativeRegisterInterfaceRewrite.cpp:3781` `appendVarArgTails` 在 Win64 变参调用传浮点实参时（ABI 规定同时写入 `XMMi` 和对应 `RCX/RDX/R8/R9`），若同时保留同位置 `index` 的 GP 与 Float tail，会导致重复传参。

## 2. 精确修改规格

### 允许修改的文件白名单
1. `lib/passes/vararg/NativeVarArgRewrite.cpp`
2. `lib/passes/register/NativeRegisterDemandAnalysis.cpp`
3. `lib/passes/register/NativeRegisterInterfaceRewrite.cpp`
4. `tests/native_register_vararg_test.cpp`

### 详细设计（遵循 `docs/MatchingCompiler.md`）

1. **`lib/passes/vararg/NativeVarArgRewrite.cpp` — Win64 变参序言分支**：
   - 在 `runNativeVarArgRewrite`（~line 1564）中同时接受 `isX86_64SysVAbi(*abi)` 和 `isX86_64Win64Abi(*abi)`，按 ABI 分派到现有 SysV 路径或新增的 Win64 路径（`analyzeWin64Function` / `applyWin64Plan`）。
   - 在 `foldManualVaArgSequences`（~line 3925）入口增加 SysV 守卫（`isX86_64SysVAbi(*abi)`），防止 SysV 24B `va_list` 菱形折叠误触 Win64。
   - **`analyzeWin64Function(llvm::Function &function)`**：
     - 寄存器顺序 `Win64GpArgOrder = {"RCX", "RDX", "R8", "R9"}`，对应 shadow space 偏移 `{8, 16, 24, 32}`。
     - 使用 `analyzeNativeStackAddresses(function)` 解析入口块（首个非 `notdec.*`/`llvm.*` `call` 之前）向 `[RSP_entry + 8*(i+1)]` 的 64-bit 寄存器保存 `store i64 <load @R_i>, ptr (inttoptr (RSP_entry + 8*(i+1)))`（允许 `load` 经 cast/同块直接引用）。
     - 在函数内寻找 `va_start` 地址计算候选：经 `NativeStackAddressAnalysis` 解析为 `Offset ∈ {8, 16, 24, 32}`（对应 `k = Offset / 8 - 1 ∈ {0, 1, 2, 3}`）且**非**仅被直接 `inttoptr`+`load`/`store` 解引用（即作为指针/整数值写入局部栈槽、非 RSP 寄存器或传入 `call`）。
     - **Soundness 护栏**（全部满足才命中，否则整体放弃）：
       1. 存在唯一的 `firstVarArgOffset = 8 * (k + 1)` 候选（多个等价指令计算出同一 `firstVarArgOffset` 允许一并收集替换）；
       2. 入口块连续保存了完整的变参后缀 `R_k .. R_3` 到 `[RSP_entry + 8*(k+1) .. +32]`；
       3. 函数内不存在对变参后缀槽 `[RSP_entry + firstVarArgOffset .. +32]` 的直接 `load`（避免误判普通参数 home 后直接读回）；
       4. 当 `k == 3`（仅保存了 `R9` 单个寄存器）时，额外要求函数内存在对已知 `va_list` 消费者外部函数（如名含 `vprintf`/`vfprintf`/`vsprintf`/`vsnprintf`/`__stdio_common_v`）的直接调用，防止把普通 4 参函数取 `&arg4` 误判为变参。
   - **`applyWin64Plan(Win64FunctionPlan &plan, ...)`**：
     1. 删除变参后缀 `R_k .. R_3` 的保存 `store` 及死地址/死寄存器读链（不影响其他仍被使用的指令）；
     2. 对于固定参数 `0 .. k-1` 的 shadow 槽 `[RSP_entry + 8*(i+1)]`：若函数内对该槽仅有直接 `load`/`store` 访问（无地址逃逸），为每个访问到的槽创建 8B `alloca [8 x i8], align 8`（命名为 `notdec_stack.shadow.<off>` 并调用 `notdec.register.native_frame.keep`），将对应的直接 `load`/`store` 指针改写到该 local alloca，消除残余 `@RSP` 读；
     3. 在入口块 alloca 区插入 `%notdec.va_list = alloca ptr, align 8`，在每处 `va_start` 地址计算点插：
        ```llvm
        call void @llvm.va_start.p0(ptr %notdec.va_list)
        %notdec.va_list.val = load ptr, ptr %notdec.va_list, align 8
        %notdec.va_list.int = ptrtoint ptr %notdec.va_list.val to i64
        ```
        将原地址计算 `V` 替换为其整数/指针结果并清理死指令；
     4. 挂 `!notdec.vararg` 元数据（`fixed_gp=k`, `fixed_fp=0`, `save_area=0`, `va_list=0`, `saved=...`, `source=x86_64_win64_pattern`）。

2. **`lib/passes/register/NativeRegisterDemandAnalysis.cpp`**：
   - `firstVarArgOverflowStackOffset`（~line 2276）：若 `isX86_64Win64Abi(Abi)`，默认 `end = std::max<uint64_t>(Abi.StackShift, Abi.StackShift + 32)`（40），跳过 32B shadow space。
   - `initializeLocalBoundaryValues`（~line 3415 / 3480）：在 `isX86_64Win64Abi(Abi)` 下，变参尾巴寄存器仅通过 GP 槽（`RCX/RDX/R8/R9`）传递（Win64 ABI 规定变参浮点实参同步放入对应 GP 槽），当 `isFloat` 为 true 时跳过，避免把无关 `ZMM` 或重复浮点拉入需求。

3. **`lib/passes/register/NativeRegisterInterfaceRewrite.cpp`**：
   - `appendVarArgTails`（~line 3780）：在 `isX86_64Win64Abi(Abi)` 下，若同位置 `index` 已有 GP tail（或所有 Win64 变参 tail 仅保留 GP 槽，因为 Win64 `va_list` 仅读取 GP home area），跳过 Float tail，避免浮点变参重复传两遍。

4. **`tests/native_register_vararg_test.cpp`**：
   - 新增正例单测：
     - Win64 `O2` 寄存器化 `va_start`（`printf` 1 固定参，保存 `RCX..R9`，计算 `RSP+16` 传给 `__stdio_common_vfprintf`）；
     - Win64 `Od` 落栈 `va_start`（`printf` 1 固定参，保存 `RCX..R9`，`RSP+16` 存入帧槽，`RCX` 从 `[RSP+8]` 读回）；
     - Win64 `fprintf`（2 固定参，保存 `RDX/R8/R9`，计算 `RSP+24`）；
   - 新增负例单测：
     - 普通 Win64 函数保存 `RCX/RDX` 到 shadow space 并直接读回（不应误判为变参）；
     - 普通 4 参 Win64 函数保存 `R9` 到 `[RSP+32]` 并取 `&[RSP+32]` 传给非 `v*printf` 函数（不应误判为变参）。

## 3. 轻量验收标准

1. `ninja -C build native_register_vararg_test native_pe_test notdec-native-llvm` 编译 0 错误；
2. `./build/bin/native_register_vararg_test` 与 `./build/bin/native_pe_test` 全部 PASS；
3. 对真实 PE 样本 `O2/fannkuch.exe`、`Od/fannkuch.exe`、`O2/linpack-pc.exe` 运行 `notdec-native-llvm --all-confirmed`，通过 LLVM 22 `llvm-as` + `opt -passes=verify`，`--register-read-audit` 确认 `fannkuch` 残留读清零（或接近 0）且 `printf`/`fprintf` 被正确重写为变参签名 + `llvm.va_start`；
4. x86_64 Linux `fortune` 回归 0 reads / 0 unknown / verify OK。

## 4. 实施与验收结果（2026-12-16）

- **改动文件**：
  - `lib/passes/vararg/NativeVarArgRewrite.cpp`（+716 / -1）：新增 Win64 变参序言匹配与改写（`analyzeWin64Function` / `applyWin64Plan`，含 `k=3` 已知 `va_list` 消费者护栏、固定参数 shadow 槽本地化为 `notdec_stack.shadow.<off>`、`llvm.va_start.p0` 插入与地址值替换、`!notdec.vararg` 元数据附加）；在 `foldManualVaArgSequences` 入口增加非 SysV ABI 守卫。
  - `lib/passes/register/NativeRegisterDemandAnalysis.cpp`（+16）：`firstVarArgOverflowStackOffset` 在 Win64 下跳过 32B shadow space（起点 `Abi.StackShift + 32`）；Win64 变参尾巴跳过 `isFloat` 避免重复拉起浮点寄存器需求。
  - `lib/passes/register/NativeRegisterInterfaceRewrite.cpp`（+9）：`appendVarArgTails` 在 Win64 下跳过 `tail.Float`，避免浮点变参被 GP 与 Float 重复传参。
  - `tests/native_register_vararg_test.cpp`（+462）：新增 5 组 Win64 正/负例单测（O2 printf、Od printf、fprintf、普通 shadow space 读回、普通 4 参取 `&arg4` 传非 `v*printf` 函数）。
- **二次审计与独立复验**：
  - `./build/bin/native_register_vararg_test`：59/59 PASS（exit 0）；
  - `./build/bin/native_pe_test`：65/65 PASS（exit 0）；
  - 真实 PE 验证（LLVM 22 `llvm-as` + `opt -passes=verify` 全部 exit 0）：
    - `O2/fannkuch.exe`：14 reads → **0 reads**（`FUN_140001340` 重写为 `(i64 %RCX.arg, ...)` + `llvm.va_start.p0`）；
    - `Od/fannkuch.exe`：12 reads → **0 reads**（`FUN_1400018c0` 重写为 `(i64 %RCX.arg, ...)` + `notdec_stack.shadow.8` + `llvm.va_start.p0`）；
    - `O2/linpack-pc.exe`：79 reads → **0 reads**（`FUN_140002450` 重写为 `(i64 %RCX.arg, i64 %RDX.arg, ...)` + `llvm.va_start.p0`）；
  - x86_64 `fortune` 回归：LLVM 22 verify OK，**0 reads / 0 unknown**。
