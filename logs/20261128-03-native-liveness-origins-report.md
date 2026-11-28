# hexx64 当前活跃性源头报告（LivenessOriginReports，2026-11-28）

## 用户原始 prompt

> 当前在hexx64.so上，有一些保守的分析，使得函数多了很多参数和返回值透传的情况。后面有个叫好像LivenessOriginReports的步骤负责找到这些问题的根源。当前代码又更新了一版了，再看看当前状态下的根源有哪些，都是什么问题。时间非常紧迫，要复用之前的快照。

## 跑法（复用快照，DEBUG.md §2.1.1 / §2.1.2）

1. 复用 `/tmp/hexx-pad-snap/000-stack-pad-slot-before.bc`（11-27 17:33 的 instcombine 后快照）：
   旧快照的 `stack-pad-slot-after` 早于 11-28 的 pad-reclaim 提交，不能直接当 RE 输入。
2. 当前二进制先跑 `stack-pad-slot`（10 s）得到当前代码的 RE 输入：
   `/tmp/hexx-cur2/snap/000-stack-pad-slot-after.bc`。
3. 从该快照只跑 `register-elimination` + `rewrite:false`（**1m54s**），`--register-ssa-summary`；
   另跑一次 `NOTDEC_TRACE_LIVENESS=R10` 取逐读细节。
   产物：`/tmp/hexx-cur2/re.err`（报告）、`re.ll`、`trace.err`。

`rewrite:false` 只跳过签名重写/vararg 重写；活跃性源头报告在 summary 阶段产生，与全量跑一致。

## 当前报告（CF/ZF 已消失，确认 11-28 的 repz 预检查前递生效）

| 寄存器 | nodes | edges | sources | sinks | pass_through |
|---|---:|---:|---:|---:|---:|
| R8 | 1726 | 4820 | 34 | 387 | **1305** |
| R9 | 1903 | 5811 | 33 | 396 | **1474** |
| RCX | 868 | 1451 | 43 | 290 | **535** |
| RDI | 393 | 621 | 78 | 81 | 234 |
| RSI | 709 | 1261 | 110 | 164 | 435 |
| RDX | 674 | 847 | 189 | 201 | 284 |
| R10 | 448 | 1149 | 3 | 93 | **352** |
| R11 | 444 | 1135 | 5 | 91 | **348** |
| RAX | 3767 | 8876 | 2930 | 661 | 176 |
| RBX / R12 / R13 / R14 | 5 / 2 / 2 / 2 | 3 / 1 / 1 / 1 | 3 / 1 / 1 / 1 | 2 / 1 / 1 / 1 | 0 |

Top sources（全部是 `local_read`，只有 RAX 的 FUN_2b3900 带 `abi_root`）：

- R10：`FUN_340d90(428) FUN_1156e0(373) FUN_1d52d0(71)`
- R11：`FUN_340d90(419) FUN_128600(368) FUN_12bb90(367) FUN_1156e0(365) FUN_1d01c0(70)`
- R8：`FUN_1d01c0(1672) FUN_1d52d0(1672) FUN_2e3dc0(1666) FUN_a5750(1665) FUN_1d8f30(1662) FUN_1e30a0(1662) FUN_2e4330(1662) FUN_1156e0(1661) …(+26)`
- R9：`FUN_296910(1891) FUN_1f0550(1874) FUN_a5750(1851) FUN_1d8f30(1847) FUN_2e4330(1847) FUN_110960(1846) FUN_1156e0(1846) FUN_12b020(1846) …(+25)`
- RCX：`FUN_19f8c0(737) FUN_2abde0(737) FUN_245840(728) FUN_2a21b0(728) FUN_2ad120(728) FUN_2ad560(728) FUN_2d7c90(728) FUN_2e82a0(728) …(+35)`

## 三类根源

### 1. vararg 保存区读取 → 六个实参寄存器全部变成入口形参（R9/RCX/RDX/RSI/RDI/R8 的主因）

全模块 6,187 个函数里有 **37 个** 带 `!notdec.vararg`。它们的序言无条件保存整型实参寄存器
（RCX/R8/R9，部分还有 RDI/RSI/RDX），再做 `AL != 0` 检查并保存 ZMM0–7。保存动作读入口寄存器，
于是 `MayUseEntry` 直接变成 "六个实参寄存器 + RAX"（metadata `!5708` 这类节点）。

例：`FUN_296910`（R9 source，reach 1891）

```llvm
%unique_6b00_8  = load i64, ptr @RCX   ; 保存区
%unique_6b00_88 = load i64, ptr @R8
%unique_6b00_811= load i64, ptr @R9
%AL = partial_read.i64.i8(@RAX, 0)     ; al 数
```

这些都是二进制里真实存在的寄存器读，但只有 `va_arg` 真正消费到的寄存器才是"参数"；保存区的读
不应让调用点准备六个实参。现在每个调用点都必须答出这六个位，于是顺着调用图摊到几百上千个函数。

### 2. setcc 字节写 + 宽读：保留下来的高位被当成入口值（R8/R11 的 top source）

`FUN_1d01c0`（R8 的 top source，reach 1672）0x1d0521：

```asm
setne %r8b
setbe %r11b
and   %r11d,%r8d     ; 32 位读，高 24 位是 setcc 没写的保留位
...
test  %r8b           ; 真正被观察的只有 bit 0
```

IR 里就是 `partial_write.i64.i8(@R8/@R11, flag)` 之后 `partial_read.i64.i32(@R8/@R11)`
（FUN_1d01c0.ll:900-930）。高 24 位的保留位只能在入口找到定义，于是 `MayUseEntry{R8,R11}`
（`!10789 = {FS_OFFSET,R11,R8,RDI}`）成立，`FUN_1d01c0` 同时成为 R8 的最大源头和 R11 的源头。
按被观察位只需要 bit 0；当前两遍定点没有把这几个读收窄到 1 位（`rewrite:false` 下仍是 32 位读）。

### 3. 本地临时值的读被记成 root（R10 全图没有真正的入口源头）

R10 的 3 个 source 都**不在**各自函数的 `MayUseEntry` 里：

| source | may_use_entry | 含 R10？ |
|---|---|---|
| FUN_340d90 `!5338` | FS_OFFSET, RDI | 否 |
| FUN_1156e0 `!6411` | DF, FS_OFFSET, R13, R8, R9, RCX, RDI, RDX, RSI | 否 |
| FUN_1d52d0 `!5512` | FS_OFFSET, RDI, RSI | 否 |

例 `FUN_340d90`：R10 在 `bb_342c75/bb_343d42/bb_343e22` 被写成常量 2/4/8
（`store i64 2/4/8, ptr @R10`），随后 `bb_342c86` 读它；对应汇编 0x342ca1
`mov %r10d,-0x1fc(%rbp)`，值完全由本函数定义。报告仍把它记成 `local_read` 源头（reach 428）——
源头归因只要块里有寄存器读就记，不要求该读向上暴露（该函数 R10 的 `MayUseEntry` 为 0）。

结论：**R10 的整张 448 节点活跃性图没有任何真正的入口输入**，它的"根源"是本地临时值；
352 个函数只是在替它透传，下游拿到的 R10 返回槽都不是真实接口。

### 4. 不是问题的部分

- RAX 有 2,930 个 source，但 `pass_through` 只有 176：RAX 是返回寄存器，调用后读 RAX
  本来就是真实源头；`FUN_2b3900(local_read+abi_root)` 是顶层导出，属于正常 ABI 根。
- R12/R13/R14 各 1 个 source、0 透传，量级可忽略。
- RDI/RSI/RDX 的 source 大部分是真实 ABI 实参 + 上面的 vararg 保存区；`RDI` 的
  `cuttable_callsites=419`（observable inputs 行）说明其中相当一部分调用点其实不需要这个实参。

## 建议的下一步（按收益/成本排序）

1. **vararg 保存区不算参数**：`MayUseEntry` 跳过"序言把实参寄存器写进 va 保存区"的读；
   同时去掉内部 vararg 调用点无条件塞六个整型实参（`appendAbiVarArgSlots`）。
   验收：同一快照上 RCX/RDX/RSI/RDI/R8/R9 的 reach/pass_through 应整体塌缩。
2. **setcc + 宽读收窄**：让被观察位把 `and` 两侧的 `partial_read` 收窄到 1 位，
   消掉 `FUN_1d01c0` 这类"保留高位即入口值"；顺带消掉 R8/R11 最大的两个 hub。
3. **源头归因收紧**：只有"被观察位非空 + 该位向上暴露（`MayUseEntry`）"的读才记
   `local_read` 源头（即此前押后的 "load 只在被观察位非空时记 origin"）。R10 这类
   本地临时链会直接 sources=0，暴露出透传本身没有真实根源。

## 复现

```bash
build/bin/notdec-native-llvm /tmp/hexx-pad-snap/000-stack-pad-slot-before.bc \
  --config /tmp/hexx-cur2/pad.json --dump-stages /tmp/hexx-cur2/snap --dump-stage-bitcode -o /tmp/hexx-cur2/pad.ll
build/bin/notdec-native-llvm /tmp/hexx-cur2/snap/000-stack-pad-slot-after.bc \
  --config /tmp/hexx-cur2/re.json --register-ssa-summary -o /tmp/hexx-cur2/re.ll
```
