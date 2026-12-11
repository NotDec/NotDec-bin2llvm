# 20261211-06 coreutils 动态栈对齐与 `RSP.entry` 残留读

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave5-gcc13-all107-4ddd750`（commit `4ddd750`）
- **问题类别**：函数入口残留单条 `%RSP.entry = load i64, ptr @RSP`（如 `Os/wc FUN_7b5f` 的 `and rsp, -32` 动态栈对齐及 `O2/O3` 下 `ls`/`dir`/`vdir`/`cp`/`install`/`mv`/`mkdir`），属于 `stack-frame-rewrite` 栈帧模式识别缺失的真实 bug。
- **受影响范围**：11 个 case、各 1 条 `RSP.entry` 残留读（共 11 条）。
- **建议分支名**：`fix/coreutils-rsp-entry-dynamic-align`

## 1. 问题现象与关键指标

- 代表性 `audit.txt` 摘要：
  - `gcc13/Os/wc`：`reads=1 entry=1 range_entry=0 | sinks: address=1 control=1 external=1 store=1 | units: RSP=1`
    - `FUN_7b5f` 入口：`%RSP.entry = load i64, ptr @RSP` 后接 `add %RSP.entry, -48`、`and %0, -32`、`add %1, -16360`（32 字节动态栈对齐）。
  - `gcc13/O2/ls`（与 `O2/dir`、`O2/vdir` 同构）：`FUN_8280:%RSP.entry`（`sinks: store`）。
  - `gcc13/O2/mkdir`：`FUN_e4b0:%RSP.entry`（`sinks: store, address`）。
- 受影响 case 列表（11 个，每个均含 1 条 `RSP` 读）：
  - `gcc13/Os/wc`
  - `gcc13/O2/dir`, `gcc13/O2/ls`, `gcc13/O2/vdir`, `gcc13/O2/mkdir`
  - `gcc13/O3/dir`, `gcc13/O3/ls`, `gcc13/O3/vdir`, `gcc13/O3/cp`, `gcc13/O3/install`, `gcc13/O3/mv`

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
OUT=/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave5-gcc13-all107-4ddd750/cases/gcc13/Os/wc/out.ll

# 1. 查看终结 sink / unit 审计
"$TOOL" "$OUT" --register-read-audit

# 2. 追踪 RSP.entry 寄存器读
"$TOOL" "$OUT" --register-read-audit --register-read-trace 'FUN_7b5f:%RSP.entry'

# 3. 复现单 case 增量 lifting（从 stack-frame-rewrite 快照重跑）
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts Os --cases wc \
  --run-id repro-rsp-entry-wc --jobs 1 --start-stage stack-frame-rewrite
```

---

## 3. Reviewer 根因分析与全量 11 个 Case 归类

对照反汇编、`/sn640/NotDec-bin2llvm-Bench/snapshots/coreutils/gcc13/*/stages/000-instcombine-after.bc` 与 `out.ll`，11 个含 `RSP.entry` 残留读的 case 实际包含 **4 类子根因**：

| 子类 | 受影响 Case（数量） | 根因定位 | 处理结论 |
|---|---:|---|---|
| **A. 动态栈对齐（`and rsp, -32` + 栈探测）** | `Os/wc` `FUN_7b5f`（1） | 序言 `push rbp; mov rsp, rbp; push r15..rbx; and $-32, %rsp; sub $0x1000, %rsp; orq $0, (%rsp)`（×4）。`NativeStackAddressAnalysis`（`lib/passes/stack/NativeStackAddress.cpp:499-514`）已将该 `and` 指令建模为 `RelativeStackPointer(Base=%and, Offset)`，但 `rewriteFunctionStackAccesses`（`lib/passes/stack/NativeStackFrame.cpp:530-534, 570-574`）只局部化 `EntryStackPointer` 且 `Offset < 0`，导致整个对齐帧（含栈 canary `0x3ff8(%rsp)` 与局部缓冲 `lea 0x20(%rsp), %r14`）完全未局部化。 | **本单修复**：在 `NativeStackFrame.cpp` 中为单一可证局部动态对齐基址生成独立 `notdec_stack.aligned` alloca，并在 `NativeStackAddress.cpp` / `NativeStackCanaryCleanup.cpp` 同步识别。 |
| **B. 帧尾越界哨兵指针（`lea 0x3f(%rbp)` → `add %RSP.entry, 55`）** | `O2/ls`, `O2/dir`, `O2/vdir`, `O3/ls`, `O3/dir`, `O3/vdir`（6，均为 `abmon_init`） | GCC 归纳变量优化将局部数组 `abmon[12][128]`（`-0x640(%rbp)`）的循环结束哨兵算为 `&abmon[0][127] + 12*128 = +0x3f(%rbp) = RSP.entry + 55`。因 `Offset = +55 >= 0`，`rewriteFunctionStackAccesses` 跳过该整数地址，**导致真实语义错误**：循环体中把 `notdec_stack.native` 地址与 `RSP.entry + 55` 做 `icmp eq` 与 `sub`（跨基址比较永不相等、差值错误）！ | **本单修复**：在 `NativeStackFrameCleanup`（已有 `notdec_stack.native` 后）对仅作为 `notdec_stack.native` 指针 `icmp`/`sub` 哨兵的 `add %RSP.entry, +C`（`C >= 0`）改写为非 `inbounds` 的 `gep + ptrtoint`。 |
| **C. 运行时动态 `alloca(n)` / VLA（`copy_internal`）** | `O3/cp`, `O3/install`, `O3/mv`（3，均为 `FUN_ed10`） | 反汇编与 IR（`bb_11662..bb_11677`）证实为真实的 C 运行时变长 `alloca(size)`（`sub $4096, %rsp` 动态探测循环 + `sub %dyn, %rsp` + `memcpy`），无法静态转为固定 `[N x i8]` alloca。 | **本单不改（合理边界）**：动态 VLA 需要独立的运行时 `alloca` 识别，不属于静态/对齐帧 bug。 |
| **D. 尾跳转进入变参函数（`leave; jmp b090`）** | `O2/mkdir` `FUN_e4b0`（1） | 原 wave5 快照建于 `5c1c6d0` 之前，`NativeStackAddressAnalysis` 当时未跟踪 `RBP`；`5c1c6d0` 已在 `main` 补齐 `RBP` 跟踪。本单重建后顺带复查该 case 变化（不越界改变参尾跳架构）。 | **复查记录**：不扩 scope。 |

**架构评估**：以上改动全部位于现有 `stack-frame-rewrite` / `NativeStackFrameCleanup` / `NativeStackAddress` / `NativeStackCanaryCleanup` 内，**不涉及 `Arch2.md` 分析阶段增减**，属于纯 bug 修复路径（阶段 D 情况 1）。

## 4. 修复规划与 Soundness 护栏

### 允许修改的文件白名单
- `lib/passes/stack/NativeStackFrame.cpp`（核心逻辑：Lines 497–738、915–988）
- `lib/passes/stack/NativeStackAddress.cpp`（`isNativeStackAlloca`：Lines 84–87）
- `lib/passes/stack/NativeStackCanaryCleanup.cpp`（`stackAllocaPointer` / `nativeFrameConstantOffset`：Lines 421–425、2072–2077）
- `tests/native_register_stack_test.cpp`（新增正/负例单元测试）

### 方案 A：动态栈对齐帧局部化（`notdec_stack.aligned`）
1. 在 `rewriteFunctionStackAccesses` 中识别满足以下全部护栏的单一对齐基址 `Base = and(StackVal, Mask)`：
   - `Mask` 为合法 2 的幂对齐掩码（`isStackAlignmentMask`，对齐粒度 `A = 0 - uint64_t(mask)`，取 `Align(std::clamp<uint64_t>(A, 16, llvm::Value::MaximumAlignment))`）；
   - `StackVal` 经 `addresses.addressForIntegerValue` 解析为 `EntryStackPointer` 且 `preAlignOffset <= 0`；
   - 函数内不存在已有的 `notdec_stack.aligned` alloca，且最多只有 **1 个** 存在局部访存/整数地址的对齐 `And` 基址（超过 1 个则整体保守跳过）；
   - 所有已局部化或待局部化的 `EntryStackPointer` 偏移均满足 `offset >= preAlignOffset`（保证对齐帧 `[Base + alignedLow, Base)` 严格位于 `EntryStackPointer` 帧下方、绝不重叠）；
   - 对该 `Base` 的所有 `IntToPtrInst` 指针访存均满足 `Offset < 0` 且 `*size <= bytesBelowBase`；若存在任意针对该 `Base` 且 `Offset >= 0` 的 `IntToPtrInst` 访存，则**整函数放弃**该对齐帧改写（`docs/MatchingCompiler.md` 全有或全无原则）；
   - 整数地址跳过 `valueFeedsStackPointerStore` 或向 `RelativeStackPointer(Base, Offset >= 0)` 传播的值；
   - 创建 `%notdec_stack.aligned = alloca [alignedSize x i8], align A`，调用 `attachNativeFrameKeepAlive`，用 `createStackFramePointer` + `ptrtoint` 重写所有指针与整数地址。
2. 命名隔离与下游协同：
   - 命名为 `notdec_stack.aligned`（不以 `notdec_stack.native` 开头），因此 `findNativeStackFrameAlloca` 与 `RegisterSummarySupport::nativeFrameOrigin` 继续只认单一 `notdec_stack.native`，不触发 `Ambiguous`；
   - 在 `NativeStackFrame.cpp`（`stackAllocaPointer` / `stackAllocaBase` / `cleanupStackAllocaAccesses`）、`NativeStackAddress.cpp`（`isNativeStackAlloca`）与 `NativeStackCanaryCleanup.cpp`（Lines 424、2074）同步识别 `notdec_stack.aligned`，使对齐帧内的栈探测死 load 与栈 canary 能被正常清理。

### 方案 B：帧尾越界哨兵整数地址改写（`add %RSP.entry, +C`, `C >= 0`）
1. 仅在 `existingFrame.Storage != nullptr`（即 `runNativeStackFrameCleanup` 阶段，已有 `notdec_stack.native` 且寄存器 SSA 已完成）启用；
2. 对满足 `EntryStackPointer`、`Offset >= 0` 且 `!valueFeedsStackPointerStore` 的整数指令 `I`，要求其所有传递使用（穿透 `PHINode`、`SelectInst`、常量 `Add`/`Sub`，以及写入未逃逸的精确 `notdec_stack.native` 槽 GEP 再从同槽 GEP `LoadInst` 读出）的**全部终结使用**均为 `ICmpInst` 或 `BinaryOperator(Sub)`，且另一操作数可证明派生自 `storage`（`PtrToIntInst` of `storage` GEP → 常量 `Add`/`Sub` → `PHINode` 非自环入边 → 同槽 `LoadInst` 回溯 `StoreInst`）；且至少存在 1 个此类终结使用；
3. 只要遇到任意 `IntToPtrInst`、`CallBase`、`ReturnInst`、非槽 `StoreInst` 或与非帧值的比较/相减，立即保守拒绝（绝不误伤调用方栈参数或 `va_start` `overflow_arg_area`）；
4. 改写时使用**非 `inbounds`** `builder.CreateGEP(i8Ty, storage, Offset - frameLow)` + `CreatePtrToInt`，修复 `abmon_init` 的跨基址指针比较/相减语义错误并消除 `%RSP.entry`。

### 单元测试规格（`tests/native_register_stack_test.cpp`）
1. 正例：`and rsp, -32` + `sub rsp, 64` + 局部 load/store/`lea` + `lea -8(rbp), rsp` 尾声 → 生成 `notdec_stack.aligned`（`align 32`），`runNativeStackFrameCleanup` 后无 `@RSP` 读；
2. 正例：`notdec_stack.aligned` 内的栈 canary 检查可被 `runNativeStackCanaryCleanup` 完整清理；
3. 负例：`EntryStackPointer` 存在低于 `preAlignOffset` 的偏移（如 `and(EntrySP - 16, -32)` 且访问 `EntrySP - 32`）→ 必须保守跳过对齐帧改写；
4. 负例：对齐基址存在 `Offset >= 0` 的 `inttoptr` 访存 → 必须整体放弃对齐帧改写；
5. 正例：已有 `notdec_stack.native`，`add %RSP.entry, 55` 存入帧槽并在循环中仅与 `notdec_stack.native` 指针做 `icmp eq` 与 `sub` → `runNativeStackFrameCleanup` 改写为非 `inbounds` GEP + `ptrtoint` 并消除 `@RSP` 读；
6. 负例：`add %RSP.entry, 8` 被 `inttoptr` 解引用或作为 `call` 实参传出 → 绝不可改写。

### 工单拆分
- **工单 T1**（单工单聚焦实施）：在 `$WT` 内按上述白名单实现方案 A + 方案 B 及 6 项单测，编译运行 `native_register_stack_test`，并编译 `notdec-native-llvm` 对 `gcc13/Os/wc` 与 `gcc13/O2/ls` 做增量重跑验证（`--start-stage stack-frame-rewrite` + LLVM 22 `llvm-as`/`opt -passes=verify` + `--register-read-audit`）。

---

## 5. 实施与验收结果（2026-12-11）

### 5.1 工单与审计记录
- **T1**（`dsh` session `/tmp/dsh-rsp-align-t1.jsonl`，`exit=0`，`completed`）：在白名单 4 个文件内完成方案 A（`notdec_stack.aligned` 动态对齐帧局部化及下游识别）、方案 B（`isFrameRelativeSentinel` + `isDerivedFromNativeFrame` 帧尾越界哨兵改写）与 6 项正/负例单测。
- **二次审计纠偏 T1b**（`dsh` session `/tmp/dsh-rsp-align-t1b.jsonl`，`exit=0`，`completed`）：Reviewer 逐行审查 `git diff` 发现两处边界 bug 并即刻纠偏：
  1. `reachingStoresToSlotLoad` 在 `load` 为基本块首指令（`item.From->getIterator() == block->begin()`）或空块时对 `begin()`/`end()` 做 `std::prev` 存在 UB → 新增 `skipScan` 守卫，直接跳过本块扫描转入前驱块遍历；
  2. `attachNativeFrameKeepAlive(function, *alignedStorage)` 原先在 `alignedRewritten == 0` 检查之前调用，可能导致空对齐帧无法 `eraseFromParent` → 移入 `else` 分支与 `entryEligible` 对齐。

### 5.2 单元测试验证
- `ninja -C build native_register_stack_test && ./build/bin/native_register_stack_test`：退出码 **0**（全部 73 项通过，含新增 6 项动态对齐与帧尾哨兵正/负例）。

### 5.3 Bench 增量复现与 LLVM 22 Verify 对比
全部从 `000-instcombine-after.bc` + `--start-stage stack-frame-rewrite --config /sn640/NotDec-bin2llvm-Bench/configs/default-pipeline.json` 独立复测，均通过 LLVM 22 `llvm-as` + `opt -passes=verify`（退出码均为 0）：

| Case | 修复前 `RSP` 读 / 总读 | 修复后 `RSP` 读 / 总读 | LLVM 22 verify | 备注 |
|---|---:|---:|---|---|
| `gcc13/Os/wc` | 1 / 1 | **0 / 0** | OK (0) | 方案 A 命中：`FUN_7b5f` 生成 `notdec_stack.aligned` (`[16384 x i8], align 32`)，栈 canary 与栈探测死 load 均清理干净 |
| `gcc13/O2/ls` | 1 / 2 | **0 / 1** | OK (0) | 方案 B 命中：`FUN_8280` `add %RSP.entry, 55` 改写为非 `inbounds` GEP (`+1823`)；剩余 1 条为基线既有 `R14` |
| `gcc13/O2/dir` | 1 / 2 | **0 / 1** | OK (0) | 同 `O2/ls` |
| `gcc13/O2/vdir` | 1 / 2 | **0 / 1** | OK (0) | 同 `O2/ls` |
| `gcc13/O3/ls` | 1 / 1 | **0 / 0** | OK (0) | 方案 B 命中，总读清零 |
| `gcc13/O3/dir` | 1 / 1 | **0 / 0** | OK (0) | 方案 B 命中，总读清零 |
| `gcc13/O3/vdir` | 1 / 1 | **0 / 0** | OK (0) | 方案 B 命中，总读清零 |
| `gcc13/O2/mkdir` | 1 / 20 | **0 / 18** | OK (0) | 叠加基底 `5c1c6d0` 后 `RSP` 与 `R12` 读均归零 |
| `gcc13/O3/cp`, `install`, `mv` | 各 1 | 保留（未改） | — | `FUN_ed10` (`copy_internal`) 为真实 C 运行时 `alloca(n)` VLA 动态栈分配循环，属合理边界 |

### 5.4 真实 IR 语义抽检
- **`Os/wc` `FUN_7b5f`**：入口生成 `%notdec_stack.aligned = alloca [16384 x i8], align 32`，向 `FUN_5411`（`read` 包装）传入 `notdec_stack.aligned + 32` 与长度 `16320`，与反汇编 `lea 0x20(%rsp), %r14; mov $0x3fc0, %edx` 完全一致；`__stack_chk_fail` 已清零，无 `%RSP.entry` 残留。
- **`O2/ls` `FUN_8280`**：`bb_82fb` 中原 `%unique_6b00_884 = add i64 %RSP.entry, 55` 改写为 `%notdec_stack.native.sentinel.ptr3901 = getelementptr i8, ptr %notdec_stack.native, i64 1823`（`55 - (-1768) = 1823`，非 `inbounds`）+ `ptrtoint`，修复了循环体 `icmp eq` 与 `sub` 原本跨 `notdec_stack.native` / `%RSP.entry` 基址比较的真实语义错误。
