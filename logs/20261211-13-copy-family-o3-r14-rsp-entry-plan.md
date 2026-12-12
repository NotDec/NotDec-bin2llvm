# 20261211-13 `O3/cp`、`O3/install`、`O3/mv`（`copy.c` 家族）`R14.entry.gap_read` 与 `RSP.entry` 残留

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave7-gcc13-all107-6fee5c4`（commit `6fee5c4`）
- **问题类别**：`copy.c` 家族在 `-O3` 下高度同构的双残留（每 case 各 1 条 `%R14.entry.gap_read` + 1 条 `%RSP.entry`）
- **受影响范围**：3 个 binary × `-O3`（`O3/cp`、`O3/install`、`O3/mv`），共 6 条残留寄存器读（均为 `entry=2`）
- **Agent 工作流现状**：3 个 case 均已运行 Agent 语义覆盖工作流，均为零收益：
  - `gcc13/O3/cp`：`2 -> 2`（`improved=False`, `verify_ok=True`, `wall_sec=541.764`），见 `cases/gcc13/O3/cp/agent/status.json`
  - `gcc13/O3/install`：`2 -> 2`（`improved=False`, `verify_ok=True`, `wall_sec=569.648`），见 `cases/gcc13/O3/install/agent/status.json`
  - `gcc13/O3/mv`：`2 -> 2`（`improved=False`, `verify_ok=True`, `wall_sec=380.838`），见 `cases/gcc13/O3/mv/agent/status.json`
- **建议分支名**：`fix/copy-family-o3-r14-rsp-entry`

## 1. 问题现象与关键指标

- 代表性 `audit.txt` 摘要（`gcc13/O3/cp` 基线与 Agent 后一致）：
  - `reads=2 entry=2 range_entry=0 post_call=0 placeholders=0 unobserved=0 (dead=0 cycle=0)`
  - `sinks: control=1 external=1 store=2`
  - `units: R14=1 RSP=1`
  - `agent/audit.txt` 提示：`variadic_callsite caller=FUN_ed10 block=bb_f1b7 callee=error occurrence=0 reads=1`
- 受影响 case 与残留读位置：
  - `gcc13/O3/cp`：
    - `FUN_18300`: `%R14.entry.gap_read = load i64, ptr @R14`
    - `FUN_ed10`: `%RSP.entry = load i64, ptr @RSP`
  - `gcc13/O3/install`：
    - `FUN_18ca0`: `%R14.entry.gap_read = load i64, ptr @R14`
    - `FUN_d3f0`: `%RSP.entry = load i64, ptr @RSP`
  - `gcc13/O3/mv`：
    - `FUN_17090`: `%R14.entry.gap_read = load i64, ptr @R14`
    - `FUN_cc10`: `%RSP.entry = load i64, ptr @RSP`

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
OUT=/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave7-gcc13-all107-6fee5c4/cases/gcc13/O3/cp/out.ll

# 1. 查看终结 sink / unit 审计
"$TOOL" "$OUT" --register-read-audit

# 2. 追踪代表性寄存器读
"$TOOL" "$OUT" --register-read-audit --register-read-trace 'FUN_18300:%R14.entry.gap_read'
"$TOOL" "$OUT" --register-read-audit --register-read-trace 'FUN_ed10:%RSP.entry'

# 3. 复现单 case 增量 lifting（从缓存快照快速重跑）
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts O3 --cases cp install mv \
  --run-id repro-copy-family-o3-r14-rsp-entry --jobs 1 --start-stage stack-frame-rewrite
```

## 3. Reviewer 阶段 A：归属判定、Agent 复盘与根因定位

### 3.1 归属判定与架构评估

- **归属结论**：`O3/cp`、`O3/install`、`O3/mv` 的 6 条残留读（每 case 1 条 `%R14.entry.gap_read` + 1 条 `%RSP.entry`）**全部属于静态分析算法问题**，不属于语义 override / Agent 工作流问题。
- **Agent 工作流零收益（2 -> 2）复盘**：
  1. 3 个 case 的残留读均不是变参/外部签名信息缺失导致：`R14.entry.gap_read` 来自 `NativeRegisterDemandAnalysis` 的流不敏感帧槽逃逸误判；`RSP.entry` 来自 `NativeStackFrameRewrite` 未识别 GCC `-fstack-clash-protection` 动态/局部 `alloca` 模板。
  2. `--register-read-audit` 的 `semantic override hints` 将动态 `alloca` 缓冲区地址流向 `__mempcpy_chk` 以及 `mkdirat` 前的栈写误报为 `variadic_callsite`，导致 Agent 生成的 `semantic-hints.json`（针对 `error` / `FUN_8540`）无法触及真实根因。
- **架构判定**：两项修复均落在现有 pass 内部（`NativeRegisterDemandAnalysis` 与 `NativeStackFrameRewrite`），**不涉及 `Arch2.md` 分析阶段增减**，属于纯 Bug 修复 / 现有 pass 内部增强，审后按阶段 D 情况 1 线性快进合流。

### 3.2 根因 1：`%R14.entry.gap_read`（`cp:FUN_18300` / `install:FUN_18ca0` / `mv:FUN_17090`）

- **真实二进制语义（`objdump` 核实，gnulib `xvasprintf`）**：
  - 函数入口（`0x18300`）建立帧指针 `push %rbp; mov %rsp, %rbp; sub $0x10, %rsp`。
  - **快路径**（`0x18347`）：`lea -0x10(%rbp), %rsi`（即 `RSP_entry - 24` = `notdec_stack.native + 96` = `%notdec_stack.native.ptr11`）传给 `FUN_141f0`（逃逸），随后直接 `leave; ret` 退出。`ptrtoint ptr %notdec_stack.native.ptr11 to i64` 被提升到了 `entry` 块，但其唯一真实使用点在快路径 `bb_18347`。
  - **慢路径**（`0x18387`）：`leave; jmp 0x18030` 尾跳进共享慢路径序言（GTIRB 合并入 `FUN_18300`），`0x18030..0x1803c` 依次 `push %rbp / %r15 / %r14 / %r13 / %r12 / %rbx`，其中 `push %r14` 恰好写入 `RSP_entry - 24`（`notdec_stack.native + 96` = `%notdec_stack.native.ptr11`），并在返回前（`0x18208..0x18212`）全部 `pop` 恢复。
- **源码根因**：
  - `lib/passes/register/NativeRegisterDemandAnalysis.cpp:699-718`（`frameSlotHasPtrToIntEscape`）与 `:876`、`:1044`（`isProvenCalleeSavedFrameStore`）采用**全函数流不敏感扫描**：只要函数任意位置存在指向 `[offset, offset+size)` 的 `PtrToIntInst`，即判定该槽逃逸。
  - `R15`/`R13`/`R12`/`RBX` 的保存槽（offset 104/88/80/72）无 `ptrtoint`，均被 `isProvenCalleeSavedFrameStore` 正确跳过；唯独 `R14`（offset 96）与完全互斥的快路径逃逸局部变量复用同一偏移，被 `frameSlotHasPtrToIntEscape` 误拒，导致 `R14` 的 `EntryObserved` 变为全 1，而 `R14` 是 preserved callee-saved（不在 `shape.Params` 中），最终在 `NativeRegisterInterfaceRewrite::buildEntryValue`（`:2056`）落成 `%R14.entry.gap_read`。

### 3.3 根因 2：`%RSP.entry`（`cp:FUN_ed10` / `install:FUN_d3f0` / `mv:FUN_cc10`）

- **真实二进制语义（`objdump` 核实，coreutils `copy.c` `copy_internal`）**：
  - 函数建立标准帧指针（`push %rbp; mov %rsp, %rbp; ...; sub $0x418, %rsp`），所有固定局部变量通过 `%rbp` 访问，尾声通过 `lea -0x28(%rbp), %rsp; pop ...; pop %rbp; ret` 恢复 `%rsp`。
  - 函数体包含两处 GCC `-fstack-clash-protection` 编译 `alloca(...)` 生成的栈分配（3 个 binary 完全同构）：
    1. **常量局部 `alloca(32)`**（`cp:bb_10028` / `install:bb_e600` / `mv:bb_db68`）：`sub $0x20, %rsp` + `orq $0, 0x18(%rsp)` 栈探测（InstCombine 折叠为只算 flags 的死 `load`）+ `lea 0xf(%rsp), %rax; and $-16, %rax` 对齐缓冲区地址，无配对 `add $0x20, %rsp`。
    2. **动态 `alloca(n)`（4KB stack-probe 循环）**（`cp:bb_11629/bb_11662/bb_11677/bb_11685/bb_1168b`、`install:bb_11c27/bb_11c3c/...`、`mv:bb_10d17/bb_10d2c/...`）：
       - Header：`%pages = %raw & -4096`，`%rounded = %raw & -16`，`%target = %rsp0 - %pages` 存目标寄存器，`%rounded` 存余数寄存器，`br (%rsp0 == %target), %tail, %loop`；
       - Loop：`@RSP -= 4096` + `0xff8(%rsp)` probe 读 + `br (@RSP == @target), %tail, %loop`；
       - Tail：`%rem = @rem_reg & 4095`，`@RSP -= %rem`，`br (%rem == 0), %done, %tail_probe`；
       - TailProbe（可选）：`-8(%rsp, %rem)` probe 读 + `br %done`；
       - Done：`%buf = ((load @RSP) + 15) & -16`（随后传给 `__mempcpy_chk` 等，之后不再通过 `@RSP` 访问该动态区）。
  - 除这两处 `alloca` 外，全函数其余所有 `@RSP` 修改均为序言/尾声以及各调用点平衡的传出栈实参 `push`/`add`。
- **源码根因**：
  - `lib/passes/stack/NativeStackFrame.cpp` 当前仅支持固定偏移 `notdec_stack.native` 与单次对齐 `notdec_stack.aligned`，未识别 GCC `-fstack-clash-protection` 局部/动态 `alloca`。因此 `@RSP` 变为动态值并在几十个后继块上生成 `RSP.range_summary_ssa` PHI，导致 `NativeStackAddressAnalysis` 无法将后续调用点的传出栈实参归入静态帧，`%RSP.entry` 与死传出栈实参 `store` 一并残留。

## 4. 修复规划与工单拆分

### 允许修改的文件白名单

1. `lib/passes/register/NativeRegisterDemandAnalysis.cpp`（参考行号 695-720、870-885、1035-1065）
2. `tests/native_register_demand_test.cpp`
3. `lib/passes/stack/NativeStackFrame.cpp`（参考行号 935-960 及相关 helper 区域）
4. `tests/native_register_stack_test.cpp`

### Soundness 护栏

1. **流敏感 `frameSlotHasPtrToIntEscape`（工单 T1）**：
   - 增加可选锚点 `const llvm::Instruction *anchor = nullptr`。
   - 当 `anchor != nullptr` 时，对每个地址落在 `[offset, offset+size)` 的 `PtrToIntInst`，沿 `users()` 穿透纯无副作用地址计算（`CastInst`、`GetElementPtrInst`、常量操作数 `add`/`sub`/`or`/`and`）收集实际使用点（遇到非 `Instruction` User、超深度、或任何其他指令包括 `PHINode`/`SelectInst`/`CallBase`/`StoreInst`/`LoadInst` 即停在该指令；`PHINode` 保守视为在其所在块或 incoming block 使用）。
   - **共现判定（100% sound）**：仅当存在某个实际使用点 `U` 与 `anchor` 可能在同一次函数调用中共现（同块，或 CFG 上 `canReach(anchorBB, useBB)` 或 `canReach(useBB, anchorBB)`）时，才判定为可能逃逸；若所有实际使用点与 `anchor` 均**互不可达**（严格互斥分支），则该 `ptrtoint` 在经过 `anchor` 的路径上绝未逃逸。
   - 若 `ptrtoint` 存在未解析/非指令使用，保守返回 `true`。
2. **GCC `-fstack-clash-protection` 动态/局部 `alloca` 识别改写（工单 T2，遵循 `docs/MatchingCompiler.md`）**：
   - **函数级前置护栏**：仅对 `@RSP`（64 位）且存在标准帧指针建立（入口将 `@RSP` 写入 `@RBP`）且存在从 `@RBP + const` 恢复 `@RSP` 的尾声的函数启用；否则整体跳过。
   - **要么完整命中、要么整体放弃**：
     - 模式 1（常量局部 `alloca`）：严格验证单块内 `store (add (load @RSP), -C), @RSP`（`C` 为 16 的倍数且 `16 <= C <= 4096`）、块内无配对正向 `+K`、仅存在 flags 计算 + 可选 probe 读 `(%rsp + C - 8)` + 对齐指针 `and(add(%rsp, A-1), -A)`（`A` 为 2 的幂且 `A <= C`），无其他对新 `@RSP` 的数据/内存使用。命中后生成 `%dyn = alloca [C x i8], align A`（命名 `notdec_stack.dyn_alloca`，不与 `notdec_stack.native` 冲突），将对齐指针替换为 `ptrtoint ptr %dyn to i64`，删除 `store @RSP` 与只写 flags 的死 probe `load`。
     - 模式 2（4KB probe 循环动态 `alloca`）：严格验证 `HeaderBB -> LoopBB -> TailBB -> [TailProbeBB] -> DoneBB` 的 CFG 拓扑、`-4096` 步长、同一 `%raw` 的 `%pages = %raw & -4096` 与 `%rounded = %raw & -16`、`LoopBB`/`TailProbeBB` 无除 flags/probe/`@RSP` 外的副作用、`TailBB` 仅做 `%rem = @RemReg & 4095` 并 `@RSP -= %rem`、`DoneBB` 中首次使用 `@RSP` 为 `and(add(load @RSP, A-1), -A)`。命中后在 `HeaderBB` 末尾插入 `%dyn = alloca i8, i64 %rounded, align A`（命名 `notdec_stack.dyn_alloca`），同步写入 `store i64 (and %rounded, 4095), ptr @RemReg` 以保留 `@RemReg` 精确语义，将 `HeaderBB` 改为无条件跳转 `DoneBB`，在 `DoneBB` 中将对齐指针替换为 `ptrtoint ptr %dyn to i64`，并清理变为不可达的 `LoopBB`/`TailBB`/`TailProbeBB`。

### 单元测试规格

- **T1（`tests/native_register_demand_test.cpp`）**：
  - 正例：互斥分支中，分支 A 对 `notdec_stack.native + off` 做 `ptrtoint` 并传给外部调用（`ptrtoint` 提升在 `entry` 块），互斥分支 B 保存并恢复 preserved callee-saved `R14` 到同一偏移 `off` -> 验证 `R14` 不被拉入 `EntryObserved`/`EntryDemanded`，不生成 `R14.entry.gap_read`。
  - 负例 1：`ptrtoint` 的逃逸调用位于保存 `store` 之后（从 `store` 可达逃逸调用）-> 保守拒绝跳过，`R14` 保持被观察。
  - 负例 2：`ptrtoint` 的逃逸调用位于保存 `store` 之前（从逃逸调用可达 `store`）-> 保守拒绝跳过，`R14` 保持被观察。
- **T2（`tests/native_register_stack_test.cpp`）**：
  - 正例 1：带 `RBP` 帧指针与尾声恢复的函数中，常量局部 `alloca(32)` + `orq $0, 24(%rsp)` probe + `(%rsp + 15) & -16` -> 改写为 `notdec_stack.dyn_alloca` 且移除该 `store @RSP` 与 probe 读。
  - 正例 2：带 `RBP` 帧指针与尾声恢复的函数中，GCC 4KB stack-clash-protection 动态 `alloca`（`HeaderBB/LoopBB/TailBB/TailProbeBB/DoneBB`）-> 改写为 `alloca i8, i64 %rounded, align 16`、`HeaderBB` 直跳 `DoneBB`、死块删除且 `@RSP` 不再被动态修改。
  - 负例：无 `RBP` 帧指针恢复的函数，或 `LoopBB` 含额外副作用调用 -> 整体保守跳过，不改写。

### 工单拆分

- **工单 T1**：在 `$WT` 中实施根因 1 修复与 `native_register_demand_test` 单测（仅编跑 `native_register_demand_test`）。
- **工单 T2**：在 `$WT` 中实施根因 2 修复与 `native_register_stack_test` 单测（仅编跑 `native_register_stack_test`）。
- **Reviewer 统一验收**：审核两份 `git diff`、独立复跑两项单测、增量构建 `notdec-native-llvm`、复跑 `O3/cp`、`O3/install`、`O3/mv` 的 `stack-frame-rewrite` 起跑验证（`--register-read-audit`、LLVM 22 `llvm-as` + `opt -passes=verify`、真实 IR 语义抽检）。

## 5. 实施记录与最终验收结果

### 5.1 改动摘要

- `lib/passes/register/NativeRegisterDemandAnalysis.cpp`（+115 / -5）：
  - `frameSlotHasPtrToIntEscape` 新增可选锚点 `const llvm::Instruction *anchor = nullptr`，在 `provenPreservedCalleeSavedGlobal`（`load`）与 `isProvenCalleeSavedFrameStore`（`&store`）两处传入锚点。
  - 对偏移重叠的 `PtrToIntInst` 沿纯无副作用地址计算（`CastInst`/`GEP`/常量 `Add`/`Sub`/`Or`/`And`）收集实际使用点，仅当存在与 `anchor` 可能同路径共现（同块或 CFG 正/反向可达）的使用点时才判定逃逸；严格互斥分支上的 `ptrtoint` 不再误拒 preserved callee-saved 保存槽。
- `lib/passes/stack/NativeStackFrame.cpp`（+1343）：
  - 在 `rewriteFunctionStackAccesses` 中构造 `NativeStackAddressAnalysis` 之前新增 `rewriteDynamicStackAllocas`，在严格的函数级护栏（x86_64 `@RSP` + `entry` `@RBP` 帧指针建立 + 尾声 `@RBP` 恢复 `@RSP`，含 phase 0 折叠后的 `add(setterValue, const)` 形态）下识别并改写：
    1. **模式 1**（常量局部 `alloca` + 共享 `AddrAdd` 多条 probe 读 + 对齐指针）→ `alloca [C x i8], align A`（`notdec_stack.dyn_alloca`），删除单向 `store @RSP` 与死 probe 读；
    2. **模式 2**（GCC `-fstack-clash-protection` 4KB stack-probe 循环动态 `alloca`，支持 header 双 `load @RSP`、tail `notdec.partial_write` 余数寄存器写、窄化 `icmp eq i16 %rem16, 0`）→ `alloca i8, i64 %rounded, align A`（`notdec_stack.dyn_alloca`），`HeaderBB` 直跳 `DoneBB`，删除死块并保留 `@RemReg` 精确低 12 位语义；
  - 所有 `dynStack*` helper 统一使用 `llvm::dyn_cast_or_null` 与空指针守卫。
- `tests/native_register_demand_test.cpp`（+148）：新增 3 个正/负例单元测试（互斥分支不逃逸、正向可达逃逸拒绝、反向可达逃逸拒绝）。
- `tests/native_register_stack_test.cpp`（+742 / -6）：新增 6 个正/负例单元测试（常量局部 alloca、共享 AddrAdd 多 probe、4KB probe 循环、真实 O3 折叠/双 load/窄 cmp 形态、TailBB `partial_write` 余数、以及无 RBP 恢复 / 含外部调用的负例跳过）。

### 5.2 单元测试与真实 Case 验收

- **单元测试**：
  - `native_register_demand_test`：退出码 0（60/60 通过）
  - `native_register_stack_test`：退出码 0（全部通过）
- **核心基准复现（`--start-stage stack-frame-rewrite`，LLVM 22 `llvm-as` + `opt -passes=verify`）**：

| Case | 修复前 reads (`units`) | 修复后 reads (`units`) | `notdec.unknown` | LLVM 22 verify |
|---|---:|---:|---:|---|
| `gcc13/O3/cp` | 2 (`R14=1 RSP=1`) | **0** | 0 | OK |
| `gcc13/O3/install` | 2 (`R14=1 RSP=1`) | **0** | 0 | OK |
| `gcc13/O3/mv` | 2 (`R14=1 RSP=1`) | **0** | 0 | OK |

- **真实 IR 语义抽检（`gcc13/O3/cp`）**：
  - `FUN_18300`：快路径 `bb_18347` 完整保留 `call i64 @FUN_141f0(i64 %notdec_stack.native.int22, i64 %RDI.arg, i64 %RSI.arg)`；慢路径 `bb_18387` 中 `R14` 保存槽不再生成 `%R14.entry.gap_read`。
  - `FUN_ed10`：`bb_10028` 还原为 `%notdec_stack.dyn_alloca1 = alloca [32 x i8], align 16`；`bb_11629` 还原为 `strlen -> %notdec_stack.dyn_alloca = alloca i8, i64 %671, align 16 -> __mempcpy_chk -> memcpy`，原 4KB stack-probe 循环块（`bb_11662`/`bb_11677`/`bb_11685`）与全部动态 `RSP.range_summary_ssa` PHI 及传出栈实参死 store 彻底消除，与 C 源码 `alloca` 语义一致。


