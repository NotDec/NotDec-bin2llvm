# stack pad reclaim 加上 outgoing 区锚定（2026-11-29）

## 用户原始 prompt（节选）

> 当前在 hexx64.so 上依然还有不少寄存器读没有消除掉，找一个具体的例子分析一下吧。
> 当前经常会出现那种透传的情况，好像之前在某个 Pass 加入了逻辑 LivenessOriginReports
> 检测这种情况，并尝试找到根源并报出 warning，看看那部分代码怎么样，是否正确检测出了
> 问题的根源。注意不要在意归因算法本身的问题，不要找什么透传部分的问题，而是找那种
> 根源问题，比如某个汇编特性没考虑到等导致的 IR 中有原始汇编中不重要或者不存在的
> 寄存器读的语义。

> 现在时间非常紧迫，实现出来，IR 形态正确之后，就直接先 commit 吧，然后再把其他的
> 验证挂在后台。

## 例子：`mov rdi,[rsp]` 被当成补位 pop 删掉

`FUN_3033d0` 把 qvector 的 data 指针存在当前栈顶 `[rsp]`，每次调用后重载：

```asm
30347d: mov    [rsp],rax          ; 局部变量
3034c2: call   QWORD PTR [r8]
3034e1: mov    rdi,[rsp]          ; 调用后重载（被删）
303509: mov    ecx,[rdi+rbx]      ; 循环体用 RDI 做基址
```

pad reclaim 的候选条件只有“load 地址 == load 前的 SP”，保留条件只有“到达定义是
同寄存器的非补位 push”。`mov [rsp],rax` 是 RAX，目标寄存器是 RDI → 删除。
trace 证据：

```text
PADPOP FUN_3033d0 off=-88 reg=RDI calls=2 defs=1 rewrite
PADPOP FUN_3033d0 off=-88 reg=RDI calls=1 defs=0 rewrite
PADPOP FUN_3033d0 off=-88 reg=RDI calls=1 defs=0 rewrite
```

后果链：RDI 调用后无定义 → summary 给 callee 造 RDI 返回槽 → 返回绑定落成
`load @RDI`（`reason=return_binding_clobber`，`FUN_3004e0`）→ caller 用这个
未定义值当循环基址（语义错误，不是“多一条读”）。

## 修法

pad 回收只可能出现在某个调用的 outgoing 参数区里：

```text
slot ∈ [sp_before(call), sp_before(call) + alignTo(D, 16))
```

- `identifyCallsitePads` 对每个 `info.Known` 的调用登记它的 outgoing 区槽位
  （按调用点分开存，避免同地址的 D=0 调用点误用别的调用的区）；
- `decideReclaims` 在原有 same-reg push / prologue-save 判断之后，要求槽位落在
  **这个 pop 自己到达的某个调用点**的 outgoing 区里，否则 `keep=non-outgoing`；
- D=0 贡献空区；D 未知（外部/间接/变参）不登记，回收侧保守保留；
- 新计数器 `reclaim_non_outgoing`。

真正的补位/参数回收不变：`D≡8` 的补位槽、`D=16` 的两个栈参数槽都在区内，
现有 `native_stack_pad_slot_test` 全绿。

## hexx64 数据（同一份 stage0 快照）

| 指标 | 修前 | 修后 | 对照：pads off |
|---|---:|---:|---:|
| reclaims_rewritten | 2713 | 1238 | — |
| reclaim_non_outgoing | — | 1475 | — |
| local_register_reads | 2407 | **634** | 773 |
| boundary_register_reads | 337 | 207 | 210 |
| clobber_placeholders | 99 | 20 | 20 |
| 最终 IR 读（audit） | 2843 | **861** | 1003 |
| RDI / RSI 读 | 539 / 730 | **19 / 36** | 17 / 90 |
| R9 / RCX / RDX 读 | 394 / 184 / 267 | **65 / 47 / 57** | 82 / 45 / 48 |
| R11 读 | 24 | **5** | 77 |

IR 形态：`FUN_3004e0` 恢复为 `define internal void … ret void`（无 RDI 返回槽、
无 `load @RDI`）；`FUN_3033d0` 的循环基址来自 alloca load。`llvm-as` + `opt
-passes=verify` 通过。

## 验证与后续

- 单测：新增 `testStackTopLocalReloadKept`、`testOutgoingArgSlotReclaim`；
  `native_stack_pad_slot_test` 通过。
- 后台：ctest 全套、fortune 回归、hexx64 全量 binary 跑。
- 剩余 R9/R8/R10 读属于另一族（setcc 字节写 + 宽读 / 返回槽闭环），与本修无关；
  tail call 返回值通道也是独立问题（28 个函数）。

## 全量 binary 复核（2026-11-29，521 s）

- 最终 IR 读 **2843 -> 859（−70%）**：RDI 539->17、RSI 730->35、R9 394->65、
  RCX 184->47、RDX 267->56、R8 145->102、R11 24->5；
- `local_register_reads` 2407 -> **632**，`boundary_register_reads` 337 -> 207，
  `clobber_placeholders` 99 -> **20**，`notdec.unknown` 23 -> 21；
- RDI 不再有活跃性行（没有 LivenessEdges）；RSI 667/107/408 -> **65/2/44**；
- `llvm-as` + `opt -passes=verify` 通过；ctest 24/24；fortune x86_64/i386 通过。
