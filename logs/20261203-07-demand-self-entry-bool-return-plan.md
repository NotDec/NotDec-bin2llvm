# 20261203-07 `NativeRegisterDemandAnalysis` 自入口高位污染的 `bool` 返回窄化（判据 C）

## 用户原始 Prompt

> 继续按照之前的方式推进试试修复剩下的问题吧
>
> （承接 2026-12-03 首轮分析：先追根因、每次修复单独建规划文件到 `logs/`、交由 `dsh` 在双 worktree 并行实施，分级验收后再统一跑全量里程碑。）

---

## 1. 问题根因（`hexx64.so` 纯静态下的 4 条 `FUN_28e570/590/5b0/5d0` `RAX` 寄存器读）

在 `hexx64.so` 纯静态模式下，4 个仅被取地址作为谓词回调传递的函数（`FUN_28e570`、`FUN_28e590`、`FUN_28e5b0`、`FUN_28e5d0`，无直接调用者）均残留 `%RAX.entry.gap_read = call i24 @notdec.partial_read.i64.i24(ptr @RAX, i64 8)`，此前只能在 `--semantic-hints` 中手动钉死返回类型为 `RAX:8`。

查看它们的汇编提升 IR（见 `001-stack-frame-rewrite-after.bc` 与 `000-local-register-ssa-after.ll`），全部属于典型的 GCC x86-64 `bool` 返回优化习惯用法：

```asm
seta  al        ; 仅写 RAX[0:8]，RAX[8:32] 仍为入口未初始化垃圾
setne dl        ; 仅写 RDX[0:8]
and   eax, edx  ; (或 `or eax, edx`) GCC 为避免 partial-register stall 用 32 位运算合并两个 bool
                ; 结果：RAX[0:8] = AL & DL (纯本地定值)，RAX[8:32] = RAX.entry[8:32] & RDX[8:32]，RAX[32:64] = 0
ret             ; 返回 bool（仅 AL 有效）
```

在 [NativeRegisterDemandAnalysis.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/register/NativeRegisterDemandAnalysis.cpp#L1597-L1698) 的 `initializeAbiReturnLive` 中：
- 已有**判据 A**（`setcc al; ret`）：要求 `rawUse == 0 && (mayEntry & lowByte) == 0 && (mayEntry & upperTo32) != 0`；
- 已有**判据 B**（`setcc bl; mov eax, ebx; ret` / `call; setg dl; mov eax, edx; ret`）：检查出口 `[8:32)` 是否到达保留 callee-saved 入口或非主整型 `call_out`。
- 上述 4 个函数中，`and/or eax, edx` **读取了 `RAX[8:32)`**（`rawUse = [8:32) != 0`）并**覆写了 `RAX[0:32)`**（`mayEntry = 0`），且高位垃圾来自 `RAX` 自身的入口（而非 callee-saved 或 call clobber），因此同时绕过了判据 A 与判据 B。
- 在 SysV x86-64 ABI 中，对非变参函数而言 `RAX` 不是输入参数寄存器（`Abi.Inputs.count("RAX") == 0`），入口 `RAX[8:32)` 必然是未初始化垃圾。若根函数的返回寄存器满足：低 8 位出口完全本地计算、与 `RAX.entry` 位级无关，而 `[8:32)` 出口在位级上依赖 `RAX.entry[8:32)`，则该函数必然只返回 8 位（`bool`/`uint8_t`），应把 `LiveOut(RAX)` 收窄为低 8 位。

---

## 2. 修复方案

修改文件（严格限定 2 个文件）：
- [NativeRegisterDemandAnalysis.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/register/NativeRegisterDemandAnalysis.cpp)
- [native_register_demand_test.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/tests/native_register_demand_test.cpp)

### 步骤 2.1：新增位级反向可达判定辅助函数（判据 C）
在 `NativeRegisterDemandAnalysis.cpp` 的 `DemandAnalysis` 内部新增辅助函数 `exitUpperBitsReachSelfEntryWithoutLowByte(llvm::Function &function, llvm::GlobalVariable *global)`：

1. **低 8 位独立性证明（保守方向：`mayReachSelfEntry(value, mask, global)` 返回 `false` 才算通过）**：
   - 使用 `(const llvm::Value *, llvm::APInt)` 工作表（上限 256 次访问；超限保守返回 `true`）。
   - 对当前 `(val, mask)`（若 `mask.isZero()` 跳过）：
     - 若 `val` 是 `notdec.reg.entry` 且 `boundary->Global == global`：若其位段 `[BitOffset, BitOffset+BitWidth)` 与 `mask` 移位后非零（或者简单地与全宽度映射后的 `mask` 相交非零），返回 `true`；否则 `false`。
     - 若 `val` 是 `Constant`：跳过。
     - `TruncInst`：向操作数传播 `mask.zext(srcWidth)`。
     - `ZExtInst`：向操作数传播 `mask.trunc(srcWidth)`（高扩展位自动被零掩码截断）。
     - `SExtInst`：向操作数传播低 `srcWidth` 位；若 `mask` 有 `>= srcWidth` 的位非零，额外把操作数符号位（`srcWidth - 1`）置 1。
     - `And`：若一侧为 `ConstantInt C`，对另一侧传播 `mask & C`（这正是 `and i32 %2, -256` 在 `mask = 0xFF` 时立刻清零断链的关键！）；否则向两侧各传播 `mask`。
     - `Or` / `Xor`：向两侧各传播 `mask`（若 `Or` 一侧是 `ConstantInt C` 且全 1 覆盖某位亦可按 `mask & ~C` 收紧，至少向非常量侧传播 `mask`）。
     - `Shl` 常量位移 `k`：向操作数 0 传播 `mask.lshr(k)`（`k >= width` 则为 0）。
     - `LShr` 常量位移 `k`：向操作数 0 传播 `mask.shl(k)`（`k >= width` 则为 0）。
     - `AShr` 常量位移 `k`：向操作数 0 传播 `mask.shl(k)`，若 `mask` 有高位超出 `width - k` 则额外置操作数 0 符号位。
     - `PHINode`：向所有 incoming 传播 `mask`。
     - `SelectInst`：向 true/false 值传播 `mask`（条件操作数不影响数据位，但为了保守起见可向 condition 传播全 1 掩码）。
     - 其他指令（如 `Add`/`Sub`/`Mul`/`ICmp`/`Call` 等）：保守地向所有整型操作数传播各自的 `fullMask`（若其中任一操作数能走到 `Entry(global)` 就会返回 `true`，绝不误判）。
   - 对 `ExitNodes[&function]` 中每个 `boundary->Global == global` 且覆盖 `[0, 8)` 的出口节点，计算其在 `boundary->Value` 中对应低 8 位的掩码 `lowSliceMask`，要求全部返回 `false`（即低 8 位出口完全不依赖 `Entry(global)`）。

2. **高位自入口污染确认（严格方向：`strictlyReachesSelfEntry(value, mask, global)` 返回 `true` 才算命中）**：
   - 仅沿位保留/位重组指令反向传播（`Trunc`、`ZExt`、`SExt`、`And`、`Or`、`Xor`、`Shl` 常量、`LShr` 常量、`AShr` 常量、`PHI`、`Select` 的 true/false 分支），遇其他指令直接跳过（不误报），访问上限 256。
   - 对 `ExitNodes[&function]` 中每个 `boundary->Global == global` 且与 `[8, 32)` 重叠的出口节点，计算其在 `boundary->Value` 中对应 `[8, 32)` 的掩码 `upperSliceMask`，要求**至少存在一个**出口节点在 `upperSliceMask` 下严格到达 `Entry(global)` 的 `[8, 32)` 位段。

### 步骤 2.2：接入 `initializeAbiReturnLive`
- 在 [NativeRegisterDemandAnalysis.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/register/NativeRegisterDemandAnalysis.cpp#L1665-L1686) 的 `!narrowHighBits && width >= 32` 块中（已受 `!Options.Sound && Abi.Inputs.count(slot.UnitName) == 0 && !isNativeVarArgFunction(function)` 保护）：
  - 若判据 A、B 均未命中，且存在 `fact` 满足：
    - `(mayEntry & lowByte).isZero()`（低 8 位出口已定值），
    - `(rawUse & lowByte).isZero()`（入口低 8 位未被读），
    - `!(rawUse & upperTo32).isZero()`（入口 `[8:32)` 存在向上暴露读），
    - `exitUpperBitsReachSelfEntryWithoutLowByte(function, global)` 为真，
  - 则置 `narrowHighBits = true`（将 `LiveOut(global)` 窄化为低 8 位 `0xFF`）。

### 步骤 2.3：补充单测与轻量验收
- 在 `tests/native_register_demand_test.cpp` 增加 3 个单测：
  1. **正例 1（`and eax, edx` 形态，复现 `FUN_28e570`）**：`setcc al; setcc dl; and eax, edx; ret`（`exit.i8` + `exit.i24` + `exit.i32(0)`），验证 `LiveOut(RAX) == 0xFF` 且 `EntryDemanded(RAX) == 0`。
  2. **正例 2（`or eax, edx` 形态，复现 `FUN_28e590`）**：`setcc al; setcc dl; or eax, edx; ret`，验证 `LiveOut(RAX) == 0xFF` 且 `EntryDemanded(RAX) == 0`。
  3. **负例（低 8 位也依赖 `RAX.entry` 或非位运算 `add` 导致低位受入口影响）**：验证不触发窄化，保持完整 `LiveOut(RAX)`。
- 增量编译并只运行 `native_register_demand_test`（秒级）。

---

## 3. 验收标准

- `native_register_demand_test` 全部通过（含新增 3 个测试）。
- 编排者微样本验证（`/tmp/diag-rem5.ll`）：`FUN_28e570` 在纯静态下返回 `i8` 且 0 条 `%RAX.entry.gap_read`。
- 全量 `hexx64.so` 纯静态下 `FUN_28e570/590/5b0/5d0` 全部消除 `RAX` 寄存器读，无需在 `--semantic-hints` 中手动覆盖。

---

## 4. 实测与验收记录

- **实现提交**：`8d65579`（主 worktree `dsh` 实施并经 diff 审计提交 `main`）。
- **单测验收**：
  - `native_register_demand_test`（含新增 `and eax, edx`、`or eax, edx` 两个正例及低位受入口影响负例）全绿通过；其余 5 个相关单测二进制全绿通过。
- **`fortune` 双架构回归**（LLVM 22 `llvm-as` + `opt -passes=verify` 全过）：
  - `fortune x86_64`：`WALL=0.58s`，`reads=0`，`unknowns=0`；
  - `fortune i386`：`WALL=0.64s`，`reads=11`，`unknowns=0`。
- **`hexx64.so` 全量里程碑验收**（合流后 `36118d3`，6,187 函数，LLVM 22 `llvm-as` + `opt -passes=verify` 全过）：
  - 4 个地址被取用的谓词回调在**纯静态**下全部自动收窄为 `i8` 返回并清零 `%RAX.entry.gap_read`：
    - `define internal i8 @FUN_28e570(i64 %RDI.arg, i64 %RSI.arg)`（微样本核查：语义为纯 `zext i1 ((%0 != 0) && (%RSI > %0)) to i8`）
    - `define internal i8 @FUN_28e590(i64 %RDI.arg, i64 %RSI.arg)`
    - `define internal i8 @FUN_28e5b0(i64 %RDI.arg, i64 %RSI.arg)`
    - `define internal i8 @FUN_28e5d0(i64 %RDI.arg, i64 %RSI.arg)`
  - 全量 `hexx64.so` 纯静态下 **`RAX=0`**、**`sinks.abi_return=0`**，`reads=51`（较 `58` 再降 `7`），`WALL=108.10s`，`unknown=0`, `poison=0`；
  - `--semantic-hints` v3 彻底移除这 4 个手工函数签名覆盖后，`reads=5`（`4 entry / 1 range_entry`），`WALL=106.07s`，`unknown=0`, `poison=0`, `unobserved=0`。
