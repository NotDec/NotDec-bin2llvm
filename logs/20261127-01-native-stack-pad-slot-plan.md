# native 栈对齐补位槽（stack pad slot）识别与消除计划

## 用户原始 prompt

> 仅关注这种栈对齐的push操作吧。思考是不是在前面lifting的过程中识别更合适？专门识别这种栈
> 对齐操作。首先，去看看LLVM源码里面，在需要对齐的时候会生成什么样的指令。怎么判断某个函数
> 是不是需要再push8字节。然后思考怎么在二进制中识别出这种模式和逻辑。
> 先讨论，不要直接开始改。

> 在序言和尾部的栈调整，一般就是调整当前栈空间的实际大小，使得对齐16字节。那其实感觉不太需
> 要管。现在要做的就是，在具体调用时，如果因为栈上传参而没有对齐，以及，不要的参数 pop 到
> 不用的寄存器中，特别是后者，这里识别得还不到位，导致会出问题。怎么样能够很好地判定后者这
> 里 pop 到的寄存器是不用的呢？……要不在寄存器分析之前单独找到这种情况，然后把对应的 pop 改
> 成对 RSP 的直接操作？

> 另外还有一个问题，"最多在审计里多一条 load RAX 不影响正确性？"这个可能也不太对，因为我们
> 当前寄存器分析的是各种使用关系……所以如果能识别出补位槽的话，其实可以同时使得前面的 rax
> 和后面的比如 R10 都能够去掉变成纯的rsp操作？这里还有一个点，就是可以从这个寄存器当前是否
> 有用，这个点入手吗？但是可能还是识别补位槽更容易一些，而且更直接一些吗？

> 那么怎么样去识别补位槽呢？另外，对于之前比如 push 0 这个参数，后面对应也会有一个 pop 寄存
> 器，把这个 0 消除掉，这种也不算是补位槽了，这种需要怎么处理吗？

> 仅讨论，不要改动代码，不要直接开始做。

> 不需要再做这种验证了，就单独前面搞个独立 pass 吧。

## 计划

1. 固化"栈对齐账本"模型与判据（第 1、2 节）。
2. 新增 pass 模块 `NativeStackPadSlot`（`.h`/`.cpp` + summary + 单元测试），挂在
   `runNativeStackFrameRewrite` 之前。
3. 第一阶段只统计不改写（`Rewrite=false`），在 hexx64 上量收益。
4. 第二阶段做精确改写：序言补位 + 内部 callee 的调用点补位 + 回收侧死写。
5. 第三阶段再评估未知外部 callee 与变参调用（第一版默认跳过）。
6. 验证：ctest、fortune、hexx64 audit 数字、Bench2 对拍、性能对比。

## 0. 术语

- **outgoing 区**：调用点为传栈参数而推下去/预留的字节区，实参从 `[sp_call+0]` 起排列。
- **补位槽（pad slot）**：只为满足 16 字节对齐而存在的 8 字节槽，不是参数、不是局部变量，
  值恒为 don't care。
- **回收**：调用后把 outgoing 区还回去的指令，形态是 `add $N,%rsp` 或 `pop <reg>`。
- **D**：某个调用点实际传给栈的字节数。
- 其余术语沿用 `Terms.md`：寄存器读、`LiveOut`、`LiveIn`、`MayUseEntry`。

## 1. 账本模型（本次讨论的结论）

x86-64 SysV 下唯一的硬约定：**执行 `call` 时 RSP ≡ 0 (mod 16)**。

序言负责让函数体里 RSP 恒 16 对齐，于是每个调用点的 outgoing 区必须是 16 的倍数：

```text
outgoing 区 = D + pad
pad = alignTo(D, 16) - D  ∈ {0, 8}
pad ≠ 0  ⟺  D ≡ 8 (mod 16)          （即栈槽个数为奇数）
pad 槽地址 = [sp_call + D]           （紧贴最后一个实参之上）
```

两种还债方式（都在 `call` 点被检查，其余时刻不管）：

| 方式 | 形态 | 例 |
|---|---|---|
| 常数凑数 | 余数折进 `sub $N` 的立即数，或单独的 `sub $8` | FUN_334770 的 `sub $0x9a8`（2472 ≡ 8） |
| 掩码清零 | `and rsp,-N` + 强制帧指针，余数问题一次性消失 | `_Alignas(32)` 函数的 `and $-32,%rsp` |

LLVM 侧源码依据：`PrologEpilogInserter.cpp:1131-1141`（StackAlign=16 与 `alignTo`）、
`X86FrameLowering.cpp:1792-1794`（`NumBytes = StackSize - CalleeSavedFrameSize`）、
`X86FrameLowering.cpp:3815`（调用点 `alignTo(Amount, 16)`）、
`X86FrameLowering.cpp:323-346`（剩余量正好一个 slot 时发 `push`/`pop`，压栈侧操作数标 `Undef`）。

### 实测证据（hexx64.so）

FUN_334770：

- 序言 `push rbp,r15,r14,r13,r12,rbx`（6×8=48）+ `sub $0x9a8`（2472）→ T=2520 ≡ 8 (mod 16)；
- 尾声 `lea -0x28(%rbp),%rsp` + 6 个 `pop`，完全对称，**没有独立的对齐指令**；
- 0x3396a8 `push %r10`（补位）+ 0x3396b3 `push $0x0`（第 7 个参数）+ 0x3396c7 `call 329c70`
  → D=8，补位槽 = `[sp_call+8]`；
- 回收在独立块 0x337a55：`pop %r10`（弹参数槽）+ `pop %r11`（弹补位槽），由 0x3396cc `jmp`
  和 0x337a50 fall-through 共用；
- 同一 callee 的另一个调用点 0x337a31 用的是 `push %r14` 而不是 `%r10` → **压的值是
  don't care**，寄存器身份不可作为判据。

序言侧也存在独立补位：0x36cee 处 4 个 callee-saved push（32 ≡ 0）+ `push %rax`。

全库形态统计（`objdump -d`）：

```text
sub $0x8,%rsp  1664      add $0x8,%rsp  1527      （主流：add/sub 形态）
push %r10        16      push %r11        19      （push 形态是少数）
push %rax       179      push %rdx        35
```

## 2. 二进制形态清单

| 位置 | 形状 | 是否要治 |
|---|---|---|
| 序言 | 余数折进 `sub $N` 立即数 | 否：没有额外 store |
| 序言 | `push %rax`（或任意死寄存器） | **是**：产生寄存器读 + 栈槽 store |
| 调用点 | `sub $8,%rsp` / `add $8,%rsp` | 否：本来就是纯 SP 操作 |
| 调用点 | `push <死寄存器>` 作补位 | **是**：同上 |
| 调用点 | `pop <寄存器>` 回收补位槽 | **是**：虚假寄存器写 + 一次无意义 load |
| 调用点 | `pop <寄存器>` 回收**参数**槽（`push $0` 之后） | **是**：不是补位，但回收仍是死写 |

## 3. 为什么现有机制吃不掉（已读代码确认）

`NativeStackFrameRewrite` 只本地化 `EntryStackPointer` 且 `Offset < 0` 的访问
（`NativeStackFrame.cpp:528-534`），补位槽在 entry-SP 下正是负偏移，会被整成
`notdec_stack.native` 上的一格；GEP 按 offset CSE（`645-655`），所以"同一个槽"共用一个指针值。

- **序言补位**：`store (load @RAX), [native-k]` 无人 load → `stackAllocaStoreIsLoaded` 为假
  → 分类为寄存器 spill（`valueIsRegisterSpill`，`766-780`）后按普通活性规则删除
  （`974`）。**会被删，但是**——
- **调用点补位**：回收的 `pop` 从同一 native offset 读，指针值相同 → 永远"被 load"
  → store 永不删除。
- **时机问题**：`runNativeStackFrameCleanup` 在 `NativeRegisterElimination.cpp:449`，
  即第一次 summary（232）、第二次 summary（283）、elimination（309）**全部之后**。
  所以序言补位那对 `load @RAX` + store 在 summary 和活跃性期间一直是存在的。

结论：序言补位和调用点补位都必须在 summary **之前**处理，而且要作为**独立的槽级判定**，
不能依赖 late cleanup。

## 4. 判据

### 4.1 补位槽（Rule A，作用于 store 侧）

四层，从硬到软：

- **L0 账本约束**：只可能在两处——调用点 `[sp_call + D]`（且 `D ≡ 8 (mod 16)`）、序言
  `[entry_sp − (callee-saved 字节 + 8)]`。
- **L1 位置**：D 的来源决定精度。

  | callee | D 来源 | 精度 |
  |---|---|---|
  | 内部、非变参、栈地址不逃逸 | `appendInternalStackParams` 已算出（`RegisterSignatureSlots.cpp:392-437`） | 精确 |
  | 已知 prototype 的外部 | prototype | 精确 |
  | 未知外部 / 变参 | 不可知 | 走 L3 |

- **L2 不可观察性**：槽必须不在数据流里——(a) 没有把它当值读的 load（或 load 只喂一个死写）；
  (b) 没有第二个 store 写它（防止它其实是局部变量槽，见 LLVM `k` 例）；
  (c) 地址没被取走。
- **L3 值来源（兜底）**：store 的值是"上一个 call 之后没被写过的 caller-saved 寄存器读"
  → garbage。只对未知外部 callee 使用，必须计入警告。

### 4.2 回收侧死写（Rule B，作用于 load 侧）

> 如果这个槽里存的**不是 `@REG` 自己的旧值**，那么 `@REG` 在 pop 处必然是死的。

```text
%v = load [slot]                      %v 只有一个使用者（下面的 store）
store %v, @REG                →       RSP += 8
RSP += 8
```

- 槽里是常量（`push $0` → `pop %r10`）→ 改写；
- 槽里是别的寄存器（`push %r14` → `pop %r11`）→ 改写；
- 槽里是同寄存器（`push %r10 ... pop %r10`）→ **跳过**（真 spill/restore）。

`push $N` 那条 store 本身**原样保留**（它是真参数）。

**必要条件（逃逸检查）**：push 到 pop 之间，只要有指针指向这块 outgoing 区（作为实参传给任何
call），就放弃。理由见第 8 节 sret/out-param。这与 `NativeStackFrameCleanup` 的
`collectEscapedStackAllocas` / `EscapedFrameStoresKept` 是同一个概念。

### 4.3 为什么不用"寄存器是否活"当主判据

- push 侧：`push %reg` 只**读**寄存器，活值也能占位（`push %r14`、`push %rax` 当参数）。
  "寄存器死"既不必要也不充分。
- pop 侧：活性是全局性质，被调用副作用模型和不可达块污染；现有
  `registerValueDiesAfter(..., ignoreCallReads)` 就是在给这些缺陷打补丁。
- 槽判据是局部的：一次 use-count + 一次向后找 store，无不动点。

## 5. 变换

```text
# 补位 push
%v = load @R10 ; store %v, [slot] ; RSP -= 8   →   RSP -= 8

# 回收（补位槽或参数槽）
%v = load [slot] ; store %v, @R11 ; RSP += 8   →   RSP += 8
```

**必须保留 SP 效果**：删整条指令会把 T 改掉，后续所有 call 全部错位。

改写后的调用点应该是：

```text
RSP -= 8                      ; 补位
store $0, [RSP]               ; 真参数（保留）
call
RSP += 8                      ; 回收参数槽
RSP += 8                      ; 回收补位槽
```

## 6. 落地位置

```cpp
truncateKnownNoReturnCalls(module);            // NativeRegisterElimination.cpp:166
runNativeStackPadSlot(module, options);        // ← 新 pass
runNativeStackFrameRewrite(module);            // 168
runNativeStackCanaryCleanup(module);           // 170
runNativeRegisterPreSummaryPeephole(module);   // 179
...
runNativeRegisterSummary(...);                 // 232
```

硬约束：**必须在 `runNativeStackFrameRewrite` 之前**。rewrite 之后 SP 关系消失，`[sp_call + D]`
这个位置判据不复存在，补位槽退化成一个普通的 native frame 对象。

形态：pass 模块（自有 `.h`/`.cpp` + summary + 单元测试），挂在 `register-elimination` stage
内部，**不做成新 stage**——顺序是正确性的一部分，不应暴露成可重排配置。可配置性通过
`NativeRegisterEliminationConfig` 增加一个布尔项（`RewriteStackPadSlots`，默认先 false）。

## 7. 实施步骤

1. **骨架 + 统计**（不改写）
   - 新建 `include/notdec-bin2llvm/passes/stack/NativeStackPadSlot.h`、
     `lib/passes/stack/NativeStackPadSlot.cpp`；
   - summary 字段：`FunctionsSeen` / `PadSlotsFound` / `ProloguePads` / `CallSitePads` /
     `PadPushStores` / `PadReclaimLoads` / `ReclaimOnlyLoads`；
     跳过原因分开计：`SkippedNoD` / `SkippedVariadic` / `SkippedEscaped` / `SkippedAmbiguousSP`；
   - 只读 `NativeStackAddressAnalysis`，不改 IR。
2. **序言补位改写**：`push %rax`（callee-saved 区正下方那一格、且槽不可观察）→ `RSP -= 8`。
3. **内部 callee 的调用点补位改写**：D 由 `appendInternalStackParams` 取；L1+L2 命中后删 store。
4. **回收侧 Rule B**：局部判据 + 逃逸检查。
5. **未知外部 / 变参**：先只统计，评估误判率再决定是否开启（默认关闭）。

## 8. 风险与未决问题

1. **共享回收块的 SP 合并歧义**：FUN_334770 的 `pop` 在 0x337a55，由两个调用点共用。若两个
   调用点的 outgoing 区大小不同，`stackPointerBefore` 在合并点返回 `nullopt`。push 侧不受影响
   （每个调用点各有自己的补位 push）。缓解：回收侧改用"pop 的 load 地址 == 该块当前的 SP"+
   Rule B 的局部判据，不依赖跨前驱的 SP 一致。
2. **D 的欠估**：内部 callee 若声明了栈参数但从不读，D 会被低估。因为"删掉没人读的 store 是
   无害的"（SP 效果保留），这种误判本身安全；但两个例外必须跳过——**变参 callee**（va_arg
   动态读）和**栈参数地址被取走**（`&arg` 传给别的函数）。
3. **sret / out-param 逃逸**：x86-64 SysV 没有"多返回值走栈"，结构体走隐藏指针且内存由调用者
   提供。但 callee 可以通过指针写回调者的 outgoing 区，此时 `pop` 读到的是真结果 → 必须靠
   4.2 的逃逸检查兜住。
4. **序言补位槽可能被复用为局部槽**：LLVM 的 `k`（`push %rax` 之后紧接 `mov %rax,(%rsp)`）
   就是活例。L2 的"不可观察"必须真的检查，不能只看位置。
5. **32 位 x86**：cdecl 全栈传参，账本模型不变，但 `main` 历史上带 `and $-16,%esp`，且
   `call` 点对齐的保证方式不同；第一版只在 x86-64 上验证。
6. **`and rsp,-N` 函数**：SP 变成 `RelativeStackPointer`，callee 侧栈输入识别本来就不通
   （`RegisterSignatureSlots.cpp:401` 要求 `EntryStackPointer`）；这是"帧指针锚定"的独立议题，
   本计划不处理，但 pass 里要显式跳过这类函数并计数。

## 9. 验证

- 单元测试：`tests/native_stack_pad_slot_test.cpp`（补位 push / 补位 pop / 参数槽 pop /
  同寄存器 save-restore 不误删 / 逃逸不删 / `and rsp` 跳过）。
- `ctest` 全绿。
- fortune x86_64：寄存器读 0、unknown 0、verify ok、性能不退化。
- hexx64（`--register-read-audit`）基线
  （来自 20261126 讨论，`/tmp/hexx-s5.ll`：寄存器读 4,952：
  entry=835、range_entry=477、post_call=3,399、unobserved=88；
  vararg 3,643、external 505、store 492、abi_return 259、control 120、address 84、
  indirect 40；R10 nodes=453 pass_through=403，R11 421/447）：
  - 目标 1：R10 / R11 的 `pass_through` 从 403 / 421 显著下降；
  - 目标 2：`store` 类 492 中的补位 store 归零；
  - 目标 3：IR 指令数下降，且 verify ok。
- Bench2 对拍：挑带栈参数（≥7 个参数）的用例，人工核对调用点实参与 callee 形参是否仍一一对应。
- 性能：同一 pipeline 参数下与改动前对比 fortune 与 hexx64 的耗时。

## 10. 与现有 pass 的关系

- 不重复 `NativeStackFrameCleanup`：那个是在 native frame 建好之后做对象级死存取删除，且在
  elimination 之后；本 pass 在 frame 建立**之前**做槽级判定。
- 不重复 `forwardNativeSpillReloads`：那个处理"值级 spill/reload"（`store V ... load 回寄存器`），
  保留 store；本 pass 判定槽根本不是对象，直接删 store。
- 两者可以共存：补位槽先被消掉，剩下的 spill/reload 才是 forward 的目标。

## 实现进度（2026-11-27）

### 落地文件

- `include/notdec-bin2llvm/passes/stack/NativeStackPadSlot.h`
- `lib/passes/stack/NativeStackPadSlot.cpp`
- `tests/native_stack_pad_slot_test.cpp`（4 个用例：补位 push+回收、序言补位、
  同寄存器 spill 不误删、统计模式）
- `NativeRegisterElimination.cpp`：插在 `runNativeStackFrameRewrite` 之前
- config 键 `stack_pad_slot`（`register-elimination` stage，默认 true；
  false = 只统计不改写）

### 实现中确认的四个细节（plan 里没料到的）

1. **D 必须按 8 字节槽向上取整**。callee `mov 0x50(%rsp),%r12d` 只读 4 字节，但
   `[entry+8]` 整槽存在。不取整会把 `D=4` 判成“不需要补位”。
2. **参数装载夹着提升器 helper**：`push %r10` 和 `call` 之间是
   `partial_read/partial_write`、`zext`、flag store。按“遇到 CallBase 就停”的
   扫描永远找不到补位 push，必须只把 `notdec.*` / `llvm.*` 当非真实调用。
3. **序言补位在 callee-saved 保存之后**，检测必须先跳过它们，且遇到帧分配
   （一次减 N≠8）就停。
4. **补位槽被多个调用点共用同一个地址**（FUN_334770：-2528 上有 R10/R11/R14/
   R8/RCX/RAX/R9/RSI 共 8 条 push）。用“全函数同寄存器 push”否决会过度触发，
   改成只看本块 + 直接前驱的局部配对，并把序言 callee-saved 槽整体豁免。

### 实测（hexx64，同一 lift，只切 `stack_pad_slot`）

| 版本 | R10 nodes/pass | R11 nodes/pass | pad_pushes | reclaims |
|---|---|---|---|---|
| 基线（关） | 453 / 403 | 447 / 421 | 0 | 0 |
| 修 D + helper 扫描 | 448 / 404 | 444 / 422 | 82 | 2456 |
| 局部配对（当前） | 453 / 408 | 450 / 427 | 26 | 5967 |

- `FUN_32d250` 的返回值从 `{7 x i64}` **缩到 `{i64,i64,i64}`**：R10/R11 返回槽
  已经消失，说明补位 push 的 store sink 在大部分调用点被拆掉了。
- `FUN_334770` 仍剩 **1 条** `store %R10.ret_slot.m, ptr [pad]`（bb_33969c 那个
  `push %r10`），因此 R10 的 408 函数透传链还在。
- 阻塞点：该调用点的补位槽上还有一条“未改写”的存活 load，`slotHasSurvivingLoad`
  把整个槽否掉（`pad_observed_skipped=56`）。

### 下一步

1. 拿到存活 load 的见证（哪个块、什么形状），判断是“同寄存器 pop 被局部配对
   否决”还是“非 pop 的真实读”。
2. 若是前者：把局部配对的范围扩到支配前驱，或对“槽只被 pop 读”的槽放开。
3. 之后重测 R10/R11 透传与 `--register-read-audit` 总量。

### 收敛结论（2026-11-27 收尾；2026-11-28 更正）

- **不能拿寄存器读数量当判据**。关掉回收侧时 R12/R13/R14 的活跃性图几乎消失，
  是因为假的 pop 定义压住了下游，不是因为 pop 真的该保留：hexx64 上
  `reads 4952 → 6670`（+1718）是下游退化的读数，不是“删错了”的证据。
- **补位 push 和回收 pop 是同一个假“寄存器→内存→寄存器”往返的两端**。只删 push
  的半改写既不是生产口径，也会让统计和改写看到不同的槽分类。现在只有一个开关：
  `rewrite=true` 时两者一起删，`rewrite=false` 时只统计不改 IR。
- **当时的问题（2026-11-28 已修）**：回收判定用的是局部同寄存器配对（当前块 +
  直接前驱）和 entry-only 的 prologue save 扫描。`FUN_100ec0` 的 push
  R12/RBP/RBX 在 bb_100ec5、pop 在 bb_100f01，三条真实 restore 被误删；
  final IR 返回 `{i64,i64}`，RBX 返回槽取的是循环里的下一个指针，而不是被保存的
  入口 RBX。修法见文末“根因更正”。

82 条补位 push + 5967 条回收 `load+store` 在旧判定下被改写；修判定后回收改写
2472 条（真实 restore 保留），`pad_observed_skipped=0` 不变。

### 目标函数 FUN_334770 的验证

| 指标 | 基线 | 现在 |
|---|---|---|
| `{7 x i64} @FUN_32d250` 返回值 | 7 个字段 | **`{i64, i64}`** |
| FUN_334770 里的 `R10.ret_slot` / `R11.ret_slot` | 2 条 | **0 条** |
| R10 活跃性的 sources | `FUN_1d52d0 FUN_334770 FUN_340d90` | `FUN_1d52d0 FUN_340d90` |

即：**补位 push 造成的 R10 返回槽和透传源头已经被消掉**。

### 但全局 R10 透传没有明显下降的原因

R10 的 448 节点 / 399 透传不是由 FUN_334770 单独支撑的。去掉这个源头之后，
剩下的两个源头仍然覆盖同一片函数：

- `FUN_1d52d0`：`setbe %r10b` + `and %r10d, %r8d` 的高 24 位泄露
  （`NarrowPartialAccesses` 没收窄），见 plan 里“例子 B”；
- `FUN_340d90`：尚未分析。

所以下一步要动的是这两个源头，而不是补位槽。

### 回归

- `ctest`：当时 24 项里 23 项通过。失败项 `notdec.register_elimination.stack`
  已用 `git stash` 核实是**改动前就有的**（干净源码同样失败）。
  2026-11-28 现状：`stack-pad-slot` 变成独立 stage 后，`notdec.native_pipeline_config`
  的 stage 数量期望（9/8）没更新，ctest 变成 22/24；这是测试未更新，不是本 pass
  的语义回归。
- `scripts/native-fortune-x86_64-regression.sh`：通过。
- 新增 `notdec.native_stack_pad_slot`：当时 5 个用例通过；2026-11-28 删除
  “只删 push”的 opt-out 用例后剩 4 个。

### 调试开关

`NOTDEC_TRACE_PAD=<函数名>` 打开该函数的逐调用点追踪（`PADPUSH` / `PADTRACE`，
含 `no-push-store` / `push_reg=` / `observed_skip` 三种结果），与
`NOTDEC_TRACE_ZMM0_DEMAND` 同一套用法；不设环境变量时完全静默。

### 迭代提速：把它做成可单独运行的 stage（2026-11-27）

原来 `stack-pad-slot` 是 `register-elimination` 内部的调用，只能整条 pipeline 跑，
一轮 hexx64 要 ~500 s。改成**独立 stage** 后：

- `NativeStageKind::StackPadSlot` + 描述符 `"stack-pad-slot"`，默认 pipeline 里
  紧贴在 `register-elimination` 之前（顺序仍然由配置固定，没有变松）；
- options：`rewrite`（默认 true；false = 只统计不改写）、
  `unknown_external_callee`（默认 false）；
- 支持 IR 输入（`.bc`/`.ll`）+ 任意 pipeline 子集。

快照迭代实测（`000-instcombine-after.bc`，61 MB，6187 个函数）：

| 跑法 | 耗时 |
|---|---|
| 全量 binary → 全 pipeline（旧） | ~500 s |
| 快照 .bc → **只有 `stack-pad-slot`** | **7.4 s** |
| 快照 .bc → 完整 pipeline | ~200 s（收尾验证用） |

只跑一个 stage 的配置：

```json
{"schema_version": 1,
 "pipeline": [{"stage": "stack-pad-slot",
               "options": {"rewrite": true}}]}
```

````bash
notdec-native-llvm /tmp/snap/000-instcombine-after.bc \
  --config /tmp/pad-only.json --register-ssa-summary -o /tmp/padonly.ll
````

### 决策：不以“寄存器读”作为本 pass 的目标（2026-11-27）

补位槽的 push/pop 本来就是假的“寄存器→内存→寄存器”往返，**push 和 pop 都必须消掉**。
先前为了压“寄存器读”把回收侧关掉，是把指标当成了目标。现在的口径：

- `rewrite` 是唯一开关：true 时补位 push 和回收 pop 一起删；false 只统计；
- 下游裸寄存器读变多不能反过来当“保留 pop”的理由；但也不能把它全部归因成
  “缺第三种状态”（见下一节）。

实测代价（hexx64，同一 lift）：

| | 只删 push | push+pop 都删 |
|---|---|---|
| 寄存器读 | 4926 | 6670 |
| `post_call` | 3395 | 4903 |
| 多返回值函数 | 465 | 808 |

多的 343 个多返回值函数对应的现象：删掉 pop 的 `store @REG` 之后，这个寄存器在函数里
**一次写都没有**，range-SSA 回退到入口值（`!notdec.register.summary_ssa.entry`），
于是函数被当成“转发了调用者给的 RSI/RCX”，凭空长出返回槽。例：`FUN_2300a0`
从 `void @FUN_2300a0(i64)` 变成 `{i64,i64,i64,i64} @FUN_2300a0(i64)`，
返回槽 metadata `!{i32 0, i32 0, !"RCX", i32 0, i32 64}`。

**这不是单纯“缺第三种状态”就能解释的**：`FUN_2300a0` 这类函数里，被删的 pop
到底是真的补位回收，还是 callee-saved 恢复，取决于 push 有没有被局部配对找到。
局部判据漏掉非 entry 的 push 时，删掉的就是语义相关的 restore；range-SSA 的
entry fallback 只是删定义后的表示层现象。第三态是独立议题，但先要把“哪些 pop
真的可删”判对。

### 根因更正（2026-11-28）

上面的“净损失”结论和“第三态”归因都误导了后续排查。具体反例：

`FUN_100ec0` 的序言在 `bb_100ec5`（不是 entry block）：

```text
load @R12; sub RSP,8; store -> [RSP]    ; push %r12
load @RDI; store @R12                   ; 函数体把 R12 当临时寄存器
load @RBP; push %rbp
load @RBX; push %rbx
```

尾声在 `bb_100f01`（前驱是循环块 `bb_100ecf`）：

```text
load [RSP];    add RSP,8;  store -> @RBX   ; pop %rbx
load [RSP+8];  add RSP,16; store -> @RBP   ; pop %rbp
load [RSP+16]; add RSP,24; store -> @R12   ; pop %r12
```

三条都是正常的 callee-saved 恢复，但旧开关打开时它们被当回收 pop 删了：

- `collectPrologueSaveSlots()` 只扫 entry block，这三个 push 没被登记；
- `pushOfSameRegisterNear()` 只看当前块 + 直接前驱，pop 和 push 隔着循环块，
  配不上；
- 于是函数不再恢复 RBX/RBP/R12；final IR 把 `FUN_100ec0` 改成
  `{i64,i64}`，RBX 返回槽取循环里的下一个指针（`%unique_df00_820`），
  不是被保存的入口 RBX。

结论：

1. `rewrite_reclaims` 不应是独立开关，已删除并并入 `rewrite`：true 时 push/pop
   一起删，false 只统计。没有“只删 push”的模式。
2. “clobber/entry 缺第三态”是删定义后的表示层现象，不是这批活跃性图膨胀的
   根因；根因是回收判定漏掉非 entry 的同寄存器 push。
3. 判定已修（2026-11-28）：`identifyReclaims` 现在只在“同寄存器的 push 不是
   补位 push”时才保留 pop。实现分成三步：
   - `collectReclaimCandidates()` 先把所有 pop 形态的 load 归类（让补位槽判定
     不把 pop 自己当存活读者），不决定删不删；
   - `identifyCallsitePads()` / `identifyProloguePad()` 先识别补位 push；
   - `buildNonPadPushRegisters()` 收集“非补位”的 (槽, 寄存器)，`identifyReclaims()`
     对每个 pop 查这张表；局部配对仍保留，先做便宜的判断。
   这样 `FUN_100ec0` 的 R12/RBP/RBX push 在非补位表里，pop 保留；`FUN_334770`
   共享槽上的 pad push 被排除，`pop %r11/%r12` 仍删。

   验证（hexx64 快照，只跑 `stack-pad-slot`，7 s）：
   - `pad_pushes_rewritten=82`、`pad_observed_skipped=0`，补位 push 收益不变；
   - `reclaims_rewritten 5967 → 2472`，`reclaim_same_reg 17665 → 21160`，
     多保留的正是真实 save/restore；
   - `FUN_100ec0` 的 pad 输出与“完全不做回收改写”的 IR 逐行一致
     （RBX/RBP/R12 三条 `load+store` 都在）；
   - `FUN_334770` 共享尾声上的 `pop %r11/%r12` 仍被删。
   未重跑完整 RE / ctest（时间原因）；本次只保证 pad stage 的 IR 形态正确。


## 2026-11-28 重构：call-anchored 到达定义（pop/push 同生共死）

### 用户原始 prompt

> 当前时间非常紧迫，必须快速迭代和开发。在那边第二个worktree做吧，当前项目有另外一个任务在开发。
> 总之要确保pop 侧和 push 侧一致，要删就都删掉，不要独立决策。直接重构，不要有任何这种“最小安全版”的想法。

### 诊断

旧实现的两个缺陷：

1. `findPushStoreBefore` 只在 call 所在基本块内反向扫。编译器做 cross-jumping/tail-merging 时，
   相同 call 被提到合并块，`push pad` 留在各分支前驱；push 找不到就被当成 `sub` 形态静默跳过
   （`no-push-store`，无计数器）。
2. pop 侧按“地址 + 同寄存器 push”独立决策，和 push 侧不共享任何关系。push 漏识别时 pop 仍可能
   被删，或反过来 pop 被无关的 push 保留，留下半对。

在 `FUN_340d90` 上可复现：15 个 `call @FUN_329c70` 的补位 push 在 `bb_3421fd`/`bb_342335` 等
前驱，call 在 `bb_34223e`/`bb_341d4f`；旧 pass 全部打印 `no-push-store`。对应 full.ll 里
`%16 = gep %1, 8` 有 15 条 store、0 条 load，`%R11.ret_slot4757.m` 的 store 把 R11 推成
`FUN_32d250` 的 LiveOut，于是 `FUN_32d250` 变成 `{i64,i64}` 并在 entry 读 R11。

### 新模型

不再用“地址级寄存器名匹配”，改为以调用点为锚的到达定义：

- `collectDefs(target, before)`：从 `before` 沿 CFG 反向走，每个路径遇到第一笔写 target 的 store
  就停；遇到更早的真实 call 标 `BlockedByCall`（本区域到此为止），SP 未知/超上限标
  `Unresolved`。允许补位 push 落在前驱块，也允许一个调用点有多个前驱定义。
- 补位 push：对每个 `D` 已知且 `D ≡ 8 (mod 16)` 的 call，`A = sp_before(call) + D`；
  `defs = collectDefs(A, call)`。只有所有定义都是“8 字节 push 到 A”时整组标记；有非 push
  定义或 `Unresolved` 就整体跳过。`BlockedByCall` 且无定义按 sub 形态处理。
- 回收 pop：从 pop 反向找最近的 call，遇到 push 或 call 就停；把这些 call 处该槽的到达定义
  取并集。只要定义里有“同寄存器的非补位 push”就保留，否则改写。补位 push 已被标记，所以
  同寄存器的 pad push/pop 也能删；常量/别的寄存器说明 pop 目标寄存器是死的。
- 成对定点：有存活 load 的 pad push 取消；因 pad push 取消而失去依据的 pop 也取消。重复到
  不再变化。没有“只删一半”的模式。
- 序言 callee-saved 保存槽仍单独豁免（真实 save/restore，不是补位）。
- 补位 push 形态不再要求值来自 `load @REG`：常量、指针、任意 8 字节值都可能是补位 push。
- 加了 caller 侧 outgoing 区逃逸检查：outgoing 区里的指针值作为实参/栈值传出去时跳过。

### 实测（hexx64，`000-stack-pad-slot-before.bc`，只跑 `stack-pad-slot`，7.4 s）

| 指标 | 旧实现 | 新实现 |
|---|---|---|
| pad_slots | 464 | 464 |
| pad_pushes | 82 | 126 |
| pad_pushes_rewritten | 82 | 126 |
| pad_cross_block | — | 42 |
| pad_shared_defs | — | 13 |
| pad_defs_missing（sub 形态） | — | 359 |
| pad_defs_nonpush | — | 4 |
| pad_defs_unresolved | — | 3 |
| reclaims | 23632 | 23632 |
| reclaims_rewritten | 2472 | 2591 |
| reclaim_same_reg | 21160 | 20981 |
| reclaim_unresolved | — | 60 |
| pair_unmarked_pushes | — | 0 |
| pair_unrewritten_pops | — | 0 |

- `FUN_340d90`：15 个跨块 `call @FUN_329c70` 的补位 push 全部找到；`-592` 槽的 57 个 pop
  全部改写；`bb_341d68` 的 `push %r10`、`bb_3421fd` 的 `push %r11` 及其回收都消失。
- `FUN_334770`：`bb_33969c` 的 `push %r10`（`-2528`）也消失，旧计划里剩余的 R10 返回槽源头
  被清掉。
- `pad-pushes=126` 与 `pad_pushes_rewritten=126` 相等，`pair_unmarked_pushes=0`：没有半对。
- 新增单测：跨块 push、两个前驱各推不同寄存器的 shared defs、同寄存器 pad push/pop、
  同地址上的真实 save/restore 保留。`native_stack_pad_slot_test` 全过。

### 验证

- `ctest -j8`：24 项里 23 项通过；`notdec.register_elimination.core` 失败（“external clobber
  effect was not observed”），在第一个 worktree 的 main 基线构建上同样失败，与 pad pass 无关。
- `notdec.native_llvm.realworld_fortune_x86_64` / `_i386` 通过。
- 性能：pad stage 7.39 s，与旧实现 7.4 s 持平。
- full pipeline：`FUN_32d250` 的 `%R11` 返回槽消失；`FUN_340d90` 的 `%16` 只剩 3 条真实
  参数 `store 0`，没有 R10/R11 派生的 store；`FUN_334770` 的 R10 pad store 消失。

### 最终 full pipeline 观察（hexx64，`--start-stage stack-pad-slot`，4m07s）

- `FUN_32d250`：`{ i64, i64 }` → **`i64`**；entry 的 `load @R10/@R11` 全部消失。
- `FUN_340d90`：`%16`（`-592`）只剩 3 条真实参数 `store 0`，没有 R10/R11 派生的 store。
- `FUN_334770`：`bb_33969c` 的 R10 pad store 消失。
- `--register-read-audit`：reads 6538 → 6318；entry 917 → 855；post_call 4801 → 4645；
  R11 96 → 70；R10 39 → 43（另一个来源，非本次目标）；store sink 2099 → 1904。
- `llvm-as` + `opt -passes=verify`：通过。
- `return_fields_removed` 2171 → 1747：发明返回字段少了，总寄存器读同时下降，不是退化。

## 2026-11-28 与 frame rewrite 结合：phase 0 帧指针折叠

### 用户原始 prompt

> 和 frame rewrite 结合：分成三块是好的，但是感觉没必要独立为三个Pass，要不就合并做成一个pass吧？
> 和 vararg 结合真的不行吗？……能不能迁移到 frame rewrite 之后的形式上？
> 那vararg那一块先不要太在意，先不处理吧。先做这里提到的pad识别和frame rewrite的结合。
> 替换掉旧的代码，旧版代码就不要留着了。另外rewrite=false 的语义重新定义是没问题的，
> “FP 归一化总是执行，rewrite 只控制 pad 改写”这样可以，或者直接去掉rewrite这个选项也行。
> 先做这个吧，一个 pass，内部三 phase。
> 另外，当前这个pad 改写部分，应该是只在x86系列架构上启用吧？看看有没有这一块架构判定的逻辑。

### 设计

不再让 `computeCalleeStackInfo` 自己实现第二套 RBP 分析，而是复用它已经在
`NativeStackFrameRewrite` 里的帧指针模型：

```text
stack-pad-slot pass
  phase 0  runNativeFramePointerFold(module)
           = replaceFramePointerLoads 的模块级包装；只把
             `load @RBP`（可证明来自 mov %rsp,%rbp）折成 RSP 派生值，
             不建立 native frame。总是执行，不受 Rewrite 控制。
   phase 1  computeCalleeStackInfo(module)
           现在 callee 的 `RBP+16` 已经变成 `RSP+16`，D 才能算全。
            对还残留的、被当作内存指针使用的 load @RBP 标 Incomplete，
            该 callee 整体跳过（Known=false）。
   phase 2  identify/rewrite pad push/pop（原有到达定义 + 成对定点）
            Rewrite=false 只跳过这一步。
```

架构判定加在 pass 入口：

- `StackPointerRegister == "RSP"`；
- `StackShift == 8`；
- `DataLayout.getPointerSize() == 8`。

不拿 ABI 的 `extrapop` 当判据：hexx64 的默认 cspec 标成 `__stdcall`、
`extrapop=8`，但实际是 x86-64 调用者清栈；用 `extrapop` 会把整个 pass 关掉。
i386 的 `ESP/StackShift=4` 会直接 `skipped_unsupported_abi=1`。

`NativeStackFrameRewrite` 里的 `replaceFramePointerLoads` 保留（自定义 pipeline
可能没有 pad stage），pad stage 先折之后它再跑是幂等的；默认 pipeline 里
`NativeStackFrameRewriteSummary.FramePointerLoadsReplaced` 会变成 0，
折叠计数由 pad summary 的 `frame_pointer_loads_folded` 报告。

变参按用户要求暂不处理：`skipped_variadic` 仍然是 0。为了确认没有因为
RBP 折叠把变参 callee 误判成定参，临时打印了所有 `D % 16 == 8` 的 callee，
37 个内部变参函数没有一个命中；风险在当前 hexx64 上没有实际触发，但
pre-frame 变参检测仍应作为后续项。

### 实测（hexx64，`000-stack-pad-slot-before.bc`，只跑 pad stage）

| 指标 | b091640 | 现在 |
|---|---:|---:|
| frame_pointer_loads_folded | — | 23533 |
| functions_frame_pointer_folded | — | 495 |
| pad_slots | 464 | 645 |
| pad_pushes / rewritten | 126 / 126 | **157 / 157** |
| pad_cross_block | 42 | 42 |
| pad_shared_defs | 13 | 13 |
| pad_defs_missing（sub 形态） | 359 | 508 |
| skipped_incomplete_stack_inputs | — | 284 |
| reclaims_rewritten | 2591 | 2713 |
| pair_unmarked / unrewritten | 0 / 0 | 0 / 0 |
| skipped_unsupported_abi | — | 0 |

- `FUN_10ba70` / `FUN_effc0`：在 `FUN_1156e0` 里的调用从 D=0 变成 **D=8**，
  `-768` 的补位 push（R11/RSI/R8/RAX…）被找到并改写。
- `FUN_1156e0` 的 `-768` pop：23 个全部 `rewrite`，旧 trace 里的
  `keep=same-reg` 消失。
- 37 个内部变参函数：D 仍为 0 或不满足 `D % 16 == 8`，没有新的 pad 判定。
- 单测新增：帧指针 callee 的 pad、`Rewrite=false` 仍做 phase 0、
  非 x86-64 ABI 整体跳过；`native_stack_pad_slot_test` 全过。

### full pipeline / audit / verify

- `FUN_32d250` 仍是 `i64`，entry 没有 `load @R10/@R11`。
- `FUN_340d90` 的 `%16` 仍是 3 条真实参数 `store 0`、0 条 load；
  R10/R11 ret_slot store = 0。
- `FUN_334770` 的 `bb_33969c` R10 pad store 消失。
- audit：reads 2935 → **2843**；post_call 1997 → 1930；R11 70 → **24**；
  store sink 1904 → **1762**；vararg sink 84 不变。
- value sources：local_register_reads 5374 → **2407**；boundary 636 → 337；
  clobber placeholders 308 → 99。
- `llvm-as` + `opt -passes=verify` 通过。
- `ctest -j8`：24/24 通过（1ec4385 已刷新 core test 的旧期望）。
- pad stage 8.01 s（旧 7.4 s，+0.6 s 是 FP 折叠）。

### 待补

- pre-frame 变参检测（按用户要求押后）。已经临时确认：37 个内部变参函数
  没有一个在 FP 折叠后满足 `D % 16 == 8`，当前 hexx64 上没有实际触发误判。
- `runNativeStackFrameRewriteSummary.FramePointerLoadsReplaced` 在默认
  pipeline 变为 0 的问题已随“合并为 stack-frame-rewrite 一等 stage”修复；
  折叠计数回到 frame rewrite summary。

## 2026-11-28 合并为 stack-frame-rewrite 一等 stage

### 用户原始 prompt

> 讨论一下，vararg当前是怎么做的，怎么样能够和vararg 结合，并且基于frame rewrite之后的形式上去识别这种push pop。
> 这一块思路我没有跟上。
> ……（架构讨论）
> 等一下，之前不是应该合并成一个Pass了吗，名字叫什么？我觉得应该名字保持stack frame rewrite这样，
> 识别pad slot只是附属的功能。
> ……（选择 B）
> B. 把 stack-frame-rewrite 提成默认 pipeline 的一等 stage，RE 不再调用它

### 设计

`NativeStackFrameRewrite` 成为唯一的 pass，`stack-pad-slot` 不再是独立 stage：

```text
默认 pipeline:
  instcombine
  stack-frame-rewrite        ← 一等 stage（本次新增）
  register-elimination

runNativeStackFrameRewrite:
  phase 0  runNativeFramePointerFold
  phase 1  runNativeStackPadSlotPhase   （pad 子功能）
  phase 2  rewriteFunctionStackAccesses （native frame）
  设置 !notdec.stack_frame.rewritten
```

- `NativeStackPadSlot` 保留为实现文件/内部 phase，入口改名为
  `runNativeStackPadSlotPhase`；它假设 phase 0 已经跑过，不再自己折叠 RBP。
- 配置：`NativeStackFrameRewriteConfig { RewritePads, UnknownExternalCallee }`，
  JSON 键为 `rewrite_pads` / `unknown_external_callee`；默认 pipeline 用
  `stack-frame-rewrite` 替换 `stack-pad-slot`。
- RE 不再无条件调用 frame rewrite：先检查 `!notdec.stack_frame.rewritten`，
  缺失时静默补跑（兼容自定义 pipeline，不打印 warning，避免 smoke test
  把 stderr 判成失败）。
- RE 需要的 SP/ignored register 改为从 `!notdec.abi` 读取；不再依赖
  `NativeStackFrameRewriteSummary` 的返回值。
- `NativeStackFrameRewriteSummary` 增加嵌套的 `PadSlots`，
  `runStackFrameRewriteStage` 同时打印 frame summary 和 pad summary。
- 旧的 `NativeStackPadSlotSummary.FramePointerLoadsFolded` /
  `FunctionsFramePointerFolded` 删除，折叠计数回到
  `NativeStackFrameRewriteSummary.FramePointerLoadsReplaced`。

### 当前结果

- `--list-stages` 只有 `stack-frame-rewrite`，没有 `stack-pad-slot`。
- 单跑 `stack-frame-rewrite`（hexx64 快照）：9.18 s，
  `functions=6187 rewritten=4855 accesses=310144 frame_pointer_loads=23533`；
  pad summary 仍然 `pad_slots=645 pad_pushes=157 rewritten=157`，
  `pair_unmarked=0 pair_unrewritten=0`。
- IR 里写入 `!notdec.stack_frame.rewritten = !{}`。
- `ctest -j8`：24/24 通过。
- full pipeline / audit 结果见下一节。

### full pipeline / audit（一等 stage 版本）

- 默认 pipeline：`instcombine -> stack-frame-rewrite -> register-elimination -> ...`；
  `--print-config` 里只有 `stack-frame-rewrite`，`rewrite_pads` 默认 true。
- full pipeline（hexx64 快照起跑）3m53s；stderr 里 frame rewrite summary 只出现一次
  （stage 打印；pass 内部不再重复打印），pad summary 一次。
- `FUN_32d250` 仍是 `i64`；`FUN_340d90` 的 `%16` 仍是 3 条真实 `store 0`、0 条 load；
  `FUN_334770` 的 `bb_33969c` R10 pad store 消失。
- audit：reads=2843 entry=469 post_call=1930；R11=24；store sink=1762；
  value sources local=2407 boundary=337 clobber=99 unknowns=23。
- `llvm-as` + `opt -passes=verify` 通过；`ctest -j8` 24/24。
- 单跑 `stack-frame-rewrite` 9.18 s；pad summary `pad_slots=645 pad_pushes=157
  pad_pushes_rewritten=157`，与合并前一致。
- `cli_signature_rewrite_ll_smoke` 的自定义 pipeline 不含该 stage，RE 静默 fallback；
  去掉 warning 后 stderr 保持为空。

## 2026-11-28 变参 callee 一律跳过

### 用户原始 prompt

> 那就一律都跳过吧，当做一个vararg算了。当前是这么做的吗？

### 现状

不是。`computeCalleeStackInfo` 里虽然有

```cpp
if (function.isVarArg() || function.hasMetadata("notdec.vararg")) {
  info.Variadic = true;
  return info;
}
```

但 pad stage 在 `NativeVarArgRewrite` 之前，lift 出来的内部函数类型是定参，
`!notdec.vararg` 也还没挂，所以这个 guard 实际不生效，`skipped_variadic=0`。
之前没出事只是因为 RSP-only 的 D 通常算成 0，`D % 16 != 8` 碰巧跳过。

### 实现

在 `computeCalleeStackInfo` 里加 pre-frame 检测
`isPreFrameVarArg(function, addresses)`：

1. **AL 测试**：`partial_read.i64.i8(@RAX, 0)`；
2. **register save area**：`load @RDI..R9` 单用 -> store 到
   `EntryStackPointer` 槽，按 `offset - 8*index` 分组，至少 2 个不同寄存器；
3. **va_list 初始化**：同一段负偏移槽上相邻 i32 常量
   `gp_offset = 8k (0..48)`、`fp_offset = 48 + 16m (>=48)`。

判据是 `hasVaListPair && (hasSaveArea || hasAlTest)`。va_list 对是最强信号，
避免把普通函数的 AL 测试或参数 spill 误判成变参。命中就
`Variadic=true`，该 callee 的所有调用点在 `identifyCallsitePads` 里
`++SkippedVariadicCallee` 后整体跳过。

### 实测

- 检出 **38** 个函数：`NativeVarArgRewrite` 检测到的 37 个内部变参全部命中，
  另加 `FUN_2ec260`（其 pre-frame 形状满足，保守跳过；它不在 post-frame
  rewrite 的 37 个里，可能是一个漏检的变参）。
- `skipped_variadic=707`（37 个的 706 个调用点 + `FUN_2ec260` 的 1 个）。
- `pad_slots=645`、`pad_pushes=157`、`pad_pushes_rewritten=157` 与检测前完全一致。
- 带/不带检测器的 `stack-frame-rewrite` 输出 IR **byte-identical**，说明 hexx64
  上这 707 个调用点本来就没有被错误改写；这次是补上语义保险。
- `native_stack_pad_slot_test` 通过；`ctest -j8` 24/24。

### 后续

- 没有 va_list 对、但确实是变参的 callee 仍可能漏检；pad 侧还有
  `SkippedIncompleteStackInputs` 作为第二道保险。
- 如果以后要精确到 call site，还是需要 call 的实际参数列表 + ABI 分类；
  当前选择是“检测到变参就整体跳过”。
