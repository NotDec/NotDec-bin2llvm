# 外部函数知识迭代 + 跳板/noreturn 修复（hexx64）

## 用户诉求（原文摘录）

> 当前对plt的函数没有特殊处理吗？感觉应该利用好它所在的section的信息。这些plt stub应该是专门放在某个段放一起的吧？
>
> 跳板是不是应该不作为IR函数呢？
>
> 对，按照这个方式都实现一下吧。

上下文：外部函数原型 JSON（`--external-prototypes`）与 stage 快照迭代
（`--dump-stage-bitcode` / `--start-stage` / `scripts/native-iterate-prototypes.py`）
已经在同一轮里落地，这里记录 P1/P2 的实现与数据；P3（返回槽扩张闸门）待做。

## 计划

| 编号 | 内容 | 状态 |
|---|---|---|
| P1 | noreturn 知识：内置表补 `_Unwind_Resume`/`__cxa_throw`/`_ZSt20__throw_*` 等；并把 noreturn 沿调用图在 **final summary 之前** 传播到不动点 | 完成 |
| P2 | 纯跳板识别：`函数体 = 单条 tail call + ret`、目标为声明 → 跳板的返回槽复制到目标 | 完成 |
| P3 | 返回槽的取值只能来自无法解析的 clobber 时落寄存器读（`return_binding_bare_read`，默认开） | 完成 |

## 关键发现

1. **`.plt` 之外的跳板**：`isNativeRuntimeSectionName()` 已经把 `.plt/.plt.got/.plt.sec/.init/.fini`
   排除在函数发现之外，调用点也靠 `lookupPltExternal()` 解析。但 hexx64 里那 31 个
   “`jmp <name>@plt`” 跳板位于 `.text`（如 `0x23bd80 = .text+0x216340`），是 16 字节槽 +
   nop 填充，`--all-confirmed` 按 ddisasm 的 confirmed 集合照样 lift。section 判据只能
   看**跳转目标**的 section，函数自己的 section 不够。
2. **noreturn 必须在 final summary 之前闭合**：只给外部函数加 noreturn 会让
   “noreturn 包装函数”（如 `FUN_2e4e70` 末尾 `__cxa_throw`）的调用者先被 demand 要求
   返回值、随后代码被截断，返回槽无处取值 → 反而 +72 个 unknown（338 → 410）。
   把 `truncateKnownNoReturnCalls` 放在 base summary 之后、final summary 之前反复到
   不动点（结构判据：函数体里没有可达的 `ret`）后，同一个改动从 +72 变成 −92。
3. **对未知外部函数，“非 ABI 输出的寄存器”也可以是返回槽**：跳板把调用者的
   caller-saved 需求（R8-R11 等）转发给目标时，若按 `abi.Outputs` 过滤，这些位会重新
   变回 unknown（实测 246 → 375）。它们是“调用后该寄存器里有值”的接口值，保留更好。

## 数据（hexx64，`--all-confirmed`，快照迭代 ~220 s）

| 指标 | 基线 | P1+P2 |
|---|---|---|
| unknown 总数 | 338 | **246** |
| `return_binding_uses_clobber_value` | 316 | **224** |
| `call_arg_rewrite_missing_binding` | 19 | 19 |
| `call_effect_mixed` | 2 | 2 |
| `range_return_rewrite_missing_value` | 1 | 1 |
| 本地寄存器读 | 9,589 | **9,045** |
| boundary 寄存器读 | 761 | 744 |
| clobber 占位 | 270 | **241** |
| 指令数 | 1,088,067 | 1,077,794 |
| IR 字节 | 83,241,863 | 82,287,969 |
| verify | ok | ok |

- 识别出 94 个纯跳板；`FUN_23bd80` 从 `tail call void @merge_handler_perform_diff()`
  + unknown 变成 `%0 = tail call i64 @merge_handler_perform_diff(); ret i64 %0`。
- `FUN_2975a`/`FUN_328ec` 的 `_Unwind_Resume` 之后变成 `unreachable`，对应 unknown 消失。
- `FUN_d68f0` 对 `FUN_2e4e70`（`__cxa_throw` 包装）的调用点后补上 `unreachable`，
  该函数的 5 个 unknown 归零。
- memcached 指标不变（unknown 1 / local 268 / boundary 91 / clobber 31）；fortune
  x86-64 回归门通过；`ctest` 19/19。

## P3：返回绑定落寄存器读（`return_binding_bare_read`）

`collectFunctionReturnValues` 在"返回槽的值是纯 clobber 图"时原本造
`notdec.unknown`（reason=`return_binding_uses_clobber_value`）。按表示准则
（接口值 > 寄存器读 > unknown），改成在该返回点读寄存器槽的位段（`load @REG` /
`notdec.partial_read.iFULL.iW(@REG, off)`，带
`!notdec.register.summary_ssa.call_effect_read reason=return_binding_clobber`）。
选项 `return_binding_bare_read` 默认 true，配置键同名。

| 指标 | P1+P2 | +P3 |
|---|---|---|
| unknown 总数 | 246 | **22** |
| `return_binding_uses_clobber_value` | 224 | **0** |
| 本地寄存器读 | 9,045 | 9,230 |
| boundary 寄存器读 | 744 | 783 |
| 指令数 | 1,077,794 | 1,077,794 |

残留总量（unknown + 本地寄存器读 + boundary 寄存器读）两者都等于 10,035——这是纯表示替换：
把 224 个"丢掉寄存器/位段/位置"的 unknown 换成可后续提升的寄存器读。语义上这些位本来
就是"出口处的寄存器值"，寄存器读保留了它，后续可以由 ReturnEntryMask 的入口形参闭合
（待做项）把它们提成形参。

## 后续

- 入口形参闭合：P3 换出来的寄存器读是 `ReturnEntryMask`（出口要交回、入口只能来自形参的位）
  的典型场景，下一步按 Arch2.md 第 13 节把它们提升成入口形参，才能真正减少残留总量。
- 跳板还可以更进一步：选函数时判定（`jmp` 目标在 `.plt` + 槽对齐/填充）后直接不生成
  函数体、用 alias 承接地址；当前实现是 IR 层“签名与目标一致”，已经能消掉这两类 unknown。
