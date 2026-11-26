# 残留寄存器读的源头：hexx64 实测与清理阶段诊断设计

## 用户原始 prompt

> 阅读Arch2.md，认真理解当前代码架构。当前在处理10.这一块新增的内容。当前在hexx64上，还是有很多原始汇编中不存在的寄存器读，比如R9，以及将这些不存在的寄存器读写当做参数和返回值的情况。这种情况本身是保守地估计了寄存器的传递，即宁可错误增加寄存器传递，也不能漏掉寄存器传递。但是，这种复杂的反复传递阻碍了找到第一个导致问题的源头。如果没有任何源头的话，其实后面的清理部分应该清理掉的。所以，我觉得后面清理部分应该对那些没有清理掉的读写，也应当能找出对应的源头。
> 找一些没有消除的寄存器读的例子，跨函数找找看看对应的源头到底是什么情况，思考后面的清理部分怎么样打印出这种源头。

## 计划

1. 在 hexx64 最终 IR 上枚举残留寄存器读（IR 寄存器读 + 残留 `summary_clobber` 占位），按寄存器/读类型/首个使用点分类。
2. 对每条读做跨函数值依赖追踪（调用点实参 → callee 形参；callee 返回字段 → 调用点结果字段），统计“值最终被谁消费”。
3. 挑 R9 等代表用例，逐个核对原始汇编，确认“原始汇编里到底有没有这条读”，以及是哪一层把它造出来的。
4. 归纳造出这些读的机制（代码位置 + 实测条数）。
5. 设计清理阶段（final cleanup / 新 audit stage）如何打印每条读的源头：判据、算法、输出分层、放置位置、性能与验收。
6. 先落地只读诊断原型的口径，删除/裁剪动作另立实验。

## 术语（本次新增，待讨论后进 Terms.md）

- **寄存器读的源头**：从这条读的值出发，沿 SSA 使用边（跨函数时经“调用点实参 → callee 形参”与
  “callee 返回字段 → 调用点结果字段”两条边界边）走到的第一个**真 sink**；若所有路径只回到
  dead 值或值环，则源头是**无观察者**（no observer），此时这条读没有任何真实需求。
- **真 sink**：值在这里被真正消费、不再属于“寄存器传递”的位置。本审计只认六类：外部函数调用实参、
  内部变参调用实参、间接调用实参、内存 store（值或地址）、控制流（br/switch/resume）、
  load/store 的地址计算。
- **透传帧**（pass-through frame）：链路上的一个函数，对本寄存器没有任何本地访问，只是把值转给
  下一个形参/返回字段。打印时应折叠，不让人顺着它一个个点。
- **无观察者读**：源头为“无观察者”的残留读，即现清理流程应该删掉、但没删掉的读。

与已有术语的关系：Arch2 §10 的“sink”只认 ABI 输出槽 / ABI 实参 / 逃逸内存 store / 分支 / resume，
那是 **interface-pruning 的裁剪判据**；本文的“真 sink”是**诊断口径**，多认了内部变参实参和间接
调用实参（这两类目前无法继续往下裁决，只能按边界报告），不直接作为删除判据。

## 结论摘要

1. hexx64 当前最终 IR 有 **5,128 条IR 寄存器读**（local 4,680 + boundary 448），另有 **241 条残留
   `summary_clobber` 占位**（全部是 RDX，166 条仍被使用）。metrics 的 `register_reads=5128` 不含占位，
   口径低估了 241 条“未兑现的寄存器读”。
2. **71% 的读（3,814 条）只通向内部变参调用点**，且集中在 9 个变参 callee：`FUN_cc790`、`FUN_7b1c0`、
   `FUN_4ae60`、`FUN_4f650`、`FUN_a3d80`、`FUN_245840`、`FUN_2a21b0`、`FUN_4e530`、`FUN_2ad560`。
   机制是 `appendAbiVarArgSlots` 把**全部 6 个整型实参寄存器**固定塞进每个内部变参调用点
   （`FunctionBuilderSignature.cpp:462/554`），不管 callee 的 `va_arg` 实际会不会读到。
3. **798 条读（14.9%）没有任何观察者**（所有路径只到 dead/cycle）。其中 225 条是入口读、441 条是
   post-call 读、132 条是 range 读。这些正是“没有源头、清理应该删掉”的部分：
   - 变参函数的返回字段永远不裁（`applyNativeInterfacePruning` 见到 `isVarArg()` 直接跳过，
     `InterfacePruning.cpp:1134`），例如 `FUN_2a21b0` 的 8 个返回字段只有 1 个被用过一次；
   - 尾跳转 dispatcher 被建模成“返回整个寄存器状态”，返回字段只被少量调用点读、其余全是自环；
   - post-call 读的 `ExitDemand` 在重写后已经没有任何使用者，但返回槽还在。
4. 跨函数链本身不长：均值 3.2 个函数、中位数 2、最长 39；真正难找的是**链上的透传帧**
   （Demand 图里 R9 有 840/1263 个函数是纯透传）。所以打印必须做两件事：**给出终点（真 sink 或
   无观察者）**，并**折叠透传帧**。
5. 例子 `FUN_2a9cf0` 是“原始汇编里不存在”的典型：二进制只 `mov 0x70(%rax),%rax`，IR 返回
   `{RAX,RCX,RDX,R8,R9}` 五个字段；R9 字段的链是
   `FUN_2a9cf0 post-call → FUN_2b3900 call site → FUN_fb420(R9) → FUN_fb2e0(R9) → get_func`。
   链尾是未知外部 `get_func` 的实参重写（原汇编只设 RDI；IR 传了 6 个寄存器实参）。

## 1. 实测口径与总量

环境：hexx64（`/sn640/NotDec-Exp/Bench2/hexx64.so`），当前默认 pipeline，从
`/tmp/hexx-ana-snap/000-instcombine-after.bc` 重跑（与 2026-11-25 基线一致：5,128 读 / 21 unknown /
verify ok），审计工具为 `scripts/native-register-read-provenance.py`。

| 项 | 数量 |
|---|---:|
| IR 寄存器读（`load @REG` + `partial_read(@REG,off)`） | 5,128 |
| 残留 `summary_clobber` 占位 | 241（RDX，166 条被使用） |
| 合计读取点 | **5,369** |
| `notdec.unknown.*` | 21 |

按寄存器（含占位）：

| 寄存器 | 合计 | entry | range_entry | post_call | 占位 | 只通向变参 | 无观察者 |
|---|---:|---:|---:|---:|---:|---:|---:|
| R9 | 1,915 | 212 | 272 | 1,431 | 0 | 1,624 | 225 |
| R8 | 1,146 | 235 | 45 | 866 | 0 | 934 | 140 |
| RCX | 894 | 92 | 48 | 754 | 0 | 815 | 48 |
| RDX | 450 | 34 | 44 | 131 | 241 | 344 | 60 |
| RSI | 197 | 24 | 20 | 153 | 0 | 82 | 28 |
| R10 | 185 | 92 | 9 | 84 | 0 | 0 | 178 |
| R11 | 183 | 97 | 4 | 82 | 0 | 0 | 106 |
| RAX | 83 | 4 | 8 | 71 | 0 | 0 | 3 |
| RBX/RBP/R12/R13/R14/R15 | 248 | 191 | 59 | 0 | 0 | 18 | 1 |
| RSP | 31 | 31 | 0 | 0 | 0 | 0 | 0 |
| RDI | 26 | 2 | 0 | 24 | 0 | 0 | 9 |
| FS_OFFSET | 11 | 11 | 0 | 0 | 0 | 0 | 0 |

读类型合计：entry 1,022、range_entry 510、post_call 3,596、占位 241。

## 2. 按终点分类

注意同一读可以到达多个终点（多路径），下表为“到达该类终点的读数量”：

| 终点 | 读数量 |
|---|---:|
| 内部变参调用实参 | 3,859 |
| dead | 1,645 |
| cycle | 1,477 |
| 内存 store | 463 |
| 外部调用实参 | 132（其中 `get_func` 103） |
| 控制流 | 118 |
| load 地址 | 81 |
| 间接调用实参 | 39 |
| store 地址 | 25 |
| intrinsic 实参 | 21 |
| 没有直接调用者（只被间接调用） | 63 |

- **无观察者读：798 条（14.9%）**：entry 225 + post_call 441 + range_entry 132。
- **只通向内部变参的读：3,814 条（71%）**。
- 链上函数数：均值 3.2、中位数 2、最长 39。
- 对照 Demand 图的透传比例（同一次运行）：R9 `nodes=1263 pass_through=840`、R8 `510/284`、
  RCX `136/36`、RDX `384/31`。即“读的链”与“Demand 的链”是同一批透传帧。

## 3. 代表用例（全部核对过原始汇编）

### 3.1 `FUN_2a9cf0`：post-call R9/R8/RCX/RDX 是链尾未知外部逼出来的

IR（hexx-spill3.ll:4707-4727）：

```llvm
define internal { i64, i64, i64, i64, i64 } @FUN_2a9cf0() !notdec.register.returns !5489 {
entry:
  %1 = call i64 (i64, ...) @get_module_data(i64 %0)
  ...
  %RCX.return_read = load i64, ptr @RCX, !notdec.register.summary_ssa.call_effect_read !5423
  %RDX.return_read = load i64, ptr @RDX, ...
  %R8.return_read  = load i64, ptr @R8,  ...
  %R9.return_read  = load i64, ptr @R9,  ...
  ... ; 返回 {RAX(=内存读), RCX, RDX, R8, R9}
}
```

原始汇编（0x2a9cf0）：

```asm
sub  $0x8,%rsp
lea  0x35697d(%rip),%rax
mov  (%rax),%edi
call get_module_data@plt
mov  0x70(%rax),%rax     ; 只用 RAX
add  $0x8,%rsp
ret
```

**原始汇编里没有 RCX/RDX/R8/R9 的读**。这四个 post-call 读存在的唯一原因是：某个调用点要求
`FUN_2a9cf0` 返回这四个寄存器。追踪其中 R9 字段（`hexx-spill3.ll:4720`）：

```text
FUN_2a9cf0  %R9.return_read  R9[0:64]  post_call(return_binding_clobber)
  ret 第 4 字段
  <- FUN_2b3900:1045670  取第 4 字段后作为第 6 个实参
  <- FUN_fb420 形参 5 (R9)    【透传，无本地访问】
  <- FUN_fb2e0 形参 5 (R9)    【透传，无本地访问】
  <- get_func  未知外部，IR 传 6 个寄存器实参
```

核对 0xfb420、0xfb2e0、0xfb324：

```asm
; FUN_fb420 = 0xfb420
sub  $0x8,%rsp
mov  0x60(%rdi),%rax
mov  0x2d8(%rax),%rdi
call 0xfb2e0
test %rax,%rax
setne %al
ret
; FUN_fb2e0 = 0xfb2e0
push %r12 ; mov %rdi,%r12
mov  %rsi,%rdi          ; 唯一被设置的实参寄存器
push %rbp ; mov %rsi,%rbp
...
call get_func@plt       ; RSI/RDX/RCX/R8/R9 都是入口残值，未设置
```

IR 里的调用（hexx-spill3.ll:407049）是
`@get_func(%RSI.arg, %RSI.arg, %RDX.arg, %RCX.arg, %R8.arg, %R9.arg, 0, 0, 0, 0)`：
6 个寄存器实参，而原汇编只设了 RDI（值来自 RSI）。`FUN_fb420`/`FUN_fb2e0` 的 R9 形参、
`FUN_2a9cf0` 的 R9 返回字段、以及那条 post-call 读，都是这个调用点实参表向上传播的结果。

**源头判定**：未知外部 `get_func` 的实参重写（`inferExternalCallShapes` + 实参绑定回填），不是
`FUN_2a9cf0` 本身。要消掉这条读，只能从 `get_func` 的实参表/原型下手；在 `FUN_2a9cf0` 内部做任何
demote 都只是把读搬到别处。

### 3.2 `FUN_2e4e70 → FUN_4f650`：内部变参调用点固定吃满 6 个整型实参寄存器

IR（hexx-spill3.ll:4999-5004）：

```llvm
%R8.call_read57 = load i64, ptr @R8,  !notdec.register.summary_ssa.call_effect_read !5502
%RCX.call_read56 = load i64, ptr @RCX, ...
%R9.call_read55 = load i64, ptr @R9,  ...
call void (i64, ...) @FUN_4f650(i64 3517071, i64 %R12..., i64 %0,
                                i64 %RCX.call_read56, i64 %R8.call_read57, i64 %R9.call_read55)
```

原始汇编（块 0x2e4f77）：

```asm
mov  %ebp,%edx
mov  %r12,%rsi
lea  0x75b0c(%rip),%rdi
xor  %eax,%eax
call 0x4f650            ; 只设 RDI/RSI/RDX
jmp  0x2e4ee9
```

多出来的 RCX/R8/R9 是 `get_merge_state` 调用之后的残值（IR 里就是三条 post-call 读）。机制：

- `FunctionBuilder::callParamSlots`（`FunctionBuilderSignature.cpp:541`）对**内部变参 callee**
  （`isNativeVarArgFunction`）调用 `appendAbiVarArgSlots`（:462），后者把 ABI 整数输入寄存器
  **全部**补成形参槽；
- 调用点于是必须给出 RSI/RDX/RCX/R8/R9 的值；没有本地写的槽就落成 entry 读或 post-call 读。

`FUN_4f650` 的二进制在序言把 R8/R9 等全部存进变参保存区，再把 `va_list` 转发给全局函数指针
（`call *(%rcx)`）；`va_arg` 实际读多少个槽是数据相关的，所以“吃满 6 个”是保守建模。
顺带一个独立缺口：IR 里这个间接调用只剩 `call void %0(i64 23)`，RDI/RSI/va_list 实参没被恢复，
说明间接调用实参推断也不完整，但这不影响本节的结论。
这解释了 71% 的残留读：**它们不是原始汇编在 caller 侧显式读的，而是内部变参调用点实参表固定
扩张的产物**。

### 3.3 `FUN_dfd90`：尾跳转 dispatcher 被建模成“返回 7 个寄存器”

原始汇编 0xdfdb5 是 `jmp *%rax`（跳转表分发）。IR 把它建模成 switch + 间接调用，函数返回
`{RCX, RDX, RSI, R8, R9, R10, R11}` 七个字段，入口为每个字段读一次寄存器。实测：

- 1,376 个 direct call site；1,255 个完全不用返回值；
- 只有 115 个调用点取 R9 字段（`extractvalue ..., 4`）；
- 这些调用点读到的 R9 继续流向 vararg / store / 自身 return。

这类函数是“整寄存器状态返回”的主要来源（`FUN_e46b0`、`FUN_e9dc0`、`FUN_e8ce0`、`FUN_df900`…
同一形态），也是无观察者读的重灾区（`FUN_e46b0` 41 条 post-call 无观察者）。

### 3.4 `FUN_2a21b0`：变参 callee 的 8 个返回字段只有 1 个被用，但永远不会被裁

IR 返回 `{RCX, RDX[8:32], RSI, RDI, R8, R9, R10, R11}`；入口读 R8/R9/R10/R11 并原样返回。
实测 54 个 direct call site：53 个完全不用返回值，1 个只取第 7 字段（R11）。

- 于是 R9/R8/R10 的入口读没有任何观察者，属于“无观察者读”；
- 但 `applyNativeInterfacePruning` 的第一行过滤就是
  `if (function->isDeclaration() || function->isVarArg() || ...) continue;`
  （`InterfacePruning.cpp:1134`），**变参函数的返回字段永远不会被裁**。
- 变参函数的*返回 struct* 裁剪与 `...` 无关（变参在形参侧），是安全的；被 `isVarArg` 挡住的
  应该是“删固定形参”（会移动 vararg 寄存器/栈布局），不是删返回字段。

### 3.5 241 条 `summary_clobber` 占位没有兑现

残留的占位全部是 RDX，metadata 只有 `name=RDX / kind=clobber / call_index=N`，**没有
`bit_offset` / `bit_width`**（创建处 `RegisterSignatureRewrite.cpp:1630-1641`）。而兑现函数
`replaceResidualClobberPlaceholders`（`NativeRegisterFinalCleanup.cpp:214`）要求
`bit_width != 0`，于是这些占位被静默跳过：

- 241 条中 166 条仍被使用（`zext`→`shl`/`or` 拼 64 位值），166 条是“隐形寄存器读”；
- 它们不在 `register_reads` 口径里，也不在 residue audit 里。

修法很直接：缺 `bit_width` 时用占位 call 的返回类型宽度 / unit 全宽兜底。

### 3.6 自维持环

`FUN_f2850` 的 R9：`FUN_f2850:%R9.range_summary_ssa1136` ← `FUN_f2ba0:%20` ← `FUN_e8ce0:%160`
← `FUN_1cc580:%41` ← `FUN_1c4470:%1` ← `FUN_1b7920:%24` ← `FUN_f2850:%36`，绕回自身，没有任何
真 sink。这类环是无观察者读的另一半（1,477 条读至少到达一个环）。

## 4. 制造这些读的机制清单

| # | 机制 | 代码位置 | 实测影响 |
|---|---|---|---:|
| 1 | 内部变参调用点固定补满 ABI 整型实参寄存器 | `appendAbiVarArgSlots` `FunctionBuilderSignature.cpp:462` + `callParamSlots:541` | 3,814 读（71%） |
| 2 | 未知外部实参重写：按证据推断 vararg 原型，把调用点寄存器状态生成实参 | `inferExternalCallShapes` `RegisterExternalShapes.cpp:549`、`localDefinitionPrefix:203`、`RegisterSignatureRewrite.cpp` 实参绑定 | `get_func` 103 读 |
| 3 | 返回槽只能由 clobber 支撑时落成 post-call 读 | `returnBindingBareReadHelper` `FunctionBuilderSignature.cpp:1377` | 441 条无观察者 post-call 读 |
| 4 | 入口 MayEntry 透传位并进返回槽（Arch2 §8 的 `ReturnEntryMask`） | `RegisterSignatureSlots.cpp` `shapeForInternalFunction` | entry 读 225 条无观察者 |
| 5 | 尾跳转 dispatcher 建模成“返回整个寄存器状态” | 间接调用 + `addConservativeUnknownReturnSlots` | `FUN_dfd90` 等 7 字段返回 |
| 6 | 变参函数返回字段不裁 | `InterfacePruning.cpp:1134` | `FUN_2a21b0` 7 个死字段 |
| 7 | 占位 metadata 缺 `bit_width`，兑现函数跳过 | `RegisterSignatureRewrite.cpp:1630` + `NativeRegisterFinalCleanup.cpp:214` | 241 占位（166 被用） |

## 5. 清理阶段怎么打印源头（设计）

### 5.1 目标与判据

对最终 IR 里的**每一条残留读**（含占位）回答三个问题，并按答案聚合：

1. **它被谁消费**：跨函数链路的终点是哪一个真 sink（打印函数、指令行、类别）。
2. **有没有观察者**：所有路径都是 dead/cycle → 无观察者读；打印时必须单独成组，因为它对应
   “清理应该删掉但没删掉”的部分。
3. **链上谁是透传帧**：连续没有本地访问的函数折叠成 `… N pass-through frames …`，只保留
   起点、转折点和终点。

判据与 Arch2 §10 的裁剪判据分开：
- 诊断的 sink 集合 = 六类真 sink（见术语）；
- 删除动作（后续）仍要求“没有任何真 sink”，且要过 channel 级检查（见 §6）。

### 5.2 算法

```text
枚举：
  对每个函数扫描指令，收集
    - load @REG                -> read(unit, [0, width))       kind=entry/post_call
    - partial_read(@REG, off)  -> read(unit, [off, off+width))
    - summary_clobber.*        -> read(unit, called-range)     kind=placeholder
  kind 由 metadata 判定（summary_ssa.entry / range_entry / call_effect_read / call_value）。

建值图（惰性，按需展开）：
  节点 = (Function*, Value*, field)
    field 为空：标量或整块聚合；field=k：跟踪返回 struct 的第 k 个字段。
  边：
    - 同函数 use 边（phi/select/insertvalue/extractvalue 按字段传递）；
    - call 实参边：arg#i -> callee 形参（用 !notdec.register.params 解析 unit/range；
      超出固定形参的部分是 vararg 尾）；
    - ret 边：callee 返回字段 k -> 每个 direct call site 的结果字段 k
      （用 !notdec.register.returns + extractvalue/整块使用解析）。
  终点：
    - 真 sink（外部调用实参 / 内部变参实参 / 间接调用实参 / store / 控制流 / 地址）；
    - 无观察者：dead（use 为空 / 只被无使用者接收）或值环。

求解：
  对可达子图求 SCC；环内节点不向环外传播“已观察”；
  按逆拓扑序汇总每个节点可达的 root 集合（root 身份 = 指令 + 类别）。
  memo 按节点缓存；单条 trace 只保留一条 witness path。

聚合：
  verdict = observed(root 集合) | unobserved(只有 dead/cycle)；
  按 (verdict, root 类别, root 指令) 聚合，输出 top N + 每组的读数量/函数数；
  对每组的代表读打印折叠链。

详情：
  --trace 模式打印整条链（每跳函数/块/指令行/unit range/是否透传）。
```

关键实现点：
- **SCC 必须在缩点后做可达性**，否则“环里有出口”的节点会被误判成无观察者；
  原型里用“DFS 遇到在栈节点返回 cycle”的近似已经能给出可用结果，正式实现建议 Tarjan。
- **字段跟踪**只对返回 struct 有意义；`scalarizeAggregateExtracts` 之后绝大多数使用是逐字段
  `extractvalue`，整块使用只有 0.3–0.5%（见 2026-11-24 review），可以不为整块使用做特殊优化，
  但必须保守当作“所有字段都可能被观察”。
- **跨函数边界用 metadata 而不是重新分析**：`!notdec.register.params` / `!notdec.register.returns`
  在 final IR 仍然完整，足以做映射；不需要 summary facts。

### 5.3 输出分层（建议格式）

第一层（默认，一行 + 分组）：

```text
Native register read audit: reads=5369 (entry=1022 range_entry=510 post_call=3596 placeholder=241)
  observed=4571 unobserved=798
  sinks: vararg=3859 dead=1645 cycle=1477 store=463 external=132(get_func=103)
         control=118 load_addr=81 indirect=39 store_addr=25 no_direct_caller=63
  unobserved: 798 in 184 functions; top: FUN_e46b0=41 FUN_e9dc0=24 FUN_e8ce0=18 ...
  pass_through: R9 frames=840/1263 R8=284/510 RCX=36/136
```

第二层（`--examples` / `report_examples=N`，每个 top 组一条折叠链）：

```text
[unobserved/dead] FUN_2a21b0 %R9.entry R9[0:64] line 17159
  ret field 5 -> FUN_4c860.%6 (call result unused)
  root: dead
  note: FUN_2a21b0 is vararg; return-field pruning skipped (InterfacePruning.cpp:1134)

[unobserved/cycle] FUN_ec190 %R9.range_entry350 R9[32:32] line 95358
  ret -> FUN_f2ba0.%32 -> ret -> FUN_f2850.%36 -> (cycle back through FUN_f2850)

[observed/vararg] FUN_2e4e70 %R9.call_read55 R9[0:64] line 5003
  arg -> FUN_4f650 vararg#5
  root: internal-vararg (callee FUN_4f650 forwards va_list to an indirect callback)

[observed/external] FUN_2a9cf0 %R9.return_read R9[0:64] line 4720
  ret field 4 -> FUN_2b3900:1045670 arg#5 -> FUN_fb420(R9) [pass-through]
  -> FUN_fb2e0(R9) [pass-through] -> get_func (unknown external, 6 register args)
  root: unknown-external-argument
```

第三层（`NOTDEC_TRACE_REGREAD=FUN:VAL` 或 `--trace`，完整链）：

```text
FUN_2a9cf0:%R9.return_read field=None
  [dead]                    ret -> FUN_48aa0.%0 (unused)
  [cycle]                   ret -> FUN_ea2b0.%0 -> arg#4 -> FUN_e9dc0(%R9.arg)
  [external_arg] get_func   ret -> FUN_2b3900.%1007 -> arg#5 -> FUN_fb420(%R9.arg)
                            -> arg#5 -> FUN_fb2e0(%R9.arg) -> arg -> get_func@FUN_fb2e0:407049
```

每条链的 hop 都带 `function:line`，方便直接跳 IR；跨函数 hop 标 `[pass-through]` 或
`[local access]`。`[local access]` 的定义：该函数内该形参/返回字段的值参与过非纯搬运的使用
（算术、地址、控制、内存），即“这个函数确实用了它”。

### 5.4 放置位置、开关与 metrics

- **位置**：新增只读 stage `register-read-audit`，放在默认 pipeline 末尾
  （`erase-dead-helpers` 之后），README/DEBUG 里说明它不修改 IR。
  - 理由：此时 IR 是最终形态，不会有后续 pass 改变值图；也便于用 `--start-stage` 单独重跑。
  - 若不想加 stage，备选是在 `NativeRegisterFinalCleanup` 末尾调用同一分析函数（final IR 也基本
    定型，差别只是 dead helper 声明还在）。
- **开关**：stage option `report`（默认 true，打印第一层）、`examples`（默认 2）、
  `trace`（默认空，`FUN:VAL[,field]`）、`max_chains`（默认 16）。
- **metrics**：在 `--metrics-json` 里新增
  - `register_reads`（IR 寄存器读，保持现有口径）
  - `latent_clobber_reads`（残留占位，被使用的）
  - `unobserved_register_reads`
  - `register_read_sinks{vararg, external, indirect, store, control, load_addr, no_direct_caller}`
  - `pass_through_frames{REG: carried/total}`（来自 Demand 图，复用现有统计）
- **不改 IR**：本阶段只报告，不删任何东西；删除另立实验（§6）。

### 5.5 性能

- 原型（Python，解析 78 MB `.ll` + 5,369 条读全量追踪）：5.6 s；其中解析约 4 s、追踪约 1.5 s。
- C++ 侧：值图只在从读出发可达的子图上展开，节点数远小于 1.05M 指令；memo + SCC 后预计
  百毫秒级。默认开启第一层报告、关闭 example/trace 时开销可忽略。
- 若担心最坏情况（dispatcher 全连通），给节点预算（如 2M 节点）并在超预算时降级为
  “budget_exceeded” 计数，不阻塞 pipeline。

### 5.6 与 Demand summary 的关系

现有 `Native register demand: REG nodes=… pass_through=… sources=…` 回答的是“谁在要这个寄存器”
（caller → callee 的需求传播）；本审计回答的是“这条读的值最后被谁真正消费”（read → sink）。
两者应共用同一套“透传帧”口径，避免出现两个数对不上：

- Demand 的 `sources` = 没有入边的函数（本地读/ABI 初始值）；
- Read audit 的 `observed` = 到达真 sink 的读；
- 同一个 callee（如 `FUN_4f650`）在 Demand 图里是 sink（变参实参），在 read audit 里也是 sink，
  但它的上游读是否“有源头”要看它自己的 va_arg 边界，而不是继续往里追。

### 5.7 C++ 接口草案

```cpp
// include/notdec-bin2llvm/passes/register/NativeRegisterReadAudit.h
struct NativeRegisterReadAuditOptions {
  bool Report = true;
  unsigned Examples = 2;              // 每个聚合组打印几条折叠链
  unsigned MaxChains = 16;
  std::string Trace;                  // "FN:VAL[,field]"
};

struct NativeRegisterReadAuditSummary {
  uint64_t Reads = 0;                 // IR 寄存器读
  uint64_t Placeholders = 0;          // 残留 summary_clobber
  uint64_t Unobserved = 0;
  std::map<std::string, uint64_t> Sinks;   // vararg/external/store/...
  std::map<std::string, uint64_t> Units;   // R9 -> reads
  uint64_t FunctionsWithUnobserved = 0;
};

NativeRegisterReadAuditSummary runNativeRegisterReadAudit(
    llvm::Module &module, const NativeRegisterReadAuditOptions &options);
```

内部实现：

```cpp
struct ReadNode {                      // 值图节点
  llvm::Function *Function;
  llvm::Value *Value;
  std::optional<unsigned> Field;       // 返回 struct 的字段
};
struct ReadRoot {                      // 终点
  enum class Kind { ExternalArg, VarargArg, IndirectArg, Store, Control,
                    LoadAddress, AbiReturn, NoDirectCaller, Dead, Cycle };
  Kind Category;
  llvm::Function *Function;            // sink 所在函数
  llvm::Instruction *Instruction;      // sink 指令（dead 时为空）
  std::string Detail;
};
// 每个节点缓存可达 root 集合；DFS 遇到在栈节点记 Cycle 并阻止该分支
// memo 化（保证不会把“环里有出口”的节点误判成无观察者）。
llvm::DenseMap<ReadNode, llvm::SmallVector<ReadRoot, 4>> Roots;
// 模块级：DirectCallers[callee] -> vector<CallBase*>（一次构建）。
// callee 形参映射：call.getArgNo() 直接对应 callee 形参下标；
//   vararg 尾（argNo >= 固定形参数）= VarargArg。
// callee 返回字段映射：!notdec.register.returns 的顺序 = struct 字段下标。
```

打印接口与现有汇总保持一致：`printNativeRegisterReadAuditSummary(summary, errs())`；
`--metrics-json` 里挂到 `register_reads` 段（新增字段，不改旧字段含义）。

## 6. 后续动作（按优先级）

1. **落地只读审计**（本设计）：新 stage + metrics；不改 IR，风险最低。
2. **修占位兑现**：`replaceResidualClobberPlaceholders` 在缺 `bit_width` 时用占位类型宽度兜底；
   预期 241 条隐形读转为可见读（或直接消掉部分），先看 metrics 变化。
3. **变参函数返回字段裁剪**：`applyNativeInterfacePruning` 里把 `isVarArg()` 从“跳过整个函数”改成
   “只禁止删固定形参、允许删返回字段”；先量 hexx64 的无观察者读（225 条 entry 读的目标）。
4. **内部变参调用点实参收窄**（影响 71% 的读，风险最高）：`appendAbiVarArgSlots` 目前无条件补满
   6 个整型寄存器。可行方向：
   - 用 `NativeVarArgRewrite` 已识别的保存区 / `va_arg` 链，只补 callee 实际可能读到的槽；
   - 或至少用“调用点本地定义前缀”（与外部 vararg 同一证据规则）收窄，透传/残值槽不补。
   必须单独实验 + fortune 回归，不能和别的改动混在一起。
5. **未知外部固定点**（待验证）：`FUN_fb2e0` 的 `read_entry_mask` 是六个寄存器全 1，而函数体只
   用了 RDI/RSI。需要确认是“调用点实参表 → ReadEntry”还是“ReadEntry → 实参表”在先；如果是
   固定点，把实参表限定在第一遍证据（不随第二遍形参扩张）即可断环。
6. **无观察者读删除**：在 audit 稳定后，做 channel 级 DAE（删返回字段/形参 → DCE → 再 audit），
   迭代到定点；不要用 value-level DCE 硬删（会留下空壳调用）。

## 7. 需要确认的问题

1. “真 sink”集合是否就按本文六类定？内部变参实参和间接调用实参要不要算“可裁决的边界”
   （现在的答案是算边界、只报告不删除）。
2. 审计放在 pipeline 末尾新 stage，还是 `final-cleanup` 内部？前者便于单独重跑，后者少一个 stage。
3. metrics 口径是否接受 `register_reads = IR 寄存器读`、另加 `latent_clobber_reads` /
   `unobserved_register_reads` 两项（不改现有字段含义，避免历史对比断档）。
4. 术语“源头 / 真 sink / 透传帧 / 无观察者”是否按本文定义进 `Terms.md`。

## 8. 附：原型工具

`scripts/native-register-read-provenance.py`（只读，基于最终 `.ll`）：

```bash
# 总量 + 按寄存器 + 终点 + 无观察者分组
scripts/native-register-read-provenance.py /tmp/hexx.ll

# 只看 R9，并打印每个 (读类型, 首个使用) 组的两个例子链
scripts/native-register-read-provenance.py /tmp/hexx.ll --unit R9 --examples 2

# 追一条具体读
scripts/native-register-read-provenance.py /tmp/hexx.ll \
  --trace 'FUN_2a9cf0:%R9.return_read'
```

它与 `scripts/native-register-residue-audit.py` 的分工：residue audit 按行/上下文给“残留访问的
形态标签”（before_call / after_call / partial_access…），本工具按**值依赖**给“这条读的源头和
观察者”。两者都只读，不替代正式 stage。
