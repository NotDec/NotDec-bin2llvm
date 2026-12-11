# 20261211-05 coreutils callee-saved 寄存器 `entry.gap_read` 残留

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave5-gcc13-all107-4ddd750`（commit `4ddd750`）
- **问题类别**：函数入口处 callee-saved 寄存器（`RBX`/`R12`/`R13`/`R14`/`R15`）残留 `*.entry.gap_read`（共 30 条，主要流向 `store` sink，少数流向 `control`/`external`/`intrinsic`），属于寄存器需求分析 / 入口闭合 / 栈帧还原的真实 bug。
- **受影响范围**：13 个 case、共 30 条残留读（`entry.gap_read[full]` 28 条、`entry.gap_read[0]` 1 条、`entry.gap_read[32]` 1 条）。
- **建议分支名**：`fix/coreutils-callee-saved-entry-gap`

## 1. 问题现象与关键指标

- 代表性 `audit.txt` 摘要：
  - `gcc13/Os/cksum`（与 `Os/sum` 同构）：`reads=8 entry=8 range_entry=0 | sinks: store=8 | units: R12=2 R13=2 R14=2 RBX=2`
    - 典型读：`FUN_c576:%RBX.entry.gap_read` / `%R12.entry.gap_read` / `%R13.entry.gap_read` / `%R14.entry.gap_read` 均流向 `FUN_c576` `store`。
  - `gcc13/O3/cp`（与 `O3/install`、`O3/mv` 同构）：`reads=3 entry=3 | sinks: store=3 control=1 external=1 | units: R14=1 R15=1 RSP=1`
    - 典型读：`FUN_18300:%R14.entry.gap_read`、`%R15.entry.gap_read`。
  - `gcc13/Os/truncate`：`reads=1 entry=1 | sinks: control=1 external=1 intrinsic=1 | units: R12=1`
    - 典型读：`main:%R12.entry.gap_read` 流向 `ftruncate`、`llvm.sadd.with.overflow.i64` 与 `control`。
  - `gcc13/O2/pr`：`reads=1 entry=0 range_entry=1 | sinks: control=1 | units: R13=1`
    - 典型读：`FUN_8930:%R13.entry.gap_read`（`R13[0:32]`）流向 `control`。
- 受影响 case 列表（13 个）：
  - `gcc13/Os/cksum` (8: RBX/R12/R13/R14), `gcc13/Os/sum` (8: RBX/R12/R13/R14)
  - `gcc13/O3/cp` (2: R14/R15), `gcc13/O3/install` (2: R14/R15), `gcc13/O3/mv` (2: R14/R15)
  - `gcc13/O2/dir` (1: R14), `gcc13/O2/ls` (1: R14), `gcc13/O2/vdir` (1: R14), `gcc13/O2/mkdir` (1: R12)
  - `gcc13/O3/truncate` (1: RBX), `gcc13/Os/truncate` (1: R12), `gcc13/O2/pr` (1: R13), `gcc13/Os/cp` (1: RDX)

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
OUT=/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave5-gcc13-all107-4ddd750/cases/gcc13/Os/cksum/out.ll

# 1. 查看终结 sink / unit 审计
"$TOOL" "$OUT" --register-read-audit

# 2. 追踪代表性 entry.gap_read
"$TOOL" "$OUT" --register-read-audit --register-read-trace 'FUN_c576:%RBX.entry.gap_read'
"$TOOL" /sn640/NotDec-bin2llvm-Bench/runs/20261211-wave5-gcc13-all107-4ddd750/cases/gcc13/Os/truncate/out.ll \
  --register-read-audit --register-read-trace 'main:%R12.entry.gap_read'

# 3. 复现单 case 增量 lifting（从缓存快照快速重跑）
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts Os --cases cksum \
  --run-id repro-callee-saved-gap-cksum --jobs 1 --start-stage local-register-ssa
```


---

## 3. Reviewer 根因分析与分类（2026-12-11）

对本日志登记的 13 个 case（30 条残留读）逐一使用 `--register-read-audit`、`--register-read-trace`、`NOTDEC_DEMAND_DUMP` 以及 `001-stack-frame-rewrite-after.bc` 快照抽检，确认 30 条读实际分为三类：

### 3.1 A 类（真 Bug，23/30 条，6 个 case）— `leave` 跨帧指针恢复后 `NativeStackAddressAnalysis` 丢失 `@RSP` 坐标

受影响 case：
- `gcc13/Os/cksum`（8 条：`FUN_c576`、`FUN_c69b` 的 `RBX`/`R12`/`R13`/`R14`）
- `gcc13/Os/sum`（8 条：同构）
- `gcc13/O3/cp`（2 条：`FUN_18300` 的 `R14`/`R15`；连带把 `RBX`/`R12`/`R13` 误推成 3 个假形参）
- `gcc13/O3/install`（2 条：同构）
- `gcc13/O3/mv`（2 条：同构）
- `gcc13/O2/mkdir`（1 条：`FUN_e4b0` 的 `R12`）

**精确根因（两环串联）**：

1. **第一环（`NativeStackAddressAnalysis` 不追踪帧指针 `@RBP`/`@EBP`）**：
   - 文件：`include/notdec-bin2llvm/passes/stack/NativeStackAddress.h:62-115`、`lib/passes/stack/NativeStackAddress.cpp:234-474`。
   - 上述函数均包含合并进函数体 CFG 的尾调用第二序言：入口块执行 `push rbp; mov rbp, rsp`（`store %notdec_stack.native.int, ptr @RBP` 或 `store %RSP2, ptr @RBP`），尾调用前执行 `leave`（`%rbp = load @RBP; store %rbp, @RSP; pop rbp; rsp = %rbp + 8`），随后展开第二序言 `push rbp; mov rbp, rsp; push r14/r13/r12/rbx; sub rsp, N`，并在尾声 `add rsp, N; pop rbx/...; pop rbp; ret`。
   - `NativeStackAddressAnalysis` 目前仅追踪 `@RSP`（`StackPointerState::Address`），完全不追踪 `@RBP`/`@EBP`。当 `leave` 执行 `store %RBP_val, ptr @RSP` 时，`addressForInteger(%RBP_val)` 返回 `std::nullopt`，导致 `@RSP` 从此处起永久失焦。
   - 结果：第二序言里所有 callee-saved `push`/`pop` 的 `fixedStackSlot(...)` 均返回 `std::nullopt`，`NativeRegisterSummary`（`lib/passes/register/RegisterSummaryFlow.cpp:425-458`）退回 `markInstructionEntryValueReads`，把这些保存/恢复寄存器错标为 `MayUseEntry = 0xFFFFFFFFFFFFFFFF` 与 `MayBeDefined = 0xFFFFFFFFFFFFFFFF`。
   - 进一步，在 `NativeRegisterDemandAnalysis::isProvenCalleeSavedFrameStore`（`lib/passes/register/NativeRegisterDemandAnalysis.cpp:923-925`）因 `MayBeDefinedMask != 0` 拒绝跳过保存 store，同时 `unaffectedParamReachesUnclosableExternal` 拦截了提升，最终 `EntryObserved != 0, EntryDemanded = 0`，`buildEntryValue` 落成 `%Rxx.entry.gap_read`（`O3/cp FUN_18300` 更把 `RBX`/`R12`/`R13` 放大成 3 个假形参）。

2. **第二环（`isProvenCalleeSavedFrameStore` 仅覆盖 `NativeFrame`，未覆盖 `EntryStackPointer` 负偏移保存槽）**：
   - 文件：`lib/passes/register/NativeRegisterDemandAnalysis.cpp:937-970`。
   - 在 `O2/mkdir FUN_e4b0` 中，入口块 `@RBP` 保存的是 `EntryStackPointer(-8)`（未被 `stack-frame-rewrite` 改写成 `alloca`），`leave` 后 `push r12` 写入 `EntryStackPointer(-16)`（`inttoptr (add %RSP.entry, -16)`）。
   - `isProvenCalleeSavedFrameStore` 目前通过 `frameAddress()` 仅接受 `NativeStackAddressKind::NativeFrame`，对 `EntryStackPointer` 直接返回 `false`。即使第一环修复使 `R12` 证明 `MayBeDefined = 0, MayUseEntry = 0`，`FUN_e4b0` 的 `store i64 %R12.entry, ptr (%RSP.entry - 16)` 仍会作为普通内存 store 被注入观察点并落成 `R12.entry.gap_read`。

### 3.2 B 类（非 Bug / 合规 Sound 保留，6/30 条，6 个 case）

- `gcc13/Os/truncate` (`main:%R12.entry.gap_read`)、`gcc13/O3/truncate` (`main:%RBX.entry.gap_read`)、`gcc13/O2/pr` (`FUN_8930:%R13.entry.gap_read`)、`gcc13/O2/dir`/`ls`/`vdir` (`FUN_14200:%R14.entry.gap_read`)。
- `NOTDEC_DEMAND_DUMP` 证实这 6 例的 `MayBeDefined` 均已为 `0x0`（callee-saved 已证保留），但 C 源码中存在由布尔标志保护的未初始化局部变量（如 `truncate.c` 中由 `got_size` 保护的 `off_t size`）被 GCC 分配到 callee-saved 寄存器，导致 CFG 上存在语法可达但语义不可行的入口值路径流入循环/汇合 PHI。
- 按 `Arch2.md` §8（值来源优先级：接口值 > 寄存器读 > `notdec.unknown`；禁用 `poison`/`undef`），在无法静态证明路径不可行且 `unaffectedParamReachesUnclosableExternal` 正确阻止向外部/根函数放大假形参的前提下，保留单点局部 `entry.gap_read` 是唯一 sound 表达，**不得**通过伪造 0/undef 或不 sound 启发式强行消除。

### 3.3 C 类（分诊计数夹带，1/30 条）

- `gcc13/Os/cp` 唯一残留读为 `%RDX.clobber_read`（caller-saved `RDX`，非 callee-saved `entry.gap_read`），不在本问题范围内。

### 3.4 架构变更评估

- 本修复仅补全现有 `NativeStackAddressAnalysis` 对帧指针（`RBP`/`EBP`）的坐标传播与 `NativeRegisterDemandAnalysis::isProvenCalleeSavedFrameStore` 对负偏移 `EntryStackPointer` 保存槽的支持，**不涉及 `Arch2.md` 分析阶段增减**，属于纯 Bug 修复（阶段 D 情况 1）。

---

## 4. 修复规划与工单规格

### 允许修改的文件白名单

1. `include/notdec-bin2llvm/passes/stack/NativeStackAddress.h`（L62-L116）
2. `lib/passes/stack/NativeStackAddress.cpp`（L196-L474）
3. `lib/passes/register/NativeRegisterDemandAnalysis.cpp`（L768-L975）
4. `tests/native_register_stack_test.cpp`（尾部追加 `NativeStackAddressAnalysis` 帧指针 `leave` 正/负例单测）
5. `tests/native_register_demand_test.cpp`（尾部追加 `EntryStackPointer` 负偏移 callee-saved 保存槽正/负例单测）

### 精确修改规格与 Soundness 护栏

1. **`NativeStackAddressAnalysis` 追踪帧指针（`RBP`/`EBP`）**：
   - 构造时按 `StackPointerName` 映射帧指针名（`"RSP"` -> `"RBP"`，`"ESP"` -> `"EBP"`，其他为空），通过 `findNativeStackPointerGlobal` 查找 `FramePointer`（同 `notdec.register` 查表）。
   - `StackPointerState` 增加 `std::optional<NativeStackAddress> FramePointerAddress;`（入口块初值为 `std::nullopt`，不得假设入口 `RBP` 为本地栈地址），`operator==` 同时比较 `Address` 与 `FramePointerAddress`；`blockEntryState` 分别对 `Address` 与 `FramePointerAddress` 做交汇（任一前驱不一致则置 `std::nullopt`）。
   - `build()` 的 worklist 阶段对 `isStackPointerLoad(instruction) || isFramePointerLoad(instruction)` 均写入 `Before[&instruction] = state`。
   - `transfer(instruction, state)`：
     - `isStackPointerStore`: 更新 `state.Address = addressForInteger(store.getValueOperand())`；
     - `isFramePointerStore`: 更新 `state.FramePointerAddress = addressForInteger(store.getValueOperand())`；
     - **Soundness 护栏**：若指令是对 `StackPointer` 或 `FramePointer` 的 `notdec.partial_write.*` 调用（如 32 位写 `EBP`），必须将对应 `state.Address` 或 `state.FramePointerAddress` 清为 `std::nullopt`；非栈地址写入（如 `pop rbp` 或 `mov rbp, rdi`）经 `addressForInteger` 自然返回 `std::nullopt`。
   - `addressForInteger`：识别 `isFramePointerLoad(*candidate)`，返回 `framePointerBefore(*load)`。

2. **`NativeRegisterDemandAnalysis::isProvenCalleeSavedFrameStore` 支持负偏移 `EntryStackPointer` 保存槽**：
   - 在 `provenPreservedCalleeSavedGlobal` 的 `LoadInst` 分支增加 `frame != nullptr` 护栏（防止 `frame == nullptr` 时误匹配 `Base == nullptr` 的 `EntryStackPointer`）。
   - 当 `frameAddress(store, store.getPointerOperand())` 返回 `std::nullopt` 时，回退查询 `analysis->addressForPointer(store.getPointerOperand())`：
     - 仅当 `address->Kind == NativeStackAddressKind::EntryStackPointer` 且 `address->Offset < 0` 且 `size > 0` 且 `address->Offset <= -static_cast<int64_t>(size)`（严格落在入口 `RSP` 以下，绝不触及 `Offset >= 0` 的入栈实参区）；
     - 且 `entryStackSlotHasEscape(*function, *analysis, address->Offset, size)` 为 `false`（遍历函数内所有解析到 `EntryStackPointer` 且偏移落在 `[offset, offset+size)` 的指令，若其存在非 `inttoptr` / 非 `add`/`sub` 常量偏移之外的逃逸使用，或经 `inttoptr` 逃逸到非 `load`/`store` 指针操作数的使用，则保守判为逃逸返回 `true`）；
     - 且 `provenPreservedCalleeSavedGlobal(store.getValueOperand(), *function, /*frame=*/nullptr, /*depth=*/0, visiting, /*allowLowByteUsed=*/false) != nullptr`（严格要求 `MayBeDefined == 0` 且低字节无原始入口使用，不走 `allowLowByteUsed=true` 放宽）。
   - 满足全部条件时返回 `true`，跳过该死 callee-saved 保存 store。

### 待补单元测试规格

1. `tests/native_register_stack_test.cpp`：
   - **正例**：`push rbp; mov rbp, rsp; ...; leave (mov rsp, rbp; pop rbp; rsp += 8); push rbp; mov rbp, rsp; push r14` 后，`NativeStackAddressAnalysis::addressForPointer` 能精确解析第二序言 `push r14` 与尾声 `pop r14` 到相同 `NativeFrame`/`EntryStackPointer` 槽位。
   - **负例**：`RBP` 被 `partial_write` 或非栈值覆写后，经 `mov rsp, rbp` 赋值给 `@RSP`，`addressForPointer` 必须返回 `std::nullopt`（不得残留旧帧坐标）。
2. `tests/native_register_demand_test.cpp`：
   - **正例**：函数使用 `EntryStackPointer` 负偏移（`add %RSP.entry, -16`）保存已证保留的 callee-saved 寄存器 `R12`（`MayBeDefined=0, MayUseEntry=0`），`NativeRegisterDemandAnalysis` 不应将 `R12` 记入 `EntryObserved`/`EntryDemanded`。
   - **负例**：若该 `EntryStackPointer` 负偏移地址逃逸给外部调用，或偏移 `>= 0`（入栈实参区），或 `R12` `MayBeDefined != 0`，则不得跳过该 store。

### 轻量验收标准

- `ninja -C build native_register_stack_test native_register_demand_test native_register_summary_test native_register_interface_test` 编过且 4 个单测全 pass；
- 编译 `notdec-native-llvm` 后，对 `Os/cksum`、`O3/cp`、`O2/mkdir` 从 `001-stack-frame-rewrite-after.bc` 增量重跑（`--start-stage local-register-ssa`）：
  - `Os/cksum`：`reads=0`（原 `8`），`FUN_c576` / `FUN_c69b` 无 `entry.gap_read`；
  - `O3/cp`：`R14`/`R15` `entry.gap_read` 清零，且 `FUN_18300` 参数由 5 个收敛为 2 个（`RDI`, `RSI`，消除 3 个假形参 `RBX`/`R12`/`R13`）；
  - `O2/mkdir`：`FUN_e4b0` `R12.entry.gap_read` 清零；
  - 3 份产物均通过 LLVM 22 `llvm-as` + `opt -passes=verify`。


---

## 5. 实施与验收结果（2026-12-11）

### 5.1 改动摘要

通过 `dsh` 在独立 worktree（`worktrees/NotDec-bin2llvm1`，分支 `fix/coreutils-callee-saved-entry-gap`）完成修复，白名单 5 文件零越界：
- `include/notdec-bin2llvm/passes/stack/NativeStackAddress.h`、`lib/passes/stack/NativeStackAddress.cpp`：`NativeStackAddressAnalysis` 追踪帧指针 `@RBP`/`@EBP`（含前驱交汇与 `notdec.partial_write.*` 清除护栏），使 `leave` 后 `@RSP` 坐标保持连续；
- `lib/passes/register/NativeRegisterDemandAnalysis.cpp`：`provenPreservedCalleeSavedGlobal` 补 `frame == nullptr` 护栏，新增 `entryStackSlotHasEscape`，`isProvenCalleeSavedFrameStore` 支持严格位于入口 `RSP` 以下且无逃逸的 `EntryStackPointer` 已证保留 callee-saved 保存槽；
- `tests/native_register_stack_test.cpp`、`tests/native_register_demand_test.cpp`：补齐 `leave` 第二序言正/负例与 `EntryStackPointer` 负偏移保存槽正/负例单测。

### 5.2 独立二次审计与验收

1. **单元测试（4 个目标二进制全通过）**：
   - `native_register_stack_test`（67 项）：PASS（exit 0）
   - `native_register_demand_test`（55 项）：PASS（exit 0）
   - `native_register_summary_test`（37 项）：PASS（exit 0）
   - `native_register_interface_test`（66 项）：PASS（exit 0）

2. **代表性 Bench case 增量复现对比（`001-stack-frame-rewrite-after.bc` -> `--start-stage local-register-ssa`）**：

| Case | 修复前（callee-saved `entry.gap_read`） | 修复后 | LLVM 22 `llvm-as` + `opt -passes=verify` |
|---|---|---|---|
| `gcc13/Os/cksum` | `reads=8` (`RBX/R12/R13/R14` 各 2) | **`reads=0`**（全零） | OK |
| `gcc13/O3/cp` | `reads=3` (`R14=1 R15=1 RSP=1`)，`FUN_18300` 5 参（含 3 个假形参 `RBX/R12/R13`） | **`R14=0 R15=0`**（仅余 `RSP=1`），`FUN_18300` 收敛为 2 参 `(RDI, RSI)` | OK |
| `gcc13/O2/mkdir` | `FUN_e4b0` 残留 `R12.entry.gap_read` | **`R12=0`** | OK |

3. **真实 IR 语义抽检**：
   - `Os/cksum` `FUN_c576` 保持 `(i64 %RDX.arg, i8 %RCX.arg, i8 %R9.arg)` 签名，`bb_c5e7` 中 `FUN_c44a`、`__printf_chk`、`putchar_unlocked`、`fwrite_unlocked` 调用与数据流完整，无任何 `entry.gap_read`；
   - `O3/cp` `FUN_18300` 定义与全部调用点一致收敛为 `(i64 %RDI.arg, i64 %RSI.arg)`，消除 3 个假 callee-saved 形参及 2 条 `R14/R15` 残留读；
   - `O2/mkdir` `FUN_e4b0` 保持 `(i64 %RDI.arg, i64 %RSI.arg)`，`R12.entry.gap_read` 归零。
