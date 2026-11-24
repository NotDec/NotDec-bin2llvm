# NotDec 术语表（Terms）

本文件是仓库内讨论、计划、日志、代码注释和提交信息中术语的统一来源。

## 使用规则

1. 只使用本表已列出的术语；同义词不混用。
2. 新概念先在本表登记、讨论一致后再使用；未登记的词首次出现必须用一句话精确定义，不得自造术语。
3. 英文/代码标识符可以保留；中文表述以本表为准。历史代码里的 `BareRead`、`Seed` 等标识符与本表冲突时，按本表的中文术语解释；改到相关代码时逐步改名，配置键为兼容保留。
4. 引用历史原文（如 plan 顶部的用户原始 prompt）保留原词，并在引用处标注现术语；新写的正文不再使用旧词。
5. 不使用“裸读”，统一说“寄存器读”。不使用“seed”，替换词见 §4（当前拟用“注入”）。

## 1. 寄存器与值

| 术语 | 英文/代码 | 定义 |
|---|---|---|
| 寄存器 | register | lifted 出来的 CPU 寄存器 global，例如 `@RAX`、`@XMM0`。 |
| 寄存器单元 | register unit | summary/位段 SSA 中按位段建模的寄存器单位；一个寄存器可拆成多个单元。 |
| 寄存器位段 | register bit range | 一个寄存器单元内连续的一段位。 |
| 寄存器读 | register read | 直接以寄存器 global 为地址的 `load`，或 `notdec.partial_read.*(@REG, offset)`；值不来自载体。旧称“裸读”。 |
| 寄存器写 | register write | 直接写寄存器 global 的 `store` 或 `notdec.partial_write.*`。 |
| 入口值 | entry value | 函数入口处寄存器位段的值。 |
| 出口值 | exit value | 函数返回处寄存器位段的值。 |
| 调用前状态 | pre-call state | 调用指令之前寄存器位段的值。 |
| 调用后状态 | post-call state | 调用指令之后寄存器位段的值。 |
| 调用效果 | call effect | summary 记录的调用对寄存器位段的影响（可能写、可能保留入口值等）。 |
| 位段 SSA | range SSA | 对寄存器位段建立的 SSA 形式。 |
| 未知值 | unknown value | `notdec.unknown.*` 加 `!notdec.unknown.source` 表示的未知值；不是寄存器读。 |
| ABI 未定义 | ABI-undefined | ABI 未规定值的位段；用带 `!notdec.abi_undefined` 的 `notdec.unknown` 表示。 |

## 2. 接口与载体

| 术语 | 英文/代码 | 定义 |
|---|---|---|
| 载体 | carrier | 在函数边界承载寄存器位段的值：入口形参、返回槽字段、调用点实参。载体是值的导线，不是源。 |
| 入口形参 | entry parameter | internal 函数签名中承载入口寄存器位段的参数。 |
| 返回槽 / 返回字段 | return slot / return field | internal 函数返回 struct 中承载出口寄存器位段的字段。 |
| 调用点实参 | call-site argument | 调用 internal 函数时传给入口形参的值。 |
| 接口 | interface | 函数的参数/返回类型以及调用点的约定；外部函数接口不可改，内部函数接口可重写。 |
| 通道 | channel | 接口中承载某个寄存器位段的一个位置（某入口形参或返回字段）。载体是值，通道是接口位置；能用“载体”说清楚时不用“通道”。 |
| 接口裁剪 | interface pruning | 在寄存器消除之后，按有用性类型级删除返回字段/形参并重建调用点的过程。 |
| 类型级删除 | type-level removal | 直接改函数类型/调用点来删除载体，不生成 0 或 unknown 替代值。 |
| 占位 | placeholder | 为尚未解析的接口值合成的临时值，例如 `summary_clobber`、`notdec.unknown`；占位不是寄存器读。 |
| 占位解析 | placeholder resolution | 按最终接口形状把占位替换成真实返回槽/实参值。 |
| 顶层字段 | top-level field | 返回 struct 的直接字段；一个顶层字段对应一个寄存器位段。 |
| 字段敏感 | field-sensitive | 分析/改写按顶层字段独立处理，不把整个 aggregate 当成一个不可分的值。 |
| 整块 aggregate | whole aggregate | 一个 aggregate 值被整体使用（store、phi、select、insertvalue、调用实参），而不是被单个 `extractvalue` 使用。 |
| 标量化 | scalarization | 把整块 aggregate 的 `extractvalue`/`phi`/`select` 折成逐顶层字段的标量值，避免整块使用掩盖字段独立性。 |
| 死值 | dead value | 不在有用集合里的值；“没有用户”不等于“死值”。 |
| 死链 | dead chain | 由死值组成的 def-use 链。 |
| 死 store 删除 | DSE | 删除不会影响可观察内存的 store。 |
| 内部函数 | internal function | 接口可改写的函数。 |
| 外部函数 | external function | 接口固定或未知、不能改写的函数。 |
| 间接调用 | indirect call | 通过函数指针/未知 callee 的调用。 |
| 未知外部调用 | unknown external call | 没有可恢复原型/形状的外部调用。 |
| 汇点 | sink | 观察值的位置：external 函数返回、逃逸 store/keep 帧 store、条件分支、external/indirect 调用实参、`resume`。 |
| 有用 | useful | 从汇点反向可达的接口值/字段/形参；接口裁剪的保留判据。 |
| 可观察 | observable | 值可能影响程序行为的语义性质；不要和“有用”（分析结果）混用。 |
| 有来源 | fed | 调用点实参/形参有真实来源：常量、内存 load、external 结果、ABI 输入、有来源的形参/返回字段；寄存器读不算有来源。 |
| 逃逸帧 / 可观察帧 | escaping frame / observable frame | 帧指针可能被调用/回调/`native_frame.keep` 观察的帧；其帧槽保存值按汇点处理。 |

## 3. 流程

| 术语 | 英文/代码 | 定义 |
|---|---|---|
| 寄存器消除 | register elimination | 建立寄存器位段 SSA、改写函数接口和调用点的 stage。 |
| 签名重写 | signature rewrite | 按接口形状重建函数类型、参数、返回 struct 和调用点。 |
| 需求 | demand | 某个边界上要求提供的寄存器位段集合。 |
| 退出需求 | exit demand / `ExitDemand` | caller 要求 callee 在出口提供的位段。 |
| 入口需求 | entry demand / `EntryDemand` | callee 在入口要求调用点提供的位段。 |
| 需求定点 | demand fixpoint | caller→callee 退出需求、callee→caller 入口/透传需求双向单调迭代到不动点。 |
| 注入 | inject | 在需求定点开始前，把额外位段 OR 进 `ExitDemand`/`EntryDemand`，使后续定点/形状包含这些载体；替换旧词“seed”。当前拟用，待确认。 |
| 全量注入 | all-MayNonEntry injection | 对每个 internal callee，把 `Effects.MayNonEntry` 的全部位段注入 `ExitDemand`。当前拟用，待确认。 |
| 帧槽 | frame slot | lifted 栈帧中的一个栈槽。 |
| `native_frame.keep` | — | 标记帧可能被回调/未知指针观察的调用；其保存值按汇点处理。 |

## 4. 待定 / 讨论

- **seed 的替换词**：
  - **注入（inject）**（推荐）：准确描述“把额外位段放进 demand 集合”的动作；可组成“注入需求”“全量注入”。代码 `SeedAllWrittenCarriers` 可改 `InjectAllWrittenCarriers`。
  - **预置（preset）**：也可理解，但容易和“初始值”混淆。
  - **补入**：描述性强但不够通用。
  - **播种 / 种子**：不推荐；seed 本身有随机种子、起点等多种含义，正是要避免的歧义。
  - 状态：拟用“注入”，等确认后固定；确认前不要把它当已统一术语。
- **通道 vs 载体**：优先用“载体”；“通道”只指接口位置，不指值。
- **有用 vs 可观察**：不要混用；有用是分析结果，可观察是语义性质。
- 单独的“裸”字（如“裸地址”“裸调用”）不在本表定义；需要时写精确描述，例如“直接地址”“直接调用”。
