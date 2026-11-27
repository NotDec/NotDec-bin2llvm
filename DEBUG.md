# NotDec-bin2llvm 本机跑法

这个文件只记录当前这台机器上跑 Bench2 真实项目的常用方式。

## 0. 迭代指标：用 Demand 源头追踪替代“寄存器读数量”

不要拿最终 IR 的**寄存器读数量**当优化目标：

- 单个虚假根源经调用图透传会放大出成百上千条寄存器读，总量对单点修复不敏感；
- 修对语义时（例如 `stack-pad-slot` 删掉虚假补位 `pop` 之后），原本被假定义遮住的缺口会暴露出来，寄存器读数量反而会临时上升。

日常迭代应以 `register-elimination` 在 Demand 定点结束后输出的 **Demand 源头追踪结果**（`Native register demand:`，带 `--register-ssa-summary` 打印）为准。它会做单寄存器后向归因，覆盖 `caller -> callee` 的 `ExitDemand`、`callee(ReadEntry) -> caller` 的反向传播以及调用环/自递归：

```text
Native register demand: R10 nodes=448 edges=1149 sources=3 sinks=93 pass_through=352
  warning: 352/448 functions forward a R10 demand without originating it; the demand is
  pass-through, not a real value need. Fix the source(s) first instead of chasing the chain.
  sources: FUN_340d90(local_read,reach=428) FUN_1156e0(local_read,reach=373) FUN_1d52d0(local_read,reach=71)
  pass_through_examples: ...
```

重点盯非 ABI 返回寄存器（`R10`/`R11`/`CF`/`ZF`/`R8`/`R9`/`RCX`/`RDX`/`RSI`/`RDI` 等）的三组数：

1. **`sources` 数量**：真正本地产生 Demand 的独立根源（按 `local_read` / `external_arg` / `abi_root` 归因），修掉 1 个根源就实打实减 1；
2. **`pass_through` 数量**：不产生本地 Demand、只转发 Demand 的透传函数数（与 `sources` 互斥），衡量虚假 Demand 的扩散规模；
3. **Top source 的 `reach`**：该源头在 Demand 流向图上的影响半径，按 `reach` 从大到小排定排查优先级；同时检查 `unexplained_sources` 必须为空（若出现说明追踪本身有漏）。

常用定位命令：

- **只跑 summary 看 Demand 源头**（在快照上给 `register-elimination` 配 `"rewrite": false`，跳过重写阶段，hexx64 从 ~230 s 降到 ~113 s）：
  ```json
  {"schema_version": 1,
   "pipeline": [{"stage": "register-elimination", "options": {"rewrite": false}}]}
  ```
- **追某个寄存器的逐边/逐块 Demand 细节**：
  ```bash
  NOTDEC_TRACE_DEMAND=R10 build/bin/notdec-native-llvm ... 2> trace.err
  ```
- **在最终 `.ll` 上按需抽查单条残留寄存器读的消费链**（只做定位辅助，不拿总数当目标）：
  ```bash
  build/bin/notdec-native-llvm /tmp/hexx.ll --register-read-audit
  build/bin/notdec-native-llvm /tmp/hexx.ll --register-read-audit --register-read-trace 'FUN_2a9cf0:%R9.return_read'
  ```

## 1. native discovery (只做“发现”，不产出 IR)

输入一个 ELF，输出一份 discovery JSON：函数边界、基本块、CFG、重定位表、.eh_frame 信息。它默认读 DDISASM 生成的 GTIRB facts，再用 ELF/LIEF 补全。

产出的 JSON 是后面 lift 的输入之一。它不产出 IR，也不跑任何 pass。

native discovery 默认读取 DDISASM 生成的 GTIRB facts，并补充 ELF、重定位和
`.eh_frame` 信息：

```bash
build/bin/notdec-native-discover \
  --summary-json /sn640/NotDec-Exp/Bench2/rootfs/usr/bin/memcached \
  >/tmp/memcached.discovery.json
```

要点：

- 输入用 `/sn640/NotDec-Exp/Bench2/rootfs/...` 里的本地副本
- 需要审计 CFG 时再用 `--blocks-json`、`--seeds-json` 或 `--xrefs-json`
- 当前 native 主链不消费 Ghidra heritage JSON

## 2. native lower and LLVM 22 verification

```bash
build/bin/notdec-native-llvm \
  /sn640/NotDec-Exp/Bench2/rootfs/usr/bin/memcached \
  --all-confirmed --register-ssa-summary \
  -o /tmp/memcached.native.ll

/sn640/NotDec/llvm-22.1.0.obj/bin/llvm-as \
  /tmp/memcached.native.ll -o /tmp/memcached.native.bc

/sn640/NotDec/llvm-22.1.0.obj/bin/opt \
  -passes=verify /tmp/memcached.native.bc -o /tmp/memcached.native.opt.bc
```

## 2.1 pipeline 配置（--config）

默认 pipeline 是内置的；要改 pass 顺序/参数、或对单个函数替换 IR 时用 JSON 配置：

```bash
# 导出当前默认配置（可直接当模板改）
build/bin/notdec-native-llvm --print-config > /tmp/pipeline.json

build/bin/notdec-native-llvm /path/to/bin --all-confirmed \
  --config /tmp/pipeline.json -o /tmp/out.ll

# 查 stage 列表和每个 stage 的默认参数
build/bin/notdec-native-llvm --list-stages
```

`ir-override` stage 用外部 `.ll`/`.bc` 整函数替换目标函数体：

```json
{"stage": "ir-override", "options": {
  "file": "overrides/foo.ll", "select": [{"name": "foo"}]}}
```

- 相对路径相对配置文件所在目录解析（不相对 CWD）。
- 被替换的函数挂 `!notdec.override`，带 `--config` 的产物挂 `!notdec.config`（注：新增的命名
  元数据会让后续 metadata 编号整体后移，diff 时先忽略 `!notdec.*` 编号）。
- `--dump-stages <dir>` 保存每个 stage 前后的 IR；`--manifest-out <path>` 输出配置与外部文件的
  sha256 清单。
- 旧的逐 pass 开关（`--no-instcombine-pass`、`--no-register-ssa-pass`、
  `--no-summary-register-residue-removal`、`--no-vararg-recovery`、`--abi-for-all-functions`）
  已删除，统一走 `--config`。
- 例外：`--external-prototypes <file>`。它不是 pass 开关，只是"覆盖
  `register-elimination.options.external_prototypes` 这一个键"的快捷方式：迭代外部函数
  原型时只改这一份 JSON，不用每次维护整份 pipeline 配置。语义等价于在 `--config` 里
  写同名的 stage option。

## 2.1.1 增量迭代：stage 快照

`external_prototypes` 只在 `register-elimination` 里被消费，它之前的
lift + stage0 instcombine 与原型内容无关。所以可以 lift 一次、把 stage0 之后的模块
存成 bitcode 快照，之后每次只改原型重跑 RE 及下游：

```bash
# 1) 一次性：lift + 全量跑，同时存每个 stage 前后的 .bc 快照
build/bin/notdec-native-llvm /path/to/bin --all-confirmed --gtirb /tmp/bin.gtirb \
  --dump-stages /tmp/bin-snap --dump-stage-bitcode -o /tmp/bin.ll

# 2) 每次迭代：从 stage0 快照起跑，只跑 register-elimination 及下游
build/bin/notdec-native-llvm /tmp/bin-snap/000-instcombine-after.bc \
  --start-stage register-elimination \
  --external-prototypes /tmp/prototypes.v2.json \
  --register-ssa-summary --metrics-json /tmp/v2.metrics.json -o /tmp/v2.ll
```

- `--dump-stage-bitcode` 让 `--dump-stages` 写 `.bc`（解析比 `.ll` 快一个数量级）。
- `--start-stage <name>` 截断配置 pipeline 里该 stage 之前的 stage。
- 快照里带 `notdec.preserved.functions` named metadata（final-cleanup 的 `@llvm.used`
  需要它），所以从 `.bc` 重跑与全量跑指标一致，只有未命名值的编号会漂移。
- 已知限制：走 IR 输入重跑时 `functions[].select` 里的**地址选择器**不可用（没有 lift
  现场的 `NativeFunctionIdentity` 表）；按名字选仍然可用。
- 驱动脚本（自动判断快照是否过期，按 elf/gtirb/tool 的 size+mtime 指纹）：

```bash
scripts/native-iterate-prototypes.py --elf /path/to/bin --gtirb /tmp/bin.gtirb \
  --workdir /tmp/bin-iter --prototypes v1.json v2.json
```

  实测 hexx64：全量 ~520 s → 快照迭代 ~220 s（lift+stage0 占 257 s）。

## 2.1.2 只改一个 pass：子 pipeline + 快照缓存

`--config` 只能选 **stage**，stage 内部的子 pass 选不了。所以“只改一个 pass”的前提是
那个 pass 自己是 stage（`--list-stages` 能查到）。如果它还被内联在某个 stage 里，先把它
拆成独立 stage —— `stack-pad-slot` 就是这么从 `register-elimination` 里拆出来的。

```bash
# 1) 一次性：拍快照（每个 stage 前后各一份 .bc）
build/bin/notdec-native-llvm /path/to/bin --all-confirmed --register-ssa-summary \
  --dump-stages /tmp/snap --dump-stage-bitcode -o /tmp/bin.ll

# 2) 每轮：从“目标 stage 的输入快照”起跑，pipeline 里只留目标 stage
cat > /tmp/one.json <<'EOF2'
{"schema_version": 1,
 "pipeline": [{"stage": "stack-pad-slot",
               "options": {"rewrite": true, "rewrite_reclaims": true}}]}
EOF2
build/bin/notdec-native-llvm /tmp/snap/000-instcombine-after.bc \
  --config /tmp/one.json --register-ssa-summary -o /tmp/one.ll
```

耗时（hexx64，61 MB 快照、6187 个函数）：

| 跑法 | 耗时 | 用在哪 |
|---|---:|---|
| 单 stage | **7 s** | 判据、命中率、形状 |
| 快照 + `register-elimination` | **230 s** | 看 summary / Demand |
| 快照 + 完整 pipeline | 245 s | 看最终 IR、`--register-read-audit` |
| binary + 完整 pipeline | ~500 s | bench、fortune、提交前 |

注意第二行的数字：**`register-elimination` 自己就占 ~223 s**（summary 两遍 + 逐函数重写），
是当前迭代的真正瓶颈；其余所有 stage 加起来只有 ~15 s。所以：

- 改的是 RE **之前/之后**的独立 stage（如 `stack-pad-slot`）→ 7 s 一轮；
- 改的是 RE **内部**的东西 → 至少要付 230 s，要么先把它拆成独立 stage，要么优化 RE 本身
  （`logs/20260924-02-native-ssa-stage-performance-plan.md` 分析过它的平方级开销）。

要点：

- 快照是**模块级**的（`!notdec.abi`、`!notdec.memory_map`、重定位元数据都在），所以单独
  跑某个 stage 与全量跑看到的是同一份输入 —— 这就是“缓存”的依据。
- 起点必须是**目标 stage 的 before 快照**：`ls /tmp/snap` 里
  `NNN-<stage>-before.bc`（或等价地取上一个 stage 的 `-after.bc`）。跳着起跑会静默失效，
  例如 `stack-pad-slot` 依赖 lifting 写下的 `!notdec.abi`，快照选错就全量 `skipped`。
- 改了 lifter 或更早的 stage 就必须重拍快照。
- 同一份快照可以直接做 A/B：两份 config（或两份二进制）各跑一次，lift 只付一次。
- 编译成本单独算：改一个 `.cpp` → `ninja notdec-native-llvm` 约 40 s（要重链 559 MB）。
  纯判据形状问题先写成单测（编对应的小测试二进制，秒级），别动大二进制。

## 2.2 指标对比（--metrics-json + 矩阵脚本）

每轮实验都该用同一套口径记录"还剩多少洞"，不要临时 grep 产物（口径会漂）：

```bash
# 单个配置：把指标写到 JSON（unknown 按 reason/function/callee、ABI 未定义位、
# poison、寄存器读、模块规模、verify 结果）
build/bin/notdec-native-llvm /path/to/bin --all-confirmed --register-ssa-summary \
  --config /tmp/pipeline.json -o /tmp/out.ll --metrics-json /tmp/out.metrics.json

# 多个配置一条命令跑完并打印对比表（MATRIX 每行 <label>\t<config|->
cat > /tmp/matrix.tsv <<'EOF2'
default	-
abi	/tmp/pipeline-abi.json
EOF2
scripts/native-metrics-matrix.sh build/bin/notdec-native-llvm /path/to/bin \
  /tmp/matrix.tsv /tmp/metrics -- --gtirb /path/to/bin.gtirb
```

指标口径（三种洞要分开看，别混成一个数）：

- `unknown.calls` —— 建模缺口/信息缺失，是要收敛的目标；
- `abi_undefined.calls` —— ABI 未定义位（`!notdec.abi_undefined`），二进制里本来
  就没有约定值，不算缺口，不要用声明更宽的返回槽去"消掉"它；
- `poison_operand_instructions` —— 只应出现在 ABI 保证的死值上（如 x87 空槽）。

## 3. 当前已经跑过的样本

- `memcached limit20`
- `lighttpd limit20`
- `openssh limit20`

这些结果会继续写进仓库根目录的 `logs/`。这里只放命令骨架，不重复贴每次结果。

## 4. native debug oracle

Bench2 native discovery 的 debug-info oracle 作为手动 coverage gate 使用，不接入默认 CTest。

具体命令和当前期望结果见：

- [`logs/20260521-01-proj-RizinCliAndGhidraAutoAnalysis/08-more-bench2/20260524-01-bench2-selected-targets-rerun-script.md`](logs/20260521-01-proj-RizinCliAndGhidraAutoAnalysis/08-more-bench2/20260524-01-bench2-selected-targets-rerun-script.md)

常用入口：

```bash
cd /sn640/NotDec/external/NotDec-bin2llvm
/usr/bin/time -f 'TIME debug-oracle-selected6 %e' \
  scripts/bench2-native-discovery-debug-check.py \
  --target libuv:shared-library \
  --target vsftpd:executable \
  --target memcached:executable \
  --target python:shared-library \
  --target vim:executable \
  --target wolfssl:shared-library
```

## 5. 调试工具

除主链路 `notdec-native-discover` / `notdec-native-llvm` 外，构建还会产出几个只用于
手工排查的工具，不接入 CTest：

- `notdec-native-pcode`：只跑 discovery + SLEIGH，打印某个函数/范围的 p-code，
  用来确认"lift 之前"的形态。
- `notdec-sleigh-pcode`：给定原始字节直接反汇编并打印 p-code，不依赖 ELF。
- `notdec-sleigh-llvm`：给定原始字节直接 lower 成 LLVM IR，用来隔离 lowering 问题。
- `notdec-lief-elf`：打印 LIEF 解析出的 section/segment/relocation/symbol，核对 ELF facts。

用法都是 `--help` 或直接给输入路径；这些工具的定位是"隔离一层看输入"，不要在主链路里调用。
