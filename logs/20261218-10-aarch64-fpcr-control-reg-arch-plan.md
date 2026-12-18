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
