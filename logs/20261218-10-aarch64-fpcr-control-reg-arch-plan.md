# AArch64 `fpcr`/`fpsr` 浮点控制/状态寄存器建模架构方案（待人工审批）

## 用户原始 Prompt
> /goal 作为 Reviewer 持续迭代推进 NotDec-bin2llvm，遵循 AGENTS.md、Arch2.md、workflow/Reviewer.md 和 workflow/DSH-AGENT.md。连续 2 轮无新静态根因或仅剩待审批项则停止。

## 1. 归属判定

- **归属**：涉及 `Arch2.md` 寄存器模型与系统控制寄存器约定变化（Reviewer 阶段 D 情况 2），**禁止直接合并到 `main`**，在独立 worktree 提交完整方案并登记至 `worktrees/messages.md` 等待人工审批。

## 2. 现象与影响范围

- 在 `5a89490` 的 AArch64 106 样本里程碑（`20261218-goal-r2-aarch64-all106-5a89490`）中，总残留读已降至 `100` 条，其中 **`fpcr` 占 `48` 条（48%）**，分布在 11 个样本（`numfmt`, `dir`, `ls`, `vdir`, `cksum`, `dd`, `df`, `du`, `seq`, `od`, `sort` 等）。
- 全部 48 处读均来自 libgcc 静态链接进二进制的 binary128 软浮点辅助函数（如 `__addtf3`、`__multf3`、`__divtf3`、`__subtf3` 等），通过 `mrs xN, fpcr` 读取 FPCR 的：
  - `bit 11`（`UFE` / underflow trap enable）：`call i1 @notdec.partial_read.i64.i1(ptr nonnull @fpcr, i64 11)`
  - `bits [23:22]`（`RMode` / IEEE 754 舍入模式）：`call i2 @notdec.partial_read.i64.i2(ptr nonnull @fpcr, i64 22)`
- 因为 `fpcr` 不是 AAPCS64 参数寄存器且读取起始位非 bit 0，默认模式既不会（也不应）把它提升成函数参数，因此稳定残留为 `range_entry` 寄存器读。

## 3. 备选架构方案权衡

### 方案 A（推荐）：新增“硬件浮点环境/系统控制寄存器”语义分类（不折为常量 0，保留显式状态读或映射为标准 LLVM intrinsic）
- **核心思路**：在 `Arch2.md` 第 6/7 节正式确立“硬件浮点控制/状态寄存器”（x86 `MXCSR`/`FPUControlWord`、AArch64 `fpcr`/`fpsr`）与通用数据寄存器的边界：
  1. 它们属于线程级浮点环境状态（受 `fesetround()` / `feenableexcept()` 影响），**不是函数参数/返回值**，严禁进入跨函数参数/返回槽传播；
  2. 在寄存器读审计（`RegisterReadProvenance`）与 IR 表示上提供两种可选实现路径：
     - **A1（语义保真，推荐）**：将 `mrs _, fpcr` 的 `RMode` 读取降级/归类为 LLVM 标准浮点环境访问（或保留为显式 `@notdec.sysreg.read("fpcr")` / 线程环境状态 intrinsic），既保持 `fesetround()` 语义 100% sound，又与普通“未消除数据寄存器读”清晰解耦；
     - **A2（仅默认 IEEE 舍入模式假设）**：若明确假设目标程序不修改默认浮点环境（全模块无 `fesetround`/`fesetenv`/`msr fpcr` 写），则在模块级证明全模块零 `fpcr` 写且无 `fesetround`/`fesetenv`/`feenableexcept` 调用时，将 `fpcr` 按 `isAbiBoundaryZeroRegister` 折叠为常量 `0`（RN 舍入、无陷阱）。

### 方案 B（不推荐）：无条件把 `fpcr` 加入 `isAbiBoundaryZeroRegister`
- 类似 x86 `DF`（ABI 硬性规定入口与调用后恒为 0），但 `fpcr` 在 AAPCS64 下属于跨调用保持的浮点环境状态，若程序调用 `fesetround()` 则 `fpcr != 0`，无条件折 0 属 unsound。

## 4. 建议决策项（供人工审批）

请审阅并决定采用：
1. **A1**：保留 `fpcr`/`fpsr` 浮点环境语义，引入系统控制寄存器/浮点环境 intrinsic，并在 `Arch2.md` 与 `RegisterReadProvenance` 中将其与数据寄存器读区分；
2. **A2**：在模块级静态证明“全模块无 `fpcr` 写且无 `fesetround`/`fesetenv`/`feenableexcept` 等外部调用”前提下，条件折叠为默认 IEEE 754 环境值 `0`；
3. **维持现状**：保留这 48 条 `fpcr` 读作为真实的硬件浮点控制寄存器访问。

---

## 5. 人工审批结论与实现规划（2026-12-19）

### 5.1 审批结论
经人工讨论与确认，采用 **方案 A1（读/写 Intrinsic 模型）**，并将覆盖范围统一扩展至全部硬件浮点控制/状态寄存器：
- **覆盖寄存器**：AArch64 `fpcr`、`fpsr` 与 x86/x86_64 `MXCSR`。
- **Intrinsic 约定**：
  - 读：`iN @notdec.sysreg.read.<reg>()`（`fpcr`/`fpsr` 为 `i64`，`mxcsr` 为 `i32`），属性 `memory(inaccessiblemem: read)`、`nounwind`、`willreturn`（保证不与普通内存别名，但与 `write` 及外部函数如 `fesetround()` 保持顺序与防误 CSE，且死读可由 DCE 消除）。
  - 写：`void @notdec.sysreg.write.<reg>(iN %val)`，属性 `memory(inaccessiblemem: write)`、`nounwind`、`willreturn`（防止 DCE 误删，不与普通内存别名）。
  - 整寄存器读/写不做任何位域特判；原有 `bit 11`（UFE）、`bits [23:22]`（RMode）等位切片自然通过普通 `lshr`/`and`/`trunc` 表达。
- **落点**：在 `NativeLocalRegisterSSA` 前置规整阶段（`collectRegisterUnits` 之后、`collectAbiFacts` 与 `NativeRegisterSummary` 之前）将 `@fpcr`/`@fpsr`/`@MXCSR` 的 `load`/`store`/`notdec.partial_read`/`notdec.partial_write` 统一改写为上述读/写 intrinsic，并从 `units` 中移除、无剩余使用者时删除该全局变量。既兼容所有已有 `.bc` 快照，也一次性截断下游全部寄存器分析与 ABI 通道。

### 5.2 允许修改的文件白名单与精确规格
1. **新增** `include/notdec-bin2llvm/intrinsics/NativeSysRegIntrinsic.h` 与 `lib/intrinsics/NativeSysRegIntrinsic.cpp`（并加入 `lib/CMakeLists.txt`）：
   - `isNativeSysRegIntrinsicName(StringRef)`（前缀 `notdec.sysreg.`）
   - `isNativeSysRegReadIntrinsicName(StringRef)`（前缀 `notdec.sysreg.read.`）
   - `isNativeSysRegWriteIntrinsicName(StringRef)`（前缀 `notdec.sysreg.write.`）
   - `isNativeFloatingPointControlRegisterName(StringRef)`（`fpcr`、`fpsr`、`MXCSR`）
   - `getOrInsertNativeSysRegReadIntrinsic(Module&, StringRef regName, Type *valueType)`
   - `getOrInsertNativeSysRegWriteIntrinsic(Module&, StringRef regName, Type *valueType)`
2. `lib/passes/register/RegisterModel.cpp`（L310-315 `isNotDecRegisterHelperCall`）：纳入 `isNativeSysRegIntrinsicName`，避免被当成可分析 ABI 调用。
3. `lib/passes/register/RegisterEliminationModel.cpp`（L198-206 `isUnknownExternalFunction`）：排除 `isNativeSysRegIntrinsicName`，避免被当成未知外部函数。
4. `lib/passes/register/NativeRegisterDemandAnalysis.cpp`（L3469-3493 `initializeObservations`）：对 `!isAnalyzableCall(*call)` 中的 `isNativeSysRegWriteIntrinsicName` 调用，将其值实参通过 `enqueueAtUser(*call, arg, fullMaskFor(arg))` 注入初始观察值，确保向 `fpcr`/`fpsr`/`MXCSR` 写入的入口参数（如 `fesetround` 场景）不会被误判为死值。
5. `lib/passes/register/NativeLocalRegisterSSA.cpp`（L1455-1470）：在 `canonicalizeX87WindowAccesses` 之后、`collectAbiFacts` 之前，无条件调用 `canonicalizeFloatingPointControlRegisters(module, units)`：
   - 改写 `LoadInst`、`StoreInst`、`notdec.partial_read`、`notdec.partial_write`（其中 partial_read 转为 `read + lshr + trunc`，partial_write 转为 `read -> mask clear -> zext/shl -> or -> write`）；
   - 将对应全局从 `units` 移除，若 `use_empty()` 则 `eraseFromParent()`；若存在非预期的逃逸指针使用则保守保留该全局。
6. `Arch2.md`（第 6 节特殊寄存器处理 & 第 7.1 节 `NativeLocalRegisterSSA` 前置规整）：同步记录 `fpcr`/`fpsr`/`MXCSR` 的系统控制寄存器读/写 intrinsic 建模。
7. 单元测试（`tests/native_register_localssa_test.cpp`、`tests/native_register_demand_test.cpp`、`tests/native_register_interface_test.cpp`）：
   - AArch64 `@fpcr` 整读、`partial_read`（bit 11 / bits [23:22]）、整写、`partial_write` 改写为 `@notdec.sysreg.read.fpcr` / `@notdec.sysreg.write.fpcr`，且 `@fpcr` 全局被清理、不进入函数参数/返回槽（含 `sound=true` 模式）；
   - AArch64 `@fpsr` 与 x86 `@MXCSR`（`i32`）同样转为 `@notdec.sysreg.read.fpsr`/`write.fpsr` 与 `@notdec.sysreg.read.mxcsr`/`write.mxcsr`；
   - `NativeRegisterDemandAnalysis` + `NativeRegisterInterfaceRewrite` 正例：函数接收 `x0`（或 `rdi`）并写入 `@fpcr`/`@MXCSR` 时，`x0`/`rdi` 仍被观测并提升为函数形参（不会因 `write` 不是可分析调用而丢参）；
   - 负例/属性护栏：跨外部函数（如 `fesetround`）或 `write` intrinsic 时的两次 `read` 具备 `inaccessiblemem: read` 属性，不被误标 `readnone`；`write` 具备 `inaccessiblemem: write` 不被 DCE 删除。

---

## 6. 实施与验收结果（2026-12-19）

### 6.1 改动摘要（由 `dsh` 执行，Reviewer 审计并经独立只读复审加固）
- 新增 `include/notdec-bin2llvm/intrinsics/NativeSysRegIntrinsic.h` 与 `lib/intrinsics/NativeSysRegIntrinsic.cpp`（注册于 `lib/CMakeLists.txt`），提供 `notdec.sysreg.read.<reg>()`（`inaccessiblemem: read`, `nounwind`, `willreturn`）与 `notdec.sysreg.write.<reg>(iN)`（`inaccessiblemem: write`, `nounwind`, `willreturn`），覆盖 `fpcr`/`fpsr`/`MXCSR`。
- `lib/passes/register/NativeLocalRegisterSSA.cpp`：在 `collectRegisterUnits` 之后、`collectAbiFacts` 之前无条件运行 `canonicalizeFloatingPointControlRegisters`。实现按 global 的原子全量预校验（遇到逃逸、ConstantExpr、volatile/atomic、非法宽度或 partial 参数不匹配则整体跳过并保留 global 与 `units`）；整宽支持同类型/非指针同宽 `bitcast`，小端窄 load 走 `read + trunc`，小端窄 store 走 read-modify-write 保高位，`partial_read`/`partial_write` 严格校验 `FullWidth`/`Width` 且 `partial_write` 额外做 `and fieldMask` 后再 `or`。
- `lib/passes/register/RegisterModel.cpp`、`RegisterEliminationModel.cpp`：将 `notdec.sysreg.*` 纳入 helper 识别，排除外部函数与 ABI 边界。
- `lib/passes/register/NativeRegisterDemandAnalysis.cpp`、`InterfacePruning.cpp`：在初始观察值与裁剪 sink 集合中显式观察 `notdec.sysreg.write.*` 的非 metadata 实参，防止写入浮点控制寄存器的函数形参被误裁。
- `lib/passes/register/NativeRegisterFinalCleanup.cpp`：允许删除死 `notdec.sysreg.read.*` 调用及未使用的 `read`/`write` 声明（绝不删除活的 `write` 调用）。
- `Arch2.md`：同步补充第 6 节与第 7.1 节。
- 单元测试：`tests/native_register_localssa_test.cpp`、`tests/native_register_demand_test.cpp`、`tests/native_register_interface_test.cpp` 补齐正反例、小端窄写 RMW、逃逸保守跳过、真实 `EarlyCSEPass` 跨 `fesetround`/`sysreg.write` 防合并与 `FinalCleanup` 死读删除/活写保留测试。

### 6.2 验证结果
- 目标单测（全部 exit 0）：
  - `./build/bin/native_register_localssa_test`：PASS
  - `./build/bin/native_register_demand_test`：PASS
  - `./build/bin/native_register_interface_test`：PASS
- 代表性真实快照（`/sn640/NotDec-bin2llvm-Bench/snapshots/coreutils/gcc13-aarch64/O1/seq/stages/001-stack-frame-rewrite-after.bc`，`--start-stage local-register-ssa`）：
  - LLVM 22 `llvm-as` + `opt -passes=verify`：PASS（exit 0）；
  - `--register-read-audit`：`fpcr`/`fpsr` 残留读降至 `0`（`units: x1=2 x12=10 x3=53 x7=75 x8=6 x9=8`），IR 中保留 2 处 `@notdec.sysreg.read.fpcr()` 与 4 处 `@notdec.sysreg.read.fpsr()`，原有 `RMode`（`and 0xC00000`）与 `UFE`（`and 0x800`）位判断保持完整语义。
