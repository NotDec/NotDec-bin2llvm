# 20261210-07 Coreutils Os store 簇（ls/mv/install/ln）与 1–2 读小尾（待派发）

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261210-wave3-gcc13-all107-1b4d63b`（commit `1b4d63b`，全量 107×4=428 cases）
- **问题类别**：`-Os` 下终结 sink 为 `store` 的残留寄存器读，两档形态：(a) 中等簇——`ls/dir/vdir`(同源) 各 20 读（`R11=15,RDI=2,R9=2,RBX=1`，与 wave2 smoke 结果一致，为未清的存量类）、`mv`(38，`RDI=19`、`FUN_9405` 占 12)、`install`(62，`R8=34,RDI=21`、`FUN_108e2/FUN_7d23` 集中）、`ln`(24，`RDX=19`）；(b) 1–2 读小尾——大量 binary 的 Os case 仅剩 1–2 条，如 `cat/dd`(RCX×2)、`tail`(R9×2)、`sort`(RSI×1)、`wc`(2)、`b2sum/cksum/split`(各 2，O2/O3/Os 多档同形）、`chcon/chgrp/chmod`(R9×2)、`groups/tac/chown`(各 1)、`head/id/mktemp/sum`(各 2)
- **受影响范围**：Os 共 37 个非零 case（388 读）中的绝大部分（扣除 `numfmt` 106 读单列观察）；`ls` 族在 O2/O3 也各有 6 读（`RDI` 为主）
- **建议分支名**：`fix/os-store-clusters-wave3`
- **派发状态**：已建档待派发（本批槽位优先给 `20261210-02..05`，按 Dispatcher 补位规则在任一 Reviewer 结束后启动；与 `20261210-05` 同为 store sink 簇，派发前由 Dispatcher 按补位时序决定是否先行，避免两路同攻同一 pass）
- **与既有日志关系**：`ls` 的 Os R11 簇与 wave1 `20261209-10`（ls/cat/expr/dd clobber/intrinsic）同源存量，wave2→wave3 读数未变；本类立项时以 wave3 审计为准重新核对，不要直接沿用旧日志结论。

## 1. 问题现象与关键指标

`gcc13/Os/ls` 的 `audit.txt`：

```text
Native register read audit: reads=20 entry=14 range_entry=6 post_call=0 placeholders=0 unobserved=0 (dead=0 cycle=0)
  sinks: store=20
  units: R11=15 R9=2 RBX=1 RDI=2
```

`gcc13/Os/install`：`reads=62, sinks: address=4 external=1 store=59, units: R13=1 R14=2 R8=34 RDI=21 RSP=4`。
`gcc13/Os/mv`：`reads=38, units` 以 `RDI=19` 为首。`gcc13/Os/numfmt` 另有全 run 唯一的 12 条 `unobserved`（R8，`FUN_6024 x3 / main x4` 等），一并在本类名下观察、是否同根由 Reviewer 判断。

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
OUT=/sn640/NotDec-bin2llvm-Bench/runs/20261210-wave3-gcc13-all107-1b4d63b/cases/gcc13/Os/ls/out.ll

# 1. 查看终结 sink / unit 审计（ls/mv/install 三个代表各跑一次）
"$TOOL" "$OUT" --register-read-audit

# 2. 从 out.ll 残留读取 FN:%VAL 后追踪（路径含跨函数链时用 trace，勿逐条盲追）：
"$TOOL" "$OUT" --register-read-audit --register-read-trace '<FUNC>:%<VAL>'

# 3. 复现单 case 增量 lifting（快照已由 wave3 全量生成；改早期 stage 时用全量模式）
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts Os --cases ls,mv,install \
  --run-id repro-os-store-wave3 --jobs 1 --start-stage stack-frame-rewrite
```

---

## 3. 根因分析（Reviewer 调研结论）

对 wave3 全部 37 个非零 `-Os` case（共 388 条残留读）运行 `--register-read-audit` / `--register-read-trace`，并对照 `000-instcombine-after.bc` 快照、终态 `out.ll`、`NOTDEC_TRACE_PAD` 输出及 ELF 反汇编，确认绝大部分 `store` 终结残留读均源自 **GCC `-Os` 栈对齐/16 字节实参槽 `push` 形态未被 `NativeStackPadSlot`（`lib/passes/stack/NativeStackPadSlot.cpp`）覆盖**，共归结为四类正交根因：

### 3.1 四类根因与对应 case

1. **动态 `alloca`/VLA 函数内的已知 `D` 内部调用点补位 `push` 因全局 `no-sp` 被跳过**（`mv` 32/38 读、`install` 56/62 读，合计 ~88 读）：
   - `mv::FUN_b33b` / `install::FUN_c4db`（`copy_internal`）在冷路径 `0xd8ee` 含 VLA（`sub $0x20, %rsp`），导致 `NativeStackAddressAnalysis::stackPointerBefore()` 在后续块返回 `nullopt`（`NOTDEC_TRACE_PAD=FUN_b33b` 报 `call=FUN_9275 D=24 no-sp`、`call=FUN_a11e D=24 no-sp`、`skipped_no_sp=79`）。
   - 实际上 `0xc81f`（`push %r13` → `call FUN_9275`, `D=24`）、`0xcdcd`（`push %r8` → `call FUN_9275`, `D=24`）、`0xce45`（`push %rdi` → `call FUN_a11e`, `D=24`）均为**块内直线 32B outgoing 区 + `add $0x20, %rsp`**，且被调内部函数已有精确 `CalleeInfo.Known && !Variadic && !Escaped && !Incomplete && Bytes == 24`（`24 % 16 == 8`）。
   - `identifyCallsitePads()` 依赖全局 `entry_sp` 跳过它们，而 `identifyClobberedCallsitePads()` 虽然有块内 `ValueDeltaMap` 局部 `@RSP` 追踪，却要求寄存器被标准外部调用 clobber（既放不过 `push %r13`，也放不过内部调用 `FUN_9405`/`FUN_7d23` 之后的 `push %r8`/`push %rdi`）。

2. **16 字节 `long double`（`i80` / `x86_fp80`）栈实参槽的 GCC `-Os` `2×push + fstpt (%rsp)` 分配形态**（`numfmt` ~60+ 读、`df` 4/4 读、`du` 4/5 读、`ls`/`dir`/`vdir` `RDI=2×3=6` 读）：
   - GCC `-Os` 用两条 `push %reg` 替代 4 字节 `sub $16, %rsp` 分配 16 字节 `long double` 栈实参槽，随即执行 `fstpt (%rsp)`（在 `000-instcombine-after.bc` 表现为 `store i80 %st0, ptr (inttoptr (%RSP))`，占 10 字节 `[-16, -6)`）：
     - 例：`numfmt::FUN_6024` `0x6912`（`push %r10; push %r10; fstpt (%rsp); call 3889`）、`0x694c`（`push %rdi; ...; push %rdi; ...; fstpt (%rsp); call __fprintf_chk`）、`0x6b11`（`push %r11; push %r11; fstpt (%rsp)`）、`0x6ba0`（`push %r8; ...; push %r8; ...; fstpt (%rsp)`）、`0x6c97`（`push %rdi; push %rdi; fstpt (%rsp)`）；
     - 例：`df::FUN_7170`（`0x7346`、`0x73a2`）、`du::FUN_67e7`（`0x69b0`、`0x6a1b`）、`ls`/`dir`/`vdir::FUN_cc08`（`0xcdc8`、`0xce2e`）。
   - 关键 IR 形态细节（实测 `000-instcombine-after.bc`）：
     - 由于同块 `load @REG` CSE，两条 `push` 往往**共享同一条 `load i64, ptr @REG`**（`value->hasOneUse()` 为 `false`）；
     - `fstpt (%rsp)` 在该阶段类型为 **`i80`**（或 `x86_fp80`，`storeSize == 10`），完全覆盖第二条 `push`（`[-16, -8)`）并覆盖第一条 `push` 的低 2 字节（`[-8, -6)`），仅留高 6 字节 `[-6, 0)` 为 `long double` ABI 未初始化填充，导致后续 DSE 无法删除第一条 `store i64`；
     - 在 `human_readable`（`df`/`du`/`ls`）中，该 16B 槽常被连续复用于 `call adjust_value; fstpt (%rsp); call __sprintf_chk; call strlen` 后再 `pop %rbx; xor %ebx,%ebx; pop %r12; or $-1,%r12d` 或 `pop %r8; pop %r9` 回收，且 32 位零扩展写（`xor %ebx,%ebx`、`or $-1,%r12d`、`mov -0x180(%rbp),%r9d`）在该层表示为两条 `notdec.partial_write.i64.i32`（offset `0` + offset `32`）。

3. **内部函数调用传递外部 clobber + `noreturn` 省去回收 + 跨 0-stack-arg 调用延迟回收**（22 个 binary 的 `version_etc` 1–2 读小尾、`ls`/`dir`/`vdir::FUN_efb0` `R11=15×3=45` 读、`ln::FUN_6acd` `RDX=19/R10=4`、`pr::FUN_6c53` `RDX=10`、`numfmt::main` `RSI=27`）：
   - **内部函数传递外部 clobber / 透传保留**：`hasPureExternalClobber()`（`NativeStackPadSlot.cpp:1453-1515`）遇到任何内部调用即返回 `false`；实际反汇编与 IR 表明：
     - 许多内部 helper（如 `proper_name_lite`、`mbswidth`、`gnu_mbswidth`、`quotearg_n_style`、`quote_n`）内部调用了标准 libc 外部函数（`dcgettext`/`strlen`/`nl_langinfo`/`wcwidth`/`__ctype_get_mb_cur_max` 等），使寄存器在出口处被外部调用 clobber（其中 `ln::FUN_60f0`/`FUN_5f1a` 与 `numfmt::FUN_5c86` 在返回前仅有一条栈 canary 校验 `sub %fs:0x28, %reg; je ...; call __stack_chk_fail` 写入该寄存器，并无语义返回值）；
     - 另有纯叶函数（如 `ls::FUN_d25f` 对 `R11`、`numfmt::FUN_3889` 对 `RSI`）完全不写该寄存器（`Preserves`），反向追踪应穿透此类保留调用继续上溯；
     - `ls::FUN_efb0::bb_f3be` 的 `push %r11` 上游包含 `__sprintf_chk`、`FUN_c20d`（`MustExternalClobber`）、`FUN_d25f`（`Preserves`）及到达 `entry` 的路径（`R11` 在 x86-64 SysV 中既非 ABI 形参也非返回值/静态链/callee-saved，入口必未定义）。
   - **`noreturn` 调用后省略栈回收**：21 个 coreutils 的 `main` 中 `push %reg; push $0x0; call version_etc; xor %edi,%edi; call exit@plt` 后无 `add $16, %rsp`；`verifyReclaim()`（`1663-1749`）遇到 `call exit@plt` 返回 `false`，但 `defaultNativeExternalPrototypes()` 已登记 `proto->NoReturn == true`，在 `noreturn` 调用处栈帧永久结束，无任何后续可读路径。
   - **跨 0-stack-arg 调用延迟回收**：`ls::FUN_efb0` `0xf3e3`（`call __sprintf_chk; call FUN_76fb (D=0); pop %rax; pop %rdx`）与 `human_readable`（`call __sprintf_chk; call strlen@plt (FixedArgs=1); pop; pop`）中，GCC `-Os` 跨过一个确定不读栈实参的调用再回收 outgoing 区；`verifyReclaim()` 遇到第二个 `CallBase` 一律返回 `false`。

4. **`slotHasOnlyVerifiedReaders()` 的同槽误拒绝与 `numfmt` 12 条 `unobserved` 核查**：
   - `slotHasOnlyVerifiedReaders()`（`2008-2026`）遍历整函数 `LoadsBySlot[slotKey(*sp)]`，只要同偏移处存在其它无关调用点的 `pop`（不在当前调用点的 `verifiedReclaims` 集合内），就误判为存在未验证读者（如 `numfmt::FUN_6024` 偏移 `-400` 被 9 个不同调用点复用），应检查该 `load` 是否可能被当前 `padStore` 到达（或已在 `PendingReclaims` 中标记改写）。
   - **关于 `Os/numfmt` 12 条 `unobserved`（`R8`）的核查结论**：`FUN_6024` 处 `R8.arg` 源于 `bb_6438`（`mov %r8d, -0x170(%rbp); call __fprintf_chk; mov -0x170(%rbp), %r8d; jmp 6f22`）——`FUN_6024` 的栈帧因 `lea -0x130(%rbp)` 传给 `FUN_3c20` 而逃逸，`NativeRegisterDemandAnalysis` 将 `bb_6438` 的逃逸帧 `store` 视为初始观察根生成了 `i32 %R8.arg`，但 rewrite 后 `InstCombine` 清理了死重载导致 `%R8.arg` 变死；这与 pad `push` **不同根**，本单不强行越界修改 `NativeRegisterDemandAnalysis`，仅清理 `numfmt` 中同属本类的 ~94 条 `store` 读（`bb_68ff`/`bb_693a`/`bb_6b06`/`bb_6b89`/`bb_6c76` 及 `main::bb_347b`）。

### 3.2 架构评估

- **不涉及 `Arch2.md` 分析阶段的增减**：全部修改均在既有 `stack-frame-rewrite` Phase 1 的 `NativeStackPadSlot`（`lib/passes/stack/NativeStackPadSlot.cpp`）内完成，属于纯 bug 修复 / 编译器 `-Os` 形态补全，按 `workflow/Reviewer.md` 阶段 D 情况 1 执行审后线性快进合流。

---

## 4. 精确修改规格与工单规划

### 4.1 允许修改的文件白名单

- `include/notdec-bin2llvm/passes/stack/NativeStackPadSlot.h`（如需补 summary 字段，保持现有输出键兼容）
- `lib/passes/stack/NativeStackPadSlot.cpp`（主要参考行号段：L755–768 `run()`、L1389–2175 块内 clobber/layout/reclaim/dead 检查、L2765–2815 `applyRewrites()`、L2855–2975 `runNativeStackPadSlotPhase()`）
- `tests/native_stack_pad_slot_test.cpp`（L1800 末尾追加正/负例单元测试）

禁止修改其他任何 pass 或文件。

### 4.2 实现规格（四项聚焦改动）

1. **模块级只读 `CalleeClobberInfo` 摘要（在 `runNativeStackPadSlotPhase()` 中于 `CalleeStackInfo` 之后计算，不改 IR）**：
   - 对 8 个 caller-saved GP 寄存器集合 `{"RDI","RSI","RDX","RCX","R8","R9","R10","R11"}`，为每个有函数体的内部函数 `G` 计算 3 个 8-bit 掩码（底向上单调不动点，最多 16 轮）：
     - `Preserves`：`G` 内所有指令既不写 `R`（含 `partial_write`），也不包含未保留 `R` 的非 helper 调用（外调/间接调/未保留内部调均清零该位）。
     - `MustExternalClobber`：从 `G` 的所有 `ReturnInst` 反向遍历 CFG，每条可达路径均停在“会 clobber `R` 的调用”（标准外部调用，或已知 `MustExternalClobber[H][R]` 的内部调用），且沿途不存在对 `R` 的语义写，也不到达 `G` 入口（穿透 `Preserves[H][R]` 的内部调用；忽略仅用于 `__stack_chk_fail` 校验的 canary 写）。要求 `G` 至少有一条 `ReturnInst` 且至少见到一次 clobber。
     - `MayExternalClobber`：存在至少一条从 `G` 的某个 `ReturnInst` 反向可达的路径，停在“会 clobber `R` 的调用”（标准外部调用或 `MayExternalClobber[H][R]`），且沿途无对 `R` 的语义写（穿透 `Preserves[H][R]`，忽略 canary 校验写）。
   - **栈 canary 校验写识别（纯局部保守匹配）**：一条 `store @R` 仅当满足下列全部条件时视作 canary 校验写并在 clobber 反向扫描中忽略：
     - 位于某基本块末尾（其后到块尾无对 `R` 的语义读、无真实调用）；
     - 块终结指令为条件 `br` 且两个后继之一是仅调 `__stack_chk_fail`（或直接导向 `__stack_chk_fail`）的 fail 块，另一后继是直接/经 `common.ret` 返回的 epilogue 块（在返回前不再读 `R`）；
     - 写入值来自对 `@FS_OFFSET`（通过 `load @FS_OFFSET` + `+ 40` / `0x28` 的 `load`）的 `sub`/`xor`/`icmp` 计算链（或向该 `sub`/`xor` 提供栈槽 canary 的紧邻加载写）。
   - **外部调用对 `RDX` 的 clobber 规则**：对 `R != "RDX"`，沿用 `isStandardExternalClobber(call)`；对 `R == "RDX"`，额外要求该外部声明在 `defaultNativeExternalPrototypes()` 中有已知原型且 `proto->MaxReturnRegisters <= 1`（或 `proto->NoReturn`），确保不会把可能返回 128 位 `{RAX, RDX}` 的未知外部函数误判为 clobber `RDX`。
   - **在 `hasPureExternalClobber()` 中的消费规则**：
     - 允许 `RDX` 进入候选寄存器检查（`isClobberEligibleRegister` 保留原语义不动，另增辅助 `isClobberCandidateForPush(regName)` 允许 `RDI,RSI,RDX,RCX,R8,R9,R10,R11`）；
     - 反向遇到内部调用 `call G`：
       - 若 `Preserves[G][R]` 为真：穿透继续向前扫；
       - 若 `MustExternalClobber[G][R]` 为真：视为 clobber 停止（`sawClobber = true`）；
       - 若 `MayExternalClobber[G][R]` 为真，**且 `R != "RDX"`，且 `call G` 与 `load @R` 位于同一基本块**（无任何条件分支检验 `G` 返回值，杜绝 discriminated-union 返回寄存器误杀）：视为 clobber 停止（`sawClobber = true`）；
       - 否则返回 `false`（严格保护 `-fipa-ra` 保留与自定义返回寄存器）。
     - 若路径到达函数入口（`pred_empty`）：仅当 `R == "R11"`（非 ABI 参数、非返回值、非静态链、非 callee-saved）时允许继续（仍要求整次搜索 `sawClobber == true`）；其余寄存器到达入口一律返回 `false`。

2. **块内已知 `D` 调用点补位识别（动态 SP 函数的 sound 补齐）**：
   - 在 `identifyClobberedCallsitePads()` 同一块内 `ValueDeltaMap` 扫描中，若 `store` 为 8 字节非 volatile 寄存器 `push`（紧邻 `@RSP -= 8`、`load i64 @REG` 同块无中间写、`REG != SPName`；可含 `CalleeSaved`、`RAX`、`RDX`），且全局 `Addresses.stackPointerBefore(store)` 为 `nullopt`（即全局 `identifyCallsitePads()` 因动态 `alloca`/VLA 跳过了该点）：
     - 跳过 clobber 检查，直接以 `RequireKnownCalleeD = true` 运行 `validateForwardLayout()`（要求所有可达 `CallBase` 均为内部函数且 `info.Known && !info.Variadic && !info.Escaped && !info.Incomplete && info.Bytes % 16 == 8 && info.Bytes == -currentDelta - 8`）+ `verifyReclaim()` + `slotHasOnlyVerifiedReaders()`；
     - 通过后加入 `PendingClobberedPushes`（或单独记入 `PadPushesRewritten`）。

3. **`2×push + store i80/x86_fp80`（16 字节 `long double` 栈实参槽分配形态）**：
   - 在块内 `ValueDeltaMap` 扫描中，当检测到 10 字节 `StoreInst`（`val->getType()->isIntegerTy(80) || val->getType()->isX86_FP80Ty()`，非 volatile/atomic）写到 `currentDelta` 时，回看同一块中紧邻该槽的两次 `-8` 栈推入 `push1`（`delta = currentDelta + 8`，即 `[-8, 0)`）与 `push2`（`delta = currentDelta`，即 `[-16, -8)`）：
     - 两者均为非 volatile/atomic 8 字节 `store i64` 到当时栈顶 `@RSP`，其值来自同块非 volatile `load i64 @REG`（`REG != SPName`，允许两次 `push` 共享同一条 `load @REG`，只要求该 `load` 的全部使用者均为本次要删除的 `push1`/`push2`，删除两个 store 后 `RecursivelyDeleteTriviallyDeadInstructions` 自动删掉该 `load`！）；
     - `push1` 到 `fpStore` 之间在同一基本块内无真实 `CallBase`、无其它 `@RSP` 写、无对 `[-16, 0)` 的其它 `load`/`store`（除 `push2`）、无 `[-16, 0)` 指针逃逸；
     - 从 `fpStore` 前向验证：至少到达一个真实 `CallBase`（`callDelta <= -16 && (-callDelta) % 16 == 0`），调用前无对 `[-16, 0)` 的读或指针逃逸（允许同一 `[-16, 0)` 槽被后续 `store i80/x86_fp80` 再次覆写以复用于连续调用，如 `human_readable` 的 `adjust_value` → `__sprintf_chk`），且调用后通过 `verifyReclaim` 回到 `delta == 0`（或到达 `noreturn` 调用）；
     - 通过 `slotHasOnlyVerifiedReaders` 检验后，将 `push1` 与 `push2` 均加入待删列表（只删两个 `store` 及死 `load`/指针，完整保留两次 `@RSP -= 8` 与 `fpStore`！）。

4. **`verifyReclaim()`、`isRegisterDeadAfter()` 与 `slotHasOnlyVerifiedReaders()` 的 sound 补强**：
   - **`verifyReclaim()`**：
     - 允许在 `delta < 0` 时遇到已知 `noreturn` 外部调用（`proto != nullptr && proto->NoReturn`）直接返回 `true`（须此前未发生非法读/逃逸）；
     - 允许在 `delta <= -16 && (-delta) % 16 == 0` 时跨过最多 3 个**确定 0 栈实参的调用**（内部函数 `Known && !Variadic && !Escaped && !Incomplete && Bytes == 0`，或已知原型非变参外部函数 `FixedArgs <= 6 && ParamSlots.empty()`，或在 `long double` 槽模式下允许紧邻的 `store i80/x86_fp80` 到 `-16` 后再调），继续追踪到最终 `delta == 0` 回收；
     - 对 `[-16, 0)` 的 `long double` 模式，`-16` 和 `-8` 的回收 `pop` 均按 `isDeadPadReclaim` 校验。
   - **`isDeadPadReclaim()` / `isRegisterDeadAfter()`**：
     - 在 `registerFullyOverwritten` 中支持由多个 `notdec.partial_write.i64.*` 共同覆盖全部 `[0, 64)` 位（如 32 位零扩展写的 offset 0 i32 + offset 32 i32）作为完整覆写；
     - 对 `CalleeSaved` 寄存器：在 `isDeadPadReclaim` 中允许进入 `isRegisterDeadAfter(..., /*RequireLocalOverwriteOnly=*/true)`，仅当所有前向路径都在任何读、任何真实调用、任何 `ReturnInst` 之前被**本地全宽覆写**时才判定为死（绝不把外部 clobber 或 `ret` 当成 callee-saved 死亡依据）。
   - **`slotHasOnlyVerifiedReaders()` & 执行顺序**：
     - 在 `FunctionProcessor::run()` 中将 `decideReclaims()` 置于 `identifyClobberedCallsitePads()` 之前或之后均可，更稳妥做法是让 `slotHasOnlyVerifiedReaders(padStore, verifiedReclaims)` 对不在 `verifiedReclaims` 中的同槽 `LoadInst *load`：
       - 若 `load` 对应的 `PopRecord` 已被标 `Rewrite == true`，放行；
       - 否则用 `collectDefs(*sp, *load)` 检查：`!defs.Unresolved && !defs.BlockedByCall && !contains(defs.Stores, &padStore)`（或对 `PopRecord` 检查 `!record->Unresolved && !contains(record->Defs, &padStore)`），确认 `padStore` 不可能到达该无关调用点的 `load` 后放行；其余一律保守返回 `false`。
     - 注意调整 `FunctionProcessor::run()` 顺序：先 `identifyCallsitePads()` → `identifyProloguePad()` → `decideReclaims()` → `applyPairFixpoint()` → 再跑 `identifyClobberedCallsitePads()`（含块内已知 `D` 与 `long double 2×push`），这样 `PendingReclaims` 的最终 `Rewrite` 与 `Defs` 已稳定，既不会互相干扰也不会误伤 `applyPairFixpoint()`！

### 4.3 新增单元测试规格（`tests/native_stack_pad_slot_test.cpp`）

补充至少 8 组正/负例单测，覆盖所有新增逻辑与 soundness 护栏：
1. **正例：动态 `alloca` + 已知 `D=24` 内部调用点（含 callee-saved `push %r13`）**：验证不依赖 clobber 也能消除 pad `push`，保留 3 个栈实参、`@RSP` 更新与 `add $32, %rsp`。
2. **正例：16B `long double` `2×push + store i80`（共享同一条 `load @R8`）+ 连续调用复用 + `pop %rbx; xor %ebx,%ebx; pop %r12; or $-1,%r12d`**：验证两条 `push` store 与共享 `load @R8` 均被消除，`store i80` 与 `@RSP -= 8` 完整保留。
3. **负例：`2×push` 中间有对 `[-16, 0)` 的读或指针逃逸，或 `store i80` 偏移不是 `-16`**：验证保守保留，不改写。
4. **正例：内部 callee `MustExternalClobber`（含栈 canary 校验写 `RDX`）+ `push %rdx` + `call __printf_chk`**：验证穿透 canary 校验写识别 `MustExternalClobber` 并消除 `push %rdx`。
5. **正例：内部 callee `MayExternalClobber` 同块直连 `push %rsi` + `call version_etc` + `call exit`（`noreturn` 省略回收）**：验证消除 `push %rsi` 且保留 `push $0` 与 `exit`。
6. **负例：内部 callee `MayExternalClobber` 经条件分支后才 `push %rsi`（防 discriminated-union 误杀）**：验证保守保留。
7. **正例：`Preserves` 叶函数穿透 + `R11` 入口未定义 + 跨 0-stack-arg 内部调用延迟 `pop %rax; pop %rdx`**：还原 `ls::FUN_efb0` 形态，验证消除 `push %r11`。
8. **负例：callee-saved `pop %rbx` 在 `ret` 前未被本地全宽覆写（或经外部调用未覆写）**：验证保守拒绝；以及未知外部调用后的 `push %rdx`（防 128-bit `{RAX, RDX}` 返回误杀）：验证保守拒绝。

### 4.4 工单拆分

本修复集中在单一文件 `lib/passes/stack/NativeStackPadSlot.cpp`（加头文件与对应单测 `tests/native_stack_pad_slot_test.cpp`），拆为 1 个聚焦工单交给 `dsh` 在 `$WT` 实施，轻量编译只编跑 `native_stack_pad_slot_test`，之后由 Reviewer 审计 diff、编译 `notdec-native-llvm` 并在 wave3 快照上全量复测验证。

---

## 5. 实施与验收记录（阶段二 Reviewer 二次审计与 T2 纠偏）

### 5.1 实施轮次与二次审计纠偏

- **T1（阶段一遗留未提交现场）**：完成第 4.2 节四项主体实现与 11 组单测。Reviewer 接管后执行二次审计与增量复测（`verify-os-store-wave3-all107`，107 Os case 合计 `reads: 388 -> 207`），发现四处实现缺陷导致部分规划目标未生效：
  1. `isStackCanaryCheckWrite` 在进入“紧邻加载写”分支前就无条件拒绝后续对同一寄存器有写/读的语句，且未识别 `early instcombine` 前向替换后 `sub`/`xor` 直接使用 `%saved_canary` 的形态；同时 `blockReturnsWithoutReading` 未拒绝非 helper `CallBase`。
  2. `ls::FUN_efb0::bb_f3be` 的 `pop %rax; pop %rdx` 沿 `bb_f444` 进入内部函数 `FUN_76c2`（在读 `RAX`/`RDX` 前即全宽覆写 `@RAX`/`@RDX`），原 `isRegisterDeadAfter` 遇任何内部调用直接返回 `false`，导致 `ls`/`dir`/`vdir` 各自残留 13 条 `R11` 读。
  3. `numfmt::FUN_6024` 的 `bb_68ff`（`pop %r11; pop %rbx`）与 `bb_6b06`（`pop %r14; pop %r15`）虽已由 `applyPairFixpoint()` 定稿为 `PopRecord::Rewrite == true`（`applyRewrites()` 将直接擦除），但 `isDeadPadReclaim()` 未查询 `PopRecordByLoad`，反而被 `RequireLocalOverwriteOnly` 拒绝。
  4. `numfmt::FUN_6024::bb_6c76` 在 `2×push + store i80` 前方已有 2 个真实栈参推入（`prePush1Delta == -16`），调用 `__snprintf_chk` 后由单条 `add $32, %rsp` 一次性回收；`shifted` 中 `delta` 从 `-16` 直接跳到 `+16 == -prePush1Delta`，被 `verifyReclaim` 的 `delta > 0` 拒绝。
- **T2（聚焦纠偏工单，已审计通过）**：
  - 修改仅限 `lib/passes/stack/NativeStackPadSlot.cpp` 与 `tests/native_stack_pad_slot_test.cpp`（未改 `.h`）：
    1. 重写 `isStackCanaryCheckWrite` 两遍扫描逻辑（区分 Case 1 差值写与 Case 2 紧邻加载写，放行前向替换 `%saved_canary` 且严格约束同块无其他读写/非 helper 调用），并在 `blockReturnsWithoutReading` 拒绝非 helper `CallBase`。
    2. 为 `CalleeClobberInfo` 增加 9 寄存器集合（含 `RAX`）的 `MustOverwriteBeforeRead` 有界前向不动点掩码（复用抽出的 `externalCallClobbersWithoutReadingInfo`），并在 `isRegisterDeadAfter(..., RequireLocalOverwriteOnly=false)` 中消费；`CalleeSaved` 的 `RequireLocalOverwriteOnly` 路径保持严格未放宽。
    3. `isDeadPadReclaim` 通过基本校验后、调用 `isRegisterDeadAfter` 前，若 `PopRecordByLoad[&load]->Rewrite == true` 直接复用并标 `verified`。
    4. `verifyReclaim` / `validateLongDoubleForward` 新增 `ExtraReclaimTargetDelta`（`prePush1Delta < 0` 时为 `-prePush1Delta`），仅在 `@RSP` 常量更新直接从 `prevDelta < 0` 跳至 `ExtraReclaimTargetDelta` 时立即返回 `true`（禁止在 `> 0` 继续执行）。
  - 在 `tests/native_stack_pad_slot_test.cpp` 额外追加 5 组正/负例（覆盖前向替换 canary、`MustOverwriteBeforeRead` 正/负例、pre-pushed `add $32` 整体回收、以及 `PopRecord::Rewrite` 复用）。

### 5.2 验收结果

1. **单元测试与代码规范**：
   - `ninja -C build native_stack_pad_slot_test native_register_stack_test notdec-native-llvm`：exit 0。
   - `./build/bin/native_stack_pad_slot_test`：exit 0（`native_stack_pad_slot_test passed`，原 31 例 + 新增 16 例全过）。
   - `./build/bin/native_register_stack_test`：exit 0。
   - `git diff --check -- lib/passes/stack/NativeStackPadSlot.cpp tests/native_stack_pad_slot_test.cpp logs/20261210-07-coreutils-os-store-clusters-and-tail-wave3-plan.md`：exit 0。
2. **Wave3 Coreutils `-Os` 全量 107 case 增量重跑**（`--start-stage stack-frame-rewrite`，run_id: `verify-os-store-wave3-t2-all107`）：
   - **通过与校验**：`107/107 ok`，`107/107 LLVM 22 verify_ok=true`，`poison_instructions=0`，`unknown_calls` 无新增，**零回退**。
   - **总残留读**：非零 case `37 -> 17`，总读 `388 -> 141`（**`-247`，降幅 63.7%**）；`store` sink 独立剩余仅 16 case / 113 读。
   - **代表性 case 前后对比（`audit_reads`）**：
     - `install`：`62 -> 6`（`-56`，`R8: 34->0, RDI: 21->0, R13: 1->0`）
     - `numfmt`：`106 -> 52`（`-54`，`R10: 16->0, R11: 13->0, RDI: 3->1, RSI: 42->19`；剩余 `R8=32` 含与本类无关的 12 条逃逸帧 `unobserved`）
     - `mv`：`38 -> 6`（`-32`，`R8: 13->0, RDI: 19->0`）
     - `ls` / `dir` / `vdir`：各 `20 -> 3`（`-17×3 = -51`，`R11: 15->0, R9: 2->0`）
     - `cp`：`18 -> 7`（`-11`）；`tsort`：`4 -> 0`；`df`：`4 -> 2`；`du`：`5 -> 3`
     - 1–2 读小尾清零（19 个 case 降至 0）：`b2sum`, `cat`, `chcon`, `chgrp`, `chmod`, `chown`, `cksum`, `comm`, `csplit`, `dd`, `groups`, `head`, `id`, `mktemp`, `sort`, `split`, `sum`, `tac`, `tail`；`wc`：`2 -> 1`，`who`：`3 -> 2`。
     - 说明：`ln`（24）因 `FUN_5f1a` 内对返回 `{RAX, RDX}` 的 `FUN_5230` 调用路径上非所有路径均 clobber `RDX`（仅 `MayExternalClobber`，规则对 `RDX` 严格禁用 `May` 以防 128-bit 返回误杀）保持 `24`；`pr`（11）的 `FUN_6afd` 经核对为 `FUN_6afd` 递归调用后的真实 `vararg` 栈实参 `push %rdx`，非补位槽。
3. **`O2`/`O3` 抽检与 `fortune` 双架构校验**（run_id: `verify-os-store-wave3-t2-o2o3`）：
   - `O2`/`O3` 抽检 12 case（`ls,dir,vdir,b2sum,cksum,split`）：`12/12 verify_ok=true`，`ls/dir/vdir` `6 -> 2`，`O2/O3` `b2sum`/`cksum` 与 `O2/split` `2 -> 0`。
   - `fortune-x86_64`：`reads=0`，LLVM 22 verify 通过；`fortune-i386`：`reads=11`，LLVM 22 verify 通过。
4. **真实 IR 语义抽检**：
   - `ls::FUN_efb0` 签名由 `(i64 %RDI.arg, i64 %R11.arg)` 收敛为 `(i64 %RDI.arg)`，`bb_f3be` 消除了冗余 `push %r11` 与全部 13 条衍生 `R11` 读，真实栈实参 `%RAX` 存储完整保留；
   - `mv::FUN_b33b` 调用 `FUN_9275`/`FUN_a11e`、`install::FUN_c4db` 调用参数类型化完整，零 `notdec.unknown`；
   - `numfmt::FUN_6024::bb_6c76` 仅消除了 `long double` 分配双 `push`，前序两条真实栈参（`%RSI`/`%RAX`）与 `store i80` 实参均完整保留。

### 5.3 变基合流与 T3 / T4 最终收尾（基于 `main` `244aeac`）

1. **变基重移植与冲突消解（T3）**：
   - `bbae8f6`（`20261210-05`）先于本分支合入 `main`，新增 `identifyFp80DoublePushPads`、`canStoreReachLoadWithoutOverwrite`、`isRegisterDeadAfter` worklist、`MustCallExternal` 与共归纳 `CandPush`/`CandPop` 不动点。
   - Reviewer 将 `fix/os-store-clusters-wave3` 重置回 `main`（`244aeac`），委派 `dsh` T3 基于最新 `main` 无重复移植 T1/T2 全部增强，并与 `bbae8f6` 的共归纳/可达性逻辑融合（107 Os case 进一步降至 `90` 读、`unobserved=0`，`O2/O3` `ls,dir,vdir` 降至 `2/1`）。
2. **`O2/date` 回退定位与 T4 修复**：
   - T3 后 `O2`/`O3` 抽检（20 case）发现 `gcc13/O2/date` 由 `0` 回退至 `54`（`R10=54`，`FUN_d7f0::bb_e6a4` 的补位 `push %r10` 未被消除并沿 `FUN_9380 -> FUN_92a0 -> FUN_66f0` 传播）。
   - 根因：`bb_e6a4` 的 4 条前驱均先调用 `FUN_9380`，而 `FUN_9380` 内部顺序为 `call @fwrite -> call @FUN_92a0 -> ret`（`FUN_92a0` 自身为 `MayExternalClobber(R10)`）；`scanClobber(..., mayMode=false)` 在 `R10` 处遇到既非 `Preserves` 又非 `MustExternalClobber` 的 `@FUN_92a0` 即停步，未能继续上溯看到紧邻其前的 `@fwrite`。
   - 委派 `dsh` T4 在 `lib/passes/stack/NativeStackPadSlot.cpp`（`scanClobber`、`!mayMode` 分支）中对非 ABI 返回寄存器（`reg != "RDX"`）允许穿过 `(info.MayExternalClobber & bit) != 0` 的尾随内部调用继续回溯（不提前置 `sawClobber`、`RDX` 与 `May==0` 纯写调用仍严格停步、`hasPureExternalClobber` 不变），并在 `tests/native_stack_pad_slot_test.cpp` 追加 `testMustClobberWithTrailingMayClobberInternalCall` 与 `testMustClobberTrailingPureWriteLeafKept` 2 组正/负例。
3. **T4 最终验收结果**：
   - **构建与单测**：`ninja -C build notdec-native-llvm native_stack_pad_slot_test native_register_stack_test` exit 0；`native_stack_pad_slot_test` 58/58 通过（输出 `native_stack_pad_slot_test passed`）；`native_register_stack_test` exit 0（输出 `native_register_stack_test passed`）；`git diff --check` 无输出 exit 0。
   - **Wave3 Coreutils `-Os` 全量 107 case**（`--start-stage stack-frame-rewrite`，`verify-os-store-wave3-t4-all107`）：
     - `ok=107 failed=0 timeout=0 verify_ok=107 unknown=3 poison=0`；
     - 总残留读 `388 -> 90`（`-298`，`-76.8%`），`audit_unobserved`: `12 -> 0`，**0 回退**，**34 个 case 改善**（`numfmt 106->20`, `install 62->2`, `mv 38->2`, `ls/dir/vdir 20->3`, `cp 18->1`, `df 4->2`, `du 5->3`, `basenc 6->4`, `tsort 4->0`, `who 3->1`, `b2sum/cat/chcon/chgrp/chmod/cksum/csplit/dd/head/id/mktemp/split/sum/tail 2->0`, `chown/comm/groups/sort/tac/users 1->0`, `pr 11->10`, `wc 2->1`）。
   - **`O2`/`O3` 20 case 校验**（`verify-os-store-wave3-t4-o2o3`）：
     - `ok=20 failed=0 timeout=0 verify_ok=20 unknown=0 poison=0`，**0 回退**；
     - `gcc13/O2/date` 恢复 `54 -> 0`；`O2/{stat,test,[}` 保持 `30/32/32`、`O3/{stat,test,[}` 保持 `15/26/26`；`O2/{ls,dir,vdir}` 改善至 `2`、`O3/{ls,dir,vdir}` 改善至 `1`、`O2/O3 {b2sum,cksum,split}` 与 `O3/date` 均为 `0`。
   - **`fortune` 双架构 + LLVM 22 verify**：`fortune-x86_64` `reads=0` verify OK；`fortune-i386` `reads=8` verify OK。
   - **真实 IR 语义抽检**：`O2/date` 中 `FUN_66f0` 恢复为 `i64` 返回、`FUN_92a0`/`FUN_9380` 恢复为 `void`、`FUN_d7f0` 调用 `@__snprintf_chk` 完整保留前 5 栈实参与 `%R9.vararg.or659`；`Os/ls` `FUN_efb0` 签名为 `(i64 %RDI.arg)` 无 `R11` 读且保留 `@__sprintf_chk`/`@FUN_76fb`；`Os/df` `FUN_5e9d` 保留 `i80 %"stack+8.arg"` 与 `x86_fp80` x87 指令链；`Os/install` 与 `Os/mv` 保留 `@exit`/`@_exit`/`@__cxa_atexit`，零 `notdec.unknown`。
