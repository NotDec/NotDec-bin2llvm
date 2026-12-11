# 20261211-04 coreutils 调用后 caller-saved `clobber_read` 残留集群

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave5-gcc13-all107-4ddd750`（commit `4ddd750`）
- **问题类别**：外部/内部调用后 caller-saved 寄存器（`RCX`/`RDX`/`RSI`/`RDI`/`R8`/`R10`）产生大量子区间或全宽 `*.clobber_read`（及 2 处 `range_summary_ssa`）残留读，绝大多数流向 `store` sink，属于 lifter/寄存器分析真实 bug（占当前 coreutils 全部 296 条残留读的 86.1%）。
- **受影响范围**：25 个 case、共 255 条残留读（全部 428 case 中总计 296 条）。其中 `clobber_read[0]` 92 条、`clobber_read[32]` 89 条、`clobber_read[8]` 66 条、`clobber_read[full]` 5 条、`clobber_read[16]` 1 条、`range_summary_ssa[full]` 2 条。
- **建议分支名**：`fix/coreutils-post-call-clobber-read`

## 1. 问题现象与关键指标

- 代表性 `audit.txt` 摘要：
  - `gcc13/O2/[`（与 `O2/test`、`O2/stat` 同构）：`reads=30 entry=0 range_entry=30 post_call=0 placeholders=0 unobserved=0 | sinks: store=30 | units: RCX=30`
    - 典型读：`FUN_5790:%RCX.clobber_read`（`RCX[32:32]`、`RCX[8:24]`、`RCX[0:8]`），紧跟在 `%117 = call i64 @__errno_location()` 之后。
  - `gcc13/Os/od`：`reads=10 entry=0 range_entry=10 | sinks: store=10 | units: RDX=10`
    - 典型读：`FUN_9563:%RDX.clobber_read`（`RDX[32:32]`、`RDX[0:32]`），紧跟在 `@__snprintf_chk(...)` 之后。
  - `gcc13/Os/ln`：`reads=24 entry=1 range_entry=23 | sinks: store=24 control=4 | units: R10=4 RCX=1 RDX=19`
    - 典型读：`FUN_3863:%RDX.range_summary_ssa` 经跨函数链流向 `FUN_6acd` `store`。
  - `gcc13/Os/basenc`：`reads=4 entry=2 range_entry=2 | sinks: store=4 | units: RCX=4`
    - 典型读：`FUN_4bd8:%RCX.clobber_read` 紧跟在 `@dcgettext(...)` 和 `@FUN_4bb7()` 之后。
- 受影响 case 列表（25 个，按残留读数降序）：
  - `gcc13/O2/[` (30, RCX), `gcc13/O2/stat` (30, RCX), `gcc13/O2/test` (30, RCX)
  - `gcc13/Os/ln` (24, RDX/R10/RCX), `gcc13/Os/numfmt` (22 RSI + 1 RDI), `gcc13/O2/mkdir` (18: RCX=12, R8=6)
  - `gcc13/O3/[` (17: RCX=15, RSI=2), `gcc13/O3/test` (17: RCX=15, RSI=2), `gcc13/O3/stat` (15, RCX)
  - `gcc13/Os/od` (10, RDX), `gcc13/Os/pr` (10, RDX), `gcc13/O2/env` (6, RDX)
  - `gcc13/Os/basenc` (4, RCX), `gcc13/O2/basenc` (3, RDX), `gcc13/O3/basenc` (3, RDX), `gcc13/Os/du` (3, RSI)
  - `gcc13/O2/numfmt` (2, RDI), `gcc13/O3/numfmt` (2, RDI), `gcc13/Os/df` (2, RDI), `gcc13/Os/dir` (2, RDI), `gcc13/Os/ls` (2, RDI), `gcc13/Os/vdir` (2, RDI)

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
OUT=/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave5-gcc13-all107-4ddd750/cases/gcc13/O2/[/out.ll

# 1. 查看终结 sink / unit 审计
"$TOOL" "$OUT" --register-read-audit

# 2. 追踪代表性 clobber_read 寄存器读
"$TOOL" "$OUT" --register-read-audit --register-read-trace 'FUN_5790:%RCX.clobber_read'

# 3. 查看 Os/od 与 Os/ln 的同类读
"$TOOL" /sn640/NotDec-bin2llvm-Bench/runs/20261211-wave5-gcc13-all107-4ddd750/cases/gcc13/Os/od/out.ll \
  --register-read-audit --register-read-trace 'FUN_9563:%RDX.clobber_read'

# 4. 复现单 case 增量 lifting（从缓存快照快速重跑）
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts O2 --cases '[' \
  --run-id repro-clobber-read-bracket --jobs 1 --start-stage local-register-ssa
```

## 3. Reviewer 根因分析与架构判定

通过 `--register-read-trace`、反汇编与 `000-instcombine-after.bc` + `NOTDEC_TRACE_PAD` 定位，本集群中的 `*.clobber_read` 均来自 **GCC 生成的栈对齐补位 `push` / `long double` 双 `push` / 序言补位 `push`+尾声 `pop` 未被 `NativeStackPadSlot` 消除**（随后逃逸栈帧 `store` 把调用后 caller-saved 寄存器的 clobber 值拉入使用闭包）。

**架构判定**：不涉及 `Arch2.md` 分析阶段的增减，全部为既有 `NativeStackPadSlot`（位于 `stack-frame-rewrite` 内）与 `NativeExternalPrototype` 表的纯 bug 修复，按阶段 D 情况 1 处理。

### 根因清单（4 处精确缺陷）

1. **`hasPureExternalClobber` 与 `isRegisterDeadAfter` 的 CFG 预算过小导致大函数提前放弃**（`lib/passes/stack/NativeStackPadSlot.cpp`）：
   - `hasPureExternalClobber`（约 L2391）硬编码 `MaxBlocks = 128`、`MaxInstructions = 32768`；
   - `isRegisterDeadAfter`（约 L2972）硬编码 `MaxDeadBlocks = 512`、`MaxDeadInsts = 65536`。
   - 实测 `gcc13/O2/[`（及 `stat`/`test`/`O3`）的 `FUN_5790`（gnulib `vasnprintf`）有 **588 个基本块**，`gcc13/Os/numfmt` 的 `FUN_6024` 有 **240 个基本块**。`bb_6b94`（`push %rcx` + 3 个栈实参 + `call __snprintf_chk` + `add $32, %rsp`）与 `bb_7619`（`pop %rdx; pop %rcx`）在共归纳不动点内因超过 128/512 块上限被保守放弃，直接造成 `O2/[`、`O2/stat`、`O2/test`、`O3/[`、`O3/test`、`O3/stat`、`Os/numfmt` 共约 **161 条**残留读。
   - **修复**：提高上限（`MaxBlocks = 1024`、`MaxInstructions = 131072`、`MaxDeadBlocks = 1024`、`MaxDeadInsts = 131072`）。算法本身与 soundness 不变。

2. **`isProloguePadEpilogueReclaim` 遇到多次顺序调用时因 `record.Blocked == true` 误拒绝**（`lib/passes/stack/NativeStackPadSlot.cpp` 约 L4396-4416）：
   - 典型样本：`gcc13/Os/basenc` `FUN_4bd8`（序言 `push %rcx` 位于 `off=-40`，经 `dcgettext` -> `FUN_4bb7` -> `FUN_3cfb` 三次调用后，在 `bb_4c21` 用 `pop %rdx` 回收）。
   - `NOTDEC_TRACE_PAD=FUN_4bd8` 显示：`PADPOP FUN_4bd8 off=-40 reg=RDX calls=3 defs=1 keep=non-outgoing`、`PADUNMARK FUN_4bd8 off=-40 witness=kept-pop bb=bb_4c21`。
   - 原因是 `defsAt(FUN_3cfb, -40)` 反向扫到 `FUN_4bb7` 时置 `BlockedByCall = true`，导致 `record.Blocked = true`，进而被 L4407 `if (... || record.Blocked || defs.size() != 1 || defs.count(ProloguePadPush) == 0)` 直接拒绝，随后 `applyPairFixpoint` 取消了序言补位。
   - **Sound 修复**：在 `isProloguePadEpilogueReclaim` 中，若 `record.Key == prologue->second.Key && !record.Unresolved`：
     - 允许 `record.Blocked == true`，前提是必须通过以下显式校验（全部满足才放行）：
       1) `ProloguePadPush` 位于入口块（保证支配 `record.Load`）；
       2) `defs` 中若非空，则只能包含 `ProloguePadPush`（无其它已知写到达）；
       3) 整个函数 `F` 内除 `ProloguePadPush` 外，没有任何 `StoreInst` 写入与 `[prologue->second.Offset, prologue->second.Offset + 8)` 重叠的栈槽（对 `Addresses.addressForPointer(store.getPointerOperand())` 解析为同函数栈槽且区间重叠的 store 一律拒绝）；
       4) 序言补位槽地址不逃逸：函数内不存在任意非 helper 调用其 `OutgoingRegionKeys` 包含 `prologue->second.Key`，且不存在指向 `[padOff, padOff+8)` 的栈指针派生值逃逸（如作为调用实参、内存 store 的 value、或传给未知指令）；且对所有非 helper 调用，`sp_before(call)` 未知或 `sp_before(call) > padOff` 时保守拒绝（正常函数调用时 `sp_before(call) <= padOff`）。

3. **`isKnownNoReturnExternalCall` 未识别 `error(const_nonzero, ...)` / `error_at_line(const_nonzero, ...)`**（`lib/passes/stack/NativeStackPadSlot.cpp` 约 L2341-2349）：
   - 典型样本：`gcc13/O2/numfmt`、`O3/numfmt` `FUN_74c0` `bb_8772`（`push %rdi; push %rdi; fstpt (%rsp); store i64 1, ptr @RDI; call @error()`）。
   - `NativeLocalRegisterSSA` 已将 `error(const_nonzero)` 截断为 `unreachable`，但 `NativeStackPadSlot` 在 `stack-frame-rewrite` 阶段运行，`isKnownNoReturnExternalCall` 仅查 `proto->NoReturn`，导致 `identifyFp80DoublePushPads` 在 `validateForwardLayout` 处找不到回收而放弃。
   - **Sound 修复**：在 `isKnownNoReturnExternalCall` 中，对 `callee->getName() == "error" || callee->getName() == "error_at_line"`，在同基本块内从 `call` 反向扫描最近一次对 `@RDI` 的写（遇到非 helper 调用、块首或未知对 `@RDI` 的写即停）：若为 `StoreInst` 写入非零 `ConstantInt`（或 `notdec.partial_write` 在 bitOffset 0 写入非零 `ConstantInt`），则判定为 noreturn。

4. **`defaultNativeExternalPrototypes()` 缺失常见单标量返回 POSIX/C11/glibc 函数原型**（`lib/abi/NativeExternalPrototype.cpp`）：
   - `externalCallClobbersRegister(*call, "RDX")` 要求已知原型且 `MaxReturnRegisters <= 1`。缺失 `strtof`、`strtod`、`__libc_current_sigrtmin`、`__libc_current_sigrtmax`、`iswcntrl`、`iswprint`、`mbsinit`、`mbrtoc32` 导致调用点/内部函数无法确认 `RDX` 被 clobber。
   - **Sound 修复**：补全上述 8 个标准单返回值外部函数原型（`MaxReturnRegisters = 1`）。

## 4. 修复规划与工单拆分

### 允许修改的文件白名单
1. `lib/passes/stack/NativeStackPadSlot.cpp`（L2341-2349、L2391-2392、L2972-2973、L4396-4425 及新增的序言槽无覆盖/无逃逸 helper）
2. `lib/abi/NativeExternalPrototype.cpp`（补全 8 个标准外部函数原型）
3. `tests/native_stack_pad_slot_test.cpp`（补充正/负例单测）

### 待补单元测试规格（正例 + 负例）
1. **序言补位 + 多调用 + 尾声 pop（正例与负例）**：
   - 正例：入口 `push %rbp; push %rbx; push %rcx`（`off=-24`），函数体先后调用两个外部函数（如 `dcgettext`、`strlen`），尾声 `pop %rdx; pop %rbx; pop %rbp; ret` -> 序言 `push %rcx` 与尾声 `pop %rdx` 成对消除；
   - 负例：同上但在两次调用之间有显式 `store i64 42, [rbp - 24]` 覆写该槽 -> 必须保守保留，不得消除。
2. **`error(const_nonzero)` 终止的 fp80 double-push（正例与负例）**：
   - 正例：`push %rdi; push %rdi; fstpt (%rsp); store i64 1, @RDI; call @error(); br label %fallthrough` -> 识别并消除两条 `push %rdi` store；
   - 负例：同上但 `store i64 0, @RDI; call @error()`（`status == 0` 会返回）-> 必须保守保留，不得消除。
3. **`strtof` / `strtod` 等新增外部原型对 `RDX` 的 clobber 识别（正例）**：
   - `call @strtof` 后紧跟 `push %rdx; push %r13; call @__snprintf_chk; add $16, %rsp` -> `push %rdx` 识别为 clobber pad 并消除。

### 工单 1（聚焦单工单）
一次性在独立 worktree 中完成上述 4 处修复 + 5 个正/负例单测，编跑 `native_stack_pad_slot_test` 验证通过，并用 `notdec-native-llvm` 从 `000-instcombine-after.bc` 增量验收 `gcc13/O2/[`、`gcc13/Os/basenc`、`gcc13/O2/numfmt`、`gcc13/Os/numfmt` 的 `--register-read-audit` 与 LLVM 22 verify。

## 5. 实施与验收结果（2026-12-11）

### 改动摘要
- `lib/passes/stack/NativeStackPadSlot.cpp`（+243/-9）：
  1. 提高 `hasPureExternalClobber`（`MaxBlocks 128->1024`、`MaxInstructions 32768->131072`）与 `isRegisterDeadAfter`（`MaxDeadBlocks 512->1024`、`MaxDeadInsts 65536->131072`）的 CFG 搜索上限；
  2. 在 `isProloguePadEpilogueReclaim` 中对跨多条顺序调用的 `record.Blocked` 放宽，并配套 `prologuePadSlotUntouchedAndUnescaped`（检查槽无其它 store/原子写重叠、不在任何调用 outgoing 区、调用点 SP 不高于槽、槽地址不逃逸）及 `applyPairFixpoint` 的 `Blocked` 同槽保留 pop 联动 unmark 护栏；
  3. 在 `isKnownNoReturnExternalCall` 中补充 `error(const_nonzero, ...)` 与 `error_at_line(const_nonzero, ...)` 的同块 `@RDI` 非零常量识别；
- `lib/abi/NativeExternalPrototype.cpp`（+20）：补全 `strtof`、`strtod`、`__libc_current_sigrtmin`、`__libc_current_sigrtmax`、`iswcntrl`、`iswprint`、`mbsinit`、`mbrtoc32` 共 8 个标准单返回值（`MaxReturnRegisters = 1`）外部函数原型；
- `tests/native_stack_pad_slot_test.cpp`（+258）：新增 5 个正/负例单元测试（多调用序言补位回收正/负例、`error(1)`/`error(0)` fp80 双 push 正/负例、`strtof` 后 `RDX` clobber pad 正例）。

### 单元测试与 Bench 增量验收（Reviewer 独立复核）
- 单元测试：`./build/bin/native_stack_pad_slot_test` → **PASS**（退出码 0）。
- Bench 增量验收（`000-instcombine-after.bc` + `--start-stage stack-frame-rewrite` + `default-pipeline.json` + LLVM 22 `llvm-as` & `opt -passes=verify`）：

| case | 修复前 | 修复后 | LLVM 22 verify |
|---|---:|---:|---|
| `gcc13/O2/numfmt` | `reads=2 (RDI=2)` | **`reads=0`** | PASS |
| `gcc13/O3/numfmt` | `reads=2 (RDI=2)` | **`reads=0`** | PASS |
| `gcc13/Os/basenc` | `reads=4 (RCX=4)` | **`reads=2 (RDX=2, RCX=0)`** | PASS |
| `gcc13/O2/[` | `reads=30 (RCX=30)` | `reads=30 (RCX=30)` | PASS |
| `gcc13/Os/numfmt` | `reads=23 (RSI=22, RDI=1)` | `reads=23 (RSI=22, RDI=1)` | PASS |

### IR 语义抽检
- `gcc13/O2/numfmt` `FUN_74c0` `bb_8772`：两条 `push %rdi` 残留读与 store 均已消除，仅保留 `store i80 ...` + `call @error(i64 1, i64 0, i64 %485)` + `unreachable`，与 `0x8772..0x87a2` 反汇编语义一致。
- `gcc13/Os/basenc` `FUN_4bd8`：序言 `push %rcx` 与尾声 `pop %rdx` 成对消除（`PADPOP FUN_4bd8 off=-40 reg=RDX calls=3 defs=1 rewrite=prologue-reclaim`），`FUN_4bd8` 入口不再引入假 `RCX` 形参，与 `0x4bd8..0x4c2b` 语义一致。

### 剩余未消除集群边界说明（留待后续架构级讨论，本次不强行放宽 soundness）
- `gcc13/O2/[`（`FUN_5790` `bb_6b94`）、`Os/numfmt`（`FUN_6024` `bb_6c76`）、`Os/od`（`FUN_9563` `bb_968b`）、`O2/env`、`O2/basenc`、`Os/pr`、`Os/ln` 中剩余的 `push %rxx` 均落在**变参调用点**（`__snprintf_chk`/`__fprintf_chk`/`version_etc`），且到达 `push %rxx` 的多条路径同时包含**本地语义写**与**外部调用 clobber**（如 `O2/[` `bb_681a` 写 `RCX`、`Os/od` `0x95ca` `divq` 写 `RDX`、`O2/basenc` `0x530c` 写 `RDX`）。
- 在未知变参调用点栈实参字节数 `D` 的前提下，若将 `hasPureExternalClobber` 从“全路径 clobber”放宽为“存在路径 clobber”，会误删条件初始化的真实栈实参（unsound）；因此该子集群需后续引入变参调用点 `D` 推断（如格式串参数计数或人工 `--semantic-hints`）再行解决。
