# AArch64 (ARM64) ELF 支持与 Coreutils O1 基准接入规划

## 原始用户 Prompt

> /goal 向那边/sn640/NotDec-bin2llvm-Bench/模仿现在的case，为coreutils引入arm64的binary，并基于这个binary上测试并引入arm64的对ELF文件的支持。参考workflow/Reviewer.md，只需要规划，具体的执行交给DSH。简单的细节交由你来决定，按照推荐的方式，但是如果有没有考虑到的，不确定的事情，再停下来讨论。现有的代码仅针对x86_64做了支持，因此可能部分不适用arm架构的需要增加对应的if语句，判断架构。ARM64方面，仅引入O1编译的binary。目标是引入并实现初步的支持后，过一遍引入的这些binary上出现的各种问题，把其中简单的问题（不会导致大的现有分析架构变化，不增加分析步骤的问题）修复一轮即可停止goal。复杂问题的探索和修复状态可以先放到一个分支，最后goal结束后统一讨论怎么处理

## 总体计划

1. **Bench 侧引入 ARM64 coreutils O1（T1，DSH 执行）**：
   - 安装 `gcc-aarch64-linux-gnu`、`binutils-aarch64-linux-gnu`、`libc6-dev-arm64-cross`；
   - 新增 `/sn640/NotDec-bin2llvm-Bench/scripts/build_coreutils_aarch64.py`（参照 `ingest_coreutils_from_bench2.py` 与 `build_coreutils_clang_gt.py`）；
   - 从 `/sn640/coreutils` 交叉编译 `-O1 -g` ARM64 ELF，严格 strip（零 `.debug_*`、零 `.symtab`，`readelf -SW` 强校验）写入 `binaries/coreutils/gcc13-aarch64/O1/<name>`，调试载体写入 `debug-info/coreutils/gcc13-aarch64/O1/<name>.debug-carrier`，生成 `binaries/coreutils/gcc13-aarch64/manifest.tsv`；
   - 验证 `/usr/local/bin/ddisasm` 对 ARM64 `echo` 可正常生成 `.gtirb`。
2. **代码库只读审计与 AArch64 规格设计（Reviewer）**：
   - 按 `Arch2.md` 分层逐模块审计：Phase 0 (`NativeLinkedImage` / `NativeAddressResolver`)、Discovery (`NativeAnalysis*` / `NativeElfFacts` / `NativeGtirbFacts` / `NativeSleighSeeds` / `NativeEhFrame` / `NativeX86*`)、ABI (`NativeAbi` / `NativeExternalPrototype`)、Sleigh Lowering (`PcodeLowerer*` / `RegisterStorage`)、Stack (`NativeStack*`)、VarArg (`NativeVarArgRewrite`)、Register Elimination (`lib/passes/register/*`)、Function Pointer Promotion。
   - 输出精确的文件白名单、行号段与架构判断 guard 规格。
3. **初步实现 AArch64 ELF 支持（T2，DSH 执行）**：
   - 在独立 worktree（`feat/aarch64-elf-support`）按规格实现上述各层 AArch64 支持与 x86-only guard，补齐单测。
4. **端到端验证与全量 ARM64 coreutils O1 扫描**：
   - 先用 `echo` 与 `coreutils-smoke-14` 验证 `notdec-native-llvm` + LLVM 22 `llvm-as`/`opt -passes=verify` + `--register-read-audit`；
   - 再跑全量 `gcc13-aarch64/O1` coreutils，收集失败、verify 失败、unknown 与残留寄存器读根因分类。
5. **简单问题一轮集中修复与合流**：
   - 将问题分为“简单问题（不增减 `Arch2.md` 分析步骤，不改变现有分析架构）”与“复杂/架构类问题”；
   - 简单问题逐项拆单交 DSH 修复、二次审计、验证 ARM64 coreutils + x86_64 `fortune` 无回归后线性快进合流到 `main`。
6. **复杂问题探索归档与总结**：
   - 复杂/架构类问题保留探索/修复状态在独立分支（不合并 `main`），在目标结束时统一汇报讨论。

---

## 阶段 2：代码库架构相关路径审计与 T2 初步实现规格

逐层审计 `/sn640/NotDec/external/NotDec-bin2llvm` 主链（对应 `Arch2.md` §7.2），确认引入 AArch64 ELF 初步支持需要改动以下模块（不增减任何 `Arch2.md` 分析阶段）：

### 1. Phase 0: `lib/link/NativeLinkedImage.cpp`
- 新增 `aarch64Traits()`（`LIEF::ELF::ARCH::AARCH64`），注册动态重定位分类：
  - `AARCH64_RELATIVE` -> `Relative` (0)
  - `AARCH64_GLOB_DAT` -> `GlobDat` (0)
  - `AARCH64_JUMP_SLOT` -> `JumpSlot` (0)
  - `AARCH64_ABS64` -> `Absolute` (8)
  - `AARCH64_COPY` -> `Copy` (0)
  - `AARCH64_IRELATIVE` -> `IRelative` (0)
  - `AARCH64_TLS_TPREL64` -> `TlsTpOff` (8)
  - `AARCH64_TLS_DTPMOD64` -> `TlsDtpMod` (8)
  - `AARCH64_TLS_DTPREL64` -> `TlsDtpOff` (8)
  - `AARCH64_TLSDESC` -> `TlsDtpMod` (0)
- `traitsForArch` 返回 `&aarch64Traits()`；更新 433 行提示文案加入 `aarch64`。
- `.plt` 匹配（852–885 行）：AArch64 `.plt` 头部为 32 字节（非 x86 的 16 字节），且可能含 `bti c` 前缀。对 `image.Arch_ == LIEF::ELF::ARCH::AARCH64`：
  - 扫描 `.plt`（及 `.plt.sec` 若存在），按 4 字节对齐解码 `adrp x16, #page` (`(insn & 0x9f00001f) == 0x90000010`) + 紧随的 `ldr x17, [x16, #uimm12*8]` (`(insn & 0xffc003ff) == 0xf9400211`)，算出精确 `gotAddr` 与 `jumpSlots` / `globDatFunctions` 匹配（若前一条是 `bti c = 0xd503245f` 则 `StubAddress` 取 `bti c` 地址）；
  - 若上述解码未命中，回退到标准 AArch64 `.plt` 布局：`plt->Address + 32 + index * 16`。

### 2. Discovery: `lib/discovery/`
- `lib/discovery/NativeAnalysis.cpp`（95–125 行）：
  - `nativeElfArchitectureSpec` 增加 `case LIEF::ELF::ARCH::AARCH64:` 返回 `{"AARCH64.sla", "AARCH64.pspec", "AARCH64.cspec"}`；
  - 更新 `unsupportedNativeElfArchitectureMessage` 文案包含 `aarch64`。
- `lib/discovery/NativeAnalysisSupport.cpp`（47–106 行）：
  - `supportsRelocationPltAnalysis` 增加 `LIEF::ELF::ARCH::AARCH64`；
  - `isRelativeRelocation`、`isGlobDatRelocation`、`isJumpSlotRelocation`、`isAbsoluteExternalFunctionPointerRelocation`、`isIRelativeRelocation` 增加 `AARCH64_*` 分支。
- `lib/discovery/NativeElfFacts.cpp`（29–35 行）：更新不支持架构的提示文案。
- `lib/discovery/NativeX86Facts.cpp`（10–14、75–83 行）：
  - `X86PcThunkAnalyzer::run` 增加 `arch != LIEF::ELF::ARCH::I386` 守卫；
  - `X86JumpTableAnalyzer::run` 增加 `arch != LIEF::ELF::ARCH::X86_64 && arch != LIEF::ELF::ARCH::I386` 守卫，避免在 AArch64 上误跑 x86 跳表模式匹配。

### 3. ABI 与外部原型: `lib/abi/`
- `lib/abi/NativeAbi.cpp`（283–317 行）：
  - Ghidra `AARCH64.cspec` 中浮点寄存器使用 `storage="float"`（无 `metatype="float"`），且隐式返回地址寄存器 `x8` 使用 `storage="hiddenret"`；
  - `paramEntryFromElement`：若 `attr(elem, "storage") == "hiddenret"`，返回 `std::nullopt`（避免 `x8` 排在 `x0` 之前抢占第一整数形参槽）；若 `entry.MetaType.empty() && attr(elem, "storage") == "float"`，置 `entry.MetaType = "float"`。
- `lib/abi/NativeExternalPrototype.cpp`（405–442 行）：
  - `__divti3`/`__modti3`/`__udivti3`/`__umodti3` 的 128 位返回寄存器列表不再硬编码仅 `RAX`/`RDX`，根据模块 ABI（`abi.IntegerOutputsInOrder` 或 `abi.StackPointerRegister == "sp"`）在 AArch64 下映射为 `x0`/`x1`。

### 4. Sleigh Lowering: `lib/core/`
- `lib/core/PcodeToLLVMSupport.cpp`（23–42 行）：
  - `inferPointerByteSizeFromRegisters` 增加 `sp` (size 8) + `pc` (size 8) -> 返回 `8`，确保设置 64-bit DataLayout (`e-p:64:64`)。
- `lib/core/PcodeLowererCore.cpp`：
  - `isX64GprUnitName`（195–206 行）扩展支持 AArch64 64-bit GPR `x0..x30`（AArch64 写 `wN` 同样零扩展到 `xN`）；
  - `prepareX86CallReturnStackSuppression`（580–760 行）：新增 AArch64 Link Register 隐式调用/返回副作用抑制（`sp` + `pc` + `x30` 存在时）：
    - 在含 `Call`/`CallInd` 的同一条指令内（`bl`/`blr`），抑制 `COPY x30, const(inst_start + inst_size)`（与 x86 压栈返回地址等价，避免每个 `bl` 后残留死 `@x30` 写）；
    - 在含 `Return` 的同一条指令内（`ret`），抑制 `COPY pc, x30`（或任意 `COPY pc, Rn` 后紧跟 `Return [pc]`），避免每个函数末尾的 `ret` 把 `@x30` 拖成伪入口参数或产生死 `@pc` 写。

### 5. Stack Passes: `lib/passes/stack/`
- `lib/passes/stack/NativeStackAddress.cpp`（200–212 行）：
  - 增加 `else if (StackPointerName == "sp") framePointerName = "x29";`。
- `lib/passes/stack/NativeStackFrame.cpp`（371–386、944–951 行）：
  - `framePointerRegisterNames` / `isFramePointerRegisterName` 增加 `"x29"`；
  - `isFlagRegisterGlobal` 增加 AArch64 标志寄存器 `"NG"`, `"ZR"`, `"CY"`, `"OV"`, `"shift_carry"`, `"tmpCY"`, `"tmpOV"`, `"tmpNG"`, `"tmpZR"`。
- `lib/passes/stack/NativeStackCanaryCleanup.cpp`（458–463、501–509 行）：
  - `offsetFromFramePointer` 与 `isFramePointerRegister` 增加 `"x29"`。

### 6. Register Passes: `lib/passes/register/`
- `lib/passes/register/RegisterModel.cpp`（110–155 行）：
  - `storageUnitName` 增加 AArch64 向量/浮点寄存器映射：`q<n>`、`d<n>`、`s<n>`、`h<n>`、`b<n>`、`v<n>` -> `z<n>`（若 `z<n>` 存在）或 `q<n>`；`w<n>` -> `x<n>`（若 `x<n>` 存在）；
  - `isSegmentBaseUnit` 增加 `"tpidr_el0"` 与 `"tpidrro_el0"`。
- `lib/passes/register/RegisterEliminationModel.cpp`（240–330、844–849 行）：
  - 泛化 `abiPassesFirstIntegerInRdi` 为 `abiFirstIntegerInputRegister`（返回 `"RDI"` 或 `"x0"`），让 `error(status, ...)` / `error_at_line` 条件 noreturn 截断同时支持 AArch64；
  - `isValueCarryingRegisterName` 增加 AArch64 GPR `"x0"`..`"x30"` 与 `"sp"`。
- `lib/passes/register/RegisterSummarySupport.cpp`（954–970 行）：
  - `isX64GprName` / `isX64Low32GprWrite` 增加 AArch64 `"x0"`..`"x30"`（写 `wN` 清零高 32 位）。
- `lib/passes/register/NativeRegisterPreSummaryPeephole.cpp`（743、915–934 行）：
  - 743 行栈指针排除增加 `"sp"`；
  - `isSplittableRegisterGlobal` 排除列表增加 AArch64 标志位（`NG`/`ZR`/`CY`/`OV`/`shift_carry`/`tmpCY`/`tmpOV`/`tmpNG`/`tmpZR`）、`tpidr_el0`/`tpidrro_el0`、以及向量/谓词寄存器（`z0..z31`/`q0..q31`/`d0..d31`/`s0..s31`/`h0..h31`/`b0..b31`/`v0..v31`/`p0..p15`）。
- `lib/passes/register/RegisterSignatureSlots.cpp`（966–973 行）与 `RegisterSignatureRewrite.cpp`（1741 行）：
  - 非主整数外部返回寄存器判断增加 `"x1"`（与 x86-64 `"RDX"` 对应）。
- `lib/passes/register/RegisterSummarySignature.cpp`（793–795 行）与 `InterfacePruning.cpp`（206 行）：
  - 栈/帧指针判断增加 `"sp"` 与 `"x29"`。
- `lib/passes/register/NativeLocalRegisterSSA.cpp`（1709 行）与 `RegisterExternalShapes.cpp`（918 行）：
  - `constantLowByteBeforeCall(callsite, units, "RAX")` 仅在 `isLikelyX86_64SysVAbi(abi)` 时读取 `RAX`，AArch64 上为 `std::nullopt`（AAPCS64 无 AL 浮点变参计数约定）。

---

## 阶段 3：T1 + T2/T2b 实施与二次审计验收结果

### T1（Bench 侧 ARM64 coreutils O1 构建）
- 安装 `gcc-aarch64-linux-gnu` (13.3.0)、`binutils-aarch64-linux-gnu` (2.42)、`libc6-dev-arm64-cross`。
- 新增 `/sn640/NotDec-bin2llvm-Bench/scripts/build_coreutils_aarch64.py`，交叉编译并严格 strip **106 个** ARM64 `-O1` coreutils ELF（与 `gcc13/O1` 的 107 个相比仅排除共享库 `libstdbuf.so`，覆盖全部 smoke-14）。
- 全部通过 `aarch64-linux-gnu-readelf -SW` 卫生校验（AArch64、零 `.debug_*`、零 `.symtab`），生成 `binaries/coreutils/gcc13-aarch64/manifest.tsv` 与 `debug-info/coreutils/gcc13-aarch64/O1/*.debug-carrier`。
- `ddisasm` 对 ARM64 `echo` 冒烟通过（453,081 bytes `.gtirb`，exit 0）。

### T2 + T2b（NotDec-bin2llvm 侧 AArch64 ELF 初步支持）
- 共改动 31 个文件（+1267 / -79），严格在白名单内；包含 Phase 0 重定位/PLT 解码、Discovery 架构与 `ProcessorDir` 自动定位、ABI `.cspec` `hiddenret`/`storage="float"` 解析、Sleigh Link Register 抑制与 64-bit DataLayout、Stack `sp`/`x29` 与 AArch64 标志位、Register Passes `zN`/`tpidr_el0`/`x0..x30`/`x1` 与 SysV `AL` 架构 guard。
- 9 组核心单测全部 PASS（含新增 AArch64 cspec/linker/interface/pcode/analysis_facts 单测）。
- `x86_64 fortune` 回归：0 reads / 0 unknown / LLVM 22 verify OK。
- ARM64 O1 `echo`（不带 `-p`/`-s` 自动定位 spec）：lift exit 0，LLVM 22 `llvm-as` + `opt -passes=verify` OK，47 个 PLT 桩全部正确识别跳过，`--register-read-audit`: `reads=2 (sp=1, x7=1)`，`unknowns=14`（全为 `unique_*.missing`）。

---

## 阶段 4：ARM64 coreutils O1 全量 106 样本基线扫描与问题分诊

### 基线结果（`20261215-aarch64-all106-019301c`，commit `019301c`）
- **106 / 106 OK**，`failed=0`，`timeout=0`，**LLVM 22 `verify_ok=106/106`（100%）**，`poison=0`，`post_call=0`，`placeholders=0`，总耗时 46.1 s（8 并发）。
- `unknown=5,463`（100% 为 `no_reason`、`%unique_*.missing`）。
- `audit_reads=4,395`（`entry=1,347`，`range_entry=3,048`，`unobserved=116`）；Top terminal sinks: `store=4,177`、`control=581`、`intrinsic=452`、`external=10`、`address=5`、`abi_return=4`。
- 全部 106 个二进制均残留 `@__stack_chk_guard` / `@__stack_chk_fail` 栈保护样板代码。

### 根因分诊

#### 一、本轮简单修复（不涉及 `Arch2.md` 分析阶段增减，直接修复并合流 `main`）
1. **Fix 1（高优先级语义 Bug + 消除 ~5,463 条 unknown）：`PcodeLowerer` 块级 `unique` 临时量追踪**
   - **根因**：`lib/core/PcodeLowererOps.cpp`（107–137、471–518 行）中 `Values` 仅按 `varnodeKey` 存单一最新 `llvm::Value*`。AArch64 的 `csel`/`csinc`/`csinv`/`csneg`/`cset` 等指令在 Sleigh p-code 中含指令内条件跳转（`tmp = Rn; if (cond) goto <skip>; tmp = Rm; <skip>: Rd = tmp`），分支体内的 `tmp = Rm` 覆盖了前驱块里的 `tmp = Rn`，导致汇合块读 `tmp` 时在前驱边产出 `%unique_*.missing = call @notdec.unknown()`（且当 `Rm` 为常量 `0` 如 `xzr` 时，475 行直接短路返回 `0` 而静默丢弃 `Rn` 分支！）。
   - **修复**：在 `PcodeLowerer` 中维护 `ValuesByBlock[key][BasicBlock*]`（与 `Values` 同步清空/更新），当 `unique` varnode 在多块有定义（`ValuesByBlock[key].size() > 1`）或最新定义不支配当前块时，在汇合块建 PHI，并对每个前驱沿 `DominatorTree` 向上查找最近的块内定义（支持 `Instruction` 与 `ConstantInt`），仅在无支配定义时退回 `unknownValueAtEnd`。
2. **Fix 2（106/106 样本清理）：`NativeStackCanaryCleanup` 支持 AArch64 `@__stack_chk_guard`**
   - **根因**：`lib/passes/stack/NativeStackCanaryCleanup.cpp`（51–54、672–719、2760–2780 行）仅识别 x86 TLS 段基址 canary（`FS_OFFSET+40` / `GS_OFFSET+20`），未识别 AArch64 glibc 的全局符号 `load i64, ptr @__stack_chk_guard`。
   - **修复**：在 `findTlsCanaryAddress` 与 `collectTlsCanaryLoads` 中识别直接加载 `@__stack_chk_guard` 全局变量的 `LoadInst`（确保 `BaseLoad == nullptr` 时所有调用方安全处理），其余 `__stack_chk_fail` 比较与分支清理逻辑直接复用。

#### 二、复杂 / 架构相关问题（探索归档到独立分支，目标结束后统一讨论）
1. **AArch64 AAPCS64 变参序言恢复（占 4,395 残留读中 ~3,500+，如 `version_etc`、`dbg_printf`、`dd`/`date`/`touch`/`printf`/`seq`/`stty`）**：
   - AAPCS64 `va_list` 为 32 字节结构体（`__stack`, `__gr_top`, `__vr_top`, `__gr_offs`, `__vr_offs`），序言连续保存 `xK..x7` + `q0..q7` 并常按值拷贝传递 `va_list`；现有 `NativeVarArgRewrite.cpp`（3,700 行）深度绑定 x86-64 SysV 24 字节 `va_list` 与 `AL` 浮点计数协议，需独立设计与实现。
2. **AArch64 `fpcr`/`fpsr` 浮点控制/状态寄存器（48 读，11 样本，集中在 libgcc binary128 软浮点辅助函数 `__addtf3`/`__multf3` 等）**：
   - 类似 x86 `MXCSR`，属于硬件浮点控制/状态寄存器，需讨论是否纳入系统/控制寄存器模型（而非函数参数）。
3. **逃逸帧内 callee-saved 寄存器保存（`x27`/`x28` 18 读、`z8`/`z9` 41 读）与少数 `unobserved`（116 读，仅 2–4 个大函数）**：
   - 需在 AAPCS64 变参恢复后重新评估残余占比。

---

## 阶段 5：T3 简单修复验收与全量 106 样本复测结果

### T3 实施与二次审计
- 改动文件（严格在白名单内，+391 / -8）：
  - `lib/core/PcodeToLLVMInternal.h`、`lib/core/PcodeLowererOps.cpp`（块级 `ValuesByBlock` 追踪与多块定义 PHI 合并，支持常量分支与 lowering 期间非完整 CFG 前驱回退）
  - `lib/passes/stack/NativeStackCanaryCleanup.cpp`（识别 AArch64 `@__stack_chk_guard` 全局 canary 加载）
  - `tests/pcode_to_llvm_test.cpp`（新增 2 个 AArch64 `csel` 寄存器/常量分支单测）、`tests/native_register_stack_test.cpp`（新增 AArch64 `@__stack_chk_guard` + `@__stack_chk_fail` 清理单测）
- 回归验证：`pcode_to_llvm_test` PASS、新增 AArch64 canary 单测 PASS、`x86_64 fortune` 回归 0 reads / 0 unknown / verify OK。
- 真实 IR 抽检（ARM64 `echo` `FUN_2350`）：原 `%unique_1df00_8.missing = call i64 @notdec.unknown.i64()` 消失，化简为精确的 `select i1 %2, i64 %x1.arg, i64 %x0.arg`。

### 全量 106 个 ARM64 coreutils O1 样本修复前后对比

| 指标 | 初版支持 (`20261215-aarch64-all106-019301c`) | T3 修复后 (`20261215-aarch64-all106-t3`) |
|---|---:|---:|
| Cases OK | 106 / 106 | **106 / 106** |
| Failed / Timeout | 0 / 0 | **0 / 0** |
| LLVM 22 `verify_ok` | 106 / 106 (100%) | **106 / 106 (100%)** |
| `notdec.unknown` 总数 | 5,463 | **0**（-100%） |
| `poison` 指令数 | 0 | **0** |
| `post_call` / `placeholders` 读 | 0 / 0 | **0 / 0** |
| `audit_reads` | 4,395 | 4,836（修复 `csel` unknown 后恢复的真实数据流暴露） |
| 含 `call @__stack_chk_fail` 样本数 | 106 / 106 | **82 / 106**（`echo` 等 24 个样本完全清零） |
| 8 并发总墙钟 | 46.1 s | **31.2 s** |

### 合流与复杂问题归档
- 以上均为不增减 `Arch2.md` 分析阶段的通用实现与 bug 修复，已线性快进合流到 `main`。
- 剩余复杂问题（AAPCS64 32 字节 `va_list` 变参序言恢复、`fpcr`/`fpsr` 浮点控制寄存器建模、多出口/复杂形式 AArch64 canary 检查、逃逸帧 callee-saved 保存）已归档到独立探索分支 `explore/aarch64-complex-issues` 待后续统一讨论。
