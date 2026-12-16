# Native 装载与链接框架（Loader / Linker Layer）分步实施规划

## 原始 prompt

```text
设计点都按推荐的来吧，我倾向于朝着最终的目标一步到位。然后接下来开始实际的去实现吧，但是只需要分析问题并规划，不要实际去做，而是将规划的修复步骤分解，写个独立的规划文件到log/下，再交由dsh去执行。阅读DSH-AGENT.md了解dsh的用法。另外，当前时间比较紧迫，因此不需要跑太复杂的验证。当前DSH-AGENT.md统一使用opencode-go的deepseek-v4.1-flash模型（OpenCode Go提供的DeepSeek V4.1 Flash），并作为默认配置。如果这个模型的使用存在问题的话就停止，我看看怎么处理。
```

关联架构规划：`logs/20261209-12-native-loader-linker-framework-plan.md`  
关联根因单：`logs/20261209-11-code-address-constant-symbolization-plan.md`

---

## 一、已确认的最终设计决策（一步到位口径）

1. **前端阶段新增（Phase 0）**：在 `ELF Parse` 与 `NativeDiscovery / PcodeToLLVM` 之间建立 `NativeLoaderLinker` / `NativeLinkedImage` + `NativeAddressResolver`，同步更新 `Arch2.md`。
2. **库分层零污染（严格遵守 `lib/CMakeLists.txt` 依赖方向）**：
   - `notdec-bin2llvm-core`（仅依赖 LLVM，**不依赖 LIEF/SLEIGH**）：放置 `include/notdec-bin2llvm/link/NativeAddressResolver.h`、`lib/link/NativeAddressResolver.cpp`、升级后的 `NativeRelocationMetadata` 与 `PcodeLowerer`、`NativeFunctionPointerPromotion`。
   - `notdec-bin2llvm-native`（依赖 LIEF + SLEIGH）：放置 `include/notdec-bin2llvm/link/NativeLinkedImage.h`、`lib/link/NativeLinkedImage.cpp`（ELF 装载/链接引擎 + `buildNativeAddressResolver`）、`LiefElfLoadImage` 适配器与 `discovery/` 消费方。
3. **PIE vs 非 PIE 常量地址符号化（三重防线）**：
   - `NativeBinaryKind::PieOrShared`（`ET_DYN` 且无 `DT_TEXTREL`）：`ConstantAddressOrigin::RawImmediate` **严格返回 `ScalarInteger`**，彻底杜绝 `movl $0x2000, %edx`（`BUFSIZ`）误符号化为 `@FUN_2000`；
   - `NativeBinaryKind::Executable`（`ET_EXEC`）：允许 `RawImmediate` 命中合法的非运行时内部函数（排除 `RuntimeGlue` 与 `PcThunk`）；
   - `PcRelativeLea` / `PicBaseOffset`：允许命中合法非运行时内部函数、**PLT 外部函数（直接解析为 `ptrtoint (ptr @ext_fn to i64)`，如 `qsort(..., strcmp)`）** 及数据符号。
4. **外部数据重定位语义精确区分**：
   - `COPY` 重定位（如 `stdout`/`stderr`/`optarg`/`optind`）：符号自身地址即槽位 `r_offset`，静态内存访问 `ram[r_offset]` 等价于读写 `external global` `@sym`；
   - `GLOB_DAT` 外部数据重定位（如 PIE 下经 GOT 引用外部全局变量）：槽位 `r_offset` 存放的是 `&sym`，读取 `ram[r_offset]` 等价于得到 `ptrtoint (ptr @sym to i64)`；
   - `GLOB_DAT` / `JUMP_SLOT` / `ABS64|32` 外部函数重定位：槽位 `r_offset` 存放的是外部函数指针，调用点解析为直接调用 `@ext_fn`；
   - `RELATIVE` 内部函数指针槽落入 `PT_GNU_RELRO` 时标为 `IsRelroImmutable = true`，`NativeFunctionPointerPromotion` 可直接依据硬件只读保证提升（跳过保守逃逸拒绝）。

---

## 二、工单分解与执行路线（T1 → T2 → T3）

遵循 `workflow/DSH-AGENT.md` 与轻量分级验收原则，拆分为 3 个边界清晰、逐步可编译验证的顺序工单（每单新开独立 `dsh` 会话，不跑全量 `ctest` 与 `hexx64`）：

### 工单 T1：链接基础设施层（`NativeAddressResolver` + `NativeLinkedImage` + 独立单测）

- **目标**：新建核心链接层与纯 ELF 装载/链接引擎，不触碰既有 discovery/lowering 行为，率先通过独立轻量单测。
- **允许创建/修改文件**：
  - 新建 `include/notdec-bin2llvm/link/NativeAddressResolver.h`
  - 新建 `lib/link/NativeAddressResolver.cpp`
  - 新建 `include/notdec-bin2llvm/link/NativeLinkedImage.h`
  - 新建 `lib/link/NativeLinkedImage.cpp`
  - 修改 `lib/CMakeLists.txt`（分别将 `link/NativeAddressResolver.cpp` 加入 `notdec-bin2llvm-core`、`link/NativeLinkedImage.cpp` 加入 `notdec-bin2llvm-native`）
  - 修改 `CMakeLists.txt`（在 `if (TARGET notdec-bin2llvm-native)` 下注册 `native_linker_test`）
  - 新建 `tests/native_linker_test.cpp`
- **关键实现规格**：
  1. `NativeAddressResolver`（无 LIEF 依赖）：
     - `NativeBinaryKind` (`Executable`, `PieOrShared`, `Relocatable`)
     - `ConstantAddressOrigin` (`PcRelativeLea`, `DirectMemoryAddr`, `PicBaseOffset`, `RawImmediate`)
     - `ResolvedCallTarget` (`None`, `InternalFunction`, `ExternalFunction`, `PcThunk`)
     - `ResolvedIndirectSlot` (`None`, `ExternalFunction`, `RelroInternalFunction`, `MutableRelocatedSlot`)
     - `ResolvedConstant` (`ScalarInteger`, `FunctionRef`, `GlobalDataRef`)
     - `ResolvedMemorySlot` (`NormalMemory`, `GotExternalFunction`, `GotExternalData`, `CopyExternalData`, `RelroPointerSlot`, `MutableRelocatedSlot`)
     - 实现 `resolveDirectCall`、`resolveTailBranch`、`resolveIndirectSlot`、`resolveConstant`、`resolveStaticMemory`，以及清晰的注册/查询 API。
  2. `NativeLinkedImage`（基于 LIEF，参考 `docs/reference/tinylinker.h` 表驱动思想）：
     - 声明式 `NativeLinkArchTraits`（x86-64 / i386 重定位号与规范化 `NativeRelocationKind` 映射）；
     - 解析 `PT_LOAD`（含 `.bss` 补零）、`Sections`、`PT_GNU_RELRO`（计算 `isRelroAddress` / `isWritableAtRuntime`）、`PT_TLS`、`DT_TEXTREL`/`DF_TEXTREL`、`DT_BIND_NOW`/`DF_BIND_NOW`/`DF_1_NOW`；
     - 统一 `SymbolSpace`（`.symtab` + `.dynsym`）、`EntityKind`、`EntityRole`（`Application` / `RuntimeGlue` / `LinkTrampoline`）；
     - 完整重定位分类：`Relative`、`JumpSlot`、`GlobDat`、`Absolute`、`Copy`、`IRelative`、`TlsTpOff`、`TlsDtpMod`、`TlsDtpOff`、`Unsupported`（兼容 i386 `Elf32_Rel` 隐式 addend）；
     - 统一 PLT/GOT 解析（`.plt.sec`、`.plt.got`、legacy `.plt`、`plt0`）与启动钩子表（`e_entry`, `DT_INIT`, `DT_FINI`, `PREINIT_ARRAY`, `INIT_ARRAY`, `FINI_ARRAY`）；
     - 统一 `isRuntimeGlueName` / `isRuntimeGlueSection` / `isRuntimeGlueAddress`（含 x86-64 glibc `_start` 字节识别）。
- **轻量验收**：
  - `ninja -C build native_linker_test && ./build/bin/native_linker_test`
  - 覆盖：`NativeAddressResolver` PIE/ET_EXEC 规则与 PLT 取址；用 `tests/fixtures/native/downloads/fortune-x86_64/usr/games/fortune` 与 `fortune-i386/usr/games/fortune`（存在时）验证 `NativeLinkedImage` 解析 `PieOrShared`、`PT_GNU_RELRO`、PLT、重定位与 `0x2000` 的 `RuntimeGlue` 标签。

---

### 工单 T2：接入 `LiefElfLoadImage`、Discovery 与 `PcodeLowerer`（统一地址接口 + 根治 `0x2000`）

- **目标**：全线切换到 `NativeLinkedImage` 与 `NativeAddressResolver`，移除 `PcodeLoweringConfig` 的 5 张分散地址表，并在 `PcodeLowerer` 中落地带出处的常量地址符号化与外部数据/PLT 取址处理。
- **允许修改文件**：
  - `include/notdec-bin2llvm/elf/LiefElfLoadImage.h`、`lib/elf/LiefElfLoadImage.cpp`
  - `include/notdec-bin2llvm/link/NativeLinkedImage.h`、`lib/link/NativeLinkedImage.cpp`（补充 `buildNativeAddressResolver`）
  - `include/notdec-bin2llvm/discovery/NativeAnalysis.h`、`lib/discovery/NativeAnalysis.cpp`、`lib/discovery/NativeElfFacts.cpp`、`lib/discovery/NativeX86Patterns.cpp`、`lib/discovery/NativeAnalysisSupport.cpp`、`lib/discovery/NativeSleighSeeds.cpp`
  - `include/notdec-bin2llvm/core/PcodeToLLVM.h`、`lib/core/PcodeToLLVMInternal.h`、`lib/core/PcodeLowererCore.cpp`、`lib/core/PcodeLowererOps.cpp`、`lib/core/PcodeLowererCfg.cpp`
  - `tools/notdec-native-llvm.cpp`（同步适配 `PcodeLoweringConfig::AddressResolver` 以便项目可编译；详细 CLI 收口与元数据升级放到 T3）
  - `tests/pcode_to_llvm_test.cpp`、`tests/native_analysis_facts_test.cpp`
- **关键实现规格**：
  1. `LiefElfLoadImage` 新增 `LiefElfLoadImage(const NativeLinkedImage &, std::ostream &)` 构造器并复用 `NativeLinkedImage::readBytes`（保留旧 `const LIEF::ELF::Binary &` 构造器兼容 `notdec-native-pcode`）。
  2. `NativeProgramState` 持有 `NativeLinkedImage`，`ElfLoadAnalyzer`/`RelocationPltAnalyzer`/`ElfEntryAnalyzer`/`ElfSymbolAnalyzer` 改为消费 `state.linkedImage()`，同步填充现有 `Relocations`/`RelocatedPointers`/`PltEntries` 以保持 `notdec-native-discover` 与既有单测兼容；`isNativeRuntime*` 统一委托给 `NativeLinkedImage`；`isExternalFunctionPointerRelocationAt` 直接查询 `state.linkedImage().relocationAt(va)`。
  3. `PcodeLoweringConfig` 删除 5 张 `unordered_map`，改为持有 `NativeAddressResolver AddressResolver;`。
  4. `PcodeLowerer` 跟踪 `const PcodeOpView *CurrentOp`：
     - 根据 `CurrentOp->Mnemonic` 与 `CurrentOp->Body` 判定 `ConstantAddressOrigin`：`LEA` 且 `Body` 含 `[0x` → `PcRelativeLea`；`ram` 操作数 → `DirectMemoryAddr`；其他非空助记符指令 → `RawImmediate`；
     - `read()` 走 `Config.AddressResolver.resolveConstant(...)`，支持内部函数与 PLT 外部函数 `ptrtoint @func`、`GlobalDataRef`、以及 PIE 下 `RawImmediate` 返回纯 `ConstantInt`；
     - `ram` 静态读写接入 `resolveStaticMemory`：`CopyExternalData` 转为读写 `external global`；`GotExternalData` 读转为 `ptrtoint (ptr @ext_data to i64)`；
     - `prepareX86PcThunkSuppression`、`lowerCall`、`lowerCallInd`、`lowerTerminator` 统一走 `AddressResolver`（并支持 i386 `get_pc_thunk + disp` 折叠结果的 `PicBaseOffset` 解析）。
  5. `tests/pcode_to_llvm_test.cpp` 更新旧的 8 处 `config.*Targets`，补充 4 个新回归单测（PIE `MOV EDX, 0x2000` 保持标量 `8192`；PIE `LEA RDI, [0x4ef0]` 符号化为内部函数；PIE `LEA RDI, [0x1050]` 符号化为 PLT 外部函数；`ET_EXEC` 跳过运行时胶水）。
- **轻量验收**：
  - `ninja -C build pcode_to_llvm_test native_analysis_facts_test native_linker_test`
  - 运行上述 3 个单元测试二进制全部退出 0。

---

### 工单 T3：CLI 驱动收口 + RELRO 元数据与函数指针提升 + `Arch2.md` 更新 + `fortune` 验证

- **目标**：彻底清理 `tools/notdec-native-llvm.cpp` 的重复拼表逻辑，升级 `!notdec.relocation.function_pointer` 携带 `IsRelroImmutable` 并在 `NativeFunctionPointerPromotion` 中启用 RELRO 只读证明，更新 `Arch2.md`，完成 `fortune` x86_64/i386 快速端到端验证。
- **允许修改文件**：
  - `include/notdec-bin2llvm/elf/NativeRelocationMetadata.h`、`lib/elf/NativeRelocationMetadata.cpp`
  - `lib/passes/function-pointer/NativeFunctionPointerPromotion.cpp`
  - `tools/notdec-native-llvm.cpp`
  - `tests/pcode_to_llvm_test.cpp`
  - `Arch2.md`
- **关键实现规格**：
  1. `NativeFunctionPointerSlot` / `NativeFunctionPointerSlotInfo` 新增 `bool IsRelroImmutable = false;`；metadata 读写兼容 3-operand（旧快照）与 4-operand（带 `i1`/整数 `relro` 标记）。
  2. `NativeFunctionPointerPromotion`：对 `IsRelroImmutable == true` 的槽位，若无直接未知写入且唯一目标确定，跳过保守的 `Escaped` 拒绝直接提升间接调用。
  3. `tools/notdec-native-llvm.cpp`：删除 `planNativeCallTargets()`、手写 `codeAddressTargets` / `thunkCallTargets` / `isPltStubAddress`；全量模式与单函数模式统一通过 `buildNativeAddressResolver` 构建一份 `NativeAddressResolver`；`LiefElfLoadImage` 复用 `selectedState->linkedImage()`；通过统一 helper 写入 `!notdec.memory_map`（增加 `relro=true/false`）、`!notdec.relocation.function_pointer`（带 `IsRelroImmutable`）、`!notdec.preserved.functions`。
  4. `tests/pcode_to_llvm_test.cpp` 新增 RELRO 槽位逃逸后仍成功提升与 4-operand metadata 往返测试。
  5. `Arch2.md` 在当前完整流程与章节中补充 Phase 0（`NativeLoaderLinker` / `NativeLinkedImage` + `NativeAddressResolver`）说明。
- **轻量验收**：
  - `ninja -C build pcode_to_llvm_test native_linker_test native_analysis_facts_test notdec-native-llvm`
  - 运行 3 个单元测试二进制；
  - 用 `build/bin/notdec-native-llvm` 跑 `fortune` x86_64 与 i386，验证：
    1. LLVM 22 `llvm-as` + `opt -passes=verify` 退出 0；
    2. `fortune` x86_64 产物中 `ptrtoint.*@FUN_2000` 为 **0**，且 `display`/`main` 里的 `fgets`/`__sprintf_chk` 参数恢复为 `i64 8192`；
    3. `--register-read-audit` 确认 `fortune` x86_64 保持 `0` 残留读。

---

## 三、执行日志（后续由编排者按 T1 → T2 → T3 实测追加）

- **环境预检（2026-12-10）**：
  - `dsh` 版本：`0.2.3-alpha.4`；
  - `~/.dsh/profiles/headless/cordis.patch.yml` 已配置 `opencode-go / deepseek-v4.1-flash` 与 `reasoningEffort: max`（已通过 `dsh --profile headless --dump-config` 复核）；
  - HTTP 代理预检（`http://10.12.190.56:8010`）：`exit=0`，`final.reason.kind == "completed"`，耗时 ~6s；
  - `workflow/DSH-AGENT.md` §6.2 已同步更新 `reasoningEffort: max` 为默认配置说明。

- **工单 T1 执行与审计（2026-12-10）**：
  - `dsh` 会话：`session-b8fbda3b-b259-4c1c-a439-5b4b9d9311f1`，`exit=0`，`final.reason.kind == "completed"`；
  - 产出：`include/notdec-bin2llvm/link/NativeAddressResolver.h`、`lib/link/NativeAddressResolver.cpp`（合入 `notdec-bin2llvm-core`，零 LIEF 依赖）、`include/notdec-bin2llvm/link/NativeLinkedImage.h`、`lib/link/NativeLinkedImage.cpp`（表驱动 `NativeLinkArchTraits` + `PT_LOAD`/`.bss`/`PT_GNU_RELRO`/`PT_TLS`/符号空间/完整重定位/PLT/启动钩子）、`tests/native_linker_test.cpp`；
  - 独立复跑：`./build/bin/native_linker_test` 退出 0；
  - 二次审计发现 3 处细节并纳入 T2 一并修正：i386 `Relative`/`IRelative` 隐式 addend 改无符号 32 位不符号扩展；i386 `GlobDat` 公式为 `S` 不叠加隐式 addend；`resolveConstant` 中 PLT 桩属于 `LinkTrampoline` 而非 `RuntimeGlue`，避免提前截断 `lea foo@PLT`。

- **工单 T2 执行与审计（2026-12-10）**：
  - `dsh` 会话：`session-b7aa4505-b3df-450c-85cb-b1bf85031129`，`exit=0`，`final.reason.kind == "completed"`；
  - 产出：完成上述 3 处修正；`LiefElfLoadImage`、`NativeProgramState`、`RelocationPltAnalyzer`、`ElfEntryAnalyzer`、`NativeX86Patterns`、`SleighSeedInstructionAnalyzer` 全线接入 `NativeLinkedImage`；新增 `buildNativeAddressResolver()`；`PcodeLoweringConfig` 移除 5 张分散 map 统一为 `NativeAddressResolver AddressResolver`；`PcodeLowerer` 接入 `ConstantAddressOrigin`（`PcRelativeLea`/`PicBaseOffset`/`RawImmediate`）与 `CopyExternalData`/`GotExternalData` 静态内存槽映射；`tests/pcode_to_llvm_test.cpp` 更新旧 8 处调用并新增 5 个回归单测；
  - 独立复跑：`./build/bin/pcode_to_llvm_test`、`./build/bin/native_analysis_facts_test`、`./build/bin/native_linker_test` 全部退出 0；
  - 二次审计发现 2 处细节并纳入 T3 修正：`externalDataGlobal()` 创建全局时传入了 `ConstantInt(0)` 会生成本地定义而非 `external global` 声明；`buildNativeAddressResolver()` 应跳过 `function.RangeEnd <= function.Entry` 空范围函数。

- **工单 T3 执行与最终验收（2026-12-10）**：
  - `dsh` 会话：`session-e32d1b28-a61d-4215-b5e1-01440f780593`，`exit=0`，`final.reason.kind == "completed"`；
  - 产出：修正上述 2 处问题；`NativeRelocationMetadata` 升级 4-operand（含 `IsRelroImmutable` 且兼容 3-operand 旧快照）；`NativeFunctionPointerPromotion` 对 RELRO 不可变单目标槽跳过保守逃逸拒绝；彻底清理 `tools/notdec-native-llvm.cpp`（删除 `planNativeCallTargets()` 三次重复调用与散落表）；`tests/pcode_to_llvm_test.cpp` 补充 `isDeclaration()` 断言与 `testRelroFunctionPointerSlotPromotesDespiteEscape`；更新 `Arch2.md` §7.2 记录 Phase 0 前端架构；
  - 独立复跑结果：
    - 单元测试：`pcode_to_llvm_test`、`native_linker_test`、`native_analysis_facts_test` 全部退出 0；
    - `fortune` x86_64（`--all-confirmed`）：LLVM 22 `llvm-as` + `opt -passes=verify` 退出 0；`--register-read-audit` 保持 `reads=0`；`ptrtoint` 指向 `0x2000`（`FUN_2000`/`_init`）计数为 **0**；`fgets` 与 `__sprintf_chk` 大小参数全部恢复为 `i64 8192`；`@stdout`/`@stderr`/`@optarg`/`@optind` 提升为 `external global i64`；
    - `fortune` i386（`--all-confirmed`）：LLVM 22 `llvm-as` + `opt -passes=verify` 退出 0；`--register-read-audit` 残留读由基线 19 降至 **11**（`entry=11`）；输出真实 4-operand RELRO 函数指针槽元数据；
    - `/bin/echo`（`--all-confirmed`）：LLVM 22 `llvm-as` + `opt -passes=verify` 退出 0；合法回调 `atexit(close_stdout)` 的 `ptrtoint (ptr @FUN_4ef0 to i64)` 完整保留，`@stdout`/`@stderr`/`@program_invocation_name`/`@program_invocation_short_name` 提升为 `external global i64`。
