# C2-1 只读数据（.rodata）全局物化计划

## 用户原始 Prompt

> You are implementing Ticket C2-1 in `/sn640/NotDec/external/NotDec-bin2llvm/worktrees/NotDec-bin2llvm3` (branch `feat-c2-1-rodata-globals`).
>
> First, read `/sn640/NotDec/external/NotDec-bin2llvm/AGENTS.md` and relevant sections of `Arch2.md` to follow all repo conventions strictly.
>
> Goal: Materialize referenced immutable `.rodata` (non-writable, non-executable read-only PT_LOAD) addresses in lifted native LLVM IR as LLVM `constant GlobalVariable`s (especially C strings and read-only constant tables), replacing raw integer addresses in the IR so downstream decompilers (`NotDec` / `NotDec-llvm2c`) recover string literals and constant data directly from the self-contained `.ll` file.
>
> Instructions:
> 1. Inspect how `NativeAddressResolver` (`include/notdec-bin2llvm/link/NativeAddressResolver.h`, `lib/link/NativeAddressResolver.cpp`), `NativeAnalysis.cpp` (`buildNativeAddressResolver`), `NativePipeline.cpp`, and `NativePipelineConfig` work.
>    - Check how read-only memory segments are stored in `NativeAddressResolver` (note: check whether `.text` / executable PT_LOAD segments are also added to `addReadOnlyMemorySegment` — we MUST distinguish non-executable `.rodata` data segments from executable `.text` code segments, and MUST exclude relocated slots!).
>    - Check how `NativePipeline` passes `NativeAddressResolver` or `NativeLinkedImage` into stages.
> 2. Design and implement a clean late pipeline stage (e.g. `rodata-materialize` / `NativeRodataMaterialize`, placed AFTER register elimination / interface rewrite / interface pruning and BEFORE final cleanup, configurable in `NativePipelineConfig` and enabled by default in the default pipeline):
>    - Scan instructions in internal functions for constant integer `i64` (or pointer-sized `i32` for 32-bit) operands and `inttoptr (i64 C to ptr)` instructions/ConstantExprs where `C` points into an immutable non-executable read-only data segment (NOT relocated, NOT in `.text`/internal function ranges, NOT a jump table if jump-table loads should stay valid — note: even for jump table bases, if a jump table load is `inttoptr (add (shl idx, 2), 25560) to ptr`, check whether replacing `25560` breaks anything or makes it cleaner; be conservative with `add`/`sub` base constants vs direct pointer uses!).
>    - Specifically prioritize safe, high-value sites:
>      a) `inttoptr i64 <va> to ptr` (direct address of a read-only object/string) -> replace with `ptr @__notdec_rodata_<hex>` (or `@.str.<hex>`).
>      b) Call arguments (e.g. `call @getopt(..., i64 24916)`, `call @fopen(i64 ..., i64 ...)`, `call @__fprintf_chk(..., i64 ...)`) or `store i64 <va>, ptr ...` or `select`/`phi` where `<va>` is a pointer-sized integer constant pointing into a non-executable `.rodata` segment and decoding as a valid printable NUL-terminated C string (at least 1 printable ASCII/whitespace char before `\0`, bounded length e.g. <= 4096, no relocated bytes inside the string) -> create `private unnamed_addr constant [N x i8] c"...\00", align 1` (named e.g. `@.str.<hex_va>`) and replace the `i64 <va>` operand with `ptrtoint (ptr @.str.<hex_va> to i64)` (or `i32` on 32-bit).
>      c) Direct `inttoptr i64 <va> to ptr` to non-string read-only data (e.g., constant structs/tables with known read size or bounded slice up to next symbol/segment end) -> create a read-only `constant [N x i8]` global if safe, or leave untouched if bounds are ambiguous.
>    - Guard carefully against false positives:
>      - NEVER rewrite small integers or addresses outside non-executable read-only segments (note: on PIE binaries, `.rodata` VAs can be e.g. `0x5000..0x8000` = `20480..32768`, which are distinct from small constants `0..4095`, and checking exact ELF `.rodata` / non-executable read-only section bounds guarantees we only match real `.rodata` VAs!).
>      - NEVER rewrite operands of `icmp`/`add`/`sub`/`mul`/`shl`/`lshr`/`ashr`/`and`/`or`/`xor`/`switch` case constants (except `icmp eq/ne` if clearly comparing against a string pointer? Actually skip arithmetic/bitwise/switch cases to avoid rewriting unrelated numeric constants like `25560` inside `add` unless intended!).
>      - Deduplicate globals by VA so the same VA always maps to the same `GlobalVariable`.
> 3. Add targeted unit tests in `NotDec-bin2llvm` (lightweight test target per `AGENTS.md` §1) covering:
>    - C string materialization in `call` argument (`i64` -> `ptrtoint (ptr @.str.<hex> to i64)`) and `inttoptr` (`ptr`).
>    - Non-`.rodata` / `.text` / relocated slot / arithmetic operand exclusion (must NOT be rewritten).
>    - LLVM 22 `verifyModule` passes cleanly.
> 4. Build incrementally in `/sn640/NotDec/external/NotDec-bin2llvm/worktrees/NotDec-bin2llvm3/build` (check if `build/` exists; configure with Ninja if needed) and run your targeted unit test + a quick `fortune` lift verification (check `DEBUG.md` / `/sn640/NotDec-bin2llvm-Bench` for the exact `fortune` binary path and command, ~0.6s) confirming:
>    - `opt -passes=verify` passes on lifted `fortune` IR;
>    - `0` register reads regression (`--register-read-audit` stays 0 reads on `fortune`!);
>    - `getopt` format string (`"acdefilm:n:osw"`) and other `.rodata` strings appear as `constant [... x i8] c"...\00"` globals in the lifted IR!
> 5. Do NOT commit. Report concise summary of modified files, functions, and verification results.

## 设计要点

- `NativeAddressResolver` 的只读段现在记录 `Executable` 标志，并新增精确 `ImmutableDataRanges_`（由非可写、非可执行 `.rodata*` / `.rdata*` / `.srodata*` section 登记）；新增 `isImmutableDataAddress` / `overlapsRelocatedSlot` / `readImmutableDataPrefix`，统一排除 relocated slot、内部函数/PLT/thunk/glue 地址以及 `.text` 可执行段。
- 新 stage `rodata-materialize`（`NativeStageKind::RodataMaterialize`，`NativeRodataMaterializeConfig`）默认位于 `post-rewrite-peephole` 之后、`final-cleanup` 之前，默认开启；options 支持 `enable` / `materialize_strings` / `materialize_direct_data`。
- `NativePipelineContext` 新增 `AddressResolver`，由 `notdec-native-llvm` 在 binary 输入路径注入；IR 快照输入无 binary 事实时 stage 安全跳过。
- pass 只重写安全位置：`call` 实参、`store` value、`select` 两臂、`phi` 入边、`ret` 返回值中的指针宽度 `.rodata` C 字符串整数常量（改为 `ptrtoint (ptr @.str.<hex> to i64/i32)`）；直接 `inttoptr` 指令/ConstantExpr 指向 `.rodata` 字符串改为 `@.str.<hex>`，非字符串数据仅在全部使用点为已知常量偏移 load/store 时物化为 `@__notdec_rodata_<hex>`（范围有歧义则保持原样）；同一 VA 全局去重，数据全局遇更大访问范围时原地升级。算术/位运算/icmp/switch 操作数一律不重写。

## 实施与验证结果（2026-12-18）

- **改动文件**：
  - `include/notdec-bin2llvm/link/NativeAddressResolver.h`、`lib/link/NativeAddressResolver.cpp`：只读段 `Executable` 标记、`addImmutableDataRange` / `isImmutableDataAddress` / `overlapsRelocatedSlot` / `readImmutableDataPrefix`。
  - `lib/discovery/NativeAnalysis.cpp`：`buildNativeAddressResolver` 传递 `segment.Executable`，并按 section 登记非可写非可执行 `.rodata*/.rdata*/.srodata*` 范围。
  - `include/notdec-bin2llvm/passes/rodata/NativeRodataMaterialize.h`、`lib/passes/rodata/NativeRodataMaterialize.cpp`：新 pass。
  - `include/notdec-bin2llvm/core/NativePipelineSpec.h`、`lib/core/NativePipelineSpec.cpp`、`include/notdec-bin2llvm/core/NativePipeline.h`、`lib/core/NativePipeline.cpp`、`tools/notdec-native-llvm.cpp`：stage 注册、默认顺序、options、context resolver 注入。
  - `lib/CMakeLists.txt`、`CMakeLists.txt`、`tests/native_rodata_materialize_test.cpp`：新单测。
- **验证**：
  - `cmake --build build --target native_rodata_materialize_test native_pipeline_config_test native_linker_test notdec-native-llvm -j 8` 通过。
  - `./build/bin/native_rodata_materialize_test` 退出码 0（覆盖 64/32 位字符串 call 实参/select/store/phi/inttoptr、直接数据 inttoptr 与升级、ConstantExpr、非 `.rodata`/`.text`/relocated/算术/switch/歧义数据排除、pipeline/config 集成、`verifyModule`）。
  - `./build/bin/native_pipeline_config_test` 与 `./build/bin/native_linker_test` 退出码 0。
  - fortune x86_64 默认 pipeline：`notdec-native-llvm /sn640/NotDec-bin2llvm-Bench/binaries/bench2-large/fortune --all-confirmed --skip-runtime --gtirb .../fortune.gtirb -o /tmp/fortune-c2-1.ll`；`llvm-as` + `opt -passes=verify` 通过；`--register-read-audit` 输出 `reads=0`；生成 52 个 `.str.<hex>` 常量全局，含 `@.str.6154 = private unnamed_addr constant [16 x i8] c"acefilm:n:osuvw\00", align 1`（该 fortune 二进制实际格式串，`getopt` 调用实参替换为 `ptrtoint (ptr @.str.6154 to i64)`）。

## 独立 Review 修复日志（2026-12-18）

- **改动文件与函数**：
  - `lib/passes/rodata/NativeRodataMaterialize.cpp`：
    - `PointerUseExtent` / `analyzePointerUses`（L79-L207）：新增 `HasUnknownOffset`；深度截断 `depth > MaxPointerUseDepth` 及任何 `baseOffset > 0` 的未知使用都会置位 `HasUnknownOffset`，不再把深层/偏移截断当成安全边界；字符串物化条件增加 `!extent.HasUnknownOffset`。
    - `materializeIntToPtr`（L382-L430）：改写 `inttoptr` 前检查结果指针类型地址空间必须为 0。
    - `createGlobal`（L313）：C 字符串保留 `UnnamedAddr::Global`，非字符串数据全局 `__notdec_rodata_*` 使用 `UnnamedAddr::None`。
    - `scanFunction` / `replaceMaterializedIntToPtrs` / `rewriteConstantExprOperands` / `run`（L560-L735）：`ConstantExpr inttoptr` 不再调用模块级 `replaceAllUsesWith`，改为只按被扫描（非 skipped / 非 `!notdec.override`）函数内指令操作数逐处替换（支持嵌套 ConstantExpr / 聚合常量），skipped/override 函数和全局初始化器保持不变。
  - `lib/link/NativeAddressResolver.cpp` `isImmutableDataAddress` / `readImmutableDataPrefix`（L449-L540）与 `include/notdec-bin2llvm/link/NativeAddressResolver.h`：移除 `ImmutableDataRanges_` 为空时回退扫描全部 `ReadOnlyMemorySegments_` 的逻辑；仅显式 `addImmutableDataRange` 登记的地址可物化，并同步注释。
  - `tests/native_rodata_materialize_test.cpp`：新增 `testPastNulAndUnsafeIntToPtrUses`（gep +3 越过 `"aa\0"` 后 call、深度 >8 截断、非 0 地址空间）、`testEmptyImmutableDataRanges`（空 `ImmutableDataRanges_` + `ReadOnlyMemorySegment` 负例）、`testReturnStringMaterialization`（`ret i64 <va>` 字符串物化）、`testConstantExprSkippedAndOverride`（override / SkipFunctions 不修改共享 ConstantExpr）、`testConstantExprGlobalInitializerUntouched`（全局初始化器不被修改）；并校验数据全局 `UnnamedAddr::None`。
- **验证命令与结果**：
  - `cmake --build build --target native_rodata_materialize_test native_pipeline_config_test native_linker_test notdec-native-llvm -j 8`：通过。
  - `./build/bin/native_rodata_materialize_test`、`./build/bin/native_pipeline_config_test`、`./build/bin/native_linker_test`：全部退出码 0。
  - fortune x86_64 默认 pipeline：`notdec-native-llvm /sn640/NotDec-bin2llvm-Bench/binaries/bench2-large/fortune --all-confirmed --skip-runtime --gtirb /sn640/NotDec-bin2llvm-Bench/snapshots/bench2-large/fortune/fortune.gtirb -o /tmp/fortune-c2-1.ll` 退出码 0；LLVM 22 `llvm-as` + `opt -passes=verify` PASS；`--register-read-audit` 输出 `reads=0`；生成 52 个 `@.str.*` 常量全局（`@.str.6154 = ... c"acefilm:n:osuvw\00"`），未生成 `@__notdec_rodata_*`。
