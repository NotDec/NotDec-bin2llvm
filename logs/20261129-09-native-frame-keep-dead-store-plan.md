# 无逃逸帧 Alloca 死 Store 级联消除规划：清理 261 条 callee-saved 入口读（2026-11-29）

## 用户原始 prompt

> 先不急着修复具体问题，修复一下第一点里面LivenessOriginReports的问题吧。然后，针对三个具体的问题，分别在log/写出修复的规划文档，我用其他便宜的模型去修复。

## 计划总览

1. **阶段 1（区分“真实逃逸”与仅被 `notdec.register.native_frame.keep` 挂住的栈帧）**：分析 [NativeStackFrame.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/stack/NativeStackFrame.cpp#L467-L495) 中 `native_frame.keep` 的真实存在理由（防止 `clobber`/未知指针读栈帧时 InstCombine 误删帧），并在 [InterfacePruning.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/register/InterfacePruning.cpp#L152-L224)（以及/或 `NativeRegisterFinalCleanup`）区分“仅因 `native_frame.keep` 存活、但函数内没有任何真实地址逃逸/未知内存读的 frame alloca”。
2. **阶段 2（offset-sensitive 死 store 级联消除）**：对没有真实逃逸的 frame alloca，在 `InterfacePruning` 的 use-closure 中不再把 `native_frame.keep` 当作全局逃逸 sink（只把“真正被 load 的偏移”或“存在未知指针/回调逃逸的帧”当成活跃），从而让 `FUN_69260`/`FUN_15b140`/`FUN_a66a0`/`FUN_1fc500` 等 81 个函数中尾调用内联产生的 dead `pop`/`push` 链（~237 条 `RBX/RBP/R12-R15` 入口读）自动级联消除。
3. **阶段 3（单测与 `hexx64.so` 9 秒快照验证）**：补全单测（覆盖“真回调逃逸不可删”与“纯尾调用内联 `push`/`pop` 级联删”），用 `/tmp/hexx-p2-snap/007-interface-pruning-before.bc` 单跑 `interface-pruning`（~10s）验证 `RBX/RBP/R12-R15` 读从 261 条骤降，且不误删任何真实回调帧。

---

## 1. 已有 native 状态与问题复现

在 `hexx64.so` 当前 HEAD 最终 IR（`/tmp/p2_verify.ll`，总计 656 条寄存器读）中：
- **`RBX/RBP/R12/R13/R14/R15` 入口读共 261 条（占全部残留读的 40%！）**，分布在 81 个函数中；
- 其中 **237 条（175 条直连 `store` + 62 条 `zext/shl/or` 后 `store`）** 的唯一消费者是写入本函数局部栈帧 `alloca`！

典型案例（`FUN_15b140`、`FUN_69260`、`FUN_a66a0`、`FUN_1fc500`）：
```llvm
entry:
  %2..%10 = load / partial_read @RBX, @RBP, @R12, @R13, @R14
  %11 = alloca [72 x i8], align 16
  call void @notdec.register.native_frame.keep(ptr nonnull %11)
  ; 序言 push r14, r13, r12, rbp, rbx -> 写入 %13..%17 (offset 56, 48, 40, 32, 24)
  store i64 %r14, ptr %13
  ...
  ; 尾调用目标（原另一函数）被并入 CFG：先 pop rbx..r14，再 push r14..rbx 到错位槽 %12..%16 (offset 64..32)
  %271 = load i64, ptr %17
  %272 = load i64, ptr %16
  %273 = load i64, ptr %15
  %274 = load i64, ptr %14
  %275 = load i64, ptr %13
  store i64 %275, ptr %12   ; <-- offset 64 全函数 0 次 load！
  store i64 %274, ptr %13
  store i64 %273, ptr %14
  store i64 %272, ptr %15
  store i64 %271, ptr %16
```

### 根因代码分析

1. 为什么加了 `notdec.register.native_frame.keep`？见 [NativeStackFrame.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/stack/NativeStackFrame.cpp#L460-L473)：
   - 当函数内部调用了其他函数，且该栈帧地址可能经由未知 clobber / 外部调用 / 回调被观察时，加一个 `notdec.register.native_frame.keep(alloca)` 防止 LLVM `InstCombine` 把整个栈帧误当 store-only 删掉。
   - **但** `functionCanObserveFrame(function)` 条件非常宽松（只要函数里有任何 call 等就加 `keep`），导致 `FUN_15b140` 这种**栈帧地址根本没有 `ptrtoint`、也没有作为参数传给任何其他 call** 的函数，也被挂上了 `native_frame.keep`！
2. 为什么 `InterfacePruning` 的 offset-sensitive alloca 裁剪（commit `d5b0a30`）没删掉它？
   - 见 [InterfacePruning.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/register/InterfacePruning.cpp#L152-L160)：
     ```cpp
     if (callee != nullptr &&
         callee->getName().starts_with("notdec.register.native_frame.keep")) {
       return true; // 保守当成逃逸 sink
     }
     ```
   - 因为 `allocaEscapes(%11)` 直接返回 `true`，`storeIsObservableSink(*store)`（[InterfacePruning.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/register/InterfacePruning.cpp#L210-L224)）把对 `%11` 的**所有 `store`** 都标为 observable sink，offset-sensitive 裁剪根本没机会介入！

---

## 2. Ghidra 对照与策略取舍

- Ghidra 源码参考：`/sn640/ghidra/Ghidra/Features/Decompiler/src/decompile/cpp/coreaction.cc`（`ActionDeadCode`）、`heritage.cc`（栈槽作为独立 varnode 参与死代码消除，非逃逸栈槽的死写自动删除）。
- **复刻策略**：
  - 区分“帧地址真的逃逸出去（`ptrtoint`、传给非 `native_frame.keep` 的 `call`、存入内存等）”与“仅有 `native_frame.keep` 占位”；
  - 仅在能证明**没有真实地址逃逸**且**没有 `notdec.unknown` / 未消除的 `@RSP`/`@RBP` 间接访存可能别名该帧**时，允许 `InterfacePruning` 对该 frame alloca 做 offset-sensitive 裁剪！
- **保守暂缓**：
  - 不直接删除 `NativeStackFrame.cpp` 里的 `attachNativeFrameKeepAlive`（因为 `register-elimination` 之前的 `InstCombine` 仍需要它保护还没完成重写的帧）；
  - 不对存在 `ptrtoint(alloca)`、`store alloca, ptr`、或把 `alloca` 传给任何非 `keep` 函数的栈帧做激进删除（这类帧确实可能被外部回调观察）。

---

## 3. 具体实现步骤

### 阶段 1：精确核实 `native_frame.keep` 的安全放行条件

在 [InterfacePruning.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/register/InterfacePruning.cpp#L120-L224) 中：

1. 检查 `allocaEscapes(const llvm::AllocaInst &alloca)`：
   - 现有逻辑把所有 `CallBase`（包括 `native_frame.keep`）都返回 `true`。
   - 新增辅助判定 `frameKeepMayBeObservedByOpaquePointer(const llvm::Function &F)`：
     - `native_frame.keep` 最初保护的是“帧指针经由 `notdec.unknown` 或未消除的 `@RSP`/`@RBP` 读流到内存访问”的场景（见 `NativeStackFrame.cpp:460-466` 注释）。
     - 在 `InterfacePruning` 运行时（已是 `final-cleanup` + `InstCombine+BDCE` 之后！），如果函数 `F` 满足：
       1. `alloca` 除了 `GEP`/`BitCast`/`LoadInst`/`StoreInst(pointer operand)`/`lifetime.*`/`notdec.register.native_frame.keep` 之外，**没有任何其他使用者**（没有 `ptrtoint`、没有传给其他 `call`、没有被 `store` 当 value 写进内存）；
       2. 函数 `F` 中**不存在** `notdec.unknown.*`、`notdec.register.summary_clobber.*`、以及对 `@RSP`/`@RBP` 的残留读（如果存在，则保守认为可能有未恢复的栈指针别名，仍视为逃逸）。
     - 满足 (1) 且 (2) 时，`allocaEscapes(alloca)` 返回 `false`！

2. **关键检查：offset-sensitive 的级联性**：
   - 看 `FUN_15b140` 的形态：
     - `store %275, %12`（offset 64）：offset 64 全函数无 load → 不被 use-closure 标记为 useful → **不克隆**！
     - `%275 = load %13`（offset 56）：唯一使用者是 `store %275, %12` → 也不被标为 useful → **不克隆**！
     - `store %274, %13`（offset 56）：offset 56 没有任何 useful 的 load（因为 `%275` 没被标为 useful！）→ **不克隆**！
     - 依此类推，`%274` → `store %273, %14` → ... → `store %r14, %13` → `%9/%10 = partial_read @R14` 整条链**一次性全部不进入 use-closure**！
   - **必须核实** [InterfacePruning.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/register/InterfacePruning.cpp#L790-L820) 的 use-closure 中，`load` 拉入重叠 `store` 的逻辑是按“已标为 useful 的 `load`”反向触发的（而不是无条件拉入所有偏移有 `load` 的 `store`）。
     - 如果是按 useful `load` 反向触发（从 sink 反向传播），那么**单轮 use-closure 就能把整条 `pop`/`push` 链全部剪掉**！
     - 同时检查 `materializer` 在克隆 `alloca` 时，若某个 `alloca` 在新函数里所有非 `keep` 使用者都已被剪空，是否也顺手省略 `native_frame.keep` 或保留无害。

### 阶段 2：处理存在 `call_effect_read` 但帧未逃逸的函数（可选扩展）

- 检查 `FUN_69260`、`FUN_15b140`、`FUN_a66a0`、`FUN_1fc500`、`FUN_32f150` 是否含有 `@RBP` 读：
  - 注意：`FUN_69260` / `FUN_15b140` / `FUN_a66a0` / `FUN_1fc500` 入口本身就有 `load @RBP`（正是被 `push rbp` 拖活的！），所以条件 (2) 里检查的“未消除的 `@RBP` 访存”应该检查“是否存在 `@RBP` 读参与指针运算/`inttoptr`”（而不是简单存在 `load @RBP`——否则 `push rbp` 自己把自己锁死了！）。
  - 同理，`@RSP` 读如果只用于读正偏移栈参数（`entry_sp + >=8`），不会别名局部负偏移帧；简单起见可先检查 `load @RSP` 是否存在，统计在 81 个函数里有多少函数不含 `load @RSP`。

---

## 4. 判断标准与验证命令

### 4.1 单元测试（`tests/native_interface_closure_test.cpp` 与 `tests/native_interface_materialize_test.cpp`）
1. **用例 A（尾调用内联 `push`/`pop` 级联删除）**：构造含 `alloca [72 x i8]` + `native_frame.keep(alloca)` + `load @RBX/@RBP/@R12` → `store` 到偏移 24/32/40 → `load` 偏移 24/32/40 → `store` 到偏移 32/40/48（无其他 load），验证 `InterfacePruning` 后 3 条寄存器读和全部死 `store`/`load` 均被消除。
2. **用例 B（帧地址真逃逸必须保留）**：构造 `alloca` 经 `ptrtoint` 传给外部函数调用 + `native_frame.keep`，验证向该 `alloca` 的 `store` 全部保留，不得误删。
3. **用例 C（存在 `notdec.unknown` 必须保守保留）**：构造含 `native_frame.keep` 且函数内有 `notdec.unknown` 指针访存，验证保守不删。

### 4.2 `hexx64.so` 快照验证（~10s！）

```bash
# 1) 直接复用 /tmp/hexx-p2-snap/007-interface-pruning-before.bc 跑后半段（~10s）
cat > /tmp/test-prune.json <<'EOF'
{"schema_version": 1,
 "pipeline": [
   {"stage": "instcombine", "options": {"bdce": true}},
   {"stage": "interface-pruning", "options": {"rounds": 2}},
   {"stage": "instcombine"},
   {"stage": "erase-dead-helpers"}
 ]}
EOF
build/bin/notdec-native-llvm /tmp/hexx-p2-snap/007-interface-pruning-before.bc \
  --config /tmp/test-prune.json --metrics-json /tmp/frame-keep-fix.metrics.json \
  -o /tmp/frame-keep-fix.ll

/sn640/NotDec/llvm-22.1.0.obj/bin/llvm-as /tmp/frame-keep-fix.ll -o /tmp/frame-keep-fix.bc
/sn640/NotDec/llvm-22.1.0.obj/bin/opt -passes=verify /tmp/frame-keep-fix.bc -o /dev/null
build/bin/notdec-native-llvm /tmp/frame-keep-fix.ll --register-read-audit
```

**预期效果**：
- `register_reads.local` 从 `510` 降到 `~270–300`（`RBX/RBP/R12-R15` 读从 `261` 大幅下降）；
- `FUN_69260`、`FUN_15b140`、`FUN_a66a0`、`FUN_1fc500` 中 callee-saved 入口读归零；
- 现有全部 CTest（特别是 `fortune` 与回调/栈帧测试）100% 通过，`verify` 通过。

---

## 5. 风险与不做什么

- **风险**：如果某个函数里 `alloca` 的地址通过非常规方式逃逸（例如被存入全局再由外部回调读），必须确保 `allocaEscapes` 对除 `GEP`/`BitCast`/`Load`/`Store(ptr)`/`lifetime`/`native_frame.keep` 外的一切指令都返回 `true`。
- **不做什么**：
  - 不在 `NativeStackFrameRewrite` 阶段去掉 `native_frame.keep`（保持中游保护不变）；
  - 不修改 `NativeRegisterSummary` 的 callee-saved 识别逻辑（留作独立工作）。

---

## 6. 实现与实测结果（2026-11-30）

按本计划实现，`hexx64.so` 上 `RBX/RBP/R12-R15` 入口读从 **261 条降到 85 条**
（-67%，51 个函数受影响，没有任何函数变多），最终 IR 总寄存器读 683 → 507。
实现与计划的差异只有一处：计划 §3 阶段 1 的条件 (2) 描述成“函数里不存在
`@RSP`/`@RBP` 残留读”，直接照做会把几乎所有函数都挡掉（`push %rbp` 自己就
留一条 `load @RBP`）。落地时按计划 §3 阶段 2 的提示改成“残留读**参与指针运算
/`inttoptr`/实参传递**才算可疑”。

### 6.1 实现要点

改动都在 [InterfacePruning.cpp](../../lib/passes/register/InterfacePruning.cpp)：

1. **`allocaEscapes` 把 `keep` 从逃逸改成占位**（`isFrameKeepCall`）：
   遍历 alloca 的使用者时，`notdec.register.native_frame.keep` 不再
   `return true`，只记 `sawFrameKeep`；其它任何非 `GEP`/`BitCast`/`Load`/
   `Store(ptr 操作数)`/`lifetime` 的使用者仍然立即判逃逸。
2. **`functionHasOpaqueFrameAliasSource` 决定 keep 还要不要按逃逸处理**：
   帧地址没有离开函数时，唯一还能从外面读到本帧的途径是来源不明的指针，
   所以只要函数里存在 `notdec.unknown*` / `notdec.vararg_unknown*` /
   `notdec.register.summary_clobber*` 调用，或存在"参与指针用途"的
   `@RSP`/`@RBP` 残留读（`valueFeedsPointerUse`：被解引用、参与地址算术、
   或作为实参传给别的函数；只写进栈槽不算），就退回旧的保守行为。
3. **materializer 跟着帧一起丢 keep**：`shouldClone` 里
   `notdec.register.native_frame.keep` 只在它的 alloca 还在 `UsefulValues`
   里时才克隆。否则 `materializeMissingOperands` 会按需把一个已经死掉的
   大 alloca 又拉回来（keep 调用永远是 CallBase 默认保留）。

级联本身不用改：`markAggregateStores` 本来就是"被标为有用的 load 反向点亮
重叠区间内 store"，一旦偏移 64 的 store 不再是 sink，就没有任何有用 load
落在这个区间，整条 `pop → 错位 push` 链（含喂它的 `partial_read @RBX/@R12…`）
一次性全部不进使用闭包。

### 6.2 `hexx64.so` 半程快照实测（`007-interface-pruning-before.bc`，13 s）

同一份输入、同一份 pipeline（`instcombine+bdce → interface-pruning(rounds=2)
→ instcombine → erase-dead-helpers`）A/B：

| 指标 | 基线 | 修复后 |
|---|---:|---:|
| 最终 IR 寄存器读（`--register-read-audit`） | 683 | **499** |
| `RBX` | 81 | **28** |
| `RBP` | 74 | **21** |
| `R12` / `R13` / `R14` / `R15` | 40 / 34 / 18 / 14 | **15 / 9 / 6 / 6** |
| callee-saved 合计 | 261 | **85** |
| `register_reads.local`（metrics） | 510 | **341** |
| `register_reads.boundary` | 146 | 131 |
| `notdec.unknown` | 19 | 19（不变） |
| `by_sink/store` | 341 | 161 |
| 模块指令数 | 1 030 022 | 1 024 127 |
| `native_frame.keep` 调用数 | 4 856 | 2 618 |
| 耗时 | 13.42 s | 13.47 s |

`FUN_15b140` 验证（计划的典型例子）：8 条 callee-saved 读全部消失，
`ptr645..ptr649`（offset 24..64）整条 `pop`/`push` 链被删除，只剩真实局部变量
`getelementptr %frame, 12` 的 store/load，帧 alloca 与 keep 因为仍有活使用者
而保留 ✓。

### 6.3 正确性核查

1. **逃逸帧一条都没放过**：全模块里有"帧地址 `ptrtoint` 或作为实参传给非
   keep 函数"的函数数，修复前后都是 **2 324 个**（集合完全相同）；丢掉的
   2 238 个 keep 全部来自"帧地址从未离开函数"的函数。
2. **没有出现"读到没人写的帧槽"**：逐函数逐偏移比对"帧 load 与其重叠 store"，
   修复后相对基线**新增 0 个无 store 的帧读**（`newly orphaned = 0`）；
   基线里 2 831 个"看起来无 store"的读是脚本没跟上 `memcpy`/多级 GEP 的
   统计口径问题，两边一致。
3. `llvm-as` + `opt -passes=verify`（LLVM 22）通过；fortune x86_64 / i386
   回归脚本通过；全量 CTest 只有既有的
   `notdec.register_elimination.core`（`mixed call boundary unknown`）失败，
   与本改动无关。
4. 剩余 85 条落在 30 个函数里：其中 25 个函数的帧地址被 `ptrtoint` 成整数
   （例如 `FUN_32f150` 有 15 条，帧 GEP 全都被 `ptrtoint`），按计划 §2 的
   "保守暂缓"保留，不再追。

### 6.4 与第一份计划（pad slot）合并后的端到端

`/tmp/sfr-final.bc`（pad 修复后的 stage 输入）起跑 `register-elimination`
及下游：

| 指标 | 原始基线 | pad 修复后 | pad + 本修复 |
|---|---:|---:|---:|
| 最终 IR 寄存器读 | 677 | 691 | **507** |
| `local_register_reads` | 504 | 516 | **349** |
| `boundary_register_reads` | 146 | 146 | **131** |
| callee-saved 读 | 261 | 261 | **85** |
| `notdec.unknown` | 19 | 27 | 27 |

`notdec.unknown` 保持 27（那 8 条 `qfree:R9` 是 `20261129-10` 的问题 3.2，
本改动既不加剧也不消解）。
