# NativeStackPadSlot 修复规划：收紧帧指针误判与穿透 tail-call thunk（2026-11-29）

## 用户原始 prompt

> 先不急着修复具体问题，修复一下第一点里面LivenessOriginReports的问题吧。然后，针对三个具体的问题，分别在log/写出修复的规划文档，我用其他便宜的模型去修复。

## 计划总览

1. **阶段 1（收紧 `hasFramePointerSetter` / `Incomplete` 判定）**：修正 [NativeStackPadSlot.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/stack/NativeStackPadSlot.cpp#L187-L202) 与 [NativeStackPadSlot.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/stack/NativeStackPadSlot.cpp#L378-L396) 对 `-fomit-frame-pointer` 函数中普通 `RBP` 用法的误判（`hexx64.so` 当前 `skipped_incomplete_stack_inputs=297`，直接导致 `FUN_84610`/`FUN_eee80`/`FUN_334770` 的 `push r9`/`push rsi`/`push r11` 未改写，造成 `R9`(1129)、`R8`(398)、`R11`(390)、`RSI`(65) 活跃性扩散）。
2. **阶段 2（`computeCalleeStackInfo` 穿透纯 tail-call thunk）**：对 `FUN_175eb0` 这类只重排参数后直接尾跳到内部函数的 thunk（`jmp FUN_174c00`），沿 tail-call 目标传递 `CalleeStackInfo`（带防环），解决 `FUN_1a7130` 的 `push r9`（`R9` reach=1130）因 callee `D=0` 被漏掉的问题。
3. **阶段 3（单测与 `hexx64.so` 快照验证）**：补全两类单测，并用 `DEBUG.md §2.1.2` 的单 stage 快照（~9s）和 `--start-stage register-elimination` 端到端验证 `LivenessOriginReports` 指标下降与 LLVM 22 `verify` 通过。

---

## 1. 已有 native 状态与问题复现

当前实现位于：
- [NativeStackPadSlot.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/stack/NativeStackPadSlot.cpp)
- [NativeStackFrame.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/stack/NativeStackFrame.cpp#L1144-L1151)（phase 1 调用 `runNativeStackPadSlotPhase`）
- 历史设计与背景见 `logs/20261127-01-native-stack-pad-slot-plan.md`。

在 `hexx64.so` 当前快照（`/tmp/hexx-p2-snap/001-stack-frame-rewrite-before.bc`）上，单跑 `stack-frame-rewrite` + `NOTDEC_TRACE_PAD` 的实测结果：
- 总计：`pad_slots=645, pad_pushes=157, skipped_incomplete_stack_inputs=297`。
- `FUN_84610`（`85638: push r9; push 1; call FUN_ef3f0; pop r10; pop r11`）→ `PADTRACE FUN_84610 call=FUN_ef3f0 incomplete-stack-inputs`。
- `FUN_eee80`（`ef210: push r9; push rax; call FUN_ef3f0` 与 `ef26e: push rsi; push rax; call FUN_ef3f0`）→ 同样卡在 `FUN_ef3f0 incomplete-stack-inputs`。
- `FUN_334770`（`33c1b3: push r11; push 1; call FUN_29f8a0; pop r9`）→ `PADTRACE FUN_334770 call=FUN_29f8a0 incomplete-stack-inputs`。
- `FUN_1a7130`（`1a794f: push r9; push rax; call FUN_175eb0; pop r10; pop r11`）→ `FUN_175eb0` 是 4 指令 thunk（`mov rax,rdi; mov rdi,rsi; mov rsi,rax; jmp 174c00`），`computeCalleeStackInfo(FUN_175eb0)` 算出 `D=0`，不满足 `info.Bytes % 16 == 8` 而静默跳过。

### 根因代码分析

1. **`hasFramePointerSetter` 过于宽泛**（[NativeStackPadSlot.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/stack/NativeStackPadSlot.cpp#L187-L202)）：
   - 只要函数内任意块出现把 `RSP` 派生地址写入 `@RBP`（例如 `-fomit-frame-pointer` 编译时，编译器把局部结构体地址 `lea rbp, [rsp+0x20]` 暂存进 callee-saved 寄存器 `rbp`），`hasFramePointerSetter` 就返回 `true`。
   - 随后 [NativeStackPadSlot.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/stack/NativeStackPadSlot.cpp#L381-L396) 看到函数里任意一条 `load @RBP` 参与访存（如 `FUN_ef3f0` 序言 `mov rbp, rdi; mov rsi, [rbp+0x60]`，明显是普通指针寄存器），就直接标 `info.Incomplete = true`。
2. **`computeCalleeStackInfo` 不处理 tail-call**（[NativeStackPadSlot.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/stack/NativeStackPadSlot.cpp#L318-L401)）：
   - 对只做寄存器重排后直接尾调另一内部函数的 thunk，本函数体里没有 `entry_sp + 8` 的栈参数读，导致 `D=0`。

---

## 2. Ghidra 对照与策略取舍

- Ghidra 源码参考：`/sn640/ghidra/Ghidra/Features/Decompiler/src/decompile/cpp/funcdata.cc`、`heritage.cc`（栈指针追踪 `ActionStackPtrFlow`）与 `fspec.cc`（`ProtoModel::possibleInputParam`）。
- **复刻策略**：严格遵守 `docs/MatchingCompiler.md`——只匹配编译器生成的固定帧指针序言形态与纯尾调用 thunk 形态，不做通用指针别名分析；无法证明的仍保守标 `Incomplete` / 跳过。
- **保守暂缓**：
  - 不处理动态栈对齐（`and rsp, -32`）或 VLA 函数里的非固定偏移 `RBP`；
  - 不处理跨多条分支、带局部栈分配（`sub rsp, N`）后再尾跳的复杂函数（只穿透 `entry_sp` 偏移为 0 的纯 tail-call thunk）。

---

## 3. 具体实现步骤

### 阶段 1：收紧 `hasFramePointerSetter` 与 `Incomplete` 判定

修改 [NativeStackPadSlot.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/stack/NativeStackPadSlot.cpp#L184-L202) 及 [NativeStackPadSlot.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/stack/NativeStackPadSlot.cpp#L378-L396)：

1. **区分“真帧指针建立”与“普通 GPR `lea rbp, [rsp+off]`”**：
   - 先检查 `NativeStackFrame.cpp` 里 phase 0（帧指针折叠）的判据：真正的编译器帧指针序言只在**入口块**（或单前驱序言链）中以 `mov rbp, rsp`（即 `store (entry_sp + off), @RBP` 且紧跟 `push rbp`、之前没有其他非栈写到 `@RBP`）建立，且在函数主体中不被改写为非栈值。
   - 更直接且更安全的做法（数据流精确判定）：
     - 在 `hasFramePointerSetter` 中，不仅检查“是否存在 `store <RSP-derived>, @RBP`”，还要检查：**在 `computeCalleeStackInfo` 扫描到 `load @RBP` 时，仅当该 `load @RBP` 可能读到某条 `store <RSP-derived>, @RBP`（而非被本块/支配路径上 `mov rbp, rdi` 等非栈写杀死），才触发 `info.Incomplete = true`**。
     - 具体实现：做一个极轻量的 per-function 单寄存器（仅 `RBP`）正向布尔数据流 `rbpMayBeStackPtr`：
       - 入口：`false`（调用约定入口 `RBP` 是 caller 的保存值，不是本函数的栈基址）；
       - `store val, @RBP`：`rbpMayBeStackPtr = addresses.addressForIntegerValue(val).has_value()`；
       - 内部/外部调用：保持不变（`RBP` 是 callee-saved）；
       - 块入口：`OR` 合并所有前驱出口状态，迭代至不动点；
       - 扫描到 `load @RBP` 且 `valueFeedsMemoryAccess(load)` 为真时，**仅当该点 `rbpMayBeStackPtr == true` 才置 `info.Incomplete = true`**！
   - 核对 `FUN_ef3f0`：序言 `mov rbp, rdi` 置 `rbpMayBeStackPtr = false`，后续 `[rbp+0x60]` 处 `rbpMayBeStackPtr == false`，不再误标 `Incomplete`！而真正用 `mov rbp, rsp` 但 phase 0 没折叠干净的帧指针函数，其 `rbpMayBeStackPtr == true`，依然安全保守标 `Incomplete`。

### 阶段 2：`computeCalleeStackInfo` 穿透纯 tail-call thunk

修改 [NativeStackPadSlot.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/stack/NativeStackPadSlot.cpp#L318-L401) 及其调用方（`runNativeStackPadSlotPhase`）：

1. 判定“纯内部 tail-call”：
   - 函数内存在一条对内部非声明函数 `T` 的调用 `call`（且该 `call` 是尾调用：其后只有 `ret` 或无栈修改的退出指令，或通过现有 tail-call 标记识别），**且调用点处 `addresses.stackPointerBefore(*call)` 等于 `EntryStackPointer + 0`**（说明 thunk 没有调整栈帧，caller 压的栈参数原封不动在 `entry_sp + 8` 交给 `T`）。
   - 注意在 `stack-frame-rewrite` 阶段，PcodeToLLVM 对 `jmp T`（函数尾跳）生成的 IR 形态请先用 `llvm-extract --func=FUN_175eb0 -S /tmp/hexx-p2-snap/001-stack-frame-rewrite-before.bc` 核实（通常是 `tail call void @FUN_174c00()` 后紧跟 `ret void`，且 `RSP` 未修改）。
2. 传播规则（带 `visiting` 集合防递归环）：
   - 若函数 `F` 含有上述零栈偏移的内部 tail-call 目标集合 `{T_i}`：
     - 递归获取每个 `T_i` 的 `CalleeStackInfo`（若遇环则保守标 `Incomplete`）；
     - 若任一 `T_i` 为 `Variadic`/`Escaped`/`Incomplete`/`!Known`，则 `F` 继承对应保守标记；
     - 否则 `F.Bytes = std::max(F.Bytes, T_i.Bytes)`。

---

## 4. 判断标准与验证命令

### 4.1 单元测试（`tests/` 下对应的 stack pad slot 单测文件）
1. **用例 A（非帧指针 `RBP` 误判回归）**：构造 callee 入口 `mov rbp, rdi`（读 `[rbp+0x60]`），另一分支有 `lea rbp, [rsp+0x20]` 但之后覆盖 `rbp` 或不访存；验证 callee `Incomplete == false`、caller 的 `push r9; push arg; call callee; pop; pop` 成功改写。
2. **用例 B（真帧指针未折叠仍保守）**：构造 callee 入口 `mov rbp, rsp` 且存在未折叠的 `load @RBP` 访存；验证 callee 仍标 `Incomplete == true`。
3. **用例 C（tail-call thunk 穿透）**：构造 `thunk` 零栈偏移尾调 `target`（`target` 读 `[entry_sp+8]`，即 `D=8`）；验证 caller 调 `thunk` 前的 `push r9; push arg; call thunk; pop; pop` 成功改写。

### 4.2 `hexx64.so` 快照验证（严格按 `DEBUG.md §2.1.2`）

```bash
# 1) 快速单 stage 验证（~9s）：看 skipped_incomplete_stack_inputs 和 pad_pushes_rewritten 变化
cat > /tmp/only-sfr.json <<'EOF'
{"schema_version": 1,
 "pipeline": [{"stage": "stack-frame-rewrite",
               "options": {"rewrite_pads": true}}]}
EOF
build/bin/notdec-native-llvm /tmp/hexx-p2-snap/001-stack-frame-rewrite-before.bc \
  --config /tmp/only-sfr.json --register-ssa-summary -o /tmp/sfr-after.bc 2>&1 \
  | grep "Native stack pad"

# 2) 端到端验证（从 001-stack-frame-rewrite-before.bc 起跑，看 LivenessOriginReports 和 metrics）
build/bin/notdec-native-llvm /tmp/hexx-p2-snap/001-stack-frame-rewrite-before.bc \
  --start-stage stack-frame-rewrite --register-ssa-summary \
  --metrics-json /tmp/pad-fix.metrics.json -o /tmp/pad-fix.ll 2> /tmp/pad-fix.err

/sn640/NotDec/llvm-22.1.0.obj/bin/llvm-as /tmp/pad-fix.ll -o /tmp/pad-fix.bc
/sn640/NotDec/llvm-22.1.0.obj/bin/opt -passes=verify /tmp/pad-fix.bc -o /dev/null
grep -A 8 "Native register liveness:" /tmp/pad-fix.err
```

**预期效果**：
- `skipped_incomplete_stack_inputs` 从 `297` 大幅下降；
- `FUN_1a7130`、`FUN_84610`、`FUN_eee80`（`bb_ef209`/`bb_ef267`）、`FUN_334770`（`bb_33c1a7`）从 `LivenessOriginReports` 的 `R9`/`R8`/`R11`/`RSI` 源头中消失，`R9`/`R8`/`R11`/`RSI` 的 `pass_through` 数量大幅下降；
- `unknown.calls` 不恶化（不高于基线 19），`llvm-as` + `opt -passes=verify` 通过。

---

## 5. 风险与不做什么

- **风险**：若某个函数在 `rbpMayBeStackPtr == true` 的路径上把 `RBP` 存进另一个寄存器（如 `mov rbx, rbp`）再访存，只追踪 `RBP` 会漏掉；但 `valueFeedsMemoryAccess(load)` 已经顺着 `load @RBP` 的 SSA use 链递归 8 层检查，因此只要 `load @RBP` 本身处 `rbpMayBeStackPtr == true` 就会被安全拦截。
- **不做什么**：
  - 不在 `NativeStackPadSlot` 里做通用逃逸分析或改写 `NativeStackFrameRewrite` 的帧指针折叠算法；
  - 不放宽变参函数（`Variadic`）和 `outgoingEscaped` 的安全护栏。
