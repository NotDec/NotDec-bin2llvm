# 纯跳板（jmp thunk）转发到内部目标时的返回槽（2026-11-29）

## 用户原始 prompt（节选）

> 有另外一个会话去分析根A了，不要去管根A。现在关注根因B。跳板函数怎么处理更合适呢？
> 要不直接不生成到IR怎么样？类似于PLT那边的处理？

> 现在时间非常紧迫，按照推荐的方式实现吧，IR形态正确之后，就直接先commit吧，
> 然后再把其他的验证挂在后台。

## 结论：不删除跳板，做“跳板返回槽 = 目标返回槽”

### 规模（hexx64，RE 输入 /tmp/hexx-new/pre-re.ll）

| 类别 | 数量 | 地址被取 | 有直接调用点 |
|---|---:|---:|---:|
| 纯跳板 → 内部目标 | 137 | 125 | 12 |
| 纯跳板 → 外部声明 | 94 | 91 | 3 |
| 调参跳板（`mov` + `jmp`） | 48 | — | — |

- 216/231 纯跳板在 `!notdec.relocation.function_pointer` 里有函数指针槽（deleter /
  vtable 槽），**删除会留下悬空指针槽**（`preserved.functions` + `@llvm.used` 正是防这个），
  PLT 式“不生成”不可行；alias 又会改指针身份、且要等 RE 之后才能建类型，收益不划算。
- 23 万个纯跳板里 230/231 在最终 IR 已经零寄存器读：参数侧本来就能由
  `entryArgumentForSlot`（§15 ②）把调用者形参直接转发。真正缺的是**返回侧**。

### 缺陷：内部目标的返回槽没有通道

`collectForwarderTargets` 只收 `target->isDeclaration()`，于是 `jmp` 到**内部**函数的跳板
完全不进 forwarder 机制，`propagateForwarderReturns` 也不会给它补返回槽：

```llvm
; 修前：目标返回 {i64,i64,i64,i64,i24}，跳板只返回 i32（trunc 一个字段）
define internal i32 @FUN_1f06b0(i64 %0, i64 %1) {
  %12 = tail call { i64, i64, i64, i64, i24 } @FUN_1f0620(i64 %0, i64 %1, i64 %11)
  %RAX.ret_slot.m = extractvalue ..., 0
  %13 = trunc i64 %RAX.ret_slot.m to i32
  ret i32 %13
}
```

与 2026-11-29 的间接尾调用修复（`propagateIndirectTailCallReturns`）同一定义式：
**尾调用返回后直接回到跳板的调用者，所以跳板的返回槽就是目标的返回槽。**

## 修法

`lib/passes/register/RegisterExternalShapes.cpp`：

1. `collectForwarderTargets`：
   - 目标不再限定声明，内部函数也收（间接尾调用仍交给 `IndirectCallShapes`）；
   - 链式跳板（`jmp → jmp → …`）解析到最终目标，环放弃；
   - hits 判据仍要求“单块 + 一条 tail call + ret”，调参跳板不会被误收。
2. `propagateForwarderReturns` 分两步：
   - 目标是声明时保持旧方向（跳板是声明返回侧的唯一证据来源，并进声明）；
   - 所有跳板：`Shapes[forwarder].Returns = Shapes[target].Returns`（目标有返回槽时）。
     覆盖掉跳板按自己调用者 LiveOut 推的那份——后者只会更窄，或者被中段 mask
     （setcc 族）污染。
3. 计数器 `forwarder_return_copies`。

## 验证（hexx64，同一份 RE 输入快照 `002-register-elimination-before.bc`）

A/B 口径：同一份快照、同一份源码（基线 = HEAD `32f3fbc` 编出的二进制，另存在
`/tmp/notdec-base-bin`），`--start-stage register-elimination --register-ssa-summary`，
各 4m02s / 4m06s。

| 指标 | 基线（HEAD） | 本改动 | 变化 |
|---|---:|---:|---:|
| `forwarder_return_copies` | — | **7** | 7 个内部目标跳板改成目标的返回槽 |
| `forwarders` / `forwarder_return_slots`（声明目标方向） | 33 / 45 | 33 / 45 | 不变 |
| `local_register_reads` | 2371 | 2371 | 0 |
| `boundary_register_reads` | 271 | 271 | 0 |
| `notdec.unknown` | 23 | 23 | 0 |
| 最终 IR 读（audit） | 2741 | 2741 | 0 |
| `return_fields`（裁剪前） | 7649 | 7670 | **+21** |
| IR 大小 | 54,567,207 B | 54,567,654 B | **+447 B** |

形态（修前 → 修后，`FUN_1f06b0 = jmp FUN_1f0620`）：

```llvm
- define internal i32 @FUN_1f06b0(i64 %0, i64 %1) {
-   %12 = tail call { i64, i64, i64, i64, i24 } @FUN_1f0620(...)
-   %RAX.ret_slot.m = extractvalue { i64, i64, i64, i64, i24 } %12, 0
-   %13 = trunc i64 %RAX.ret_slot.m to i32
-   ret i32 %13
+ define internal i64 @FUN_1f06b0(i64 %0, i64 %1) {
+   %12 = tail call { i64, i64, i64, i64, i24 } @FUN_1f0620(...)
+   %RAX.ret_slot4.m = extractvalue { i64, i64, i64, i64, i24 } %12, 0
+   ret i64 %RAX.ret_slot4.m
```

- `FUN_1ef880` / `FUN_1f03e0` 同形（`i32` + `trunc` → 目标的 `i64` 槽）；
  `FUN_2f26b0` 与目标 `FUN_2f1ad0` 的 `{i64,i64,i64}` 对齐（裁剪后留用到的字段）。
- `llvm-as` + `opt -passes=verify` 通过（LLVM 22）；ctest 24/24。
- `FUN_1f06b0` 里仍有 3 条 RCX 中段读：根 A（setcc 族 `MayUseEntry=[8:32]`，
  中段位段不建形参）的传播，**不在本次范围**。

### 试过但否掉的方案：声明目标也复制

把“复制目标返回槽”推广到声明目标（未知外部）后：125 个 `jmp qfree` 族 deleter 从
1 个返回字段变成 8 个（`qfree` 的保守返回槽），`return_fields` 7649 → 8958（+1309）、
IR +0.27 MB，而寄存器读 **0 变化**；且这些 deleter 是 address-taken、调用点是间接
调用（类型仍是 `i64`），两边类型反而不一致。故只对**内部**目标复制。

## 后台验证（同一提交）

- **确定性**：同一份快照连跑两次，最终 `.ll` 逐字节相同（`cmp` 通过）。module 顺序
  遍历 forwarder 就是为了这个（`state.ForwarderTargets` 是 `Function*` key）。
- **fortune x86_64 / i386 完整回归脚本**（`NOTDEC_NATIVE_FORTUNE_*_OUT_DIR` 指到新目录，
  强制重跑）：`register-residue-audit.tsv` 与 `register-ssa-warnings.tsv` 和改动前
  **逐行相同**（x86_64 0 条残留，i386 23 条，行内容一致）。
- **ctest**：24/24 通过。
- **hexx64 全量 binary 跑**（不是快照）：见下节补充。

### hexx64 全量 binary 跑（不是快照，13m21s）

`forwarders=33 forwarder_return_slots=42 forwarder_return_copies=5`；最终 IR：
`reads=751`（entry=327 range_entry=192 post_call=212）、`local_register_reads=590`
`boundary_register_reads=141`、`unknowns=21`、`clobber_placeholders=20`、52.37 MB——
和改动前记录的全量数字（751 / 590 / 141 / 21 / 20 / 52.37 MB）**逐项相同**，说明本改动
对寄存器读是零影响。231 个纯跳板里 `ret` 仍然是 `trunc` 的：**0 个**（改动前
FUN_1f06b0 / FUN_1ef880 / FUN_1f03e0 这类是 `trunc`）。

`llvm-as` + `opt -passes=verify` 通过（LLVM 22）。
