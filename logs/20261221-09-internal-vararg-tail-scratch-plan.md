# 内部 vararg 调用点尾参过度捕获问题规划与路线决策（待审批，2026-12-21）

> **审批状态**：本问题覆盖最新 clang22 语义等价基线中 **13 处 NEQ**（`external_call_ub` 9 处 + `provenance_inttoptr_external_signature` 4 处），涉及内部 vararg 尾参证据静态启发式与语义输入/harness 口径权衡，按流程登记 `worktrees/messages.md` 等待决策后再实施，绝不擅自放宽 oracle 或引入不 sound 启发式。

## 1. 受影响清单（共 13 处）

1. **`external_call_ub`（9 处）**：
   - `O0` `chcon`/`chgrp`/`chmod`/`chown`/`du`/`mv`/`rm :: diropen`（7 处）：调用 `@openat_safer` / `@open_safer` 多传 `RCX=0x20000` / `RDX`（来自固定参数计算链 `and`/`cmovne` 残留）。
   - `O0/sort :: dup_safer_flag`（1 处）：调用 `@rpl_fcntl` 多传 `RCX`（`and $0x80000, %ecx; cmovne` 残留）。
   - `Os/shred :: direct_mode`（1 处）：调用 `@rpl_fcntl` 多传 `RCX`（固定参数计算中间量残留）。
2. **`provenance_inttoptr_external_signature` → `external_call_ub`（4 处）**：
   - `O0/od :: print_s_char`、`print_char`、`print_s_short`、`print_short`（4 处）：调用内部 vararg `@xprintf`（`FUN_9e90`）多传第 4 参 `RCX`（`xor %ecx, %ecx; mov %ecx, %edx` 清零/swap 残留；手动删掉多余 `, i64 0` 后 `print_s_char`/`print_char` 立即 **EQ**）。

## 2. 精确源码根因

- `lib/passes/register/RegisterSummaryFlow.cpp:195-245`：`ConsumedLocal` 仅标记 `isNonNullComparisonConsumer` / `constantIsComparedAfter`，不识别 O0/Os 中参与固定实参计算（`and`/`cmov`/`select`/拷贝到固定参数寄存器如 `mov %ecx, %edx`）的局部 scratch 寄存器。
- `lib/passes/register/RegisterExternalShapes.cpp:438-510`（`localDefinitionPrefix`）与 `lib/passes/register/FunctionBuilderSsa.cpp:1396-1463`：将连续本地定义槽全部纳入内部 vararg 实参前缀。
- `lib/passes/register/NativeRegisterInterfaceRewrite.cpp:3968-4080`（`appendVarArgTails`）：仅裁掉“SSA 值与固定实参完全相同”的尾部槽，对 O0/Os 的 `and`/`cmov`/常量中间量无效。
- `scripts/sem_equiv/canonicalize.py:2445-2464`：忠实保留 lifted 多出的 vararg 尾参；Alive2 对外部声明按“函数名 + 完整实参类型列表”建模，多 1 个尾参即判定无匹配源调用 → `triggered UB`。

## 3. 候选路线对比（请人工拍板）

- **路线 A（推荐，C++ 侧扩展 `ConsumedLocal` 静态启发式 + 保留负例护栏）**：
  - 在 `RegisterSummaryFlow` / `RegisterExternalShapes` / `NativeRegisterInterfaceRewrite` 中扩展“尾部 scratch 已被固定实参计算链消费”判定（仅裁尾部连续槽：值被用于计算某个固定实参、参与固定实参的 `icmp`/`select`/`cmov` 条件，或与后继 `mov %rcx, %rdx` 同值拷贝）。
  - 优点：静态可解决大部分 O0/Os 残留（尤其是 `diropen` ×7、`dup_safer_flag`、`direct_mode` 9 处），不改 `sem_equiv` oracle。
  - 风险：存在理论误裁边界（例如 `printf("%d %d", x, x)` 或 `printf("%d", flag ? a : b)` 恰好在寄存器分配上复用 `RCX` 既算条件又传 vararg）；需严格限定条件与负例回归测试。
- **路线 B（走 AGENTS 既定 `--semantic-hints` 语义输入接口）**：
  - 按 `AGENTS.md` 设计初衷，不引入不 sound 的静态猜测，对 `openat_safer`/`open_safer`/`rpl_fcntl`/`xprintf` 等调用点通过 `semantic-hints.json`（`vararg_int_args`）输入精确变参个数。
  - 优点：100% sound；缺点：需要为 Bench case 维护语义提示输入，不改善无 hint 直跑的 clang22 基线。
- **路线 C（不推荐，修改 `sem_equiv` harness 按 GT 调用点 arity 裁剪 lifted 多余 vararg）**：
  - 会改变 `sem_equiv` oracle 口径，对未知/不透明 vararg callee 可能掩盖真实多传参数错误。

## 4. 建议决策
请确认采用 **路线 A**（在 `NotDec-bin2llvm5` 实施保守扩展 `ConsumedLocal` 并补负例测试）、**路线 B**（走 `semantic-hints.json`），还是 **A+B 组合**（路线 A 覆盖明确 scratch 模式，剩余不可静判的 `xprintf` 交由路线 B）。

## 5. 决策与落地验收记录（2026-12-22，已采用路线 A+B）

- **决策**：采用 **路线 A+B**（C++ 侧实施保守版尾部 GP scratch 裁剪 + 严格护栏与负例单测；不可静态区分的 `O0/od::xprintf` 零常量尾参保留给路线 B `--semantic-hints`）。
- **实现摘要**：
  - `lib/passes/register/NativeRegisterInterfaceRewrite.cpp`：
    1. 显式 `vararg_int_args` / `vararg_float_args` hint 优先（在 `createReplacementFunctions` 之前缓存 `CallBase* -> hint` 并按 Int/Float 分侧控制，单侧 hint 不误伤另一侧）；
    2. 尾部连续 GP 槽裁剪扩展：`collectLocalStackStores` 严格限定为非逃逸常量偏移 alloca 的同块最后到达 store；`traverseArgumentChains` 收集固定实参链及 `chainConstants` provenance；`usedOnlyByArgumentChain` 仅跳过当前调用点 `callIns`；对更早 vararg tail 仅允许同块 `select` 的常量位运算分支臂；
    3. 新增 `allCalleeVaStartsUnreachable`（对 `open_safer`/`openat_safer` 等内部 vararg callee 证明其 `va_start` 仅在某固定参数掩码位非零时可达，而调用点该位恒为 0 时安全丢弃尾参）。
  - `tests/native_register_interface_test.cpp`：新增 14 个正/负例回归测试（含覆写/跨块 alloca store、无 provenance 常量等于 select 差异、跨调用点使用、普通变量作为更早 tail 操作数、单侧 float hint、函数替换后 hint fallback）。
- **复审与验收**：
  - 经独立只读 `dsh` 复审并完成全部 3 项阻塞项（B1/B2/B3）与 2 项非阻塞项加固；
  - `native_register_interface_test`（120 项）、`native_register_localssa_test`、`native_register_demand_test` 全部通过（0 fail）；
  - 定向语义复验：`O0/chcon::diropen`、`O0/sort::dup_safer_flag`、`Os/shred::direct_mode` 全部 **EQ**；`O0/od::print_*` 的 `i64 0` 尾参按护栏保留给路线 B。
