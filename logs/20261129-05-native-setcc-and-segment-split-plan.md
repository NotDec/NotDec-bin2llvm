# setcc(8 位)+and(32 位) 的段拆分：规划（2026-11-29）

## 用户原始 prompt

> 接下来只关注问题B吧。之前的会话没有处理好setcc+and的问题，现在由当前会话去处理，包括setcc+and在内的问题
>
> 当前的思路是，比如这种情况：
>
> 1d0531: setne  %r8b        ; 只写 R8[0:8)
> 1d053c: and    %r8d, %r11d ; 读满 32 位，写 32 位
> 1d0547: test   %r8b, %r8b  ; 只看 R8[0:8)
>
> 我期望的是，把寄存器读和 and 操作都分别针对低 8 位和 8~32 位拆开。比如分别读低 8 位和 8~32 位，然后分别做低 8 位的 AND 操作和 8~32 位的 AND 操作。这样彻底分开之后，就只需要借助后面的分析，去看到底哪里用到了 8~32 位这一块的值。如果确实都是随便传递没有实际的使用者的话，就可以消除掉。可能是interface-prune那边负责这一块吗？
>
> 先规划和讨论一下，不要直接开始改

## 计划

1. 把这个 idiom 在当前 IR 里的两副面孔钉死（lifted / RE 后 / 最终），确认到底哪一步把低 8 位和高 24 位又拼回去了。
2. 设计"按段拆分"：边界规则、op 白名单、读写两侧怎么改、对 flag 计算和非切片消费者怎么兜底。
3. 选实现位置并给出理由（lifter 规整 pass vs pre-summary peephole vs range SSA），以及迭代成本。
4. 明确拆分**不能**解决什么：段值只有接口消费者时，仍然要靠 interface-pruning 的字段级 DAE；核对它现在为什么只裁掉一部分（有实测）。
5. 给验收口径（hexx64 计数、A/B 命令、回归项）和分阶段落地顺序。
6. 风险清单：flag 正确性、地址用途、16/8 位变体、x87/向量、determinism。

## 0. 结论先行

1. **读其实已经拆开了**，在 range SSA 里已经是 `R8[0:8)` + `R8[8:32)` 两段；问题出在**下一句**：SSA 把两段用 `shl/or` 拼回一个 `i32`，再做一条 `and i32`，然后把结果再 `trunc`/`lshr` 拆出去。所以"拆分"要拆的是**op 和写**，不是读。
2. 对 `and/or/xor` 做按位切片是**恒等变换**（`(hi:lo) & (hi':lo') == (hi&hi'):(lo&lo')`），没有语义风险；真正要做对的是"边界选在哪、非切片消费者怎么兜底、拆分后谁负责删"。
3. 拆分能让**本函数内**的死亡段被现有 DCE 干掉（写观察位从"整个 i32 有效"变成"每段独立"）。实测这类候选：368 个函数 / 618 个 (函数, 寄存器) 对里有"窄写 + 宽位运算"。
4. 但**拆分本身删不掉本例**：`FUN_1d01c0` 的 `and` 结果高 24 位没有本函数消费者，消费者是**返回槽 i24**（`R8[8:32)`/`R10[8:32)`）。这段要不要留，属于接口层判断 → 归 interface-pruning。**但现状 pruning 只裁够得着的**：`FUN_1d0fd0` 返回 `{RAX[0:8), R8[8:32), R10[8:32), R11[8:32)}`，pruning 只扔掉了 `R11[8:32)`，`R8/R10[8:32)` 被 useful 闭包锚住（说明闭包在某处碰到了 sink）。所以第二期要给 pruning 加"段级"判据 + 定点迭代，并加"这个字段被哪个 sink 锚住"的诊断。
5. 因此分两期：**第一期段拆分**（本函数内的死段，收益确定、可单指令单测）；**第二期 interface-pruning 的段级 DAE**（跨函数的纯透传段）。两期各自有独立验收口径，不要混。

## 1. 现状：这个 idiom 在 IR 里的三副面孔

### 1.1 lifted（`notdec-sleigh-llvm`，单指令 `45 21 d8` = `and %r11d,%r8d`）

```llvm
%R8D  = call i32 @notdec.partial_read.i64.i32(ptr @R8,  i64 0)
%R11D = call i32 @notdec.partial_read.i64.i32(ptr @R11, i64 0)
%0 = and i32 %R8D, %R11D
call void @notdec.partial_write.i64.i32(ptr @R8, i32 %0, i64 0)
call void @notdec.partial_write.i64.i32(ptr @R8, i32 0,  i64 32)   ; 32 位写清零高位
%R8D2 = call i32 @notdec.partial_read.i64.i32(ptr @R8, i64 0)      ; SF
%R8D3 = call i32 @notdec.partial_read.i64.i32(ptr @R8, i64 0)      ; ZF
%R8D5 = call i8  @notdec.partial_read.i64.i8 (ptr @R8, i64 0)      ; PF
```

上一句 `setne %r8b`（`41 0f 95 c0`）落成 `partial_write i8 @R8, %b, 0`。

### 1.2 range SSA 之后（`FUN_1d01c0`，最终 IR，`and %r11d,%r8d` 现场）

```llvm
%390 = zext i1 %385 to i32          ; setne 写进去的那 8 位
%391 = zext i24 %349 to i32         ; R8[8:32)  —— 单独读了（entry / 前一次调用后状态）
%392 = shl nuw i32 %391, 8
%393 = or disjoint i32 %392, %390   ; ← 又拼回 32 位
%394 = and i32 %389, %393           ; ← 32 位 AND
%396 = trunc i32 %394 to i8         ; test %r8b（真消费者）
%402 = lshr i32 %394, 8             ; → trunc i24 → 返回槽 R8[8:32)（接口消费者）
```

结论：**读已经分两段取，op 和结果没分**。`%391`（`R8[8:32)` 的读）之所以活着，是因为 `%394` 的高 24 位被 `%402` 抽出去喂返回槽；而 `%394` 只被 `trunc i8` 需要低 8 位。这就是"拼回去"的代价。

### 1.3 为什么现在删不掉

- 值层：`%394` 的 demanded bits = `0xFF`（低字节）∪ `0xFFFFFF00`（`lshr 8` 抽去接口）→ 合起来满 32 位；
- 寄存器层：`R8[8:32)` 在 `and` 之后 live（返回槽要求），所以写观察位覆盖高 24 位；
- 接口层：`R8[8:32)` 是 `FUN_1d01c0` 的返回字段，且 `FUN_1d0fd0` 全部调用点都不 extract 它……**但 pruning 仍保留了它**（`R11[8:32)` 同一个函数里被裁掉了）。

## 2. 方案：按段拆分（bit-slice）

### 2.1 变换

对 `op ∈ {and, or, xor}`、结果被写回寄存器的情形，设 `W` 为 op 宽度、`0<k<W` 为拆点：

```llvm
; 拆前
%a = partial_read iW @G[0:W)      ; 或 load iW @G
%b = partial_read iW @H[0:W)
%r = op iW %a, %b
partial_write @G iW %r, 0
; 拆后
%a_lo = partial_read ik     @G[0:k)
%a_hi = partial_read i(W-k) @G[k:W)
%b_lo = partial_read ik     @H[0:k)
%b_hi = partial_read i(W-k) @H[k:W)
%r_lo = op ik     %a_lo, %b_lo
%r_hi = op i(W-k) %a_hi, %b_hi
partial_write @G ik     %r_lo, 0
partial_write @G i(W-k) %r_hi, k
```

语义上恒等（按位运算逐位独立）。之后每个段是独立 SSA 值：高段没人读 → 该 `partial_write` 的 observed=0 → 写死 → `%r_hi` 死 → `%a_hi/%b_hi` 死 → 两段的入口读消失。**这条链完全靠现有 DCE/写观察位机制，不需要新分析。**

### 2.2 拆点 `k` 怎么定

- 主规则：`k` = 同一基本块里、这次读之前**最近一次对 `G` 的写**的宽度（8 → 16 → 32），当 `0 < k < W` 时拆一次；两个操作数各自算出 `k` 后取并集（例如 R8 的 8 和 R11 的 16 → 拆点 {8,16}）。
- 后备规则（拿不到同块写时）：按 x86 子寄存器边界 8/16/32 拆。**先不做**：没有依据的拆只会增多指令、不带来死亡；保持"只在有窄写证据时拆"。
- 只拆 `0 < k < W`；`k == W` 或没有任何窄写 → 原样不动（`xor %eax,%eax` 这类由现有 `narrowMaskedRegisterReads`/常量折叠处理）。

### 2.3 非切片消费者怎么兜底

`%r` 可能还有别的消费者（flag 计算 `icmp slt 0`、`lshr 31`、`icmp eq 0`、地址用途、`select`…）：

- 消费者是 `trunc ik` → 换成 `%r_lo`；
- 消费者是 `lshr k` + `trunc i(W-k)` → 换成 `%r_hi`；
- 其它消费者 → 按需拼回一个 `iW`：`or (shl (zext %r_hi), k), (zext %r_lo)`。**只有存在这类消费者时才拼**；拼回的值与原 `%r` 等价，InstCombine 会把常见的 flag 链再折掉。
- 地址/指针用途（`inttoptr`、`getelementptr` 基址）→ 不拆（整宽读保留），避免把窄读写进地址。

### 2.4 白名单与排除

- 只做 `and/or/xor`（逐位独立）；`add/sub/shl/mul` 一律不拆（有进位/跨位）。
- 操作数必须是**寄存器读**（`partial_read`/`load @REG`）或常量；常量掩码的情形交给 `narrowMaskedRegisterReads`（已有）。
- 不做：标志位寄存器（AF/CF/OF/PF/SF/ZF/DF）、x87（ST0..ST7）、向量（XMM/ZMM）、`RSP`（栈指针）。
- 目标寄存器必须是 x64 GPR 且 64 位存储（与 `expandZeroExtensionRegisterWrites` 同一名单）。
- 结果只用于 `partial_write`/`trunc`/`lshr+trunc` 时优先；出现其它用途就按 2.3 拼回，不要 bail（否则覆盖率掉得很快）。

### 2.5 位置与顺序

**推荐：`NativeRegisterPreSummaryPeephole` 里加一个 phase（`splitWideBitwiseRegisterOps`）**，理由：

- 它已经在 RE 里、`collectRegisterUnits`/ABI facts 之后、两遍 summary 之前跑；summary/liveness/shape 都能看到拆完的形态；
- 迭代成本：从 `002-register-elimination-before.bc` 起跑 RE ≈ 4 min，**不用重 lift**；放 lifter 里每次 A/B 要重 lift（≈8 min）；
- 该 pass 里已有 partial_read/partial_write 的解析工具与 `!notdec.register.access` 复制逻辑，改动面小。

备选（等规则稳定后再迁）：`lib/core/PcodeLowererCore.cpp`，和 `narrowMaskedRegisterReads()` / `expandZeroExtensionRegisterWrites()` 并排，顺序 `narrowMasked → expandZeroExt → splitWideBitwise`。好处是单指令就能用 `notdec-sleigh-llvm` 验形态、且是所有下游的共同输入；坏处是每次 A/B 都要重 lift。

**不建议**放在 range SSA builder（`FunctionBuilderRanges`）：那里已经在"按段规划"，但 op 指令是黑盒；要切片等于在 builder 里做指令级改写，破坏 `run()` 的职责边界，而且 summary 阶段看不到。

## 3. 第二期：接口侧（interface-pruning 的段级 DAE）

拆分解决不了本例的跨函数段（消费者是返回槽）。这一块归 interface-pruning，但现状需要补三件事：

1. **定点迭代**：现在 `useful` 只算一次 closure；字段被裁掉后，别的字段/形参可能跟着死。改成"裁 → 重算 → 再裁"到不动点（`dropped_returns=2020` 说明单轮有效，但会漏）。
2. **sink 判据的段级化**：现在 `processCallResult` 有"内部 callee 的整个返回值被使用 → 所有字段都有用"的兜底，且 `storeIsObservableSink` 把任意逃逸/`inttoptr` store 当 sink。段级判据应当是：字段的值闭包只经过"寄存器读 + 接口 relay + 只写部分位的 store"时不算 sink；一旦进入 branch/switch/外部调用/整宽 store 才算。
3. **归因诊断（强烈建议先做，成本低）**：给每个 `useful_returns` 字段打印"锚点"——是哪个 sink（函数/指令）把它点亮的。这直接回答"8~32 位到底哪里用到了"，比拆分更早给出答案；也能立刻解释为什么 `R11[8:32)` 被裁而 `R8/R10[8:32)` 没有。

实测依据（本会话）：

- `FUN_1d0fd0` pruning 前 `{RAX[0:8), R8[8:32), R10[8:32), R11[8:32)}` → pruning 后 `{RAX[0:8), R8[8:32), R10[8:32)}`：**R11 段被裁掉了**；
- 它的两个调用点（`FUN_1d52d0`）只 `extractvalue ..., 0`，即 `R8/R10[8:32)` 在调用点没有消费者 → 它们的 useful 只能来自上游 relay 链，说明闭包在链尾碰到了 sink。

## 4. 验收口径与 A/B

主指标（hexx64，`--start-stage register-elimination` 从 `002-...-before.bc` 起跑）：

| 指标 | 当前 | 期望 |
|---|---:|---|
| `register_reads.local`（metrics） | 926 | 下降 |
| 最终 IR `partial_read` R9 `i24@8` / `i32@32` / `i8@0` | 94 / 84 / 68 | 下降 |
| 最终 IR R9 读总数 | 408 | 下降 |
| R8 读总数 | 109 | 下降 |
| `unknown.calls` | 24 | **不许上升** |

形态指标（必须逐条核对，不能只看总数）：

- `FUN_1d01c0`：`and i32` + `shl/or` 拼回消失，变成 `and i8` + `and i24`；高段没有本函数消费者时 `partial_read i24 @R8[8:32)` 应消失；
- 单指令形态：`notdec-sleigh-llvm` 对 `41 0f 95 c0` + `45 21 d8` + `45 84 c0` 三连，期望 `and i8` / `and i24` 两段 + 只有低段被 `test` 使用。

回归：`llvm-as` + `opt -passes=verify`、ctest 24/24、fortune x86_64/i386、scp 142 函数（当前寄存器读 26 / unknown 0 作为护栏）。

A/B 做法（DEBUG.md §2.1.1/§2.1.2）：同一份 `002-register-elimination-before.bc` 跑两次（旧/新），比 metrics + 上面几个计数；形态用 `--dump-stages` 的 `003-instcombine-after` 与最终 `.ll` 各看一遍。

## 5. 风险和开放问题

1. **flag 正确性**：`and` 后接 `js/jz/jp` 时 SF/ZF/PF 依赖整段值，拆分后必须拼回或以段重算；验收里要专门找 `and` 后紧跟 `icmp slt`/`icmp eq` 的用例（不是只跑 hexx64）。
2. **地址用途**：`and` 结果当指针/地址时不能拆；用"有 `inttoptr`/`getelementptr` 基址消费者就不拆"兜底。
3. **16/8 位变体**：`setne %al; and %ax,%cx`（16 位）与 `mov %ax,...` 后的宽读同族，规则要覆盖（k=8 或 16）。
4. **跨块窄写**：本规划只处理同块窄写（能静默证明的）；跨块需要支配关系，先不做，靠第二期接口侧收。
5. **determinism**：拆分按程序序遍历，新值命名用 `IRBuilder` 固定后缀；同一模块两次跑产物必须逐字节一致（`--dump-stages` diff）。
6. **和 `expandZeroExtensionRegisterWrites` 的先后**：必须先 expand（把 32 位写变成两条 partial_write），再拆 `and`；否则拆完的段写会被 zext-store 挡回去。
7. **收益上限**：候选 618 个 (函数, 寄存器) 对里，高段若真有消费者（如 `and` 后 `cmp` 整字）就不会死；预期收益主要在 `setcc + and + test` 这一族（bool 物化）与 `setcc + and` 后只读低字节的分支条件。

---

## 6. 实现（2026-11-29，worktree2 `feat/setcc-and-split`）

### 6.1 落点

`lib/passes/register/NativeRegisterPreSummaryPeephole.cpp` 的新 phase
`splitWideBitwiseRegisterOps()`，在 `runNativeRegisterPreSummaryPeephole` 最后调用
（`collapseZeroExtensionMaterializations` 之后，summary 之前）。summary/liveness/shape
都能看到拆完的形态；迭代不用重 lift。

### 6.2 实际判据（比规划更保守）

1. `op ∈ {and, or, xor}`、整数宽度 `W ∈ [16,64]`；
2. 至少一个操作数是本块内、op 之前出现的"覆盖 `[0,W)`"的寄存器读
   （`partial_read.i64.iW @G,0` 或整宽 `load @G`）；
3. 该寄存器在本块最近一次写是低位前缀写 `[0,k)`（`partial_write` 且 `BitOffset==0`，
   或整寄存器 store），`0<k<W`；拆点 = 各操作数 `k` 的并集；
4. `op` 只有一个使用者，且是同宽、`BitOffset==0` 的 `partial_write`，写的就是 `op`；
5. 读/写两端都必须是"可拆寄存器"：排除标志位（AF/CF/DF/OF/PF/SF/ZF）、段基址
   （FS_OFFSET/GS_OFFSET）、x87（ST*）、向量窗口（XMM/YMM/ZMM/xmmTmp）。纯整数 GPR
   （含 i386 的 EAX/ECX…）才拆。
6. 非寄存器操作数（计算出的值）用 `trunc` / `lshr`+`trunc` 取段；常量按 APInt 切。

第一版**不处理** op 结果有其它消费者（flag 计算、地址用途）的形态：直接跳过，
留待后续按 2.3 的"按需拼回"扩展。这样做的原因是不改变任何现有值图的形状，
风险最小；setcc+and 族里 op 结果的唯一消费者就是寄存器写。

### 6.3 实现细节

- 每个基本块两遍：第一遍只收集 `SplitSite`（不改 IR，保证迭代器稳定），第二遍改写 +
  删旧 op/旧写。第一版用 `make_early_inc_range` 边遍历边删会把遍历迭代器弄悬空
  （删掉的正是下一个位置），已改成两遍。
- 新 `partial_read`/`partial_write` 都复制原指令的 `!notdec.register.access`。
- 拆完把 `lowPrefix[dst] = W`，避免同一个寄存器被重复拆。
- 原操作数读如果在拆完后再无使用者，显式删除（`partial_read` 是声明函数，
  未使用的 call 不会被 DCE 掉）。
- 统计：`bitwise_split_candidates`（候选 op 数，含条件不满足的）、
  `bitwise_split_sites`（实际拆的 op 数）、`bitwise_split_segments`（生成段数）。

### 6.4 单测

`tests/native_register_peephole_test.cpp:testSetccAndSplitsWideBitwiseByLowPrefixWrite`：
`setne %r8b` + `and %r11d,%r8d` + `test %r8b` 的 lifted 形态，跑
`runNativeRegisterPreSummaryPeephole` 后断言 `and i32` 变成 `and i8` + `and i24`。

### 6.5 hexx64 A/B（同一份 `002-register-elimination-before.bc`）

| 指标 | 基线（78b1424） | 拆分后 | 差 |
|---|---:|---:|---:|
| peephole 统计 | — | candidates=6265 sites=72 segments=144 | — |
| `FUN_1d01c0` 签名 | `{i32,i24,i24}` | **`i32`** | i24 返回槽消失 |
| `FUN_1d01c0` 内 i24@8 读 | 17 | **0** | -17 |
| 模块 i24@8 读 | 227 | 216 | -11 |
| `register_reads.local` | 926 | 902 | -24 |
| `register_reads.boundary` | 183 | 185 | +2 |
| `latent_clobber_reads` / `clobber_placeholders` | 32 | 66 | +34 |
| `unknown.calls`（call_effect_mixed） | 24（5） | **57（38）** | **+33** |
| `unobserved` | 103 | 39 | -64 |
| `llvm-as` + `opt -passes=verify` | 通过 | 通过 | — |
| ctest | 24/24 | 24/24 | — |

结论：**形态层面按预期工作**（`FUN_1d01c0` 的 8/24 拆分让整条 i24 返回通道消失），
但**总量没降**：中段/窄段寄存器读 522 → 523，而且 `unknown` 涨 33（
`call_effect_mixed` 5 → 38，`clobber_placeholders` 32 → 66）。说明：
1. 中段读的主体不是 setcc+and 现场，而是接口 relay（见 6.6）；
2. 拆出来的中段写/读在部分调用点变成了"答不出来的中段通道"，落成 unknown
   （违反"接口值 > 寄存器读 > unknown"）；典型形态是一对
   `notdec.unknown.i8()` + `notdec.unknown.i16()`（= 24 位中段）拼在
   返回槽 phi 的某条入边上（例：`FUN_d8670` 16 条）。
3. 下一轮要做的两件事：**① 把中段通道的 binding 失败回退成寄存器读而不是
   unknown**（值优先级规则）；**② interface-pruning 的段级 DAE**。

### 6.6 归因诊断："8~32 位到底哪里用到了"

方法：在最终 IR 上取所有"中段/窄段"寄存器读（`partial_read` 且 offset≠0 或
width<32），沿函数内 def-use 正向走到第一个终止点，分类：
`internal_return` / `internal_call_arg` / `external_call_arg` / `control`（br、
switch 条件）/ 可观察 `store` / `local_spill`（再跟到该 alloca 的 load）/
`dead`。调用点一律作为第一跳终止（callee 是另一个 hop，属于 DAE 的问题）。

| 终止点 | 基线 | 拆分后 |
|---|---:|---:|
| `internal_return`（返回给内部函数） | 243 | 227 |
| `internal_call_arg`（作为内部调用的实参） | 191 | 214 |
| `local_spill`（本地栈槽） | 53 | 53 |
| `control`（branch/switch 条件） | 25 | 20 |
| `external_call_arg`（外部调用实参） | 5 | 5 |
| `dead` | 1 | 1 |
| 合计 | 522 | 523 |

即 **84% 的中段/窄段寄存器读在第一跳就是纯 relay**（43% 返回、41% 做实参），
直接到达真实 sink 的只有 ~5%（控制流 20 + 外部实参 5），其余是本地栈槽。
按寄存器：R9 的 251/408（150 实参 + 101 返回）、RDX 71、RAX 41、RCX 27+10。

这解释了为什么"拆分 + 本地 DCE"只能修掉 `FUN_1d01c0` 这种"链的锚点就是 AND
现场"的个例，而对总量没用：**剩下的是跨函数的接口 relay**，本地分析看不到
"最终有没有人用"。要清掉它们必须在接口层做段级 DAE（或让段通道根本不产生）。

### 6.7 全量跑确认（binary 输入，`hexx64.so --all-confirmed`，~9 min）

与 6.5 的 RE 快照 A/B 一致：

- `register_reads.local` 926 → **900**，`boundary` 183 → 185；
- `latent_clobber_reads` 32 → 66，`unknown.calls` 24 → **57**（call_effect_mixed 5 → 38）；
- `FUN_1d01c0` 最终签名 `i32`（无 i24 字段），函数内 i24@8 读 0；模块 i24@8 读 227 → 216；
- `bitwise_split_sites=72 segments=144`；
- `llvm-as` + `opt -passes=verify` 通过，ctest 24/24。

结论不变：拆分本身按预期工作，但净收益被 +33 unknown 抵消；下一步先修
"中段通道 binding 失败回退 unknown"（值优先级：接口值 > 寄存器读 > unknown），
再评估是否值得保留全部 72 个拆点（也可以只在"高段本函数内无消费者"时拆）。

### 6.8 为什么 or/xor 不能一起拆："混合态答不出来"

只拆 `and` 后 A/B（同一份快照）：

| 指标 | 基线 | and+or+xor | **and-only** |
|---|---:|---:|---:|
| 拆点 / 段 | — | 72 / 144 | **35 / 70** |
| `register_reads.local` | 926 | 902 | **854** |
| `boundary` | 183 | 185 | 183 |
| `latent_clobber_reads` | 32 | 66 | 32 |
| `unknown.calls`（call_effect_mixed） | 24（5） | 57（38） | **24（5）** |
| 模块 i24@8 读 | 227 | 216 | **180** |
| `FUN_1d01c0` | `{i32,i24,i24}`，19 条 i24 读 | `i32`，0 | **`i32`，0** |

`or/xor` 的代价来自事实分类：调用点绑定在 `FunctionBuilder::callEffect()`
（`FunctionBuilderSignature.cpp:224-250`）里按 callee 事实三分：

- `!MayBeDefined` → `Preserve`（用调用前值）
- `MayBeDefined && !MayBeEntry` → `Clobber`（只能来自返回槽）
- `MayBeDefined && MayBeEntry` → `Unknown`（"可能改过、也可能还是入口值"，签名又没这个
  范围的返回槽）→ `notdec.unknown.*`，`reason=call_effect_mixed`

拆分把"高位没写、保持入口值"（干净的 `MayBeDefined=0, MayBeEntry=1` → `Preserve`）变成了
"有些路径写、有些路径没写"（`MayBeDefined=1, MayBeEntry=1` → `Unknown`）。

两个实测对照：

1. **拆点本身**（`FUN_13d6b0`，`or %dl,%al`，post-narrow IR）
   - 基线：只有 `partial_write.i64.i8(@RDX, %228, 0)` —— 高 24 位**没写**（值层宽度窄化
     把没观察者的高段整个丢掉，保留"入口值"语义）；
   - 拆分：多出 `partial_read.i64.i24(@RDX,8)` / `(@RAX,8)` + `or i24` +
     `partial_write.i64.i24(@RDX, %231, 8)` —— 高段变成显式定义。
2. **被调函数侧**（`FUN_e2580`，函数体一行没改）
   - 签名 `i32(i64,i64,i8)` → `{i32,i24}(i64,i64,i32)`；
   - RDX 事实 `may_be_defined=0xFFFFFFFF000000FF, live_out=false` →
     `may_be_defined=full, live_out=true, return_entry_mask=0xFFFFFF00`；
   - post-narrow IR 里同一条 `movzbl %dl,%edx`：基线被窄化成 `partial_write.i64.i8`，
     拆分后保持 `partial_write.i64.i32`（`observedWrites` 从 `[0:8)` 变成 `[0:32)`）。
   - 调用点 `FUN_d8670`：第 3 个实参从 `i8 0` 变成
     `i32 (zext(i8 phi RDX[8:16)) << 8) | (zext(i16 phi RDX[16:32)) << 16)`，
     两个 phi 在 clobber 来源的入边上就是 `unknown.i8/i16`
     （`reason=call_effect_mixed, callee=FUN_d6aa0, register=RDX, offset=8/16`）。

根因一句话：**拆分把"没写=保持入口值"变成"部分路径写了"的混合态，而混合态在调用点
没有载体**。`and` 族（setcc 布尔物化）的消费者是同一条链上的布尔值，拆开是净收益；
`or/xor` 的逐字节合并在基线里本来就靠"高段不写"省掉通道，拆开只会把中段推进接口。

下一步（按优先级）：
1. 让 `callEffect` 在 `MayBeDefined && MayBeEntry` 且签名没有该范围返回槽时按值优先级
   回退成本地寄存器读（而不是 `unknown`）——这条对任何来源的混合态都成立；
2. interface-pruning 的段级 DAE（6.6 的 84% relay）；
3. 需要的话再考虑"高段本函数内无消费者才拆"的 gate，把 `or/xor` 也纳入。
