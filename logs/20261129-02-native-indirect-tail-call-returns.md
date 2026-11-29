# 间接尾调用的返回通道（Fix A + Fix B，2026-11-29）

## 用户原始 prompt

> 第一个问题已经在另一个会话里修复了，不要去管他了。现在只关注第二个问题：尾调用的恢复，
> 思考一下尾调用的恢复当前是什么逻辑，如果想要修复的话，应该怎么做。先讨论，不要直接改。

> 现在时间非常紧迫，实现出来，IR形态正确之后，就直接先commit吧，然后再把其他的验证挂在后台。

## 结论

尾调用恢复当前有三条路径：纯跳板（`collectForwarderTargets` + `propagateForwarderReturns`）、
直接外部返回槽（`addLiveExternalReturns`）、直接内部 callee 自己的 shape。**间接调用这条路是断的**，
断在两个独立缺陷：

- **缺陷 A（纯 bug）**：`SignatureRewriteState::IndirectCallShapes` 以调用指令指针为 key。签名重写创建
  新 `CallInst` 后没有把条目搬过去（直接调用的 `state.Shapes` 是搬到新函数上的），重写后的所有
  `shapeForCall` 查询都落空，clobber 占位解析被跳过，post-call 状态一律按 Clobber 处理。
- **缺陷 B（覆盖缺口）**：间接调用没有 `addLiveExternalReturns` 的等价物。`addIndirectCallsiteShapes`
  在 builder 里跑，看不到返回绑定产生的读证据；`addLiveExternalReturns` 跑在 builder 之后，但
  `callee == nullptr` 直接跳过。于是 `tail call void %p()` 从生下来就没有返回值通道。

尾调用的定义式：`tail call` 返回后直接回到本函数的调用者，所以**本函数的返回槽就是这条调用的返回槽**。
缺陷 B 的修法就是把 caller 的 ABI 输出返回槽复制到间接尾调用调用点的 shape 上。

## 修法

### Fix A：重写时迁移 IndirectCallShapes

`RegisterSignatureRewrite.cpp`：`rewriteCallInst` 返回新 call 后，若 `oldCall->getCalledFunction()
== nullptr` 且 `IndirectCallShapes` 有旧 key，把 shape move 到 `newCall` 并 erase 旧 key。
旧指令随后会被 erase，旧 key 不删就是悬空指针（key 不是 LLVM use）。

### Fix B：间接尾调用的返回槽

新增 `propagateIndirectTailCallReturns`（`RegisterExternalShapes.cpp`），在
`addLiveExternalReturns` 之后、`propagateForwarderReturns` 之前调用
（`NativeRegisterElimination.cpp`）。对每个“所在块以 `ret` 结尾”的间接 tail call：

- 只增补**已经存在**的 `IndirectCallShapes` 条目：凭空建一个只有 Returns 的 shape 会让重写
  拿不到 Params，把实参全部丢掉；
- 只补 `Abi.Outputs` 里的寄存器（未知间接 callee 只按 ABI 承诺返回），跳过 callee-saved
  （`Abi.Unaffected`：值来自调用者入口，不是 callee 返回）；
- 幂等（`signatureHasReturnForRegister` 去重）。

## 实现文件

- `lib/passes/register/RegisterSignatureRewrite.cpp`：Fix A。
- `lib/passes/register/RegisterExternalShapes.cpp`：Fix B 实现。
- `lib/passes/register/RegisterEliminationInternal.h`：Fix B 声明。
- `lib/passes/register/NativeRegisterElimination.cpp`：调用点 + 汇总输出。
- `include/notdec-bin2llvm/passes/register/NativeRegisterElimination.h`：计数器
  `IndirectTailCallReturnSlots` / `IndirectTailCallNoShape`。

## 验证（hexx64，同一份 stage0 快照）

只跑 `stack-frame-rewrite`（9 s）得到当前 RE 输入，再从 `register-elimination`
起跑（252 s）。实测：

| 指标 | 修前（pad 修复后） | 修后 | 变化 |
|---|---:|---:|---:|
| `indirect_tail_call_return_slots` / `no_shape` | — | **21 / 0** | 21 个间接 void 尾调用获得返回槽 |
| `local_register_reads` | 634 | **588** | −46 |
| `boundary_register_reads` | 207 | **141** | −66 |
| 最终 IR 读（audit） | 859 | **749** | −110 |
| RAX 读 | 189 | **77** | −112 |
| `post_call` 读 | 324（residual 265 + return_binding 59） | **212** | −112 |
| `abi_return` sinks | 266 | 177 | −89 |
| 带 tail call 且后面读 @RAX 的函数 | 43 | **8** | −35 |
| 20 个 `tail call i64 %p()` 的返回值 | 全 unused | **全部被使用** | — |
| `notdec.unknown` | 21 | 21 | 不变 |
| IR 大小 | 52.39 MB | 52.37 MB | 基本不变 |

形态验证：

```llvm
; FUN_79680：修前 tail call void %7(i64 %3) + load @RAX + ret
;           修后
%8 = tail call i64 %7(i64 %3)
ret i64 %8

; FUN_23b200 / FUN_deb40 同形态；FUN_deb40 的 common.ret phi 现在直接用 %21
; （调用结果），不再经过 @RAX 占位。
```

`llvm-as` + `opt -passes=verify` 通过（LLVM 22）。

剩余 8 条（均为预期内、不属于本次范围）：

- 4 条：已知 void 外部尾调用（`FUN_79870` / `FUN_23bd70` / `FUN_2a9df0` / `FUN_31eb20`，
  address-taken ABI root 硬要返回 RAX）；
- 2 条：`FUN_1efa20` / `FUN_1f02a0` 的 R9/RCX（非 ABI 返回槽，setcc 族）；
- 1 条：`FUN_49280` 的 RDX（同上）；
- 1 条：`FUN_e4610` 的 R8/R10（间接尾调用，但返回槽是非 ABI 寄存器；Fix B 只补 ABI 输出）。

## 后续（挂后台）

- ctest 全套；
- fortune x86_64 / i386；
- hexx64 全量 binary 跑（`llvm-as` + `opt -passes=verify`）；
- 修复不了的情况（不在本次范围）：已知 void 的外部尾调用 4 条（address-taken ABI root）、
  非 ABI 返回槽 4 条（setcc 族）、非尾“调用结果转返回”8 条（需要返回需求通道）。

## 全量 binary 复核（2026-11-29，534 s）

从 `hexx64.so` 完整跑（不是快照），与 pad 修复后的全量产物对比：

| 指标 | 修前 | 修后 |
|---|---:|---:|
| 最终 IR 寄存器读（audit） | 859 | **751**（−108） |
| RAX 读 | 189 | **77** |
| post-call 读 | 324（residual 265 + return_binding 59） | **212** |
| `abi_return` sinks | 266 | **177** |
| `local_register_reads` | 632 | **590** |
| `boundary_register_reads` | 207 | **141** |
| `notdec.unknown` | 21 | 21（不变） |
| `clobber_placeholders` | 20 | 20（不变） |
| IR 大小 | 52.39 MB | 52.37 MB |
| 带 tail call 且后面读寄存器的函数 | 43 | **8** |

- `indirect_tail_call_return_slots=21 no_shape=0`；
- `FUN_79680` 全量产物：`%8 = tail call i64 %7(i64 %3)` + `ret i64 %8`；
- 剩余 8 个函数与快照跑完全一致（4 已知 void 外部回调 + 4 非 ABI 返回槽）；
- `llvm-as` + `opt -passes=verify` 通过；ctest 24/24；fortune x86_64 / i386 通过。
