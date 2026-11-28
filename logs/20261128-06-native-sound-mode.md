# register-elimination 的 sound 模式（2026-11-28）

## 用户原始 prompt

> 先不管这个例子，我当前确实觉得问题传播得有点过分了。这样吧，为了论文里好说清楚，加一个
> 开关叫做 sound 模式，默认关。开启这个开关后，就按照 arch2.md 底部的之前的那些保守策略，
> 尽量多透传的策略来，不要在意传参的参数或者返回值的数量爆炸，尽量保证分析的 sound，减少
> 启发式策略，比如之前的只有从 0 开始的才弄成参数也关闭。
> 然后当前的默认关闭的模式下，就继续看看怎么让当前这种一个点出问题，影响的范围还是尽量小一点。
> 改好之后，替换掉 Arch2.md 底部的说法吧。

## 1. sound 模式（`register-elimination.options.sound`，默认 false）

四件事：

1. **中段位段也建形参**：`shapeForInternalFunction` 的 `paramMask.countr_zero() != 0` 限制
   在 sound 下关闭（`allowMidRegisterParams` 一路从 `NativeRegisterEliminationOptions::Sound`
   传到 `buildInitialSignatureShapes` → `shapeForInternalFunction`）。
2. **carrier-first**：`finalSummaryOptions.InitializeAllWrittenLive = options.Sound`，
   内部函数所有 `MayBeDefined` 位先当 `LiveOut`。**例外：>64 位的向量寄存器不参与**
   （`RegisterSummaryRewrite.cpp` 的 seed 循环里按 `registerBitWidth` 过滤）。
3. **不裁剪**：sound 时写模块标记 `!notdec.sound`；`runInterfacePruningStage` 见到就跳过。
4. 未知外部参数仍走调用点证据推断（NoInputs），没有用 `AbiInputs`。

**为什么不用 `AbiInputs`**：它会"假设未知外部读全部 ABI 输入"，把 8 个向量参数寄存器
也当成输入；hexx64 实测 ZMM 的 `call_effect_mixed` unknown **86,254** 条、IR 228 MB，
不是"载体不丢"而是换了一种爆法。去掉之后 unknown 只比默认多 7 条。

## 2. 效果（hexx64，2026-11-28，`--start-stage register-elimination` 全量，同一 frame.bc）

| 指标 | 默认 | sound |
|---|---:|---:|
| 形参总数 | 13,601 | 14,151 |
| 返回字段总数 | 5,652 | **47,871** |
| 最大形参 / 返回字段 | 11 / 8 | 11 / 15 |
| 寄存器读（local + boundary） | 2,407 + 337 | **40,123 + 9,081** |
| `notdec.unknown` | 23 | 30 |
| IR 体积 | 54 MB | **115 MB** |
| 耗时 | 250 s | 214 s |

R9 活跃性图：默认 `nodes=1245 sources=10 pass_through=1000` → sound
`nodes=3904 sources=3020 pass_through=68`：透传链被显式形参摊开，代价是接口和 IR。

`llvm-as` + `opt -passes=verify`：两种模式都通过。

## 3. 默认模式的 blast radius 实验（已回退）

按"活跃性传播与形状物化同规则"的直觉，在 `applyCallLiveness` 里对
`!AllowMidRegisterParams` 的 `entryNeeds` 加 `countr_zero != 0` 跳过（与形状侧拒绝
中段形参对齐）：

- 本地寄存器读 2,407 → **2,289**（-118），boundary 337 → 328；
- 但调用点的返回侧载体也随之收窄：`call_effect_mixed` unknown **23 → 98**。

按值优先级（接口值 > 寄存器读 > unknown）这是负优化，已回退。正确方向是把
`MayUseEntry`（入口侧需要）与 `ReturnEntryMask`（返回侧载体）两条传播拆开，只掐前一半；
见 Arch2 §10.3。

## 4. 复现

```bash
# 默认
build/bin/notdec-native-llvm /tmp/hexx3/frame.bc --start-stage register-elimination \
  --register-ssa-summary -o /tmp/hexx7/full.ll 2> /tmp/hexx7/full.err
# sound（config 里 register-elimination.options.sound = true）
build/bin/notdec-native-llvm /tmp/hexx3/frame.bc --start-stage register-elimination \
  --config /tmp/sound-full.json --register-ssa-summary -o /tmp/hexx9/full.ll 2> /tmp/hexx9/full.err
```
