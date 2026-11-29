# 效应定点从 identity 起步（bug A）

## 用户原始 prompt

> 当前有点跟不上，最好是对着汇编介绍，选择其中一个例子详细介绍一下吧，然后交互式地向我提问，确保我完全理解。只提选择题

> 总之不修复B，之后都不考虑修复B。思考和讨论一下bug A怎么修复吧。最好从静态分析的角度出发。一般来说，这里虽然是自递归，但是只要是有函数体的函数，为什么用applyUnknownExternalCallEffect？肯定不能按照未知的调用来吧?可能之前想的是这样也会收敛？但是现在这个例子就是不会收敛。从静态分析的角度来说，初始值到底选择什么呢

> 现在时间非常紧迫，实现出来，IR形态正确之后，就直接先commit吧，然后再把其他的验证挂在后台。

## 例子与根因（hexx64）

`FUN_10b230`（0x10b230–0x10b2c8，自递归，返回 AL）的汇编里一条都不写
RCX/R8/R9/R10/R11：

```
10b230  push r13; push r12; push rbp; mov rdi,rbp; push rbx; mov rsi,rbx
10b240  cmpb $4,(rsi); je 10b280
...
10b295  call 10b230          ; 自递归
10b2a5  call 10b230          ; 自递归
```

调用者 `FUN_1156e0` 明确依赖这些寄存器跨调用存活：

```
11b7c2  mov 0x28(%r8),%rcx
11b7e2  call 10b230
11b7ea  lea 0x30(%rcx),%rsi    ; 调用后继续用 RCX
11bf4a  mov 0x38(%r8),%r10
11bf6b  call 10b230
11bf73  lea 0x30(%r10),%rsi    ; 调用后继续用 R10
116b0e  mov %cx,0x22(%r8)      ; 调用后继续用 R8
```

根因：`runBottomUp` 按 SCC 自底向上求解，SCC 内部调用在第一次
`solveFunction` 时还没有 `Effects` 条目；`transferCall` 只判
`Effects.count(callee) != 0`，缺条目就落到 `applyUnknownExternalCallEffect`
（全 clobber）。这混了"有函数体、只是还没算到"和"没有函数体"两件事：
从 ⊤ 出发的混沌迭代收敛到最大不动点，而 clobber 自洽
（`post.MayBeDefined = (callee.P & pre.D) | callee.D`），一旦置顶收不回来。

## 修法

`runBottomUp()` 开头清空 `Effects`，并给所有有函数体的函数预置一个空的
`FunctionEffect{}`。`cellIn` 对缺失寄存器返回 `defaultCell`
（`MayBeEntry=全 1`、`MayBeDefined=MayUseEntry=0`），所以空 effect 就是
identity（⊥）：SCC 内部调用第一轮按"什么都没做"起步，再由混沌迭代把真实
读写补上，收敛到最小不动点。declaration / 间接调用仍然没有条目，继续走
clobber 路径。

每次 `runBottomUp` 都重来（窄化后的第二次求解不能复用窄化前的 effect）。

不修 bug B（`ReturnEntryMask` 不物化成入口形参），所以真 clobber 场景
（例如 `FUN_e4610` 的间接调用）的入口寄存器读作为边界残留保留。

## 验证（hexx64，同一份 `000-stack-frame-rewrite-after.bc` 快照，251 s）

```
FUN_10b230:  {i8,i64,i64,i8,i64} @FUN_10b230(i64,i64) + 4 条入口读
         ->  i8 @FUN_10b230(i64,i64)，0 条入口读
FUN_e4610:   不变（间接调用，真 clobber）
```

| 指标 | baseline | fix |
|---|---:|---:|
| summary `modified`（unit 数） | 178688 | **177637** |
| summary `preserved` | 74979 | 76030 |
| 形参数 | 13789 | 13778 |
| 返回字段数 | 7689 | 7649 |
| pruning 时寄存器读数 | 5126 | 5113 |
| 最终 `local_register_reads` | 2407 | 2417 |
| 最终 `boundary_register_reads` | 337 | 337 |
| 最终读审计 | 2843 (entry 469/range 345) | 2853 (entry 465/range 359) |
| notdec.unknown | 23 | 23 |
| IR 校验 | llvm-as + opt -passes=verify 通过 | 通过 |

R8/R9/R10 图：R8 505/380 → 495/371，R9 1245/1000 → 1231/987，R10 73/47 → 70/45。

读数的 +10 是"链条塌缩成根部的入口读"：例如 `FUN_140670` 原来两条
`call_effect_read`（R9@32、R9@0）变成三条 `range_entry`（R9@32、R9@8、R9@0）。
callee 不再被误判为写 R9 后，值改从本函数入口取；B 不修时它仍落成寄存器读，
所以总量只是搬家而非消失。

## 单测

`tests/native_register_summary_test.cpp` 新增：

- `testSelfRecursionPreservesUntouchedRegister`：自递归 + 不写 R10，要求
  `MayBeDefined=false`、`MayBeEntry=true`（修复前会失败）；
- `testMutualRecursionStillFindsRealWrite`：互递归里另一方写 R10，要求
  `first.MayBeDefined=true`（保证从 ⊥ 起步的迭代不会漏掉真实写）。

`ctest` 24/24 通过（含 fortune x86_64/i386）。

## 后续验证（后台，已完成）

1. **hexx64 端到端**（原始 ELF 走 lift + 全 pipeline，801.6 s）：
   `params_removed=229`、`return_fields_removed=2008`、`local_register_reads=2417`、
   `boundary_register_reads=337`、`unknown=23`，与快照跑逐项一致；IR 54.6 MB；
   `llvm-as` + `opt -passes=verify` 通过。说明改后的口径与快照链一致。
2. **realworld 回归**（`--all-confirmed`，生成 + llvm-as + verify 全通过）：

   | 目标 | 时间 | 寄存器读（entry/range/post_call） | unknown | IR |
   |---|---:|---|---:|---:|
   | memcached | 15.1 s | 66（17 / 4 / 30） | 2 | 2.9 MB |
   | lighttpd | 18.7 s | 1345（187 / 125 / 1016） | 17 | 4.1 MB |
   | vsftpd | 6.9 s | 142（13 / 8 / 103） | 0 | 1.4 MB |

   三者 `unobserved=0`。没有做修复前同条件基线，只能确认不崩、IR 合法、
   unknown 无异常。

## 待办

1. `modified` 掉了 1051 个 unit，逐族抽查是否都是"自递归/SCC 误判"；
2. B 不修的前提下，观察 read 搬家的分布（range_entry +14 落在哪些函数），
   评估是否需要把"载体边界"改成调用点寄存器读而不是函数入口读。
