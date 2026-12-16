# Windows PE (x86_64 MSVC) 初步支持与 llvm-test-suite 基准推进计划

## 用户原始 Prompt

> /goal 向那边/sn640/NotDec-bin2llvm-Bench/模仿现在的case，并基于引入的llvm-test-suite上测试并引入Windows PE文件的支持。参考workflow/Reviewer.md，只需要规划，具体的执行交给DSH。简单的细节交由你来决定，按照推荐的方式，但是如果有没有考虑到的，不确定的事情，再停下来讨论。现有的代码仅针对linux系统做了支持，因此可能部分不适用Windows PE文件的，可能需要增加对应的if语句判断类型。目标是引入并实现初步的支持后，过一遍引入的这些binary上出现的各种问题，把其中简单的问题（不会导致大的现有分析架构变化，不增加分析步骤的问题）修复一轮即可停止goal。复杂问题的探索和修复状态可以先放到一个分支，最后goal结束后统一讨论怎么处理

---

## 1. 现状与前置条件

- 已在 `/sn640/NotDec-bin2llvm-Bench` 引入真实 MSVC 2022 (`cl.exe` 19.44, x86_64, `/MD` 动态 CRT) 编译的 `llvm-test-suite` 纯 C 子集：
  - 55 个 case × 3 档优化 (`Od`/`O1`/`O2`) = 165 个净化 PE32+ 二进制（`binaries/llvm-test-suite/msvc2022-x64/{Od,O1,O2}/<name>.exe`）+ 165 个独立 PDB 调试载体（`debug-info/llvm-test-suite/msvc2022-x64/...`）
  - 清单：`binaries/llvm-test-suite/msvc2022-x64/manifest.tsv`
  - 14 case 冒烟子集：`configs/llvm-test-suite-msvc-smoke-14.txt`
  - 抽样 6 个 PE 已通过本机 `/usr/local/bin/ddisasm` 反汇编生成 `.gtirb` 验证。
- Ghidra Win64 compiler spec 已存在：`/sn640/ghidra/Ghidra/Processors/x86/data/languages/x86-64-win.cspec`，且 `lib/abi/NativeAbi.cpp` L315-327 已支持 `<input>` 下的 `<group>` 递归解析。
- 现有 `NotDec-bin2llvm` 架构（见 `Arch2.md`）中，Phase 0 之后的 Sleigh lifting、PcodeToLLVM、stack-frame-rewrite 及三阶段寄存器消除（`local-register-ssa` → `register-demand-analysis` → `register-interface-rewrite`）均已与可执行文件格式解耦，仅需：
  1. 在 Phase 0（`NativeLinkedImage`）、Discovery（`NativeProgramState`）与 CLI 入口（`tools/notdec-native-llvm.cpp`）支持 `LIEF::PE::Binary`（PE32+ AMD64）；
  2. 在 SysV x86-64 专属 passes（`NativeStackPadSlot`、`NativeVarArgRewrite` 等）加上明确的 ABI/平台守卫，避免把 Win64 的 callee-saved `RDI`/`RSI` 当成 SysV caller-saved 参数寄存器或误匹配 SysV 变参序言；
  3. 同步在 `/sn640/NotDec-bin2llvm-Bench/scripts/` 新增 `run_msvc_bench.py`（模仿 `run_coreutils_bench.py`），在全部 55 个 case 上跑出基线、分诊问题，并将简单问题集中修复一轮；复杂问题留存独立分支待后续讨论。

---

## 2. 详细设计与工单拆分

### 工单 W1：Windows PE (x86_64) 前端接入 + Win64 ABI 守卫（worktree: `feat/windows-pe-support`）

**核心原则**：不改变 `Arch2.md` 的分析阶段与架构；对现有 ELF 路径保持 100% 零回归。

1. **Phase 0：`NativeLinkedImage` 支持 PE32+ AMD64**
   - 文件：`include/notdec-bin2llvm/link/NativeLinkedImage.h`、`lib/link/NativeLinkedImage.cpp`
   - 新增 `enum class NativeBinaryFormat { Elf, Pe };` 及 `NativeBinaryFormat format() const` 成员（ELF 默认 `Elf`）；
   - 新增 `static NativeLinkedImage build(const LIEF::PE::Binary &binary);`：
     - 校验 `binary.header().machine() == LIEF::PE::Header::MACHINE_TYPES::AMD64`（`PointerSize_ = 8`，`Arch_ = LIEF::ELF::ARCH::X86_64` 以复用架构判断，同时 `Format_ = NativeBinaryFormat::Pe`）；
     - `BinaryKind_`：若 `binary.header().has_characteristic(LIEF::PE::Header::CHARACTERISTICS::DLL)` 设为 `SharedLibrary`，否则 `Executable`；
     - `MemoryRanges_` & `Sections_`：遍历 `binary.sections()`，VA = `imagebase + section.virtual_address()`，Size = `max(virtual_size, content.size())`（尾补零），权限由 `MEM_READ`/`MEM_WRITE`/`MEM_EXECUTE` 映射；
     - **IAT 导入槽**：遍历 `binary.imports()` 及每个 `LIEF::PE::ImportEntry`（跳过 ordinal-only 无名项或命名 `ord_<dll>_<ordinal>`），计算 IAT 槽 VA（注意验证 LIEF 0.16.6 `entry.iat_address()` 是 RVA 还是 VA，加上 `imagebase` 若为 RVA），注册 `NativeEntityKind::ExternalFunction` 到 `Entities_` 并添加 `NativeRelocatedSlot`（`Kind = NativeRelocationKind::GlobDat`，`IsRelroImmutable = true`，`SymbolIsFunction = true`），使 `buildNativeAddressResolver` 自动将其收入 `IndirectExternalFunctionSlots_`，从而 `call qword ptr [rip + iat_off]` 与 `jmp qword ptr [rip + iat_off]` 自动解析为外部函数调用；
     - **导出函数**：若存在导出表，遍历导出函数注册 `IsExported = true` 的内部实体；
     - `StartupHooks_.EntryPoint = imagebase + binary.optional_header().addressof_entrypoint()`；
     - 可选识别 PE `.pdata` 节（若有需要，也可在 Discovery 阶段解析 `RUNTIME_FUNCTION` 表作为高置信度函数区间种子，类似 `.eh_frame`）。
2. **Discovery：`NativeProgramState` 兼容 PE**
   - 文件：`include/notdec-bin2llvm/discovery/NativeAnalysis.h`、`lib/discovery/NativeAnalysis.cpp`、`lib/discovery/NativeAnalysisSupport.cpp`、`lib/discovery/NativeElfFacts.cpp`、`lib/discovery/NativeX86Facts.cpp`、`lib/discovery/NativeSleighSeeds.cpp`、`lib/discovery/NativeGtirbFacts.cpp`
   - 新增 `nativePeArchitectureSpec(const LIEF::PE::Binary &)`（AMD64 → `{"x86", "x86-64.sla", "x86-64.pspec", "x86-64-win.cspec"}`）及相关 helper；
   - `NativeProgramState` 改为持 `const LIEF::ELF::Binary *ElfBinary = nullptr;` 与 `const LIEF::PE::Binary *PeBinary = nullptr;`，保留 `explicit NativeProgramState(const LIEF::ELF::Binary &binary)` 兼容旧代码，新增 `explicit NativeProgramState(const LIEF::PE::Binary &binary)`；提供 `isElf() const`、`isPe() const`、`peBinary() const`、`arch() const`（来自 `LinkedImage.arch()`）与 `architectureSpec() const`；
   - 将所有 10 处 `.binary()` 调用改为通过 `state.isElf()` / `state.isPe()` / `state.linkedImage().arch()` 安全分派，杜绝在 PE 上空指针解引用：
     - `RelocationPltAnalyzer`：PE 上直接从 `state.linkedImage()` 导入 `relocations()`（IAT 槽）和 `relocatedPointers()`，不调 ELF header；
     - `ElfSymbolAnalyzer`：仅 `state.isElf()` 时读 ELF `symbols()`/`dynamic_symbols()`；PE 上从 `state.linkedImage().entities()` 导出实体补齐（并可解析 PE `.pdata` 中的 `RUNTIME_FUNCTION` 三元组 `[BeginRVA, EndRVA, UnwindRVA]` 补函数区间种子，source 记 `"pe-pdata"`）；
     - `X86PcThunkAnalyzer`：仅 `state.isElf() && pointerSize == 4`；
     - `X86JumpTableAnalyzer`：按 `state.linkedImage().arch()` 判断 X86_64/I386；
     - `NativeSleighSeeds::resolveSpecOptions`：用 `state.architectureSpec()`。
3. **CLI 入口：`tools/notdec-native-llvm.cpp`**
   - 按输入文件前 2/4 字节魔数自动识别：`\x7fELF` 走 ELF，`MZ` 走 `LIEF::PE::Parser::parse`；
   - `nativeFunctionLinkage` 对 PE 使用 `state.linkedImage().binaryKind() == NativeBinaryKind::SharedLibrary` 判断 DLL vs EXE，EXE 保留 `main` 与入口点/导出的外链；
   - 确认 `attachDefaultAbiMetadata` 正常读取并挂载 `x86-64-win.cspec`。
4. **Win64 ABI 守卫（防 SysV-only 逻辑误伤 Win64）**
   - `include/notdec-bin2llvm/abi/NativeAbi.h` + `lib/abi/NativeAbi.cpp`：新增轻量只读判断 helper（如 `bool isX86_64SysVAbi(const NativeAbiSpec &abi)` 与 `bool isX86_64Win64Abi(const NativeAbiSpec &abi)`，基于 `StackPointerRegister == "RSP"` 及首整型输入寄存器是否为 `"RDI"` vs `"RCX"`）；
   - `lib/passes/stack/NativeStackPadSlot.cpp`（L6340 附近）：将 `isX86_64` 收紧为 `isX86_64SysVAbi(*abi)`，避免在 Win64 PE 上错误运行 SysV pad-slot 与 `RDI`/`RSI` caller-saved 假设；
   - `lib/passes/vararg/NativeVarArgRewrite.cpp`：入口处检查 `isX86_64SysVAbi(*abi)`（若非 SysV x86-64，直接跳过 SysV 变参序言匹配）；
   - 检查 `lib/passes/stack/NativeStackCanaryCleanup.cpp` 不会误伤 Win64（当前只匹配 `__stack_chk_fail`/`__stack_chk_guard`，对 MSVC 安全无副作用）。
5. **单元测试与最小真实 PE 端到端验证**
   - 在 `tests/` 新增 PE 单元测试（测试 `NativeAbi::loadFromCspec(".../x86-64-win.cspec")`、`isX86_64Win64Abi`、`NativeLinkedImage::build(LIEF::PE::Binary)` 加载 `/sn640/NotDec-bin2llvm-Bench/binaries/llvm-test-suite/msvc2022-x64/O2/hello.exe` 的内存段与 IAT 槽解析）；
   - 用刚构建的 `build/bin/notdec-native-llvm` 对 `O2/hello.exe` 和 `O2/fannkuch.exe`（使用已缓存 `.gtirb`）端到端 lift，并用 LLVM 22 `llvm-as` + `opt -passes=verify` 验证通过，同时跑 `--register-read-audit` 记录初始读数。

### 工单 W2：Bench 侧 MSVC PE Runner（`/sn640/NotDec-bin2llvm-Bench/scripts/run_msvc_bench.py`）

- 模仿 `scripts/run_coreutils_bench.py` 新增 `scripts/run_msvc_bench.py`：
  - 读取 `binaries/llvm-test-suite/msvc2022-x64/manifest.tsv`；
  - 支持 `--opts Od,O1,O2`、`--cases`、`--subset-file`、`--all`、`--run-id`、`--jobs`、`--timeout`、`--snapshot-stages`、`--start-stage`、`--tool`；
  - 缓存 `.gtirb` 到 `snapshots/llvm-test-suite/msvc2022-x64/<opt>/<name>/<name>.gtirb`，stage 快照到 `snapshots/.../stages/`；
  - 输出到 `runs/<run_id>/cases/msvc2022-x64/<opt>/<name>/`（`out.ll`、`metrics.json`、`audit.txt`、`verify.log`、`lift.stderr`、`status.json`），并生成 `run_meta.json`、`summary.tsv`、`summary.md`、`triage.json`。

---

## 3. 执行与验收记录

### W1 验收（PE32+ 前端 + Win64 ABI 守卫）
- 改动：15 个既有文件 + 新增 `tests/native_pe_test.cpp`（+508/-57 行 + 259 行测试）。
- 单元测试：
  - `native_pe_test`：48 passed, 0 failed（覆盖 `x86-64-win.cspec`、`isX86_64Win64Abi`/`isX86_64SysVAbi`、`NativeLinkedImage::build(PE)`、`puts` IAT 槽 `0x140002178`、`.pdata` 种子、`NativeAddressResolver` IAT 解析）。
  - 既有 ELF/ABI 回归：`native_linker_test`、`native_abi_cspec_test`、`native_register_vararg_test`、`native_stack_pad_slot_test` 全部通过。
- 端到端冒烟（MSVC 2022 x64 `/MD` + `ddisasm` `.gtirb`）：
  - `O2/hello.exe`：lift/llvm-as/verify 全通过，`reads=2`（`RBX=1, RSP=1`），`main` 干净还原为 `call void @puts(i64 5368717856); ret i64 0`。
  - `O2/fannkuch.exe`：lift/llvm-as/verify 全通过，`reads=17`（`R8=4, R9=7, RBX=1, RDX=2, RSP=3`）。

### W2 验收（Bench MSVC Runner）
- 新增 `/sn640/NotDec-bin2llvm-Bench/scripts/run_msvc_bench.py`（1200 行），复用 `summarize_run.py`，支持 `--opts Od,O1,O2`、`--subset-file`、`--cases`、`--all`、`--snapshot-stages`、`--start-stage`，不更新 `runs/latest`；`py_compile` 与 `--help` 均通过。

### 全量基线（`20261216-baseline-msvc2022-x64-all55-a9ee831`）与 Wave 1（`20261216-wave1-msvc2022-x64-all55-520afae`）对比

已合流 `main` 的 commits：
- `a9ee831`: `feat(pe): add Windows x86_64 PE frontend support and Win64 ABI guards`
- `185be6a`: `feat(win64): add Win32/UCRT external prototypes and shared positional slot mapping`（W4，新增 42 个 Win32/UCRT 原型 + Win64 混合 int/float 位置共享槽映射）
- `520afae`: `feat(win64): localize non-vararg Win64 shadow space into per-slot stack allocas`（W3，Win64 非变参 32B shadow space 按 8B 桶本地化 + `va_start` 护栏 + summary/demand 帧槽支持）

| 指标（55 cases × Od,O1,O2 = 165 PEs） | 基线 (`a9ee831`) | Wave 1 (`520afae`) | 变化 |
|---|---:|---:|---:|
| OK / Verify OK | 165 / 165 | 165 / 165 | 100% 保持 |
| Unknown / Poison | 0 / 0 | 0 / 0 | 保持为 0 |
| `0-read` case 数 | 0 / 165 | **11 / 165** | +11 |
| 总残留读 (`audit_reads`) | 2781 | **1605** | **-1176 (-42.3%)** |
| `RBX` 残留读 | 322 | **0** | -322 (-100%) |
| `RSI` 残留读 | 95 | **0** | -95 (-100%) |
| `RBP` 残留读 | 80 | **1** | -79 (-98.8%) |
| `RDI` 残留读 | 48 | **1** | -47 (-97.9%) |
| `RSP` 残留读 | 826 | **201** | -625 (-75.7%) |
| Linux ELF `fortune` 回归 | `reads=0`, verify OK | `reads=0`, verify OK | 零回归 |

### 遗留复杂问题（已留存独立分支 `explore/win64-complex-issues` 待统一讨论）
剩余 1605 条残留读中约 **97.7%** 来自以下 3 类涉及编译器模式匹配/架构权衡的问题，已登记在分支 `explore/win64-complex-issues` 的 `logs/20261216-02-win64-complex-issues-exploration.md`：
1. **Win64 变参 `va_start` 序言识别**（`R9=621, R8=507, RDX=245, RSP≈195`，占剩余读 ~97.7%）：MSVC UCRT 将 `printf`/`fprintf` 等内联包装编入每个 `.exe`，无条件向 `[RSP+8..32]` 写 `RCX..R9` 并以 `&[RSP+16]` 为 `va_list` 调用 `__stdio_common_vfprintf`。
2. **MSVC 大栈帧 `__chkstk` 探测后的 `XMM6..15` 保存恢复**（`ZMM6..11` 共 10 条，3 个 case：`fp-convert`/`almabench`）。
3. **MSVC `/GS` stack cookie（`__security_cookie` / `__security_check_cookie` / `GS_OFFSET`）**（`GS_OFFSET=6`，6 个 case：`fp-convert`/`huffbench`）。
