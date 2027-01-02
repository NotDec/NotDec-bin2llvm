# NotDec 语义覆盖（`--semantic-hints`）迭代工作流

面向 headless Agent（`dsh` 等）与人工：静态分析无法 sound 判定变参调用点栈实参个数、
外部原型、函数签名等语义时，把人/Agent 从 stripped 二进制与 IR 推断出的事实写入
`semantic-hints.json`，重跑 lifting 并用 `--register-read-audit` 看残留寄存器读是否收敛。
原则：**先追根因调用点，不要盲追单条寄存器读**——一个根因会沿调用图放大成几十条读。

## 1. 工具与产物速查

| 工具 | 路径（严禁使用系统版本） |
|---|---|
| `notdec-native-llvm` | `/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm` |
| LLVM 22 `llvm-as` | `/sn640/NotDec/llvm-22.1.0.obj/bin/llvm-as` |
| LLVM 22 `opt` | `/sn640/NotDec/llvm-22.1.0.obj/bin/opt` |
| LLVM 22 `llvm-dis` | `/sn640/NotDec/llvm-22.1.0.obj/bin/llvm-dis`（同目录） |

单次全量 lifting 的典型产物（Bench case 目录）：

- `out.ll`：最终 IR；
- `metrics.json`：`--metrics-json <path>` 输出（含 `register_reads`、`unknown`、`verify` 等）；
- `audit.txt`：对 `out.ll` 跑 `--register-read-audit` 的完整输出（见 §2）；
- `stages/`：`--dump-stages <dir> --dump-stage-bitcode` 保存的逐 stage 快照，命名如
  `000-instcombine-after.bc`（lifting 后第一次 InstCombine）、
  `001-stack-frame-rewrite-after.bc`、`002-local-register-ssa-after.bc`、
  `003-register-interface-rewrite-after.bc`，其后依次为 `instcombine`、
  `function-pointer-promotion`、`post-rewrite-peephole`、`final-cleanup` 等，具体以
  `notdec-native-llvm --list-stages` 为准。重跑直接用这些 `.bc` 作输入，避免重复 lift。

重跑起点选择（`--start-stage <name>` 截断该 stage 之前的全部 stage）：

| 本轮修改内容 | 起点快照 | 命令参数 |
|---|---|---|
| `callsites[].stack_arg_bytes`、`vararg_int_args`/`vararg_float_args`（栈字节推导）、`external_prototypes`（供 pad 识别读取固定 GP/XMM 数） | `stages/000-instcombine-after.bc` | `--start-stage stack-frame-rewrite` |
| `functions[]` 的 `pin`/`attributes`/`abi`/`signature`/`preserves`，`callsites[].params`/`returns`/`preserves`/`noreturn`（寄存器接口与保留位类） | `stages/001-stack-frame-rewrite-after.bc` | `--start-stage local-register-ssa` |
| lift 本身变了、无快照、或不确定 | 原始二进制全量 lift | 不加 `--start-stage` |

注意：**绝不能用 `000-instcombine-after.bc` 配 `--start-stage local-register-ssa`**，
那会跳过 `stack-frame-rewrite`。不确定时从更早的 stage 起跑。

## 2. 根因溯源输出解读

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
$TOOL <out.ll> --register-read-audit              # 全局归类
$TOOL <out.ll> --register-read-audit --register-read-trace 'FN:%VAL'  # 单条 witness 链
```

`--register-read-audit` 每一部分的含义（字段名与源码 `RegisterReadProvenance::print` 一致）：

- 首行 `Native register read audit: reads=N entry=.. range_entry=.. post_call=..
  placeholders=.. unobserved=U (dead=D cycle=C)`：`reads` 是残留寄存器读总数（首要指标）；
  其余按读的来源种类计数；`unobserved` 是没有任何 sink 能观察到的读，括号内分死读/环两类。
- `sinks:`：按终结 sink 分类的计数，种类包括 `external`（外部函数实参）、`indirect`（间接调用）、
  `vararg`（变参实参）、`abi_return`（ABI 返回槽）、`store`（可观察 store）、`control`（控制流）、
  `address`（取址）、`intrinsic`、`no_direct_caller`、`dead`、`cycle`、`unknown`。
  占大头的 sink 决定处理方向。
- `units:`：按寄存器单位（`RDX=`、`RSI=`、`ZMM0=`…）的计数，定位受影响寄存器面。
- `vararg consumers:`：逐个变参消费函数列出 `<FN> <kind> call_sites=N`，`kind` 取
  `no-va-start`/`unused`/`unused-but-indirect`/`consumed-external`/`consumed-indirect`/
  `bounded`（此时另有 `max_end_bits=`）/`escaped`。非空时说明该函数是根因入口，
  应先修指向它的调用点实参，而不是它体内单条读。
- `unobserved <FN> [<reason>] xN e.g. UNIT[off:width]`：按 (函数, 存活原因) 聚合的未观察读，
  给一个例子值。`dead` 多为可安全忽略的死读，不要强行用 hints 去"消灭"它。
- **`semantic override hints:`（reads>0 且找到候选时才出现，优先处理）**：
  沿寄存器读的因果图（已建好的 provenance 图）追到能真正解释该读的调用点，而不是
  盲目取同块/同函数最近的变参调用；链路中途只到 `control`/`address`/`abi_return`/
  `no_direct_caller`/`dead`/`cycle` 等 sink 的读不再伪造 `variadic_callsite` hint，
  且自动排除 lifter 内部伪声明（`notdec.*`/`llvm.*`/`notdec_native_*`/`notdec_pcode_*`）。
  输出按 `reads` 降序排列，包含四类行格式（先符号级外部原型聚合，再根函数 ABI 返回聚合，最后调用点级候选）：

  ```text
    external_prototype callee=av_tx_init callsites=4 reads=13 causal=store_before_call
    abi_return_root function=FUN_88b710 reads=12 units=RDX
    variadic_callsite caller=FUN_9563 block=bb_968b callee=__snprintf_chk occurrence=0 reads=4 func_occurrence=0 causal=store_before_call
    indirect_callsite caller=<FN> block=<基本块名> occurrence=0 reads=N func_occurrence=<k> causal=arg_flow
  ```

  - `external_prototype`：不在内建标准库原型表中的第三方/私有外部符号聚合（去重 `reads` 与
    关联 `callsites` 数）。优先在 `external_prototypes` 中声明其原型（若该符号本身也是变参，
    例如 `av_log`，再配合下方的 `variadic_callsite` 写各调用点的 `stack_arg_bytes`）。
  - `abi_return_root`：经由 `ReturnInst` 终结为 `abi_return` 或 `no_direct_caller` 的外部可见/无直接调用者非 `void` 根函数聚合（按去重 `reads` 降序排列，列出涉及的寄存器单位 `units=`）。优先结合 stripped 二进制尾声反汇编确认其真实返回契约（`void`、`i8` 布尔或标量返回），在 `functions[]` 中写 `signature` 阻断假返回沿调用图向下游扩散。
  - `caller`/`block`/`callee`/`occurrence`/`func_occurrence` 可原样抄进 hints 的 `callsites[]`
    （`occurrence` 是**块内**同身份调用的 0 起序号，`func_occurrence` 是**全函数**同身份调用
    0 起序号）；`reads` 是该候选关联的读数（聚合后可能重复计同一读）。
  - 强烈建议在 `callsites[]` 中同时写入 `func_occurrence`：跨 stage 时最终 IR 的 `block` 可能因
    基本块合并/重命名而与起点快照不一致，`notdec-native-llvm` 会用 `func_occurrence` 实现跨
    stage 稳定锚定，避免触发 `unmatched callsite semantic hint` 告警。
  - `causal=arg_flow|store_before_call`：因果类型。`arg_flow` 表示读的值直接流向该
    变参/未知外部/内部变参/间接调用的实参终端；`store_before_call` 表示读到达该调用前
    的栈 `store`（如 `push %rdx` 补位/真实栈实参的写栈）终端，再由所在块向前找到最近的
    对应调用。两种都只是候选身份，仍须按 §4 三处证据核对 soundness 后才能写计数。
  **优先级原则：先解 `semantic override hints:` 与 `vararg consumers:` 指向的根因调用点**，
  再看其它 sink；通常修一处根因会让 `reads` 大幅下降。
- **未匹配 hint 告警**：重跑时若某 hint 的身份（`caller`/`block`/`callee`/`occurrence`
  在起点快照中）没有匹配到任何调用点，工具会向 stderr 输出一行明确告警（不再静默 no-op）：

  ```text
    warning: unmatched callsite semantic hint: caller=<...> callee=<...> block=<...> occurrence=<...>
  ```

  看到该告警即表示该 hint 本轮没有生效：不要靠读数变化猜它已生效，回到 §4 Step 2 用
  快照的 `block`/`occurrence` 与 `func_occurrence` 复核身份后重写。`scripts/verify_agent_hints.py`
  会统计该告警行数并在输出中报告 `unmatched_hints=<N>` 及具体行内容（见 §4 Step 4）。

`--register-read-trace 'FN:%VAL'`（必须与 `--register-read-audit` 同传）对指定值打印：
`kind=entry|range_entry|post_call|placeholder`、`unobserved=`、`survival=`，
再按根种类逐行打印跨函数 witness 路径（`[vararg]`/`[external]`/`[store]`…头 + `A -> B -> ...` 链，
或 `[dead] …`）。用法：从 `out.ll` 里找一条 `load @REG` / `notdec.partial_read.*` 的值名抄过来，
沿链直达 terminal sink，确认它是否与 hint 指向同一根因后再写 hints。

## 3. `--semantic-hints <hints.json>` Schema 与示例

根对象仅允许三个键（多余键会被解析器拒绝）：`external_prototypes`、`functions`、`callsites`。

**`external_prototypes`**：支持三种形式——内联对象映射（符号名 → 原型对象）、指向原型 JSON
文件的单个路径字符串（相对 hints 文件所在目录解析）、或由路径字符串与内联对象组成的**有序数组**
（例如 `["../../../prototypes/ffmpeg.json", {"local_sym": {...}}]`，从左到右按符号叠加覆盖，
便于跨二进制复用库级第三方原型包并做单二进制特例覆盖）。此外，命令行 `--external-prototypes`
与 `--semantic-hints` 均支持多次重复传入，按 `--external-prototypes`（左到右）→
`--semantic-hints`（左到右）顺序合并并同时对 `stack-frame-rewrite` 与寄存器三阶段生效。
原型对象字段（均可选）：`fixed_args`（固定实参个数）、
`vararg`（bool）、`noreturn`（bool）、`max_return_registers`、`max_args`（有界变参上限，
须 ≥ `fixed_args`）、`params`（类型名数组，元素取 `i32`/`i64`/`ptr`/`float`/`double`/
`long_double`/`xmm128` 等）、`return`（类型名或 `"void"`）、`returns`（寄存器槽数组）、
`param_slots`（寄存器槽数组）、`calling_convention`
（`""`/`"sysv"`/`"cdecl"`/`"stdcall"`/`"fastcall"`/`"win64"`）。
注意 `returns` 不能与 `return`/`noreturn`/`max_return_registers` 同时写；
`noreturn=true` 时返回寄存器数置 0。寄存器槽格式：`"RAX"` 或 `{"register": "RAX", "width": 64}`
（`width` 缺省按寄存器名推断）。

**`functions[]`**：每项二选一指定目标函数——简洁写法 `"name": "FUN_x"`，或
`"select": {"name"|"glob"|"symbol"|"address"|"optional": …}`（至少给一个选择键，
`name` 不能与 `select` 同时写）。其余可选键：`pin`（bool，钉死签名）、
`attributes`（对象，键取 `noreturn`/`nounwind`/`willreturn`/`noinline`/`alwaysinline`/
`cold`/`memory`，其中 `memory` 取 `none|read|write|readwrite|argmem|inaccessiblemem`，且不能为空）、
`abi`（`"external"` 或 `"internal"`）、`signature: {"params": […], "returns": […]}`（槽数组）、
`preserves`（寄存器槽数组，格式同 `params`/`returns`，如 `["R8", "R10"]` 或 `[{"register": "R8", "width": 64}]`）。
每项至少要含 `pin`/`attributes`/`abi`/`signature`/`preserves` 之一。

**`preserves` 的 Sound 边界（强制）**：
- `functions[].preserves` **仅允许匹配外部声明/未提升汇编片段**（`isDeclaration()`，例如 `notdec_native_*`）；若匹配到已定义内部函数（`FUN_*`），工具会直接报错拒绝（fail-closed），绝不用人工声明覆写内部函数 IR 静态求得的 `MayBeDefined`。
- `callsites[].preserves` **仅作用于间接调用或对声明（`isDeclaration()`）的直接调用**；若指向已定义内部函数，工具显式告警并忽略。
- `preserves` 与同一调用点/函数的 `returns`、外部原型（内置或预加载）返回槽冲突时 fail-closed 报错；栈指针（`RSP`/`ESP`/`SP`）、标志寄存器（`CF`/`OF`/`SF`/`ZF`/`PF`/`DF`）与 TLS 寄存器（`FS_OFFSET`/`GS_OFFSET`）一律禁止写入 `preserves`。
- Phase 1/2/3 一致将其作为直通位（`MayBeDefined = 0`，`throughBits` 回流调用前值 `pre`）消费，并在 Phase 1 固化临时 `!notdec.callsite_preserves_hint` 供 `--start-stage register-interface-rewrite` 快照复现，Phase 3 清理。

**`callsites[]`**：每项必须有非空 `caller`，且 `callee` 非空或 `indirect=true`。字段：

| 字段 | 说明 |
|---|---|
| `caller` / `callee` / `block` | 调用方函数名 / 被调方名（`indirect` 时可省）/ 基本块名，均取自 IR 或 audit hint |
| `indirect` | bool，该调用点是间接调用 |
| `occurrence` | 块内同身份调用的 0 起序号（audit hint 直接给出），缺省 0 |
| `func_occurrence` | 可选，全函数范围内同身份调用的 0 起序号（audit hint 直接给出）；建议填写，跨 stage 基本块合并/重命名时用于稳定锚定 |
| `stack_arg_bytes` | 该调用点栈实参区精确字节数 D，**非负且须为 8 的倍数**；写了则优先于下面的变参计数推导 |
| `vararg_int_args` / `vararg_float_args` | 变参中整型 / 浮点实参个数（无符号）；未写 `stack_arg_bytes` 时工具按 SysV 推导 D（前提：原型是变参、无 `param_slots`、调用约定为 sysv/cdecl，固定 GP/XMM 数由原型 `params` 类型或 `fixed_args` 给出） |
| `params` / `returns` | 该调用点的寄存器槽数组（格式同上） |
| `preserves` | 该不透明调用点（间接调用或对声明的调用）在调用前后保持不变的寄存器槽数组（格式同上；作为直通位 `throughBits` 回流调用前值，绝不用于普通 C 库调用或已定义内部函数） |
| `noreturn` | bool |

SysV x86-64 推导式：`D = 8 × (max(0, 固定GP + vararg_int_args − 6) + max(0, 固定XMM + vararg_float_args − 8))`；
推导不出来时工具保守地不做任何删除（等于没写），所以**能数清时直接写精确的 `stack_arg_bytes`**。

### 真实样例：`gcc13/Os/od` 的 `__snprintf_chk` 调用点（教学示例 / known-answer sanity check，不计入盲测统计）

audit 提示 `variadic_callsite caller=FUN_9563 block=bb_968b callee=__snprintf_chk occurrence=0 reads=4`
（同 case 还有 `FUN_975d`/`bb_9867`，关联 `reads=6`；合计 `reads=10`、`sinks: store=10`、`units: RDX=10`）。
对 stripped 二进制 `objdump -d` 核对 `FUN_9563`（地址 0x9563，块头 0x968b，`call __snprintf_chk@plt` 在 0x96c4 前）：

- 格式串在栈上现拼：`movl $0x2a2e2a25,-0x62(%rbp)` + `movw $0x67,-0x5e(%rbp)`，即 `"%*.*g"`（R8 指向它）；
- 固定实参：RDI=缓冲区（`lea -0x57(%rbp)`）、RSI=31、RDX=2、RCX=31、R8=格式串——占满 5 个前置 GP 寄存器；
- 变参展开：`%*` 的宽 → R9（`xor %r9d,%r9d`，第 6 个 GP）；`%.*` 的精度 → 第 7 个 GP，溢出到栈 `[rsp]`，
  即最后一个 `push %r13` 的槽（r13 为 1 或 6）；`%g` 的值 → XMM0 的 double（`al=1`）；
- 调用前共两次 push，但**先 push 的 `push %rdx` 只是对齐补位**（在真实栈实参之上，调用后 `pop %rcx`/`pop %rsi` 丢弃回收），不计入 D。

数清得：固定 GP=5、`vararg_int_args=2`（两个 `*`）、`vararg_float_args=1`（%g），
GP 溢出 1 个 → `stack_arg_bytes=8`；把补位也算进去写 16、或写 0 都会错
（前者把补位当实参留着读不降，后者会把真实精度实参当补位删掉、破坏语义）。
`FUN_975d` 同理（栈拼同样的 `"%*.*g"`，`push %rdx` 补位 + `push %r13` 栈实参，R9 清零）。完整可用文件：

```json
{
  "callsites": [
    {"caller": "FUN_9563", "callee": "__snprintf_chk", "block": "bb_968b", "occurrence": 0,
     "stack_arg_bytes": 8, "vararg_int_args": 2, "vararg_float_args": 1},
    {"caller": "FUN_975d", "callee": "__snprintf_chk", "block": "bb_9867", "occurrence": 0,
     "stack_arg_bytes": 8, "vararg_int_args": 2, "vararg_float_args": 1}
  ]
}
```

`__snprintf_chk` 的默认内置原型即 `fixed_args=5, vararg=true`，无需在 `external_prototypes` 重复声明。
该样例实测：从 `000-instcombine-after.bc` 以 `--start-stage stack-frame-rewrite` 重跑后
`reads=10 → 0`，LLVM 22 `llvm-as` + `opt -passes=verify` 通过。

## 4. 标准迭代式工作流（SOP）

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
LLVM_AS=/sn640/NotDec/llvm-22.1.0.obj/bin/llvm-as
OPT=/sn640/NotDec/llvm-22.1.0.obj/bin/opt
SNAP=/path/to/case/stages/000-instcombine-after.bc   # 按改动范围选起点，见 §1 表
BIN=/path/to/stripped-binary                          # 被 lift 的 stripped 二进制
```

- **Step 1 — 读预生成证据包 / `audit.txt`**：Bench agent 流程由 `run_agent_override.py`
  在启动 `dsh` 前自动预生成 `agent/evidence.md`，先读它（audit 摘要、trace witness、
  快照 `block`/`func_occurrence` 核对、快照 IR 窗口、调用点前反汇编窗口、格式串候选与
  `push_count`/`rsp_sub`/`al_xmm_count`/`candidate_D`，其中 `candidate_D` 仅为候选）。
  证据不足时再手工查 `objdump`/快照，或手动重新生成（只读分析，不写 hints）：

  ```bash
  python3 scripts/agent_evidence.py --audit <agent/baseline_audit.txt> \
      --baseline-ir <baseline-out.ll> --snapshot "$SNAP" --binary "$BIN" \
      --tool "$TOOL" [--external-prototypes prototypes/ffmpeg.json] \
      [--existing-hints <agent/semantic-hints.json>] \
      -o <agent/evidence.md>
  ```

  传入 `--external-prototypes` / `--existing-hints` 时，`agent_evidence.py` 会自动剔除已由库级原型包或既有 hints 覆盖的
  `external_prototype` 根因、标出已配置的 `functions[]`，并为 `abi_return_root` 生成 `## Root ABI return candidates (priority 2)` 证据段（含 IR 签名、直接调用次数、ret 指令与 stripped 二进制尾声反汇编窗口）。Bench 编排器 `run_agent_override.py` 支持
  `--auto-prototypes`（按 `prototypes/registry.json` 自动匹配库级原型）、`--proto-preflight`
  （先以纯库级原型跑预飞基线，若已归 0 则直接短路跳过 Agent，否则基于预飞残留审计生成证据包）以及 `--refine`
  （增量精化模式：保留并备份既有 `semantic-hints.json`，先在最新 `notdec-native-llvm` 上重跑既有 hints 刷新 `refine_base_*` 基线，再以 `--existing-hints` 生成残余证据包增量驱动 Agent）以及 `--strict-soundness`
  （将静态 soundness 告警纳入硬门禁：独立验证阶段若 `soundness_warnings_count > 0` 则强制 `verify_ok = False`，并向 `agent/status.json` 写入 `soundness_warnings_count` 与 `soundness_warnings`）。

  再看 `audit.txt` 首行 `reads`、`sinks:`、`units:` 以及 `vararg consumers:` 与
  **`semantic override hints:`**，锁定根因调用点（§2，含 `func_occurrence=`/`causal=`）。
  需要时用 `--register-read-trace 'FN:%VAL'` 沿 witness 链确认 terminal sink。
- **Step 2 — 定真实语义**：结合三处证据交叉核对——
  (a) `out.ll` 中该调用点的最终形态；
  (b) 起点快照 `000-instcombine-after.bc`（用 LLVM 22 `llvm-dis` 看 call 前的 store/push 布局，
  并核对将要写进 hints 的 `block`/`occurrence` 在这个快照里确实如此；audit 与快照块名不一致时
  以 `func_occurrence` 定位的快照块为准，证据包中会显式标出
  `SNAPSHOT_BLOCK_DIFF: audit=<...> snapshot=<...>`）；
  (c) **stripped 二进制**：`objdump -d "$BIN"` 找 `call <callee>@plt` 及其前置的寄存器赋值/push 顺序，
  `objdump -s -j .rodata "$BIN"` 或 `strings "$BIN"` 看格式串（栈上现拼的格式串则看写栈立即数）。
  数清每个格式转换的实参类别（GP 整型 / XMM 浮点 / 栈上第几个槽）与 `al`（XMM 变参个数），
  算出 D（见 §3 样例的数法）；动态格式串读不出来就停在这一步，不要猜。
- **红线纪律**：**严禁访问任何 `debug-info/` 目录或 `.debug-carrier` 文件**，也不要借调试符号反推；
  只能依据 stripped 二进制、反汇编与 IR 推断。**宁可保守少填，绝不猜测错误 `stack_arg_bytes`**——
  D 写小会把真实栈实参当对齐补位删掉、静默破坏语义；删错的补位/写错的计数比残留读更糟。
  **严禁为了压低 `reads` 伪造语义**：绝不允许给外部 C/库函数（如 `av_log`、`__isoc99_sscanf`、
  `av_reduce` 等）写非 ABI 返回寄存器（`RCX`/`RSI`/`R8`/`R10` 等）或给已知 `void` 外部符号写非 `void` 返回，
  绝不允许在 `semantic-hints.json` 中覆写已预加载的库级原型或声明 `notdec_native_*` 内部地址伪符号，绝不允许把 callee-saved 寄存器（`RBX`/`RBP`/`R12`..`R15`）
  或 `FS_OFFSET`/`GS_OFFSET` 伪造成普通 C 函数的形参/返回值或调用点槽位，也绝不允许把被手写子例程“保留（preserve）”的调用前寄存器（如未改写的 `RAX`/`RDX`/`RDI`/`R8`..`R11`）误写为调用点或函数签名 `returns`（写入 `returns` 表示改写并产出新值，会切断调用前后数据流；对于经 stripped 反汇编确证保留调用前寄存器的手写 SIMD/JIT 间接调用或未提升 `notdec_native_*` 汇编片段，应写入 `callsites[].preserves` 或声明级 `functions[].preserves`，并严禁对标准 C 库/预加载库函数或已定义内部 `FUN_*` 函数使用 `preserves`）。
  `verify_agent_hints.py` 内置 `check_hints_soundness` 静态护栏自动检出以上违规（规则：`external_prototype_override_preloaded`、`external_prototype_internal_pseudo_symbol`、`external_prototype_non_abi_return`、`external_prototype_suspect_return`、`function_callee_saved_param`、`function_tls_return`、`function_suspect_preserved_return`、`indirect_callsite_non_abi_return`、`direct_callsite_non_abi_return`、`callsite_callee_saved_slot`、`preserves_forbidden_register`、`preserves_conflicts_with_returns`、`preserves_standard_c_library`、`function_preserves_internal_defined_suspect`），配合 `--strict-soundness` 作为硬门禁。
- **Step 3 — 写 `semantic-hints.json`**：按 §3 schema 填写，hint 身份字段
  （`caller`/`block`/`callee`/`occurrence`）原样抄 audit，在 Bench 场景下放在该 case 的 `agent/` 目录；
  先用工具校验语法，如 `python3 -m json.tool semantic-hints.json`。
- **Step 4 — 重跑 + 验证**：

  优先用一键验证器（依次完成 hints JSON 校验、从起点快照重跑、LLVM 22 verify +
  `metrics.json` `verify.ok` 核对、新 IR audit、hinted caller 的 `store ` 计数对比），
  并捕获未匹配告警。对于大二进制（>2 MiB），迭代探索期优先用 `--fast-extract`（通过 LLVM 22
  `llvm-extract` 仅抽取 hints 涉及函数到 `agent/fast_check/`，1–3s 完成校验且不覆写全量产物），
  累计一批确定根因后再跑全量验证：

  ```bash
  # 毫秒级纯静态 Schema + Soundness 门禁快检（无需快照与 lifting）：
  python3 scripts/verify_agent_hints.py --soundness-only --strict-soundness \
      --hints <agent/semantic-hints.json> [--external-prototypes prototypes/ffmpeg.json]

  # 大二进制秒级局部快检（不覆写 agent/out.ll）：
  python3 scripts/verify_agent_hints.py --fast-extract --snapshot "$SNAP" \
      --hints <agent/semantic-hints.json> --agent-dir <agent/> --tool "$TOOL" \
      --config configs/default-pipeline.json --start-stage stack-frame-rewrite \
      [--external-prototypes prototypes/ffmpeg.json]

  # 全量端到端验证：
  python3 scripts/verify_agent_hints.py --snapshot "$SNAP" \
      --hints <agent/semantic-hints.json> --baseline-ir <baseline-out.ll> \
      --agent-dir <agent/> --tool "$TOOL" \
      --config configs/default-pipeline.json --start-stage stack-frame-rewrite \
      [--external-prototypes prototypes/ffmpeg.json] [--strict-soundness]
  # 紧凑输出：reads=<old>-><new> verify=<OK|FAIL> unmatched_hints=<N> soundness_warnings=<M> caller_store_deltas=<FN:old->new,...>
  # unmatched_hints>0、soundness_warnings>0 或 verify=FAIL 时会逐条打印告警/错误行；
  # verify 失败或开启 --strict-soundness 且 soundness_warnings>0 时退出码非 0
  ```

  批量闭环汇总（`bench2-large`，内置 `soundness` 告警列并自动按 `prototypes/registry.json` 匹配预加载原型）：`python3 scripts/summarize_bench2_agent.py --run-id latest-bench2large`。

  手工等价命令（验证器不可用时）：

  ```bash
  $TOOL "$SNAP" --start-stage stack-frame-rewrite --semantic-hints <hints.json> \
      -o <out.ll> --metrics-json <metrics.json>
  $LLVM_AS <out.ll> -o /tmp/out.bc && $OPT -passes=verify /tmp/out.bc -o /dev/null && echo VERIFY_OK
  $TOOL <out.ll> --register-read-audit > <audit.txt> 2>&1   # 看新 reads / sinks / units / hints
  ```

  （若本轮只改接口类 hints，起点换成 `001-stack-frame-rewrite-after.bc` + `--start-stage local-register-ssa`，
  其余命令不变。）
- **Step 5 — 判定去留**：`reads` 下降且 verify 通过、并抽查 IR 语义无误删（栈实参的 load/store 还在）→
  保留 hint，进入下一轮处理新的 hint 组；`reads` 归零 → 完成。**若 `reads` 反升、verify 失败、
  或发现真实实参被删 → 撤销本轮 hint**，不要为了读数好看硬凑。
  剩余读若不属语义覆盖可解（属 lifter bug、间接目标未知、格式串动态不可读等）→ 停止迭代，
  记录结论与证据（哪条 hint、reads 前后对比），留给代码修复或人工，不要用错误 hints 把读数"消灭"。

常见翻车：`stack_arg_bytes` 非 8 的倍数被拒；`functions[]` 只写 `name` 被拒（须含
`pin`/`attributes`/`abi`/`signature`/`preserves` 之一）；对已定义内部 `FUN_*` 写 `functions[].preserves` 或 `preserves` 与 `returns`/原型返回冲突被拒；根对象出现 schema 外的键被拒；hint 的
`block`/`occurrence` 与起点快照不符导致不匹配——重跑 stderr 会出现
`warning: unmatched callsite semantic hint`（一键验证器报告为 `unmatched_hints`），
回 Step 2 用快照的 `block`/`occurrence`/`func_occurrence` 复核身份。
