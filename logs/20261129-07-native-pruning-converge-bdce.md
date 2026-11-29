# interface-pruning 时序 + BDCE + 外层收敛（2026-11-29）

## 用户原始 prompt

> 试试这个思路：
>
> 1. 立竿见影：调整 Pipeline 时序 + 外层 (化简 → interface-pruning) 收敛
>
>   • 先在 final-cleanup 之后、interface-pruning 之前插入一轮 instcombine（建议在
>     runInstCombineStage 或新增选项里补上 BDCEPass）：
>       • final-cleanup 把 notdec.reg.insert/extract 展开成标准位运算后，立刻让 InstCombine + BDCE（LLVM 的
>         DemandedBits 死代码消除，比 InstCombine 局部递归更能穿过多层 PHI 环）把
>         FUN_1d52d0 这类 trunc(and(or(shl(hi, 8), lo))) 的假依赖全部切掉。
>       • 然后 interface-pruning 看到的就是干净的消费关系，FUN_1d0fd0 和 FUN_1d01c0 的 R8[8:32) /
>         R10[8:32) 返回槽、中段计算和上游寄存器读会被整链裁掉。
>   • 外层小循环（最多 2~3 轮，无删改即停）：
>       • interface-pruning 裁掉返回槽/形参并重建函数体后，若 ParamsRemoved + ReturnFieldsRemoved
>         > 0，跑一轮 instcombine(+bdce)，若 IR 有化简再跑一次 interface-pruning。这样就能把跨函数级联
>         露出的死通道也收干净。
>
> 看看它说的对不对，然后按这个思路做一下试试

## 0. 结论

1. **这个思路是对的，而且真的把那一族死通道整链删掉了**：`FUN_1f04a0/FUN_1f06c0/FUN_1f0620/
   FUN_1efa20` 的 `{i64, i24, i24}` 返回槽全部收成 `i64`，模块里返回 `i24` 的函数
   35 → 18，中段读 `R9[8:32)` 15 → 1、`RCX[8:32)` 23 → 9。
2. **它之所以有效，缺的正是 BDCE**。之前我实测过"pruning 前插一轮普通 InstCombine"只
   多裁 34 个字段；普通 InstCombine 只做局部递归，看不穿 `phi → and i24 0 → zext/shl/or`
   这类跨块/多层死位。BDCE 按位追踪，先把 `and i24 0` / 死位生产者删掉，字段的需求才
   真正消失。
3. **外层循环本身在 hexx64 上没有额外收益**（第 2 轮 `dropped=0` 即停），因为第 1 轮之前
   那次化简已经把级联的值清干净了。但保留 `rounds=2` 作为保险：它现在的成本只是多一次
   分析（<2 s），而且"无删改即停"是实测生效的。
4. **必须先修 materializer 的一个潜伏 bug**：把 IR 规范化之后再进 pruning（本方案的必要
   条件）会直接触发 `Instruction does not dominate all uses`。根因是块内克隆落位逻辑，
   见 §2。这个 bug 之前一直潜伏着（默认 pipeline 恰好没触发）。
5. 剩下的中段 relay（如 `FUN_dfd90` 的 `RDX[8:32)`）**是真的有 416 个调用点在 extract**
   并送进 store/实参；它们不属于"时点/假依赖"，要删只能走源头（不建纯 relay 的返回槽）
   或位级需求，不在本轮范围。

## 1. 实现

### 1.1 新增 BDCE（`lib/core/NativePipeline.cpp`）

- `runInstCombineStage` 的 pass 序列抽成 `runFunctionSimplification(Module, Pinned,
  EarlyCSE, Bdce, Excluded)`，BDCE 打开时序列为
  `[EarlyCSE] → InstCombine → BDCE → InstCombine → SimplifyCFG`
  （BDCE 删掉死位生产者后常留可折叠残余，所以补一次 InstCombine）。
- 新 stage 选项 `instcombine.options.bdce`（默认 `false`，只在新时序的那一轮打开）。
- 默认序列在 `final-cleanup` 与 `interface-pruning` 之间插入一轮 `instcombine`，并对
  **紧跟 final-cleanup 的那一轮**自动置 `bdce=true`（`defaultNativeConfig` 里按
  "final-cleanup 之后第一个 instcombine"判定）。

### 1.2 外层收敛（`runInterfacePruningStage`）

`interface-pruning.options.rounds`（默认 2）：

```text
round 1: analyze → materialize（裁 + 重建）
round n: [EarlyCSE+InstCombine+BDCE+InstCombine] → analyze
         若 UnusedParams+DroppedReturns 为空 → break（不重建）
         materialize → 若本轮 ParamsRemoved+ReturnFieldsRemoved == 0 → break
```

早期版本第 2 轮即使什么都没裁也会重建整个模块（+8 s）；现在先看分析结论再决定重建。

### 1.3 materializer 支配性修复（`InterfacePruning.cpp`）

两个独立原因，都是"插入点属于另一块"：

1. `insertValue`：`insertBefore` 可能是别的块的终结符（逐字段填 phi 入边时一路往下传），
   `Instruction::insertBefore` 会按**那个**块落位。修法：`insertBefore->getParent() != block`
   时忽略它，按本块收尾。
2. `insertCloned`：克隆被按需（DFS 序）拉进来时带着 `insertBefore`，于是同一个块里的
   多条克隆被依次塞到插入点前面，块内顺序变成 DFS 序（定义排在用它的指令之后）。修法：
   **克隆一律按旧指令在旧块里的相对顺序（`OldOrder`）落位**，不再使用 `insertBefore`。

修复前：`prune → instcombine → prune` 必定崩在 verifier；修复后通过。

## 2. A/B（hexx64）

### 2.1 stage 级（同一份 `007-interface-pruning-before.bc`）

| 配置 | 裁掉字段 | useful 寄存器读 | partial_read | 全寄存器读 | 审计 reads | 审计 unobserved | 时间 |
|---|---:|---:|---:|---:|---:|---:|---:|
| A 基线（rounds=1） | 2253 | 696 | 297 | 692 | 714 | 29 | 9.3 s |
| B（前面加一轮 instcombine+BDCE） | 2287 | 658 | 269 | 663 | — | — | 10.6 s |
| D = A + BDCE + rounds=3 | 2287 | 658 | 269 | 661 | **683** | **0** | 12.4 s |

`D` 的第 2 轮 `dropped=0` → 提前停（`rounds` 有效但无额外收益）。

### 2.2 端到端（同一份 `002-register-elimination-before.bc` + `--start-stage register-elimination`）

| 指标 | 基线 | 新默认 | Δ |
|---|---:|---:|---:|
| `register_reads.local` | 539 | **510** | -29 |
| `register_reads.boundary` | 146 | 146 | 0 |
| `register_reads.unobserved` | 29 | **0** | **-29** |
| `clobber_placeholders` | 27 | 27 | 0 |
| `unknown.calls` | 19 | 19 | 0 |
| 指令数 | 1,045,802 | **1,030,112** | -15,690 |
| `partial_read` 条数 | 295 | 267 | -28 |
| 返回 `i24` 的函数 | 35 | **18** | -17 |
| 时间 | 221.9 s | 224.1 s | +2.2 s |

`unobserved` 归零的含义：pruning 的判定和最终 IR 一致了——以前是"pruning 时有用、
后续 instcombine 把消费删掉"，现在是"化简在前、裁剪在后"。

形态核对（最终 IR）：

```text
FUN_1d0fd0: i8(i64,i64)          FUN_1f06c0: i64(i64,i64)
FUN_1d01c0: i32(i64)             FUN_1f0620: i64(i64,i64)
FUN_1f04a0: i64(i64,i64)         FUN_1efa20: i64(i64,i64,i32)
```

`FUN_1f04a0`/`FUN_1f06c0`/`FUN_1efa20` 原来都是 `{i64, i24, i24}`（两个中段 relay 槽）。

### 2.3 验证

- `/sn640/NotDec/llvm-22.1.0.obj/bin/llvm-as` + `opt -passes=verify`：通过；
- `ctest`：24/24；
- `--print-config` 能导出 `bdce` / `rounds`，`--list-stages` 默认值不变（`bdce=false`、
  `rounds=2`）。

## 3. 为什么之前"插一轮 InstCombine"没效果（纠正此前结论）

之前用普通 InstCombine 测的时候得到"只多裁 34 个字段、还会崩"，于是判断"时点不是杠杆"。
这次的差别是 **BDCE**：

- 普通 InstCombine 的 demanded-bits 传播是局部递归，遇到 `phi` 就停；
- 本族死通道的形态是
  `… → and i24 0, %relay → phi i24 → zext/shl 8/and 0xFFFFFF00/or`，
  死位要跨 phi、跨块才能证明；BDCE 的位级 DCE 能删掉 `and i24 0` 之后整条上游，
  字段的需求随之消失，pruning 才能把 `i24` 返回槽裁掉。

## 4. 剩余问题（不在本轮）

1. **纯 relay 且被真实消费的中段槽**：`FUN_dfd90` 的 `{i64, i24}`，`RDX[8:32)` 是入口寄存器读
   原样返回，最终 IR 里仍有 416 个调用点 `extractvalue ..., 1` 并送进 store/实参。
   审计口径下它们"有观察者"，属于"接口模型把中段 relay 当通道"的问题，要么在 shape 层
   不建这种槽（Arch2 §10.3 的 `ReturnEntryMask` 中段门），要么做位级需求。
2. `interface-pruning` 现在仍然只有"按字段裁"，没有位级/收窄；本轮的收益来自"把假依赖
   提前清掉"，不是"位级判定"。
3. `sound` 模式（`!notdec.sound`）跳过 pruning，新时序对它没有影响（只是多跑一轮化简）。

## 5. 复现

```bash
# 快照（一次性）
build/bin/notdec-native-llvm /sn640/NotDec-Exp/Bench2/hexx64.so --all-confirmed \
  --gtirb /tmp/hexx64/hexx64.gtirb --register-ssa-summary \
  --dump-stages /tmp/hexx-p2-snap --dump-stage-bitcode -o /tmp/hexx-p2.ll

# stage 级 A/B（~10 s 一轮）
cat > /tmp/pA.json <<'EOF'
{"schema_version":1,"pipeline":[{"stage":"interface-pruning","options":{"rounds":1}},
 {"stage":"instcombine"},{"stage":"erase-dead-helpers"}]}
EOF
cat > /tmp/pD.json <<'EOF'
{"schema_version":1,"pipeline":[{"stage":"instcombine","options":{"bdce":true}},
 {"stage":"interface-pruning","options":{"rounds":3}},
 {"stage":"instcombine"},{"stage":"erase-dead-helpers"}]}
EOF
build/bin/notdec-native-llvm /tmp/hexx-p2-snap/007-interface-pruning-before.bc \
  --config /tmp/pD.json -o /tmp/oD.ll

# 端到端（~225 s）
build/bin/notdec-native-llvm /tmp/hexx-p2-snap/002-register-elimination-before.bc \
  --start-stage register-elimination --register-ssa-summary \
  --metrics-json /tmp/e2e-def.metrics.json -o /tmp/e2e-def.ll
```

## 6. 复核与第二期补齐（2026-11-29）

复核 `8cbff7e` 后修了 2 处边界隐患，并补齐了 `interface-pruning` 的诊断与精准度：

1. **修复 `insertCloned` 对 `PHINode` 的落位**（`InterfacePruning.cpp`）：
   按 `OldOrder` 落位时，若 Pass B/C 通过 `insertValue` 在块内插入了不在 `BlockClones` 里的非 PHI 合成指令，按需克隆的旧 PHI 可能被插到非 PHI 之后触发 verifier 报错。改为 `isa<PHINode>(clone)` 时永不晚于 `block->getFirstNonPHI()`。
2. **修复第 2 轮早停条件**（`NativePipeline.cpp`）：
   `Removable` 按 `Config.RemoveParams` / `Config.RemoveReturns` 分别累计，避免关掉某项裁剪时仍空跑一次全模块重建。
3. **修复 `shouldClone` 误克隆死 helper**（`InterfacePruning.cpp`）：
   去掉 `deadHelper && call->use_empty()` 中的 `call->use_empty()` 限制（旧函数里的死 `partial_read` / `unknown` 只要还有死 user 就会被误克隆）；只要不在 `UsefulValues` 里就跳过。
4. **本地未逃逸 `alloca` 偏移敏感**（`InterfacePruning.cpp`）：
   `markAggregateStores` 通过 `stripAndAccumulateConstantOffsets` 按字节区间 `[start, end)` 过滤，互不重叠的局部栈槽不再互相点亮；命中的局部 `store` 记入 `UsefulValues` 供 `shouldClone` 直接复用（同时 `volatile`/`atomic` load/store 统一按可观察处理）。
5. **归因诊断（锚点追踪）**（`InterfacePruning.cpp`）：
   开启 `NOTDEC_JUSTIFY_TRACE=<fn1>,<fn2>` 时记录 BFS 父指针，打印每个 useful 返回字段 / 形参 / 寄存器读到达根 sink 的最短路径（平时零开销）。

### 验证结果

- `hexx64` 同一份 `/tmp/hexx-p2-snap/007-interface-pruning-before.bc`（`instcombine(bdce=true) → interface-pruning(rounds=2) → instcombine → erase-dead-helpers`）：
  - `unused_params`: 209 → **211**（+2）；
  - `instructions`: 1,030,112 → **1,030,022**（-90）；
  - `register_reads.local`: 510，`unobserved`: 0，`unknown.calls`: 19；
  - `llvm-as` + `opt -passes=verify` 通过。
- 实测 `NOTDEC_JUSTIFY_TRACE=FUN_dfd90,FUN_1d0fd0` 直接定位了 `FUN_dfd90` 的 `RDX[8:32)` 锚点：
  `FUN_dfd90:partial_read(RDX[8:32)) -> ret[2] -> FUN_effc0 -> FUN_f18e0 -> FUN_f1ab0 (zext+shl+or 拼进 RAX) -> ... -> external_return:FUN_f3f40[0]`。
- 新增单测：`native_interface_closure_test`（本地 `alloca` 偏移敏感）、`native_interface_materialize_test`（带死 user 的死 `partial_read` 不再被克隆）；`native_interface_*` 与 `fortune` x86_64/i386 全通过。
