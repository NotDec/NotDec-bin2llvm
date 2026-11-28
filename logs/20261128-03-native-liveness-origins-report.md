# hexx64 当前活跃性源头报告（LivenessOriginReports，2026-11-28）

## 用户原始 prompt

> 当前在hexx64.so上，有一些保守的分析，使得函数多了很多参数和返回值透传的情况。后面有个叫好像LivenessOriginReports的步骤负责找到这些问题的根源。当前代码又更新了一版了，再看看当前状态下的根源有哪些，都是什么问题。时间非常紧迫，要复用之前的快照。

> 对于vararg 的问题，当前的interface-pruning难道不会主动去掉没有用的部分吗？

## 跑法（复用快照，DEBUG.md §2.1.1 / §2.1.2）

1. 复用 `/tmp/hexx-pad-snap/000-stack-pad-slot-before.bc`（11-27 17:33 的 instcombine 后快照）：
   旧快照的 `stack-pad-slot-after` 早于 11-28 的 pad-reclaim 提交，不能直接当 RE 输入。
2. 当前二进制先跑 `stack-pad-slot`（10 s）得到当前代码的 RE 输入：
   `/tmp/hexx-cur2/snap/000-stack-pad-slot-after.bc`。
3. 全量跑（`--start-stage register-elimination`）：**4m07s**，产物 `/tmp/hexx-cur2/full.err`、`full.ll`。
4. A/B 用的 summary-only 跑（`register-elimination` + `rewrite:false`，1m54s）：
   `re.err`/`re.ll` 与 `NOTDEC_TRACE_LIVENESS=R10` 的 trace 产物；**这些 rewrite:false
   残留已按要求清理**，只保留 `full.err`/`full.ll` 与 `snap/` 快照链。

**结论先行**：summary-only 的 `rewrite:false` 会跳过 vararg 恢复（见 §2），所以 vararg 保存区
会漏进 `MayUseEntry`；汇报口径必须用**全量跑**。下面表格以全量跑为准，summary-only 只作对照。

## 1. 当前报告（全量跑；CF/ZF 已整体消失）

| 寄存器 | nodes | edges | sources | sinks | pass_through |
|---|---:|---:|---:|---:|---:|
| R8 | 527 | 1155 | 13 | 120 | **394** |
| R9 | 1269 | 4161 | 11 | 238 | **1020** |
| RSI | 669 | 1205 | 107 | 151 | **411** |
| RDX | 494 | 562 | 180 | 150 | 164 |
| RDI | 393 | 621 | 78 | 81 | 234 |
| RCX | 173 | 224 | 27 | 55 | 91 |
| R10 | 448 | 1149 | 3 | 93 | **352** |
| R11 | 444 | 1135 | 5 | 91 | **348** |
| RAX | 3767 | 8876 | 2930 | 661 | 176 |
| RBX / R12 / R13 / R14 | 5 / 2 / 2 / 2 | 3 / 1 / 1 / 1 | 3 / 1 / 1 / 1 | 2 / 1 / 1 / 1 | 0 |

Top sources（全量跑，除 FUN_fb2e0 是 `external_arg`、FUN_2b3900 带 `abi_root`，其余都 `local_read`）：

- R9：`FUN_340d90(1174) FUN_1a7130(1150) FUN_110960(1149) FUN_1156e0(1149) FUN_12b020(1149) FUN_14d620(1149) FUN_ac680(1149) FUN_e9a20(1149) …(+3)`
- R8：`FUN_340d90(428) FUN_12bb90(374) FUN_81a60(374) FUN_1156e0(373) FUN_1d01c0(76) FUN_1d52d0(76) FUN_fb2e0(external_arg,70) FUN_1c9070(20) …(+5)`
- R10：`FUN_340d90(428) FUN_1156e0(373) FUN_1d52d0(71)`
- R11：`FUN_340d90(419) FUN_128600(368) FUN_12bb90(367) FUN_1156e0(365) FUN_1d01c0(70)`
- RSI：`FUN_1971f0(346) FUN_195880(345) FUN_1a6ac0(345) FUN_340d90(287) FUN_289f20(286) …(+99)`
- RCX：`FUN_231290(68) FUN_1ef7d0(42) FUN_1f0330(42) FUN_1f06c0(42) FUN_1f0790(42) FUN_19f8c0(24) FUN_340d90(14) …(+19)`

## 2. vararg：callee 侧已被 vararg 恢复修掉，不是 liveness 的根源

`NativeVarArgRewrite` 在 summary 之前跑，但 `RewriteVarArgs` 被 `EnableRewrite` 门控
（`NativeRegisterElimination.cpp:193`）：

```cpp
varArgOptions.RewriteVarArgs = options.EnableVarArgRecovery && options.EnableRewrite;
```

所以 `rewrite:false` 时保存区没被换成 `llvm.va_start`，序言的 `load @RCX/@R8/@R9` 就变成
`MayUseEntry`，把六个实参寄存器都撑成形参。全量跑里这些读已经消失：

- `FUN_296910`：全量 `define internal void @FUN_296910(i8 %0, ...)`（只剩 `AL` 计数）；
- `FUN_2a21b0`：`(i64 %0, i64 %1, i32 %2, i8 %3, ...)`（固定形参 + AL）。

A/B（全量 vs summary-only）：

| 寄存器 | nodes | sources | pass_through |
|---|---:|---:|---:|
| R8 | 1726 → **527** | 34 → **13** | 1305 → **394** |
| R9 | 1903 → **1269** | 33 → **11** | 1474 → **1020** |
| RCX | 868 → **173** | 43 → **27** | 535 → **91** |
| RDX | 674 → **494** | 189 → **180** | 284 → **164** |
| R10 / R11 / RDI / RSI / RAX | 不变 | 不变 | 不变 |

## 3. interface-pruning 为什么不裁 vararg：两道显式例外

1. **调用点尾部实参全部当根**（`InterfacePruning.cpp:760-773`）：对内部 vararg callee，
   `callee->arg_size()` 之后的所有实参都 `markValue`，注释写明"消费是动态的，按 ABI 边界当根"。
2. **vararg callee 的命名形参永不裁**（`InterfacePruning.cpp:864-876`）：
   `if (!useful && !varArg) unusedParams.push_back(index);`——`varArg` 直接豁免。
   （返回字段没有这个豁免，vararg 函数的返回槽照裁。）

所以 `appendAbiVarArgSlots`（`FunctionBuilderSignature.cpp:462`）在每个内部 vararg 调用点
把**全部整型 + 全部浮点 ABI 输入槽**都塞进去，pruning 一个都不裁。实测全量产物：

```llvm
define internal void @FUN_296910(i8 %0, ...)
call void (i8, ...) @FUN_296910(i8 0, i64 %679, i64 %2, i64 3434615, i64 %680, i64 %681, i64 %682)
```

149 个内部 vararg 调用点、985 个实参槽 vs 302 个命名形参 = **683 个多余槽**（平均 4.6 个/调用），
全部保留到最终 IR。这是真实浪费（每个调用点多算 6 个整型 + 最多 8 个浮点值），
但它发生在签名重建阶段、在 liveness 之后，**不是** R8/R9/R10 活跃性透传图的来源。

正确的修法不在 pruning（判据上确实无法证明 va_arg 不读某个槽），而在
`appendAbiVarArgSlots`：只传"调用点确实定义过的寄存器"或"callee 的 va_arg 实际读到的保存区槽"。

## 4. 剩下的真实透传：hub 函数 + 本地临时值

### 4.1 巨型 hub 函数（R8/R9 的主因）

`FUN_340d90`（693 loads / 399 calls）、`FUN_1156e0`、`FUN_12b020`、`FUN_110960`、`FUN_1a7130`
等同时是 R8/R9/R10/R11/RDI/RDX/RSI 的 top source。它们把多个寄存器值跨大量内部调用保活，
每个"callee 可能改写"的调用点都变成一条返回槽 → 下游整片透传。
其中一部分确实是入口实参（`FUN_1156e0` 的 `MayUseEntry` 含 R8/R9/RCX/RDI/RDX/RSI），
另一部分不是（`FUN_340d90` 的 `MayUseEntry` 只有 `FS_OFFSET,RDI`；`FUN_12b020` 同）。

### 4.2 本地临时值的读被记成 root（R10/R11，最干净的无根源样本）

R10 的 3 个 source 都**不在** `MayUseEntry` 里（`FUN_340d90={FS_OFFSET,RDI}`、
`FUN_1156e0`、`FUN_1d52d0`）。例 `FUN_340d90`：R10 在 `bb_342c75/bb_343d42/bb_343e22`
被写成常量 2/4/8（`store i64 2/4/8, ptr @R10`），`bb_342c86` 再读（0x342ca1
`mov %r10d,-0x1fc(%rbp)`）。源头归因只要块里有寄存器读就记，不要求该读向上暴露，
于是本地临时值被报成 reach=428 的"根源"，352 个函数在替它透传。
**R10 的 448 节点图没有任何真实入口输入。**

### 4.3 setcc 字节写 + 宽读（FUN_1d01c0，全量跑里已降为小 hub）

`FUN_1d01c0` @0x1d0521：`setne %r8b; setbe %r11b; and %r11d,%r8d; test %r8b`。
IR 是 `partial_write.i64.i8(@R8/@R11)` 后接 `partial_read.i64.i32`，高 24 位保留位只能在入口
找到定义 → `MayUseEntry{R8,R11}`。实际只观察 bit 0；全量跑里该函数 reach 从 1672 降到 76，
但仍留着一个可收窄的入口读。

### 4.4 不是问题

RAX 2,930 个 source、pass_through 仅 176：返回寄存器，调用后读 RAX 是真实源头；
`FUN_2b3900(local_read+abi_root)` 是顶层导出，正常。

## 5. 建议的下一步

1. `appendAbiVarArgSlots` 收窄：每调用点少传 ~4.6 个槽，去掉 683 个多余实参槽
   （改签名重建，不动 pruning 判据）。
2. 源头归因收紧：只有"被观察位非空 + 该位向上暴露（`MayUseEntry`）"的读才记 `local_read`
   源头 → R10/R11 这类本地临时链直接 sources=0，暴露透传本身没有真实根源。
3. setcc + 宽读收窄：让被观察位把 `and` 两侧的 `partial_read` 收窄到 1 位。
4. 注意口径：以后汇报 liveness 数据必须用全量跑（或把 vararg 恢复单独拆成 stage，
   让 `rewrite:false` 也能带上它），否则 vararg 保存区会虚增 R8/R9/RCX 的图。

## 6. 复现

```bash
# 当前代码的 RE 输入（补齐 11-28 的 pad 改动）
build/bin/notdec-native-llvm /tmp/hexx-pad-snap/000-stack-pad-slot-before.bc \
  --config /tmp/hexx-cur2/pad.json --dump-stages /tmp/hexx-cur2/snap --dump-stage-bitcode \
  -o /tmp/hexx-cur2/pad.ll
# 全量（报告口径）
build/bin/notdec-native-llvm /tmp/hexx-cur2/snap/000-stack-pad-slot-after.bc \
  --start-stage register-elimination --register-ssa-summary -o /tmp/hexx-cur2/full.ll
```

## 补充：setcc 模式归谁（2026-11-28 追加）

`setcc` 是 x86 条件置位指令族（`setne`/`setbe`/`sete`/`setl` …）：按上一条 `cmp`/`test`
的标志把 **低 8 位** 写成 0/1（如 `%r8b`），64 位寄存器的其余位不动。

`FUN_1d01c0` @0x1d0521 的二进制：

```asm
setne %r8b
setbe %r11b
and   %r11d,%r8d     ; 32 位 and：读满 32 位，高 24 位是保留的陈旧位
test  %r8b           ; 真正被观察的只有 bit 0
```

IR（`partial_write.i64.i8` + `partial_read.i64.i32`）是 x86 语义的忠实展开，**不是 lifter 的错**；
effect 事实也只是如实把 32 位读记成 `MayUseEntry{R8,R11}`，是受害者不是原因。

问题在两层定点的耦合：`observedWrites` 用寄存器级活跃位当"这次写的观察位"
（`RegisterSummarySignature.cpp:107`）。本机 trace（`NOTDEC_TRACE_LIVENESS=R8`）证据：

- 首个分析轮里该读的 demand = `0xFF`（值层知道只需要低字节）；
- 收敛后 demand 变回 `0xFFFFFFFF`：`store i64 %174, @R8` 的 observed = `0xFFFFFFFF`，
  因为 `LIVEMASK bb=bb_1d0521 in=FFFFFF00 out=FFFFFFFF`——循环回边/返回侧 LiveOut 把整个
  R8 记成"之后还要读"，并不是这条 AND 的值真被 32 位使用；
- 于是 8 位 demand 被顶回 32 位，`NARROWSITE` 里 FUN_1d01c0 有 RAX/RDX/R15 的读窄化，
  但这两条 R8/R11 读没有窄化。

自持环：读 32 位 → 写观察 32 位 → demand 32 位 → 读不窄化 → 高位成为入口值
（`LiveIn=0xFFFFFF00`）→ 调用者必须传 R8 → 被调函数要返回 R8（`return_entry_mask`）→
LiveOut 又让写观察保持 32 位。纯返回侧透传的证据：`FUN_1d0fd0` 的 IR 里没有任何 @R8 访问，
却有 `LIVEOUT caller=FUN_1d0fd0 callee=FUN_1d01c0 bits=FFFFFF00`。

候选修法：

- A（principled）：写观察位改成按 def/按值观察（从这条值真正的消费者算，这里只有 `test %r8b`
  的 8 位），不再用寄存器级 may-liveness 当观察位；
- B（idiom）：识别 `partial_write byte + 32 位 and`，把 and 的 demand 夹到被写宽度；
- C（止血）：demand 初值不从 LiveOut 侧注入，只从函数内真实消费者算，先断开环。

R9 有同样的签名（5 个函数 `LiveIn=0xFFFFFF00`），属同一族。
