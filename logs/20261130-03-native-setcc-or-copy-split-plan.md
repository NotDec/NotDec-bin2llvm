# `setcc` + 32 位 `or`/`mov` 拆段补全规划（2026-11-30）

## 用户原始 prompt

> 先不急着修复具体问题，修复一下第一点里面LivenessOriginReports的问题吧。然后，针对几个具体的问题，分别在log/写出修复的规划文档，我用其他便宜的模型去修复。

## 计划总览

本规划建议在 [20261130-02-native-dead-partial-write-pruning-plan.md](file:///sn640/NotDec/external/NotDec-bin2llvm/logs/20261130-02-native-dead-partial-write-pruning-plan.md) 落地后执行，聚焦 GCC 规避 partial-register stall 生成的两类 8 位写 + 32 位运算/拷贝形态：

1. **阶段 1（`splitWideBitwiseRegisterOps` 放开 `or` / `xor`）**：在 [NativeRegisterPreSummaryPeephole.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/register/NativeRegisterPreSummaryPeephole.cpp) 中，将此前在 commit `d92e36e` 仅限于 `and` 的拆段重新扩展到 `or`（及 `xor`），并增加与 `splitNarrowWriteWideCopy` 相同的安全护栏（目标寄存器高段 `[k, W)` 无人消费才拆，或依赖 02 号规划的死 `partial_write` 清理），直接消除 `FUN_213030`（`setbe bpl; sete cl; or ebp, ecx; test bpl, bpl`）残留的 `RBP[8:32)` / `RCX[8:32)` 读。
2. **阶段 2（`splitNarrowWriteWideCopy` 改用同函数可达-使用判据）**：当前 `splitNarrowWriteWideCopy` 只粗暴检查“整个函数内有没有任何读目标寄存器高段 `[k, W)`”，导致 `FUN_8fd00`（`8fd35: mov ebx, ecx; ... 8fd46: xor ebx, ebx; 8fd56: mov eax, ebx`）因为后面被 `xor ebx, ebx` 覆盖后的读而被误挡。改为从该 `partial_write` 出发做有界前向 CFG 扫描（先遇到覆盖写 `kill` 即停止，不跨过覆盖写看到后面的读），精准放行 `FUN_8fd00` 等死高段拷贝。

---

## 1. 已有 native 状态与问题复现

### 1.1 `FUN_213030`（`setcc` + `or ebp, ecx`）
- 汇编（`213084`）：
  ```asm
  213084: setbe  bpl
  213088: cmp    edx, 0x3a
  21308b: sete   cl
  21308e: or     ebp, ecx       ; 32 位 OR，实际只用低 8 位！
  213090: cmp    edx, 0x43
  ...
  2130a2: test   bpl, bpl       ; 只读 RBP[0:8)
  ```
- 现状：`q4.ll` 中 `FUN_213030` 残留 2 条 `[8:32)` 入口读（`partial_read.i24(@RCX, 8)` 与 `partial_read.i24(@RBP, 8)`），且 `RCX` 活跃性扩散到 8 个函数。
- 历史原因：commit `d92e36e` 把 `splitWideBitwiseRegisterOps` 限制为只拆 `and`，原因是当时默认模式还允许建中段返回槽（导致拆出 `[8:32)` 后放大 `call_effect_mixed`）。现在 commit `8c77c6c` 已经禁止默认模式建中段返回槽，且配合 02 号规划（删除死 `partial_write`），拆出的死 `[8:32)` 会在摘要阶段直接消失。

### 1.2 `FUN_8fd00`（`setcc` + `mov ebx, ecx`）
- 汇编（`8fd2c`）：
  ```asm
  8fd2c: setne  cl
  8fd32: setne  al
  8fd35: mov    ebx, ecx        ; partial_read.i32(@RCX, 0) -> partial_write.i32(@RBX, ..., 0)
  8fd37: and    bl, al          ; 只读 RBX[0:8)！
  8fd39: jne    8fd46
  ...
  8fd46: xor    ebx, ebx        ; 覆盖写 RBX[0:64)！
  8fd56: mov    eax, ebx        ; 这里读的是 8fd46 的 0，不是 8fd35 的 RCX[8:32)！
  ```
- 现状：`q4.ll` 中 `FUN_8fd00` 残留 `partial_read.i24(@RCX, 8)`，`RCX` 活跃性扩散到 17 个函数。
- 原因：commit `8c77c6c` 为 `splitNarrowWriteWideCopy` 加的检查是“扫描整个函数的所有指令，只要存在任意一条读 `RBX[8:32)` 就跳过”，被 `8fd56` 误伤。

---

## 2. Ghidra 对照与策略取舍

- **Ghidra 参考**：
  - `/sn640/ghidra/Ghidra/Features/Decompiler/src/decompile/cpp/ruleaction.cc`（`RuleSubRight`、`RuleAndMask`、`RulePiece2Zext`）：Ghidra 按逐条 def-use 链（而非全函数寄存器名）判断高位是否存活。
- **复刻策略（本轮做）**：
  - 阶段 1：`splitWideBitwiseRegisterOps` 对 `and`/`or`/`xor` 统一放开；对 `or`/`xor` 额外检查“目标寄存器高段 `[k, W)` 从该写出发不可达任何读（即下面阶段 2 的同一可达-使用 helper）”，确保绝不把真有高段读者的 `or`/`xor` 拆成中段读。
  - 阶段 2：把 `splitNarrowWriteWideCopy` 的“全函数无高段读”替换为轻量前向可达-使用检查 `hasReachableHighSegmentRead(writeInst, dstGlobal, k, W)`：
    - 从 `writeInst` 下一条指令开始做前向基本块 BFS（每个块记录是否已访问）：
      - 遇到读 `dstGlobal` 且与 `[k, W)` 重叠（整宽 `load` 或重叠 `partial_read`）→ 返回 `true`；
      - 遇到覆盖 `[k, W)` 的写（整宽 `store`、x64 低 32 位写且 `k >= 32`、或覆盖 `[k, W)` 的 `partial_write`）→ 本路径停止继续扫描（killed）；
      - 遇到调用（非 helper/非 intrinsic `CallBase`）：保守地，若 `dstGlobal` 是 ABI 参数寄存器或该调用可能读 `dstGlobal` 则返回 `true`（对于 callee-saved 如 `RBX`/`RBP` 且非 ABI 输入寄存器，调用不会读它，但外部调用前 `ret` 前若 `dstGlobal` 是 `RAX` 出口寄存器则返回 `true`）；
      - 遇到 `ret`：若 `dstGlobal` 是 ABI 返回寄存器（如 `RAX`/`RDX`）→ 返回 `true`；否则本路径结束。
    - 整个 BFS 返回 `false` 才说明高段 `[k, W)` 100% 是死的，安全拆段！
- **保守暂缓（本轮不做）**：
  - `FUN_1806d0`（跨基本块的 `sete dl -> mov ebp, edx -> mov eax, ebp; ret`）与 `FUN_deca0`（root `bool` 函数 `AL` 返回 + `mov eax, 1`）涉及跨块低 8 位定值追踪与跨函数 `bool` 返回宽窄化，留待后续专门规划处理，不混入本轮。

---

## 3. 具体实现步骤

### 步骤 1：抽取 `hasReachableHighSegmentRead` 辅助函数

在 [NativeRegisterPreSummaryPeephole.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/register/NativeRegisterPreSummaryPeephole.cpp) 中实现：
```cpp
bool hasReachableHighSegmentRead(const llvm::Instruction &writeInst,
                                 const llvm::GlobalVariable *dstGlobal,
                                 uint64_t highOff, uint64_t highWidth);
```
核心规则：
1. 若 `dstGlobal == nullptr` 或 `highWidth == 0`，保守返回 `true`。
2. 维护 `visitedBlocks` 与 `worklist`（队列元素为 `(BasicBlock *, Instruction *startAfter)`，首块从 `writeInst.getNextNode()` 开始，后继块从 `succ->begin()` 开始）。
3. 块内顺序扫描每条指令 `inst`：
   - 读检查：整宽 `load @dstGlobal` 或 `partial_read(@dstGlobal, off, w)` 与 `[highOff, highOff + highWidth)` 重叠 → `return true;`
   - 写 kill 检查：整宽 `store @dstGlobal`，或 `partial_write(@dstGlobal, _, off, w)` 完全覆盖 `[highOff, highOff + highWidth)`（含 x64 低 32 位写覆盖 `[0, 64)` 的情形：`off == 0 && w == 32 && fullWidth == 64`）→ 本路径 `killed = true; break;`
   - 调用检查：非 helper/非 intrinsic `CallBase`：
     - 若 `dstGlobal` 是 ABI 整数输入寄存器（`RDI`/`RSI`/`RDX`/`RCX`/`R8`/`R9`）或 `RAX` → 保守 `return true;`；
     - 若 `dstGlobal` 是 callee-saved 寄存器（`RBX`/`RBP`/`R12`..`R15`）→ 跳过（被调方不会读调用者的 callee-saved 作为普通数据输入，且返回后值保留，继续往下扫）。
   - 若到达块尾且未 `killed`：
     - 若 terminator 是 `ReturnInst`：若 `dstGlobal` 是 `RAX`/`RDX` 或 callee-saved（callee-saved 在 `ret` 前须恢复，通常有 `pop` 覆盖；若没被覆盖就 `ret` 保守返回 `true`）→ `return true;`；
     - 否则将所有未访问后继块入队。
4. 队列排空未返回 `true` → `return false;`。

### 步骤 2：在 `splitNarrowWriteWideCopy` 中替换原有全函数扫描

将 [NativeRegisterPreSummaryPeephole.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/register/NativeRegisterPreSummaryPeephole.cpp) 中 `splitNarrowWriteWideCopy` 的高段读者检查替换为 `hasReachableHighSegmentRead(*writeCall, dstGlobal, prefixWidth, readWidth - prefixWidth)`。

### 步骤 3：在 `splitWideBitwiseRegisterOps` 中放开 `or` / `xor`

在 `splitWideBitwiseRegisterOps` 中允许 `Instruction::And`、`Instruction::Or`、`Instruction::Xor`：
- 对 `Or` / `Xor`，额外要求 `!hasReachableHighSegmentRead(*writeCall, dstGlobal, splitWidth, totalWidth - splitWidth)`（保证只有高段真正是死的情况下才拆 `or`/`xor`，彻底杜绝 `d92e36e` 曾遇到的回归）。

### 步骤 4：补充单元测试

在 `tests/native_register_peephole_test.cpp` 新增两个单测：
1. `testSplitNarrowWriteWideCopyAllowsKilledLaterRead`：构造 `FUN_8fd00` 形态（`setne cl; mov ebx, ecx; and bl, al; br ...; xor ebx, ebx; mov eax, ebx`），断言 `mov ebx, ecx` 被拆成 `[0:8)` 和 `[8:32)`。
2. `testSplitWideBitwiseOrSplitsWhenHighSegmentDead`：构造 `FUN_213030` 形态（`setbe bpl; sete cl; or ebp, ecx; test bpl, bpl`），断言 `or ebp, ecx` 被拆段；并构造对照用例（高段在后续被读）断言不拆。

---

## 4. 判断标准与验证命令

```bash
ninja -C build native_register_peephole_test native_register_core_test notdec-native-llvm
ctest --test-dir build --output-on-failure -R native_register

build/bin/notdec-native-llvm /tmp/sfr-final.bc \
  --start-stage register-elimination --register-ssa-summary \
  --metrics-json /tmp/fix3.metrics.json \
  -o /tmp/fix3.ll 2>/tmp/fix3.err

/sn640/NotDec/llvm-22.1.0.obj/bin/llvm-as /tmp/fix3.ll -o /tmp/fix3.bc
/sn640/NotDec/llvm-22.1.0.obj/bin/opt -passes=verify /tmp/fix3.bc -o /dev/null
```

### 验收指标
- `FUN_8fd00` 与 `FUN_213030` 中不再残留 `RCX[8:32)` / `RBP[8:32)` 寄存器读，两者从 `RCX` 的 `LivenessOrigins` 源头消失；
- `notdec.unknown` 不上升（`call_effect_mixed` 保持 0），`verify.ok == true`；
- `fortune` 回归通过。

## 5. 风险与不做什么

- **风险**：如果某个间接调用或未知内部调用恰好使用了 `RBX`/`RBP` 作为非常规参数，跳过 callee-saved 的调用检查可能误判高段已死。不过在 `FUN_8fd00` / `FUN_213030` 中，`mov ebx, ecx` / `or ebp, ecx` 到 `xor ebx, ebx` / `pop rbp` 之间根本没有函数调用；若想更保守，也可以在遇到任意 `CallBase` 时直接 `return true`（先按最保守实现测试 `FUN_8fd00` 与 `FUN_213030` 是否已经 100% 命中！）。
- **不做什么**：不做跨块 `setcc` 追踪；不改 `NativeRegisterSummary` 或 `InterfacePruning`。
