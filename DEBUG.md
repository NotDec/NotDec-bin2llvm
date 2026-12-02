# NotDec-bin2llvm 本机跑法

这个文件只记录当前这台机器上跑 Bench2 真实项目的常用方式。

## 0. 迭代指标：先追终结根因，不要盲盯“寄存器读总数”

不要拿最终 IR 的**寄存器读总数**当唯一优化目标，也不要随便挑一条残留寄存器读就开始分析：

- 单个虚假根源经调用图透传会放大出成百上千条衍生寄存器读，总量对单点修复不敏感，盲追单个读大概率抓不到根因；
- 修对语义时（例如删掉虚假补位或修复逃逸帧误折叠后），原本被假定义遮住的缺口会暴露出来，寄存器读数量反而可能临时上升。

**默认三阶段路径的首选只读定位命令**（`lib/passes/register/RegisterReadProvenance.cpp`，直接吃最终 `.ll`/`.bc` 产物）：

1. **按跨函数终结 sink 全局归类**（先看 `sinks`、`units` 与 `vararg consumers` 抓大头）：
   ```bash
   build/bin/notdec-native-llvm /tmp/hexx.ll --register-read-audit
   ```
2. **追单条残留读的跨函数 witness 路径**（沿实参 / 返回值 / PHI 链直达真正 terminal sink，需与 `--register-read-audit` 同传）：
   ```bash
   build/bin/notdec-native-llvm /tmp/hexx.ll --register-read-audit --register-read-trace 'FUN_2a9cf0:%R9.entry.gap_read'
   ```
3. **查 Phase 2 单函数被观察位 / 活跃性掩码**（定位某位为何被拉进形参或返回槽）：
   ```bash
   NOTDEC_DEMAND_DUMP=FUN_168250 build/bin/notdec-native-llvm /tmp/snap/002-local-register-ssa-after.bc \
     --start-stage register-interface-rewrite --register-ssa-summary -o /tmp/out.ll
   ```

**旧 `register-elimination` stage 专用诊断**（仅在 `--config` 显式跑 `register-elimination` stage 时输出）：

- 带 `--register-ssa-summary` 会打印活跃性源头追踪（`Native register liveness: <REG> nodes=... sources=... pass_through=...`），按 `sources` / `pass_through` / Top source `reach` 排查透传源头；
- `NOTDEC_TRACE_LIVENESS=R10` 可追踪旧 `NativeRegisterSummary` 中单寄存器的逐边/逐块活跃性细节。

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
- 例外：`--external-prototypes <file>` 目前仅覆盖 `register-elimination.options.external_prototypes`。在默认三阶段路径中，需通过 `--config` 在 `local-register-ssa.options.external_prototypes` 与 `register-interface-rewrite.options.external_prototypes` 中指定外部原型路径（注意：当前这两个新 stage 按进程 CWD 解析相对路径，推荐填绝对路径或从对应目录运行）。

## 2.1.1 增量迭代：stage 快照

lift + stage0 `instcombine` + `stack-frame-rewrite` 与寄存器消除三阶段本身无关。因此可以 lift 一次、保存每个 stage 前后的 `.bc` 快照，之后按改动的 stage 选择最近的快照起跑：

```bash
# 1) 一次性：lift + 全量跑，同时存每个 stage 前后的 .bc 快照
build/bin/notdec-native-llvm /path/to/bin --all-confirmed --gtirb /tmp/bin.gtirb \
  --dump-stages /tmp/bin-snap --dump-stage-bitcode -o /tmp/bin.ll

# 2a) 改了 Phase 1（local-register-ssa）或外部原型：从 stack-frame-rewrite-after 起跑
build/bin/notdec-native-llvm /tmp/bin-snap/001-stack-frame-rewrite-after.bc \
  --start-stage local-register-ssa \
  --register-ssa-summary --metrics-json /tmp/v2.metrics.json -o /tmp/v2.ll

# 2b) 仅改 Phase 2/3（DemandAnalysis / SignatureSlots / InterfaceRewrite）：
#     直接从 local-register-ssa-after 起跑，跳过 Phase 1（hexx64 耗时压至 ~30s）
build/bin/notdec-native-llvm /tmp/bin-snap/002-local-register-ssa-after.bc \
  --start-stage register-interface-rewrite -o /tmp/v2.ll
```

- **防踩坑**：默认三阶段从 Phase 1 起跑必须用 `001-stack-frame-rewrite-after.bc` 配 `--start-stage local-register-ssa`，**绝不能**用 `000-instcombine-after.bc` 配 `--start-stage local-register-ssa`（那会跳过 `stack-frame-rewrite`）。
- `--dump-stage-bitcode` 让 `--dump-stages` 写 `.bc`（解析比 `.ll` 快一个数量级）。
- `--start-stage <name>` 截断配置 pipeline 里该 stage 之前的 stage。
- 快照里带 `notdec.preserved.functions` named metadata（final-cleanup 的 `@llvm.used`
  需要它），所以从 `.bc` 重跑与全量跑指标一致，只有未命名值的编号会漂移。
- 已知限制：走 IR 输入重跑时 `functions[].select` 里的**地址选择器**不可用（没有 lift
  现场的 `NativeFunctionIdentity` 表）；按名字选仍然可用。
- 若只需快速验证 1–3 个具体函数，可用 LLVM 22 `llvm-extract` 从快照抽取微型 `.bc`（秒级完成）：
  ```bash
  /sn640/NotDec/llvm-22.1.0.obj/bin/llvm-extract -func=FUN_4acf0 -func=FUN_4adb0 \
    /tmp/bin-snap/001-stack-frame-rewrite-after.bc -o /tmp/mini.bc
  ```
- 驱动脚本（自动判断快照是否过期，按 elf/gtirb/tool 的 size+mtime 指纹）：

```bash
scripts/native-iterate-prototypes.py --elf /path/to/bin --gtirb /tmp/bin.gtirb \
  --workdir /tmp/bin-iter --prototypes v1.json v2.json
```

  实测 hexx64：全量 ~400 s → 三阶段快照（`local-register-ssa` 起）**~113 s** → Phase 2/3 快照（`register-interface-rewrite` 起）**~30 s**。

## 2.1.2 只改一个 pass：子 pipeline + 快照缓存

`--config` 只能选 **stage**，stage 内部的子 pass 选不了。所以“只改一个 pass”的前提是
那个 pass 自己是 stage（`--list-stages` 能查到）。默认三阶段已把原先的单体
`register-elimination` 拆为独立 stage：`stack-frame-rewrite`、`local-register-ssa`、
`register-demand-analysis`（只读快照/诊断用）、`register-interface-rewrite`。

```bash
# 1) 一次性：拍快照（每个 stage 前后各一份 .bc）
build/bin/notdec-native-llvm /path/to/bin --all-confirmed --register-ssa-summary \
  --dump-stages /tmp/snap --dump-stage-bitcode -o /tmp/bin.ll

# 2) 每轮：从“目标 stage 的输入快照”起跑，pipeline 里只留目标 stage
cat > /tmp/one.json <<'EOF2'
{"schema_version": 1,
 "pipeline": [{"stage": "stack-frame-rewrite",
               "options": {"rewrite_pads": true}}]}
EOF2
build/bin/notdec-native-llvm /tmp/snap/001-stack-frame-rewrite-before.bc \
  --config /tmp/one.json --register-ssa-summary -o /tmp/one.ll
```

耗时（hexx64，6187 个函数，默认三阶段实测）：

| 跑法 | 耗时 | 用在哪 |
|---|---:|---|
| 小单测二进制（`native_register_*_test`） | **< 1 s** | 判据、边界逻辑、回归测试 |
| `fortune` 双架构真实二进制（`tests/fixtures/native/downloads/fortune-{x86_64,i386}/usr/games/fortune`） | **~0.6 s** | 轻量真实端到端回归 |
| `llvm-extract` 微型快照（1–3 个目标函数） | **< 1 s** | 定点复现大二进制单个函数 |
| 单前置 stage（如 `stack-frame-rewrite`） | **~9 s** | 栈帧/pad 判据迭代 |
| Phase 2/3 快照（`002-local-register-ssa-after.bc` + `--start-stage register-interface-rewrite`） | **~30 s** | 只改被观察位分析 / 槽映射 / 接口重建 |
| 完整三阶段快照（`001-stack-frame-rewrite-after.bc` + `--start-stage local-register-ssa`） | **~113 s** | 里程碑验证、`--register-read-audit`、LLVM 22 verify |
| binary + 完整 pipeline（含 lift） | ~400 s | 改 lifter 后重拍快照 / Bench2 全量 |

要点：

- 快照是**模块级**的（`!notdec.abi`、`!notdec.memory_map`、重定位元数据都在），所以单独
  跑某个 stage 与全量跑看到的是同一份输入 —— 这就是“缓存”的依据。
- 起点必须是**目标 stage 的 before 快照**：`ls /tmp/snap` 里
  `NNN-<stage>-before.bc`（或等价地取上一个 stage 的 `-after.bc`）。跳着起跑会静默失效，
  例如 `stack-frame-rewrite` 依赖 lifting 写下的 `!notdec.abi`，快照选错就全量 `skipped`。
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
