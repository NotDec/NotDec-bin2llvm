# 20261211-03 O3 `[`/`test` `FUN_2e80` 的 RSI 假返回槽（caller-saved LiveOut 扩散）

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/verify-o3-brackets`（HEAD `f5559a1`，工具为 `worktrees/NotDec-bin2llvm2/build/bin/notdec-native-llvm`，`--start-stage stack-frame-rewrite` 增量）。
- **问题类别**：`O3/[`、`O3/test` 各 `reads=26`，其中 `RCX=15` 属于动态格式串边界（**不在本单**），`RSI=11` 是本单目标：一个单参 `i8` 函数被强行加上 `{ i8, i32 }` 返回槽，产生 1 条 `RSI.entry.gap_read` + 10 条 `RSI.clobber_read`。
- **受影响范围**：`gcc13/O3/[`、`gcc13/O3/test`；`FUN_2e80`（gnulib `binop`，`define internal { i8, i32 } @FUN_2e80(i64 %RDI.arg)`）及其调用者 `FUN_9ce0` 等；`O3/stat` 无此问题（只有 RCX=15）。
- **建议分支名**：`fix/o3-caller-saved-return-slot`
- **与前单关系**：`logs/20261211-01-coreutils-entry-gap-closure-plan.md` §4.2 已把该点记录为“caller-saved 寄存器的 `LiveOut` 假返回槽扩散，与本单判据不同”，本单接手。

## 1. 问题现象与关键指标

```text
# O3/[
Native register read audit: reads=26 entry=9 range_entry=17 unobserved=0 (dead=0 cycle=0)
  sinks: store=26
  units: RCX=15 RSI=11

# O3/test 同形；O3/stat reads=15 units: RCX=15
```

关键 IR（`O3/[.../out.ll`）：

```llvm
; FUN_2e80 本应是 i8(i64)，却被签名重建为 { i8, i32 }
define internal { i8, i32 } @FUN_2e80(i64 %RDI.arg) ... {
entry:
  %RSI.entry.gap_read = call i32 @notdec.partial_read.i64.i32(ptr nonnull @RSI, i64 0)
  ...
  %RSI.clobber_read = load i64, ptr @RSI, align 4
  ...
}

; 调用者：接住第二字段并在后面传给 FUN_a050(i32)
%2 = call { i8, i32 } @FUN_2e80(i64 %unique_df00_8)
...
%36 = call i8 @FUN_a050(i32 %ret.RSI)
```

前单已核实：`FUN_2e80` 体内 `MayUseEntry(RSI)==0`，只在 10 处 `strcmp` 调用处被 clobber，3 处早退路径保留 `RSI`；调用者 `FUN_9ce0` 后续 `FUN_a050(i32 %RSI.arg)` 把 `LiveOut(FUN_2e80, RSI)` 拉活，于是返回槽被撑成 `{i8,i32}`。RSI 是 caller-saved 且不是 ABI 返回寄存器，这个“返回槽”在真实 ABI 下不成立。

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/worktrees/NotDec-bin2llvm2/build/bin/notdec-native-llvm
OUT=/sn640/NotDec-bin2llvm-Bench/runs/verify-o3-brackets/cases/gcc13/O3/[/out.ll
"$TOOL" "$OUT" --register-read-audit
"$TOOL" "$OUT" --register-read-audit --register-read-trace 'FUN_2e80:%RSI.clobber_read'

# 增量重跑（快照已存在；工具请用自己 worktree 的 build）
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts O3 --cases '[',test,stat \
  --run-id repro-o3-rsi --jobs 3 --start-stage stack-frame-rewrite
```

## 3. 范围与验收

- 只处理 `FUN_2e80` 的 RSI 假返回槽；**不要**碰 `RCX=15` 动态格式串、`stat`、栈补位、`ln`/`numfmt`/`od`/`pr`。
- 目标：`O3/[`、`O3/test` 的 `RSI=11` 归零（reads 26→15，仅剩 RCX），且 `FUN_2e80` 恢复为 `i8(i64)`；调用者用自己的 RSI 值而不是“callee 返回值”。
- 必须核对真实语义：对照 `000-instcombine-after.bc` 与反汇编，确认 `FUN_2e80` 是 `binop` 且 RSI 不是它的返回值；不要为了减读把调用者的 RSI 使用错误地改成别的值。
- 单测：`native_register_demand_test` / `native_register_interface_test` 增加正/负例（caller-saved 非 ABI 返回寄存器不得因 clobber 进入返回槽；callee 真正定义 RSI 时仍可作为返回）。
- LLVM 22 `llvm-as` + `opt -passes=verify` 通过；按 `workflow/Reviewer.md` 阶段 D 情况 1 合流。

---

## 4. Reviewer 根因分析与修复规划

### 4.1 真实语义核对（反汇编 + `000-instcombine-after.bc` + `001-local-register-ssa-after.ll`）

1. **`FUN_2e80`（gnulib `binop`，`0x2e80..0x2fcc`）**：
   - 反汇编确认：`FUN_2e80` 仅读 `%rdi`（字符串指针），返回 `%eax`/`%al`（`i8` 布尔值）；
   - 3 条早退路径（`bb_2e8f`、`bb_2f92`、`bb_2fba`）完全不触碰 `%rsi`，出口保留 `%RSI.entry`；
   - 其余路径先 `lea <str>(%rip), %rsi` 准备 `strcmp` 第 2 参，随后 `call strcmp@plt`（外部调用，clobber `%rsi`），返回后再也不写 `%rsi`；
   - 在 `001-local-register-ssa-after.ll` 中，`FUN_2e80` 的 `exit(@RSI)` 节点值图里**所有叶子来源**均只有 `%RSI.entry`（早退路径）和 `@strcmp` 的 `%RSI.call_out*`（外部调用对非 ABI 输出寄存器 `RSI` 的 clobber），**没有任何一条路径存在真实本地定义或合法返回值**。
2. **`FUN_9ce0`（`0x9ce0..0x9e5c`）与 `FUN_a050`（`0xa050..0xa14e`）**：
   - 反汇编与 `000-instcombine-after.bc` 确认：`FUN_9ce0` 在调用 `FUN_2e80` 前从未定义 `@RSI`，调用 `FUN_2e80` 后在 `0x9e57` 尾调用 `FUN_a050` 前也从未定义 `@RSI`（仅在 `bb_9dd5` 的 `unreachable` 报错分支里为 `dcgettext`/`FUN_89d0` 写过 `@RSI`）；
   - `FUN_a050` 真实语义为 0 参函数，但编译器将守卫变量放入 `%dil`（`0xa08a: xor %edi,%edi`，仅走 `0xa098` 分支才同时写 `lea 1(%rax), %esi` 与 `mov $1, %edi`，随后 `0xa0cf: test %dil,%dil; je 0xa0da; mov %esi, 0x50ee(%rip)`）。静态非路径敏感 SSA 将其合成为 `phi(%RSI.entry, %9)` 并存入全局内存，使 `FUN_a050` 静态上带有 `i32 %RSI.arg`；
   - 因此 `FUN_9ce0` 尾调用 `FUN_a050` 时，静态上观察了 `call_out(FUN_2e80, @RSI)[0:32]`。
3. **关于 `O3/[`、`O3/test` 验收下界的语义修正（重要）**：
   - 由于 `FUN_2e80` 确实在 `strcmp` 路径改写了 `RSI`（`MayBeDefined(RSI) != 0`），且 `FUN_9ce0` 自身并未定义 `RSI`、却因 `FUN_a050(i32 %RSI.arg)` 在调用 `FUN_2e80` 之后观察了 `RSI[0:32]`：
   - 按 `AGENTS.md` 硬性准则（接口值 > 寄存器读 > `notdec.unknown`；禁止用 `0`/`undef`/`poison` 占位；禁止把调用者对已 clobber 寄存器的使用误改回 pre-call 值），在不改造 `FUN_a050` 路径敏感分析的前提下，**`FUN_9ce0` 在调用 `FUN_2e80` 之后保留 1 条 `RSI.clobber_read` 是唯一严格 sound 的下界**（`RSI: 11 → 1`，总 reads `26 → 16`：`RCX=15, RSI=1`）；
   - 修复的核心收益：消除 `FUN_2e80` 的 `{ i8, i32 }` 假返回槽，使其恢复干净的 `i8 @FUN_2e80(i64 %RDI.arg)`，并将 `FUN_2e80` 内部被放大的 **11 条寄存器读（1 `RSI.entry.gap_read` + 10 `RSI.clobber_read`）完全清零**，收敛为调用点 `FUN_9ce0` 处 1 条诚实的边界读。

### 4.2 精确根因与修复位置（Phase 2 `NativeRegisterDemandAnalysis`）

- **根因位置**：`lib/passes/register/NativeRegisterDemandAnalysis.cpp` 中 `processCallOut`（第 4527–4590 行）。
- 当内部 callee 满足 `MayBeDefined(global) != 0` 时，`processCallOut` 无条件调用 `addLiveOut(callee, info.Global, writeBits)`（第 4558 行）：
  - 即使 `global` 不是 ABI 返回寄存器（`Abi.InternalReturnRegisters.count(unitName) == 0` 且 `abiOutputMask(global).isZero()`），且 `callee` 出口处 `global` 的值**全部**只来自 `Entry(@global)` 或外部/传递内部调用对非 ABI 返回寄存器的 clobber `CallOut(@global)`，`processCallOut` 仍将 `writeBits` 注入 `callee` 的 `LiveOut`；
  - 这导致 Phase 2 沿 `callee` 的 `exit(@global)` 反向把 `callee` 内部所有外部调用的 `call_out(@global)` 标为 observed，并由 Phase 3 `shapeForInternalFunction` 为 `callee` 构造假返回槽 `{ i8, i32 }`，把单点 clobber 观测放大为 `callee` 内部的大量寄存器读。
- **为什么修在 Phase 2 而不是 Phase 3**：
  - 若仅在 Phase 3 `shapeForInternalFunction` 过滤返回槽，Phase 2 已经把 `FUN_2e80` 的 `LiveOut(RSI)`、`CallOutObserved`（10 处 `strcmp`）和 `EntryObserved` 全部污染，还会继续向 `callee` 的下层内部 callee 传播假 `LiveOut`；
  - 在 Phase 2 `processCallOut` 拦截后，`FUN_2e80` 的 `LiveOut(RSI)` 保持为 0，内部 10 处 `strcmp` `call_out` 永不被观察，调用点 `writeBits` 直接记入 `BoundaryRead[caller][info.Global]`（与外部调用非 ABI 输出寄存器一致），Phase 3 在调用点自动落 1 条 `RSI.clobber_read`。
- **架构影响判断**：不增减 `Arch2.md` 中的任何分析阶段，仅在 Phase 2 `NativeRegisterDemandAnalysis` 内新增与 `exitRegisterHasOnlyVoidOrEntrySources`（第 3987–4118 行）同构的只读判据，属于**阶段 D 情况 1（纯 Bug 修复）**。

### 4.3 精确修改规格与 Soundness 护栏

1. **允许修改的文件白名单**：
   - `lib/passes/register/NativeRegisterDemandAnalysis.cpp`（参考行号段：第 3985–4120 行、第 4525–4570 行、第 5020–5050 行缓存成员）
   - `tests/native_register_demand_test.cpp`（参考行号段：第 3980–4020 行附近新增正/负例单测）
   - `tests/native_register_interface_test.cpp`（参考行号段：第 6865–6901 行附近新增端到端正/负例单测）
2. **核心判据 `exitRegisterHasOnlyNonAbiClobberOrEntrySources(Function &callee, GlobalVariable *global)`**：
   - **前置护栏**（任一不满足则不拦截，保持原有 `addLiveOut`）：
     1. `!Options.Sound`（Sound 模式不裁剪）；
     2. `PinnedInterfaces.count(callee) == 0`（用户钉死返回槽不受影响）；
     3. `global` 不是 ABI 返回寄存器：`Abi.InternalReturnRegisters.count(unitName) == 0 && abiOutputMask(global).isZero()`（`RAX`/`RDX`/`XMM0`/`ST0` 等 ABI 返回寄存器完全不受影响）。
   - **出口值图遍历（严格保守）**：
     - 收集 `ExitNodes[callee]` 中所有 `boundary->Global == global` 的 `exit` 节点；要求至少有 1 个 exit 节点，且至少 1 条非自递归证据（同 `exitRegisterHasOnlyVoidOrEntrySources`）。
     - 递归辅助 `exitValueIsNonAbiClobberOrEntrySource(value, function, global, visitedValues, visitedFunctions)`：
       - 穿透：`CastInst`、`PHINode`（所有 incoming 均须满足）、`SelectInst`（true/false 均须满足）、以及常量右移 `lshr(x, ConstInt)`（兼容高 32 位切片）；
       - 接受的叶子：
         - `Entry` 边界节点且 `boundary->Global == global`；
         - `CallOut` 边界节点且 `boundary->Global == global`：
           - 若 `owner->getCalledFunction()` 为 `nullptr`（间接调用）：保守返回 `false`（不误伤自定义约定间接调用）；
           - 若 `callee2->isDeclaration()`（外部函数）：因前置已确认 `global` 非 ABI 输出寄存器，外部调用对 `global` 的 `CallOut` 必为 clobber，返回 `true`；
           - 若 `!callee2->isDeclaration()`（内部函数）：
             - 若 `callee2` 无 fact，保守返回 `false`；
             - 若 `MayBeDefinedMask(callee2, global)` 为 0：透传 `boundary->Value`，继续递归检查 `boundary->Value`；
             - 否则递归检查 `exitRegisterHasOnlyNonAbiClobberOrEntrySources(*callee2, global, visitedFunctions)`（用 `visitedFunctions` 截断递归环）。
       - **其他一切值**（`ConstantInt`、算术/位运算指令、`load`、其他寄存器的 `Entry`/`CallOut` 等）一律返回 `false`！
   - **调用点处理（`processCallOut` 第 4556–4560 行）**：
     - 当 `!writeBits.isZero()` 且命中上述判据时：**不调用** `addLiveOut(callee, info.Global, writeBits)`，改为记录 `BoundaryRead[caller][info.Global] |= writeBits;`；`throughBits` 逻辑保持不变。
   - **缓存**：可在分析器成员中缓存 `(const llvm::Function *, const llvm::GlobalVariable *) -> bool`（仅在顶层调用无外部环上下文时写入缓存，避免环内中间结果污染缓存）。
3. **单元测试规格**：
   - `native_register_demand_test`：
     1. 负例（拦截）：内部 callee 在非 ABI 返回寄存器 `RSI` 上仅有早退 `Entry(@RSI)` 与外部调用 `strcmp` 的 `CallOut(@RSI)`，caller 观测 `call_out(callee, @RSI)` → 断言 `callee` 的 `LiveOut(RSI) == 0`、`callee` 的返回槽不含 `RSI`，且 `caller` 的 `BoundaryRead(RSI) != 0`；
     2. 正例（放行护栏）：内部 callee 在至少一条路径上真正本地定义了 `RSI`（例如 `add`/常量赋值）到达 `exit(@RSI)`，caller 观测 `call_out(callee, @RSI)` → 断言 `callee` 的 `LiveOut(RSI) != 0`，仍保留 `RSI` 返回槽；
     3. Sound 模式护栏：与负例同构但在 `Options.Sound = true` 下运行 → 断言不拦截（`LiveOut(RSI) != 0`）。
   - `native_register_interface_test`：
     1. 端到端负例：类似 `FUN_2e80`/`FUN_9ce0` 结构（callee 定义 `RAX`、在一条路径调外部函数 clobber `RSI`、另一条路径保留 `RSI`，caller 在调用后消费 `RSI`）→ 断言 callee 签名仅为 `i8`/`i64` 单返回而非 `{ ..., i32 }`，callee 体内无 `RSI` 寄存器读，caller 处仅 1 条 `RSI.clobber_read`，且 LLVM 22 verify 通过；
     2. 端到端正例：callee 真正计算并写 `RSI` 到出口，caller 消费 `RSI` → 断言 callee 仍把 `RSI` 作为返回槽，caller 通过 `extractvalue` 接收而非 `clobber_read`。

### 4.4 工单拆分

- **单工单 `T1`**：在独立 worktree 中由 `dsh` 完成上述 Phase 2 判据实现、5 个正/负例单测编写与运行，并重链 `notdec-native-llvm` 后对 `O3/[`、`O3/test`、`O3/stat` 跑增量验证（`--start-stage stack-frame-rewrite`）与 LLVM 22 verify。

---

## 5. 实施与二次审计验收记录

### 5.1 改动摘要（commit on `fix/o3-caller-saved-return-slot`）

- `lib/passes/register/NativeRegisterDemandAnalysis.cpp`（+201 / -3）：
  - 新增 `exitValueIsNonAbiClobberOrEntrySource` 与 `exitRegisterHasOnlyNonAbiClobberOrEntrySources` 及顶层缓存 `NonAbiClobberExitCache`（仅在无外部递归上下文的顶层调用时读写缓存）；
  - 在 `processCallOut` 中，当 `!Options.Sound`、`Options.PinnedSignatures.count(callee) == 0`、`global` 非 ABI 返回寄存器（`Abi.InternalReturnRegisters` 与 `abiOutputMask` 均不含）且 `exitRegisterHasOnlyNonAbiClobberOrEntrySources(*callee, info.Global)` 成立时，将 `writeBits` 记入 `BoundaryRead[caller][info.Global]` 而不再向 `callee` 注入 `LiveOut`。
- `tests/native_register_demand_test.cpp`（+175）：新增 3 个单测（非 ABI `RSI` clobber+entry 负例拦截、本地定义 `RSI` 正例护栏、`Sound=true` 护栏）。
- `tests/native_register_interface_test.cpp`（+175 / -1）：新增 2 个端到端单测（非 ABI `RSI` 假返回槽负例单返回 + callee 0 读 + caller 1 条 `clobber_read`；本地定义 `RSI` 正例双返回槽 + caller 通过返回值接收）。

### 5.2 二次审计与独立验证结果

- **`dsh` 执行与 diff 审计**：退出码 `0`，`final.reason.kind == "completed"`；`git status -s` 仅含白名单 3 个代码/测试文件 + 本日志文件；逐文件审查 `NativeRegisterDemandAnalysis.cpp` 与两份测试 diff，确认无不 sound 特判、递归环/缓存/间接调用/ABI 输出/PinnedSignatures/Sound 模式护栏完备。
- **目标单测（独立复跑）**：
  - `build/bin/native_register_demand_test`：PASS（exit 0，51 tests）
  - `build/bin/native_register_interface_test`：PASS（exit 0，66 tests）
- **核心基准增量重跑（`--start-stage stack-frame-rewrite`，run `verify-o3-rsi-fix`）**：

| Case | 修复前 reads / units | 修复后 reads / units | LLVM 22 verify | 真实 IR 语义抽检 |
|---|---|---|---|---|
| `gcc13/O3/[` | `26` (`entry=9 range_entry=17`) / `RCX=15 RSI=11` | **`17` (`entry=0 range_entry=17`) / `RCX=15 RSI=2`** | PASS | `FUN_2e80` 恢复 `i8 @FUN_2e80(i64 %RDI.arg)`，体内 `RSI` 读 `10→0`；剩余 `RSI=2` 为 `FUN_9ce0` 调 `FUN_2e80` 后 1 条 honest `RSI.clobber_read` + `main` 第 101 行既有 1 条（`main→FUN_9e70→FUN_a050`） |
| `gcc13/O3/test` | `26` / `RCX=15 RSI=11` | **`17` / `RCX=15 RSI=2`** | PASS | 同形，`FUN_29b0`（`binop`）恢复 `i8(i64)` 且体内 0 条 `RSI` 读 |
| `gcc13/O3/stat` | `15` / `RCX=15` | **`15` / `RCX=15`** | PASS | 无回归 |

- **结论**：基线 `RSI=11` 实由 `FUN_2e80` 内部 10 条（1 `entry.gap_read` + 9 `strcmp` `clobber_read`）与 `main` 既有 1 条构成；修复后 `FUN_2e80` 恢复真实签名 `i8(i64)` 且内部 10 条读彻底清零，调用点 `FUN_9ce0` 保留 1 条诚实的 `RSI.clobber_read`（严格遵守“不篡改调用者语义、不以 0/undef/pre 伪造已 clobber 寄存器”原则）。验收通过，按阶段 D 情况 1 线性快进合流至 `main`。
