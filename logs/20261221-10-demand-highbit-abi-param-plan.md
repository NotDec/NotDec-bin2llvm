# NativeRegisterDemandAnalysis：修复稀疏高位 ABI 入口参数被 `!hasLowBit` 误阻断（2026-12-21）

## 1. 根因分析（覆盖 `fd_safer_flag` ×4 + `mkostemp_safer` ×4 共 8 处 `target_more_undefined` NEQ）

- **现象**：`sort`（O0/O2/O3/Os）中 `dup_safer_flag` / `fd_safer_flag(int fd, int flag)` 对第 2 个形参 `RSI` 只观察 `flag & O_CLOEXEC`（bit 19，`0x80000`），不含 bit 0。结果 `fd_safer_flag` 丢失第 2 个形参 `RSI`，`mkostemp_safer` 调用 `fd_safer_flag` 时第 2 实参被丢弃、内部物化为常量 `0`。
- **源码根因**：
  - `lib/passes/register/RegisterSignatureSlots.cpp:150-182` 明文支持稀疏高位 ABI 参数掩码（如 `and %rdi, 0x600` 只观察 bits 9..10）并将其包络为从 bit 0 起的自然 ABI 宽度。
  - 但 `lib/passes/register/NativeRegisterDemandAnalysis.cpp:6034-6044`（`addEntryDemanded`）在 `!Options.Sound && !hasLowBit` 时无条件 `return`，不仅拦截了 `R12[8:32)` 这类非参数寄存器的中段访问，还误拦截了 `Abi.Inputs` 寄存器（如 `RSI` 上的 `and %esi, 0x80000`），导致 `EntryDemanded` 无法向 caller `call_in` 反向传播，且 `RegisterSignatureSlots.cpp` 在后续检查或 `synthesizeDemandFacts` 时也需确认是否与 bit0 门控保持一致。

## 2. 修复方案与 Soundness 护栏

- **白名单**：
  - `lib/passes/register/NativeRegisterDemandAnalysis.cpp`（重点 `:6020-6065` 及 `synthesizeDemandFacts`）
  - `lib/passes/register/RegisterSignatureSlots.cpp`（仅按需核对是否对稀疏高位 `Abi.Inputs` 也有额外 bit0 拒绝）
  - `tests/native_register_demand_test.cpp`、`tests/native_register_interface_test.cpp`
- **精确规则**：
  - 仅当寄存器**不是** ABI 输入参数寄存器（`Abi.Inputs` 不包含该寄存器，如 `R12`、`RBX` 等 callee-saved 非参数寄存器），或入口本身未从 bit 0 读取（例如仅存在 `offset > 0` 的 `notdec.reg.entry`）时，才应用 `!hasLowBit` 门控；
  - 对于 `Abi.Inputs` 且从 bit 0 读取的标量整数入口（如 `RSI` 上执行 `and %esi, 0x80000`），允许稀疏高位 `EntryDemanded` 正常传播到 caller `call_in` 并在 `RegisterSignatureSlots` 中经 `naturalAbiEnvelope` 建出从 bit 0 起的自然宽度形参槽（如 `i32`），保证边界两侧闭合；
  - 严格保留 `R12[8:32)` 非 ABI 输入中段不建形参、不触发正反馈环的负例护栏。

## 3. 验收与实测记录
- **复审修订与最终改动**：修改 `lib/passes/register/NativeRegisterDemandAnalysis.cpp`（+101/-9 行），统一 `entrySlotAllowsSparseHighBitParam(function, global, fact)`（排除 `ST0`/`ST1`、与 `RegisterSignatureSlots.cpp:749-760` 保持相同 convention 槽位判定、要求 `RawMayUseEntryMask[0]` 为真），并在 `addEntryDemanded` 门控与 `DeferredInternalVarArgCallIns` 注册处复用同一 predicate；同步补齐 `R10` 内部非 ABI 稀疏高位对齐回归用例及 `R12[8:32)` / `AL` 写+`EAX` 读负例。
- **小单测**：
  - `native_register_demand_test`：95/95 PASS
  - `native_register_interface_test`：103/103 PASS
  - `native_register_vararg_test`：79/79 PASS
- **定向语义等价复验（`clang22/O2/sort` 与 `clang22/O0/sort`，产物 `/tmp/wt1-sort-verify/`，均经 LLVM 22 `llvm-as` + `opt -passes=verify`）**：
  - `O2/sort :: fd_safer_flag` (`FUN_13ce0`)：`NEQ` → **EQ**
  - `O2/sort :: mkostemp_safer` (`FUN_11ed0`)：`NEQ` → **EQ**
  - `O2/sort :: dup_safer_flag` (`FUN_13d20`)：**EQ**
  - `O0/sort :: fd_safer_flag` (`FUN_19920`)：`NEQ` → **EQ**
  - `O0/sort :: mkostemp_safer` (`FUN_16c40`)：`NEQ` → **EQ**
  - `O2/O0 sort` lift 均保持 `unknowns=0, local_register_reads=0, boundary_register_reads=0`。
