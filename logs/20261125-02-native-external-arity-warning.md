# unknown external 零操作数 callsite 的参数数量推断 warning

## 用户原始 prompt

> 这个行为先保留，不做任何实质的修复，仅对这种不太确定的函数参数数量的推断打印出
> warning 吧。然后 override 的方式设置一下这个函数的参数数量是 0 看看

## 结论

`get_func` 没有 prototype；它是 unknown external，参数数量来自
`inferExternalCallShapes` 的 callsite evidence：

```text
callee=get_func arity=0..10/final=(fixed=0,...)
reason=inconsistent_unknown_external_arity uses=122
reason=inferred_unknown_external_vararg uses=122
```

`FUN_fb2e0` 的 `call void @get_func()` 没有操作数，但 `callsiteOrigin` 把默认
entry state 的 R9 判成 `ForwardedEntry`，`localDefinitionPrefix` 又把它算成
forwarded 参数，于是该 callsite 被推断成 10 个参数（含 R9），signature rewrite
把 `%R9.arg` 填进 `get_func`。汇编里这个调用没有设置 R9。

行为按要求保留，只新增 warning：

- `RegisterExternalShapes.cpp`：unknown external callsite 满足
  `arg_size()==0 && inferred args > 0` 时，按 callee 去重打印
  `zero_operand_callsite_inferred_args`，detail 是 `operands=0 inferred=N`。
- 不改 `callsiteOrigin` / `localDefinitionPrefix` / arity 推断。

## Override 验证

原型 JSON（root map 格式，不是 `{"prototypes": {...}}`）：

```json
{
  "get_func": {
    "fixed_args": 0,
    "vararg": false,
    "noreturn": false
  }
}
```

命令：

```bash
build/bin/notdec-native-llvm /tmp/hexx-ana-snap/000-instcombine-after.bc \
  --start-stage register-elimination --register-ssa-summary \
  --external-prototypes /tmp/get_func0.json \
  --metrics-json /tmp/hexx-getfunc0c.metrics.json \
  -o /tmp/hexx-getfunc0c.ll
```

结果：

- `FUN_fb2e0`：6 参数（含 R9）→ 2 参数 `(i64 RDI.arg, i64 RSI.arg)`；
- `get_func` 调用：10 参数 → `call i64 @get_func()`；
- 寄存器读：5,128 → **5,038**（local 4,599 + boundary 439），−90；
- unknown 21，verify ok；
- `get_func` 的 `arity=0..10` warning 消失；
- 零操作数 warning 去重后只剩每个 callee 一条（如 `qfree`）。

但 `FUN_83bc0` 仍有 R9 形参，`FUN_803b0` 仍返回 `{i8,i64}`，`FUN_16afc0` 仍返回
`i24` R9；说明 `get_func` 只是这条 R9 链的一个来源，后面还有其它 R9 来源（例如
`FUN_803b0` 的 call-clobber read）。

## 后续（未做）

- 若要根治：`ForwardedEntry` evidence 要求 caller 的 `MayUseEntry` 覆盖该 mask；
  或零操作数 callsite 的 forwarded 前缀直接按 0 处理。
- 本次只加 warning + override 验证，未改推断行为。
