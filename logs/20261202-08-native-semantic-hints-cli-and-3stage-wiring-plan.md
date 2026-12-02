# AI/命令行语义交互接口与三阶段全链路打通规划（2026-12-02）

## 0. 用户原始 prompt

> 阅读Arch2.md，充分理解代码。当前架构已经改进成了新的三阶段模式，旧的链路已经清理掉了。
> 当前在hexx64.so上还剩下一点寄存器访问没有消除掉，继续找问题分析，然后看看怎么修复合适。之前修复的都是代码自身的问题，如果还存在这种问题的话，就继续找到原因修复。对于这最后一点寄存器访问，还可能是有一些语义信息从外界之中恢复不出来。
> 我们的项目本身就是希望它能够和 AI 交互，其实也就是提供一些命令行的人工接口，去输入一些代码自身的语义信息。比如说函数、外部函数的参数数量、调用约定，以及变参函数的每个调用点的具体参数量等。从这个角度可以去分析一下hexx64里面的二进制语义，然后针对这种分析不出来的情况，可以输入一些信息进去。
> 找hexx64.so上残留的根源问题再分析思考怎么解决。因为一个问题可以会导致对某个寄存器的需求透传出去，导致大量其他的寄存器读。所以不能随便找到一个寄存器读就开始分析，大概率分析不到根因，注意要使用AGENTS.md里面介绍的RegisterReadProvenance的--register-read-audit --register-read-trace功能。其次，当前时间比较紧迫，因此需要加快迭代的速度，参考AGENTS.md里面的分级验收和多worktree并行。
> logs/20261201-01-local-ssa-deferred-interface-plan.md 里面很多的修复都挤在一起，不要这样，这次开始每次修复都创建新的单独的log文件。
> 只需要分析问题并规划怎么修复，不要实际去做，而是将规划的修复步骤分解，写个独立的规划文件到log/下，再交由dsh去执行。阅读DSH-AGENT.md了解dsh的用法。

## 1. 二进制语义缺口分析与现有接口审计

### 1.1 `hexx64.so` 中静态无法从二进制自身恢复的语义

在 `hexx64.so`（依赖 `libida64.so` 的共享库）的 177 条残留寄存器读中，**超过四分之一**源于应用私有外部依赖与无法静态恢复的调用点语义（绝不应硬编码进反编译器内置表）：

1. **应用私有外部函数 `noreturn` / `void` / 原型缺失（~46–50 条读！）**：
   - `interr(int code)`（`libida64.so` 的 `[[noreturn]] void interr(int)`）：因为静态不知道它 `noreturn`，GCC 在 `call interr` 之后无保存的 fallthrough 路径污染了 8 个函数（`FUN_28aba0` 26 条、`FUN_b3b20` 4 条、`FUN_2d24b0` 3 条、`FUN_23f2d0` 3 条、`FUN_a41c0` 3 条、`FUN_a42f0` 2 条、`FUN_1768b0` 2 条、`FUN_a2c60` 1 条），并把伪 `RBX`/`RBP` 形参传给调用者 `FUN_2b3900`（+2 条），单这一个外部符号就制造了 **46 条寄存器读**！
   - `qfree(void *ptr)`（`void`，1 参）：不知道它是 `void` 导致 6,187 个函数中大量 `call @qfree` 被推断成 `i64 (...)`，并给析构函数（`FUN_16c680`、`FUN_647b0`）注入伪 `RAX` 返回路径；
   - `verror(const char *, va_list)`（`noreturn`，2 参）、`qexit(int)`（`noreturn`，1 参）、`clear_tinfo_t(void*)`（`void`，1 参）、`cleanup_argloc(void*)`（`void`，1 参）、`qsnprintf(char*, size_t, const char*, ...)`（3 固定参 + vararg，返回 `int`）等 `libida64.so` SDK 接口。
2. **内部根函数/回调函数的精确签名与调用约定**：
   - 导出函数或被取址存入虚表/回调表的根函数没有直接调用点，若存在静态无法唯一确定的返回宽度、调用约定或 `noreturn` 属性，需要允许 AI/用户按函数钉死（如 `functions[].signature` / `functions[].abi` / `functions[].attributes`）。
3. **变参函数逐调用点的具体参数量 & 间接调用点签名**：
   - 变参调用点（如 `FUN_2ce490:bb_2ce4c8` 调用 `FUN_4f650(fmt, ...)`，或 `qsnprintf`/`msg` 调用点）：静态无法解析运行时格式串，需要允许 AI/用户按调用点指定精确的变参个数（`vararg_int_args` / `vararg_float_args` 或显式 `vararg_slots`）；
   - 间接调用点（如 `FUN_161400:bb_161620` 虚函数调用 `call %fp`，`FUN_298950` 调用 `callui(165, ...)`）：动态目标未知，需要允许 AI/用户按调用点指定实参/返回寄存器槽或 `noreturn`。

### 1.2 现有代码接口的缺口审计

当前仓库已经具备了部分原型与配置基础，但在切换到**默认三阶段架构**后尚未接通：
1. **`--external-prototypes <file.json>` 在默认三阶段上失效**：
   - `tools/notdec-native-llvm.cpp` L1494 `applyExternalPrototypesPath()` 只写旧的 `RegisterElimination` stage，在默认三阶段下直接打印 `warning: --external-prototypes had no register-elimination stage` 并忽略！
   - `lib/core/NativePipelineSpec.cpp` L834 的相对路径解析与 sha256 清单记录也只做了 `RegisterElimination`，未覆盖 `LocalRegisterSSA` / `RegisterDemand` / `RegisterInterfaceRewrite`；
   - `lib/passes/register/NativeRegisterDemandAnalysis.cpp` L325 写死 `Prototypes = &defaultNativeExternalPrototypes()`，完全未接收用户外部原型，导致 Phase 2 看不到用户的 `void`/`noreturn`/栈参外部声明！
2. **`functions[].signature`（`NativeSignaturePin`）与 `functions[].abi`（`external`/`internal`）未接入三阶段**：
   - `lib/core/NativePipeline.cpp` L417–419 只把 `PinnedSignatures`、`ForcedExternalAbiFunctions`、`ForcedInternalAbiFunctions` 传给了旧的 `runRegisterEliminationStage`，新三阶段完全忽略它们。
3. **缺少逐调用点语义覆盖（`callsites[]`）与统一的 `--semantic-hints <file.json>` 轻量 CLI 入口**：
   - 目前缺少输入“某变参调用点具体几个参数”或“某间接调用点的签名/noreturn”的 JSON schema 与 CLI 入口；AI/用户每次交互不得不手写整份 pipeline `--config`。

## 2. 架构设计：面向 AI 交互的语义输入接口

### 2.1 CLI 与 JSON Schema 设计（100% 向后兼容）

1. **修复 `--external-prototypes <prototypes.json>`**：
   - 在 `applyExternalPrototypesPath()` 中，同时写入 `LocalRegisterSSA`、`RegisterDemand`、`RegisterInterfaceRewrite`（以及保留兼容的 `RegisterElimination`）四个 stage；
   - 外部原型 JSON 在兼容既有 schema（`fixed_args`, `vararg`, `noreturn`, `max_return_registers`, `typed_params`, `typed_return`, `max_args`, `return_slots`）基础上，新增可选字段：
     - `"calling_convention"`（字符串，如 `"sysv"`, `"cdecl"`, `"stdcall"`, `"fastcall"`, `"win64"`，默认沿用模块 ABI；初期支持标准 ABI 映射并校验未知值报错）；
     - `"param_slots"`（与 `return_slots` 同形的寄存器槽数组 `[{"reg":"RDI","width":64}, ...]`，供非标准寄存器传参场景使用）。
2. **新增 `--semantic-hints <hints.json>` 轻量交互入口（并与 `--config` 的顶层字段统一）**：
   - 允许 AI/用户只写一份极简语义 JSON 传给 `notdec-native-llvm <in> --semantic-hints <hints.json> -o <out.ll>`，无需复制完整 pipeline 配置；
   - 顶层支持三类语义输入（均可选，可单独出现，也可组合出现，亦可直接写在 `--config` 中）：
     ```json
     {
       "external_prototypes": {
         "interr": { "fixed_args": 1, "noreturn": true, "max_return_registers": 0 },
         "qfree":  { "fixed_args": 1, "max_return_registers": 0 },
         "verror": { "fixed_args": 2, "noreturn": true, "max_return_registers": 0 }
       },
       "functions": [
         {
           "select": { "name": "FUN_28e570" },
           "abi": "external",
           "attributes": { "noreturn": false },
           "signature": {
             "params": [{"reg": "RDI", "width": 64}, {"reg": "RSI", "width": 64}],
             "returns": [{"reg": "RAX", "width": 8}]
           }
         }
       ],
       "callsites": [
         {
           "caller": "FUN_2ce490",
           "callee": "FUN_4f650",
           "block": "bb_2ce4c8",
           "occurrence": 0,
           "vararg_int_args": 0,
           "vararg_float_args": 0
         },
         {
           "caller": "FUN_161400",
           "block": "bb_161620",
           "indirect": true,
           "occurrence": 0,
           "params": [{"reg": "RDI", "width": 64}, {"reg": "RSI", "width": 64}],
           "returns": [],
           "noreturn": false
         }
       ]
     }
     ```
   - 同时为 `functions[]` 支持简洁别名 `"name": "FUN_xxx"`（等价于 `"select": {"name": "FUN_xxx"}`），降低 AI 生成 JSON 的出错率。

### 2.2 三阶段全链路消费语义（严守只读 Phase 2 分工）

1. **数据结构**（`include/notdec-bin2llvm/abi/NativeExternalPrototype.h`）：
   - 新增 `NativeCallsiteHint`（`Caller`、`Callee`、`Block`、`Indirect`、`Occurrence`、`VarArgIntArgs`、`VarArgFloatArgs`、`Params`、`Returns`、`NoReturn`）与 `NativeSemanticHints`（聚合 `ExternalPrototypes`、`Functions`、`Callsites`）。
2. **Phase 1（`NativeLocalRegisterSSA`）**：
   - 消费合并后的 `ExternalPrototypes`（执行 `truncateKnownNoReturnCalls` 与 `inferExternalCallShapes`）以及 `Function::doesNotReturn()`（用户通过 `functions[].attributes.noreturn` 标记的内部/外部函数同样被截断！）；
   - 消费 `CallsiteHints`：
     - 若某调用点命中 `NoReturn == true`，在 `truncateKnownNoReturnCalls` 中截断该调用点之后指令并接 `unreachable`；
     - 若某间接调用点命中 `Params` 覆盖，直接将用户指定的寄存器槽写入 `!notdec.indirect_inputs`（覆盖静态推断）；
     - 若某变参调用点命中 `VarArgIntArgs` / `VarArgFloatArgs`，将精确变参个数挂为临时元数据 `!notdec.callsite_vararg_hint !{i64 intCount, i64 floatCount}`（Phase 3 收尾清理）。
3. **Phase 2（`NativeRegisterDemandAnalysis`，纯只读）**：
   - `NativeRegisterDemandOptions` 新增 `ExternalPrototypesJsonPath`、`ExternalPrototypes`（可选指针）、`PinnedSignatures`、`ForcedExternalAbiFunctions`、`ForcedInternalAbiFunctions`；
   - 使用用户合并后的 `ExternalPrototypes`（而非写死 `defaultNativeExternalPrototypes()`）；
   - 若函数命中 `PinnedSignatures`：
     - `LiveOut` 直接按 `pin.Returns` 注入（若 `pin.Returns` 为空则跳过 `initializeAbiReturnLive`，精确表示 `void`）；
     - `EntryDemanded` 直接按 `pin.Params` 注入；
   - 对带 `!notdec.callsite_vararg_hint` 的变参调用点，只把前 `intCount` 个整数尾参寄存器与前 `floatCount` 个浮点尾参寄存器的 `call_in` 作为初始观察值（其余多余 `call_in` 不拉入使用闭包！）。
4. **Phase 3（`NativeRegisterInterfaceRewrite`）**：
   - `NativeRegisterInterfaceRewriteOptions` 接收 `PinnedSignatures`、`ForcedExternalAbiFunctions`、`ForcedInternalAbiFunctions`、`CallsiteHints`（与合并后的 `ExternalPrototypes`），并转发给内置的 `NativeRegisterDemandAnalysis`；
   - 对命中 `PinnedSignatures` 的函数，用 pin 构造精确的 `SignatureShape`（参数与返回槽完全按用户指定）；
   - 对命中 `ForcedExternalAbiFunctions` / `ForcedInternalAbiFunctions` 的函数，按对应 `AbiConvention` 构建 shape；
   - 在 `appendVarArgTails` 中，若调用点带 `!notdec.callsite_vararg_hint`（或命中 `CallsiteHints`），严格按 `vararg_int_args` / `vararg_float_args` 截断/选取变参实参；
   - 对命中 `CallsiteHints` 的间接调用点，若用户显式给出 `Returns`（包括显式空列表 `[]` 表示 `void`），直接按用户指定构造 `IndirectCallShapes[call].Returns`；
   - 收尾清理 `!notdec.callsite_vararg_hint`。

## 3. 分解实施步骤（分两子工单以最大化并行与零冲突）

### 子工单 8a（Wave 2 副 worktree，与 Plan 7 零文件冲突并行！）
- **范围**：仅允许修改 `include/notdec-bin2llvm/abi/NativeExternalPrototype.h`、`lib/abi/NativeExternalPrototype.cpp`、`include/notdec-bin2llvm/core/NativePipelineSpec.h`、`lib/core/NativePipelineSpec.cpp`、`include/notdec-bin2llvm/core/NativePipeline.h`、`lib/core/NativePipeline.cpp`、`tools/notdec-native-llvm.cpp`、`tests/native_pipeline_config_test.cpp`（注意：暂只更新 `NativePipeline.cpp` 中已存在的 options 字段，新增的 pass header 字段若尚未添加则用 `NativePipelineContext` 存好，或在 8b 一次性对接 pass headers）。
- **步骤**：
  1. 在 `NativeExternalPrototype.h/.cpp` 增加 `NativeCallsiteHint`、`NativeSemanticHints`、`loadNativeSemanticHintsJson(...)`，并在 `NativeExternalPrototype` JSON 解析中补充可选 `"calling_convention"` / `"param_slots"` 校验与解析；
  2. 在 `NativePipelineSpec.h/.cpp` 为 `LocalRegisterSSA`、`RegisterDemand`、`RegisterInterfaceRewrite` 补齐 `ExternalPrototypes` 的路径解析、sha256 manifest 与 `!notdec.config` 记录，并解析顶层 `callsites[]` 与 `functions[].name` 简写；
  3. 在 `tools/notdec-native-llvm.cpp`：
     - 修复 `applyExternalPrototypesPath()` 覆盖全部 3-stage stages；
     - 新增 `--semantic-hints <file.json>` CLI 选项，加载并合并进 `NativeConfig`；
  4. 在 `tests/native_pipeline_config_test.cpp` 新增解析、校验、三阶段 `--external-prototypes` 传递与 `--semantic-hints` 单元测试并编跑通过（`ninja -C build native_pipeline_config_test && build/bin/native_pipeline_config_test`）。

### 子工单 8b（Wave 3 主 worktree，在 Plan 7 与 8a 合流后执行）
- **范围**：`include/notdec-bin2llvm/passes/register/NativeLocalRegisterSSA.h`、`include/notdec-bin2llvm/passes/register/NativeRegisterDemandAnalysis.h`、`include/notdec-bin2llvm/passes/register/NativeRegisterInterfaceRewrite.h`、`lib/core/NativePipeline.cpp`、`lib/passes/register/NativeLocalRegisterSSA.cpp`、`lib/passes/register/NativeRegisterDemandAnalysis.cpp`、`lib/passes/register/NativeRegisterInterfaceRewrite.cpp`、`tests/native_register_demand_test.cpp`、`tests/native_register_interface_test.cpp`。
- **步骤**：
  1. 将 `NativePipelineContext` 中的 `ExternalPrototypes`、`PinnedSignatures`、`ForcedExternalAbiFunctions`、`ForcedInternalAbiFunctions`、`CallsiteHints` 完整接通至 `NativeLocalRegisterSSA`、`NativeRegisterDemandAnalysis`、`NativeRegisterInterfaceRewrite`；
  2. 实现 Phase 1（`doesNotReturn()` + callsite `NoReturn` / `indirect_inputs` / `!notdec.callsite_vararg_hint`）、Phase 2（用户 `ExternalPrototypes` + `PinnedSignatures` + vararg hint 观察剪枝）、Phase 3（`PinnedSignatures` + `ForcedExternal/Internal` + vararg hint 实参截断 + 间接调用 `Returns` 覆盖 + 元数据清理）；
  3. 补充端到端单测覆盖：
     - 用户外部原型 `noreturn`（模拟 `interr`）与 `void`（模拟 `qfree`）在默认 3-stage 上截断后续 clobber 并保持 `void`；
     - `functions[].signature` 在 3-stage 上钉死内部函数参数与返回宽度（含显式 `void`）；
     - `callsites[]` 为变参调用点指定 `vararg_int_args: 0`（模拟 `FUN_2ce490 -> FUN_4f650`）与为间接调用点指定 `params`/`returns`；
  4. 编跑 `native_register_demand_test`、`native_register_interface_test`、`native_pipeline_config_test` 全绿。

### 里程碑实验（编排者合流后统一执行）
- 在 `hexx64.so` 上分别测量两组结果（均通过 LLVM 22 `llvm-as` + `opt -passes=verify` + `--register-read-audit`）：
  1. **纯静态默认三阶段**（无任何外部原型/语义提示）——衡量代码本身修复带来的净收益；
  2. **AI/CLI 语义交互模式**（通过 `--semantic-hints` 传入 `hexx64`/`libida64` 语义 JSON：`interr`/`qfree`/`verror`/`qexit` 等外部原型 + 少量不可恢复调用点提示）——验证交互接口端到端效果与残余读收敛水平。

## 4. 实测与验收记录

### 4.1 实施提交
- **`f163812`**（子工单 8a，副 worktree 线性 rebase 快进合流）：
  - `include/notdec-bin2llvm/abi/NativeExternalPrototype.h` / `lib/abi/NativeExternalPrototype.cpp`：新增 `CallingConvention`（校验 `sysv`/`cdecl`/`stdcall`/`fastcall`/`win64`）、`ParamSlots`、`NativeCallsiteHint`、`parseNativeExternalPrototypesObject`；
  - `include/notdec-bin2llvm/core/NativePipelineSpec.{h,cpp}` / `NativePipeline.{h,cpp}`：三阶段全量补齐 `external_prototypes` 路径解析/sha256/manifest/`!notdec.config`；新增顶层 `external_prototypes`、`callsites[]`、`functions[].name` 简写与 `loadNativeSemanticHintsIntoConfig()`；
  - `tools/notdec-native-llvm.cpp`：修复 `--external-prototypes` 覆盖全部 4 个寄存器 stage；新增 `--semantic-hints <hints.json>` CLI 入口；
  - `tests/native_pipeline_config_test.cpp`：新增 schema 解析、校验与三阶段传递单测。
- **`af90ac9`**（子工单 8b）：
  - 接通 `ExternalPrototypes`、`PinnedSignatures`、`ForcedExternal/InternalAbiFunctions`、`CallsiteHints`、`ParamSlots` 至 `NativeLocalRegisterSSA`、`NativeRegisterDemandAnalysis`（保持纯只读 `IrUnchanged == true`）、`NativeRegisterInterfaceRewrite` 与 `RegisterSignatureSlots`；
  - `tests/native_register_demand_test.cpp` 与 `tests/native_register_interface_test.cpp` 新增 5 项端到端回归单测（`interr`/`qfree`/`doesNotReturn()`、`PinnedSignatures`、`CallsiteHints` 变参截断与间接调用覆写）。

### 4.2 里程碑实测对比（`e1f7dfa`，LLVM 22 `llvm-as` + `opt -passes=verify` 均通过）

`hexx64.so`（6,187 个函数，从 `/tmp/phase0-base-snap/001-stack-frame-rewrite-after.bc` `--start-stage local-register-ssa` 起跑）：

| 模式 | 总 reads（entry/range） | unknowns / poison | 主要寄存器分布 | verify |
|---|---:|---:|---|---|
| 基线（`09d1781`，Wave 0） | 306 (266/40) | 0 / 0 | FS_OFFSET=73, RAX=49, RDX=39, RSP=30, RBX=17, ... | OK |
| 本轮前基线（`16e749c`） | 177 (127/50) | 0 / 0 | RSP=30, RDX=29, RAX=24, RBX=17, RBP=13, R12=10, R8=9, RCX=9, RSI=10, ... | OK |
| **纯静态三阶段（`e1f7dfa`，无 hints）** | **86 (62/24)** | **0 / 0** | RSP=14, RDX=11, R8=9, RCX=9, RBX=8, RSI=8, R12=6, RAX=5, RDI=5, R10=3, R9=3, RBP=1, R11=1, R13=1, R15=1, FS_OFFSET=1 | **OK** |
| **AI/CLI 交互模式（`--semantic-hints`）** | **48 (32/16)** | **0 / 0** | RSP=14, RAX=13, RBX=7, R12=6, RCX=2, RDX=2, RSI=1, R13=1, R15=1, FS_OFFSET=1；**R8/R9/R10/R11/R14/RBP/RDI/ZMM/vararg 全归零** | **OK** |

其中 `--semantic-hints` 仅传入了 6 条 `libida64.so` 私有外部原型（`interr`/`verror`/`qexit` 为 `noreturn`，`qfree`/`clear_tinfo_t`/`cleanup_argloc` 为 `void`）与 4 条根回调 `bool` 返回宽度提示（`FUN_28e570`..`FUN_28e5d0` 返回 `RAX:8`）：
- 全部 **46 条**由 `@interr` 污染产生的 `clobber_read` 与伪 `RBX`/`RBP` 形参（`FUN_28aba0` 26 条等）彻底归零；
- 4 个根 `bool` 回调 `FUN_28e570`..`FUN_28e5d0` 全部归零；
- 声明 `qfree`/`clear_tinfo_t`/`cleanup_argloc` 为 `void` 后，额外暴露出 4 个尾调它们的根 `void` 函数（`FUN_2478f0`/`FUN_2857d0`/`FUN_2aa790`/`FUN_305d90`，合计 12 条 `RAX.clobber_read`），后续可通过同样接口标 `returns: []` 或在 Phase 2 扩展尾调 `void` 门控进一步归零。
- 墙钟耗时观察：`HEXX_STATIC_WALL=256.83s` / `HEXX_HINTS_WALL=251.74s`（相比基线 113–126s 上升约 130s，主要在 `local-register-ssa` 阶段，怀疑由 `captureCallsiteStackPointerOffsets` 在未简化前对超大函数 `FUN_2b3900` 额外构建一次 `NativeStackAddressAnalysis` 引起，留待后续性能专项优化）。
