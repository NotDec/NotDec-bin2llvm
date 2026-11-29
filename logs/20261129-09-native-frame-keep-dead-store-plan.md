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
