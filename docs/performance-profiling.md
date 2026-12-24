# 性能与内存 Profiling（CPU / heap）

这份文档记录 `notdec-native-llvm` 在本机上的标准性能定位方法：

- **时间（CPU）**：`perf` 采样 + 墙钟旁证；
- **内存（heap）**：**只用 jemalloc prof**，`jeprof` 分析；peak RSS 只作辅助；
- **套用方式**：直接复用 Bench Runner 已缓存的 `.gtirb` / stage `.bc` 快照，
  配合冻结工具快照 `/tmp/notdec-native-llvm-<sha>` 跑单 case lift，不重跑
  `ddisasm`，不覆盖既有 `runs/<run_id>`；
- **约束**：profile 产物一律写到 `/tmp` 或独立新目录；先读 §5 的注意事项。

## 0. 一句话流程

1. 先构建并冻结工具快照：
   `cp build/bin/notdec-native-llvm /tmp/notdec-native-llvm-<sha> && chmod 555 ...`；
2. 确认 Bench Runner 的 `.gtirb` / `stages/*.bc` 已在
   `/sn640/NotDec-bin2llvm-Bench/snapshots/` 缓存；
3. **时间 profile**：在不加 jemalloc 的默认 allocator 下跑 `perf record`；若容器内
   `perf_event_open` 被 seccomp 拒绝，**必须坚持在宿主机执行 `perf`**（将
   `/tmp/notdec-native-llvm-<sha>` 同步到宿主机同名路径即可直接跑），**不要改用其他
   CPU 采样器**；容器内的 `/usr/bin/time -v`、`--metrics-json`、`NOTDEC_TIMING=1` 与
   `--start-stage` 只作为阶段墙钟与指标旁证，不替代 `perf`；
4. **内存 profile**：`LD_PRELOAD=libjemalloc.so.2` + `MALLOC_CONF` 跑一次 lift，扫描所有
   `.i*.heap` 找 `inuse` 峰值，再用 `jeprof` 看峰值分配点与 churn；
5. 时间优化前后对比必须保持**同一 allocator**，并遵守 §5 的验收红线。

## 1. 环境与工具清单

| 用途 | 工具 / 路径 | 来源 / 版本 | 说明 |
|---|---|---|---|
| CPU 时间采样 | `/usr/bin/perf`（实际二进制 `/usr/lib/linux-tools/6.8.0-31-generic/perf`） | `linux-tools-common` + `linux-tools-6.8.0-31-generic`；`perf version 6.8.1` | `record` / `report` / `annotate` |
| 墙钟与 RSS 旁证 | `/usr/bin/time -v` | `time` 包 | 提供 User/System/Elapsed time 与 `Maximum resident set size`；缺失时 `run_bench2_large_bench.py` 自动回退到 `/proc/<pid>/status` 的 `VmHWM` 轮询（`run_coreutils_bench.py` 无 `/usr/bin/time` 时不轮询 `VmHWM`） |
| Runner 阶段产物 | `status.json`、`lift.time.txt`、`metrics.json` | `/sn640/NotDec-bin2llvm-Bench/scripts/run_{bench2_large,coreutils}_bench.py` | `status.json` 记录 `wall_sec` / `max_rss_kb`；`lift.time.txt` 是 `/usr/bin/time -v` 原样输出；`metrics.json` 是最终 IR 指标与 `verify.ok` |
| 内置阶段计时 | `NOTDEC_TIMING=1` 环境变量 | `tools/notdec-native-llvm.cpp`、`lib/passes/register/NativeLocalRegisterSSA.cpp` | stderr 打印 `[timing] pipeline total`、`[timing] write-module` 以及 `local-register-ssa` 内部各阶段耗时 |
| Heap profile | `libjemalloc.so.2`（`/lib/x86_64-linux-gnu/libjemalloc.so.2`） | `libjemalloc2` + `libjemalloc-dev`；jemalloc `5.3.0-2build1` | 只通过 `LD_PRELOAD` 注入 |
| Heap 分析 | `/usr/bin/jeprof` | `libjemalloc-dev`；`jeprof 5.3.0` | 读取 `.heap` 快照生成报告 |
| Peak RSS（辅助） | `/usr/bin/time -v`、`/proc/<pid>/status` 的 `VmHWM` | — | 只用于粗粒度判断“是否接近上限”，**不能替代 heap 归因** |

明确约束：

- 内存归因**只用 jemalloc prof**，**不引入 Valgrind massif / heaptrack**。
- peak RSS（`Maximum resident set size` / `VmHWM`）只是辅助信号；它看不到分配点，
  且受 allocator、页缓存和峰值回落影响。
- 时间对比与内存 profile 分开跑：`perf` 用默认 glibc malloc，jemalloc profile 才加
  `LD_PRELOAD`（原因见 §5.1）。

先构建并冻结工具（后续所有命令都指向不可变快照）：

```bash
# 先完成构建（不要在跑批/profile 过程中重链）
cd /sn640/NotDec/external/NotDec-bin2llvm
ninja -C build notdec-native-llvm

# 冻结为只读快照，<sha> 用当前提交短哈希
SHA=$(git rev-parse --short HEAD)
cp build/bin/notdec-native-llvm "/tmp/notdec-native-llvm-$SHA"
chmod 555 "/tmp/notdec-native-llvm-$SHA"
ls -l "/tmp/notdec-native-llvm-$SHA"
```

本机已存在的冻结快照可用 `ls -l /tmp/notdec-native-llvm-*` 查看；下面命令中的
`TOOL=/tmp/notdec-native-llvm-<sha>` 请替换成与实际构建提交一致的那个文件。

## 2. 时间（CPU）Profiling

### 2.1 标准 `perf` 命令

在默认 allocator（**不加** `LD_PRELOAD=libjemalloc.so.2`）下录制：

**先区分大件与小件/短窗**：本机实测，在 589 MB 的 `notdec-native-llvm` 上对
`vim` 使用 `-g --call-graph dwarf,16384` 会生成约 **1.36 GB** 的 `perf.data`，
且 DWARF 符号化耗时 **>7 min 超时**。因此：

- **大件（`vim`、`python`、`ffmpeg-libavcodec`、`ffmpeg-libavfilter`）默认 self-only**：
  录制**不加** `-g --call-graph dwarf,16384`，报告用 `-g none --no-children`，
  秒级即可产出清晰的 self 热点；
- **小件（如 `fortune`）或针对单个 stage 的短时间窗**，才按需加
  `-g --call-graph dwarf,16384` 与 `--children` 查看调用树。

大件 self-only 录制（默认）：

```bash
TOOL=/tmp/notdec-native-llvm-<sha>
BENCH=/sn640/NotDec-bin2llvm-Bench
OUT=/tmp/perf-notdec-$(date +%Y%m%d-%H%M%S)
mkdir -p "$OUT"

perf record -F 99 -o "$OUT/perf.data" -- \
  "$TOOL" "$BENCH/binaries/bench2-large/vim" \
    --all-confirmed \
    --gtirb "$BENCH/snapshots/bench2-large/vim/vim.gtirb" \
    --register-ssa-summary \
    --metrics-json "$OUT/metrics.json" \
    -o "$OUT/out.ll" \
    --config "$BENCH/configs/default-pipeline.json"
```

- `-F 99`：99 Hz 采样，开销可控；
- 大件默认**不加**调用图采集：`-g --call-graph dwarf,16384` 在大件上会产生 GB 级
  `perf.data` 与数分钟以上的 DWARF 展开，只在小件（如 `fortune`）或单个 stage 的
  短时间窗按需追加（每线程 16 KiB 栈）；若目标构建带 frame pointer，可用更轻的
  `-g`（默认 frame-pointer 展开）；
- `-o <out>/perf.data`：显式落盘，避免污染 CWD；
- `--` 后是被采样命令，注意 `--` 与后续参数的位置不能丢。

分析命令（大件 self-only 默认报告）：

```bash
# 大件 self-only 默认报告：秒级产出清晰 self 热点
perf report --stdio --no-children -g none --percent-limit 0.5 -i "$OUT/perf.data"
```

仅当录制时加了 `-g --call-graph dwarf,16384`（小件或短窗）才使用调用树视图：

```bash
# 自身耗时视图（不把子调用耗时累加到调用者）
perf report --stdio --no-children -i "$OUT/perf.data"

# 调用树累计耗时视图（看哪条调用链吃掉总时间）
perf report --stdio --children -i "$OUT/perf.data"

# 单个热点符号的源码/反汇编级指令归因
perf annotate -s <symbol> -i "$OUT/perf.data"
```

### 2.2 容器权限实测注意事项

在默认 Docker seccomp 容器（例如 `agy2`）中，`perf_event_open` 可能被拒绝，实测报错为：

```text
perf_event_open(..., PERF_FLAG_FD_CLOEXEC) failed with unexpected error 1 (Operation not permitted)
perf_event_open(..., 0) failed unexpectedly with error 1 (Operation not permitted)
Error:
No permission to enable cycles:P event.
```

此时 `perf record` 返回非零（实测 255）。明确约定：**时间（CPU）profiling 必须坚持在
宿主机执行 `perf`**，不要改用其他 CPU 采样器。宿主机 `/usr/bin/perf`（6.8.1）可用且
`perf_event_paranoid=1`，将 `/tmp/notdec-native-llvm-<sha>` 同步到宿主机同名路径即可
直接跑 `perf record` / `perf report` / `perf annotate`。

容器内的以下手段只作为阶段墙钟与指标旁证，**不替代 `perf`**：
   - `/usr/bin/time -v -o "$OUT/lift.time.txt" <tool> ...`：看 `User time`（CPU 用户态）、
     `System time`（内核态）、`Elapsed (wall clock) time`（墙钟）和
     `Maximum resident set size`；
   - runner 的 `runs/<run_id>/cases/.../status.json`（`wall_sec`、`max_rss_kb`）和
     `lift.time.txt`；
   - `--metrics-json <path>` 记录的最终 IR 指标（`module`、`unknown`、`register_reads`、
     `verify.ok` 等）用于确认改动没有改变语义口径；它本身不是计时器，不能替代时间采样；
   - `--dump-stages <dir> --dump-stage-bitcode` 保存每个 stage 前后的 `.bc`，再用
     `--start-stage <stage>` 从对应快照起跑逐段计时（见 §4.4），把瓶颈缩小到具体阶段；
   - 加 `NOTDEC_TIMING=1` 还能拿到 `pipeline total`、`write-module` 和
     `local-register-ssa` 内部阶段的 stderr 计时。

## 3. 内存（Heap）Profiling（jemalloc prof）

### 3.1 标准环境变量与关键参数

```bash
TOOL=/tmp/notdec-native-llvm-<sha>
OUT=/tmp/heap-notdec-$(date +%Y%m%d-%H%M%S)
mkdir -p "$OUT"

LD_PRELOAD=/lib/x86_64-linux-gnu/libjemalloc.so.2 \
MALLOC_CONF="prof:true,prof_active:true,prof_accum:true,lg_prof_sample:19,lg_prof_interval:30,prof_final:true,prof_prefix:$OUT/jeprof.out" \
  "$TOOL" ... <同 §2/§4 的 lift 参数>
```

关键参数：

- `prof:true,prof_active:true`：编译进采样支持并在启动时激活采样；
- `prof_accum:true`：**必须显式开启**。jemalloc 5.3 默认不记录累计分配字节，不加这项
  时 `prof_accum` 为 false，`jeprof --alloc_space` 会是空/零，无法看分配 churn；
- `lg_prof_sample:19`：平均每 `2^19 = 524288` 字节（约 512 KiB）采样一次；开销低，适合
  大件。小件（如 `fortune`）可降到 `16`（约 64 KiB）提高采样密度；
- `lg_prof_interval:30`：累计分配每约 `2^30 = 1 GiB` 周期性落盘一次
  `.i<N>.heap`（命名形如 `jeprof.out.<pid>.<seq>.i<N>.heap`）；
- `prof_final:true`：进程正常退出时落盘 final 快照 `.f.heap`；
- `prof_prefix:<dir>/jeprof.out`：输出前缀，目录必须预先存在且可写。

**抓峰值必须靠 `lg_prof_interval` 周期 dump**：像 `ffmpeg-libavfilter` /
`ffmpeg-libavcodec` 的 ~24.3 GiB 峰值在正常退出前已大幅回落，`prof_final` 产出的
`.f.heap` 可能只有几 MB。因此：

1. 不要只看 `.f.heap` 判断峰值；
2. 扫描所有 `jeprof.out.*.i*.heap`，按每个 `.heap` 第 2 行
   `t*: <objs>: <bytes>` 的 `<bytes>` 取最大，那个文件才是峰值附近快照；
3. 小件如果累计分配不足 1 GiB 不会产生 `.i*.heap`，可降低 `lg_prof_interval`
   （如 `27`）或直接看 `.f.heap`。

### 3.2 `jeprof` 分析命令

```bash
# 峰值常驻分配点（cumulative：按调用树累加）
jeprof --text --cum --inuse_space "$TOOL" "$OUT/<peak>.iN.heap"

# 峰值常驻分配点（flat：只看函数自身直接分配）
jeprof --text --inuse_space "$TOOL" "$OUT/<peak>.iN.heap"

# 累计分配 / churn 热点（必须用带 prof_accum:true 跑出的 final 快照）
jeprof --text --cum --alloc_space "$TOOL" "$OUT/jeprof.out.<pid>.<seq>.f.heap"
```

从一批 `.i*.heap` 中一行定位 `inuse` 峰值文件（读取第 2 行第 3 列字节数并降序）：

```bash
awk 'FNR==2 {print $3, FILENAME}' "$OUT"/jeprof.out.*.i*.heap | sort -nr | head -n 5
```

输出第一列是字节数，第二列是文件路径；第一行即 `inuse` 峰值快照。若目录下没有
`.i*.heap`，把通配符换成 `"$OUT"/jeprof.out.*.f.heap`。

注意：`jeprof` 需要与 `.heap` 对应的、未被覆盖/重链的二进制来解析符号；始终传冻结
快照 `"$TOOL"`，不要传已经被下一次编译覆盖的 `build/bin/notdec-native-llvm`。

## 4. 套用到 Bench Runner 单 Case Lift 命令

### 4.1 Runner 实际拼出的命令

两个 runner 的 `build_lift_command()` 逻辑一致（`run_bench2_large_bench.py` /
`run_coreutils_bench.py`）：

- 全量模式（复用缓存 `.gtirb`，不再跑 `ddisasm`）：

  ```text
  <tool> <binary> --all-confirmed --gtirb <case>.gtirb \
    --register-ssa-summary --metrics-json <metrics.json> -o <out.ll> \
    --config <config>
  ```

- 增量模式（`--start-stage`，输入是已有 stage `.bc`，不传 `--gtirb`）：

  ```text
  <tool> <stages/NNN-stage-before.bc> --start-stage <stage> \
    --register-ssa-summary --metrics-json <metrics.json> -o <out.ll> \
    --config <config>
  ```

- 只有 `--snapshot-stages` 且非增量模式时才追加
  `--dump-stages <stages_dir> --dump-stage-bitcode`；增量模式会忽略 `--snapshot-stages`；
- `.gtirb` 已存在时 runner 直接复用，不会重新调用 `ddisasm`；只有缺失时才生成；
- runner 的 run 目录是 `runs/<run_id>/cases/...`，profile 时**不要用
  `--overwrite` 覆盖既有 run**，请用独立 `/tmp` 输出或新 `--run-id`。

### 4.2 bench2-large 单 case 完整可执行模板

以下模板同时带齐 `/usr/bin/time -v`、jemalloc `LD_PRELOAD`、`--metrics-json`、
`--config`、`--gtirb`、`--all-confirmed`；直接复用缓存的 `.gtirb`，不跑 `ddisasm`，
不触碰 `runs/`：

```bash
TOOL=/tmp/notdec-native-llvm-<sha>          # 冻结工具快照
BENCH=/sn640/NotDec-bin2llvm-Bench
CASE=ffmpeg-libavfilter                     # 可换成 ffmpeg-libavcodec / vim / python 等
OUT=/tmp/profile-heap-$CASE-$(date +%Y%m%d-%H%M%S)
mkdir -p "$OUT"

SNAP_DIR="$BENCH/snapshots/bench2-large/$CASE"
BIN="$BENCH/binaries/bench2-large/$CASE"
GTIRB="$SNAP_DIR/$CASE.gtirb"
CONFIG="$BENCH/configs/default-pipeline.json"

# 检查缓存和冻结工具存在（缺失 .gtirb 时不要在这里直接跑 ddisasm）
ls -l "$TOOL" "$BIN" "$GTIRB" "$CONFIG"

/usr/bin/time -v -o "$OUT/lift.time.txt" \
env LD_PRELOAD=/lib/x86_64-linux-gnu/libjemalloc.so.2 \
    MALLOC_CONF="prof:true,prof_active:true,prof_accum:true,lg_prof_sample:19,lg_prof_interval:30,prof_final:true,prof_prefix:$OUT/jeprof.out" \
  "$TOOL" "$BIN" \
    --all-confirmed \
    --gtirb "$GTIRB" \
    --register-ssa-summary \
    --metrics-json "$OUT/metrics.json" \
    -o "$OUT/out.ll" \
    --config "$CONFIG"
```

说明：

- `ffmpeg-libavfilter` / `ffmpeg-libavcodec` / `vim` / `python` 当前均已缓存
  `snapshots/bench2-large/<name>/<name>.gtirb`；其中前两个是 24 GiB 级重件，执行前
  务必读 §5.3（**一次只跑一个**）；
- 要做**时间** profile 时，把上面的 `env LD_PRELOAD=... MALLOC_CONF=...` 整段替换成
  `perf record -F 99 -o "$OUT/perf.data" -- "$TOOL" ...` 并去掉 jemalloc（§2.1）；
  大件默认 self-only，只有小件或短时间窗才加 `-g --call-graph dwarf,16384`，
  或改用 `/usr/bin/time -v` 比对；
- 若 runner 使用了语义覆盖 hints，需要保持一致时再追加
  `--semantic-hints "$BENCH/configs/semantic-hints/<...>.json"`（没有用到则不加）。

### 4.3 coreutils 单 case 完整可执行模板

coreutils 的路径多一层 `<compiler>/<opt>/`：

```bash
TOOL=/tmp/notdec-native-llvm-<sha>
BENCH=/sn640/NotDec-bin2llvm-Bench
CC=gcc13
OPT=O2
NAME=echo                                   # 例如 echo / ls / ...
OUT=/tmp/profile-heap-coreutils-$CC-$OPT-$NAME-$(date +%Y%m%d-%H%M%S)
mkdir -p "$OUT"

CONFIG="$BENCH/configs/default-pipeline.json"
BIN="$BENCH/binaries/coreutils/$CC/$OPT/$NAME"
GTIRB="$BENCH/snapshots/coreutils/$CC/$OPT/$NAME/$NAME.gtirb"

/usr/bin/time -v -o "$OUT/lift.time.txt" \
env LD_PRELOAD=/lib/x86_64-linux-gnu/libjemalloc.so.2 \
    MALLOC_CONF="prof:true,prof_active:true,prof_accum:true,lg_prof_sample:19,lg_prof_interval:30,prof_final:true,prof_prefix:$OUT/jeprof.out" \
  "$TOOL" "$BIN" \
    --all-confirmed \
    --gtirb "$GTIRB" \
    --register-ssa-summary \
    --metrics-json "$OUT/metrics.json" \
    -o "$OUT/out.ll" \
    --config "$CONFIG"
```

coreutils 小工具（如 `echo`）建议把采样密度调高（`lg_prof_sample:16`），必要时
降低 `lg_prof_interval` 才会出现 `.i*.heap`：

```bash
NAME=echo
# MALLOC_CONF 使用 lg_prof_sample:16,lg_prof_interval:27
```

### 4.4 单 stage 隔离 profile（复用 `snapshots/.../stages/*.bc`）

使用 `--start-stage` 时输入是 stage `.bc` 快照，命令里**不放** binary / `--gtirb` /
`--all-confirmed`。以已缓存 stage 快照的 case 为例：

```bash
TOOL=/tmp/notdec-native-llvm-<sha>
BENCH=/sn640/NotDec-bin2llvm-Bench
CONFIG="$BENCH/configs/default-pipeline.json"

# 例 1：bench2-large/fortune，从 stack-frame-rewrite-after 起跑 Phase 1/2/3
CASE=fortune
SNAP="$BENCH/snapshots/bench2-large/$CASE/stages"
STAGE=local-register-ssa
OUT=/tmp/profile-stage-$CASE-$STAGE-$(date +%Y%m%d-%H%M%S)
mkdir -p "$OUT"

/usr/bin/time -v -o "$OUT/lift.time.txt" \
env LD_PRELOAD=/lib/x86_64-linux-gnu/libjemalloc.so.2 \
    MALLOC_CONF="prof:true,prof_active:true,prof_accum:true,lg_prof_sample:16,lg_prof_interval:27,prof_final:true,prof_prefix:$OUT/jeprof.out" \
  "$TOOL" "$SNAP/001-stack-frame-rewrite-after.bc" \
    --start-stage local-register-ssa \
    --register-ssa-summary \
    --metrics-json "$OUT/metrics.json" \
    -o "$OUT/out.ll" \
    --config "$CONFIG"

# 例 2：只改 Phase 2/3，直接从 local-register-ssa-after 起跑
STAGE=register-interface-rewrite
OUT2=/tmp/profile-stage-$CASE-$STAGE-$(date +%Y%m%d-%H%M%S)
mkdir -p "$OUT2"
env LD_PRELOAD=/lib/x86_64-linux-gnu/libjemalloc.so.2 \
    MALLOC_CONF="prof:true,prof_active:true,prof_accum:true,lg_prof_sample:16,lg_prof_interval:27,prof_final:true,prof_prefix:$OUT2/jeprof.out" \
  "$TOOL" "$SNAP/002-local-register-ssa-after.bc" \
    --start-stage register-interface-rewrite \
    --register-ssa-summary \
    --metrics-json "$OUT2/metrics.json" \
    -o "$OUT2/out.ll" \
    --config "$CONFIG"
```

coreutils 同理，把 `SNAP` 换成
`"$BENCH/snapshots/coreutils/$CC/$OPT/$NAME/stages"`（例如 `gcc13/O2/echo` 和
`gcc13/O2/ls` 都有 `001-stack-frame-rewrite-after.bc`、`002-local-register-ssa-after.bc`
等快照）。

要点：

- 起点必须是目标 stage 的 **before** 快照或上一个 stage 的 **after** 快照；例如
  `local-register-ssa` 用 `001-stack-frame-rewrite-after.bc`，`register-interface-rewrite`
  用 `002-local-register-ssa-after.bc`。不要用 `000-instcombine-after.bc` 配
  `--start-stage local-register-ssa`（会跳过 `stack-frame-rewrite`）；
- `--start-stage` 会截断配置 pipeline 中该 stage 之前的 stage，因此计时覆盖“目标 stage
  + 下游”，适合隔离瓶颈；若要严格只跑某一个 stage，可用 `--config` 只保留该 stage
  （保留原 options，避免语义漂移）并仍从它的 before 快照起跑；
- `bench2-large` 当前只有 `fortune` 缓存了 `stages/`；`ffmpeg-libavfilter` /
  `ffmpeg-libavcodec` / `vim` / `python` 只有 `.gtirb`。需要对这些重件做 stage 隔离时，
  先用一次全量 lift 生成快照（会占满内存，按 §5.3 单独执行）：
  ```bash
  OUT_SNAP=/tmp/snap-ffmpeg-libavfilter
  "$TOOL" "$BIN" --all-confirmed --gtirb "$GTIRB" \
    --register-ssa-summary --metrics-json /tmp/ffmpeg-filter.metrics.json \
    -o /tmp/ffmpeg-filter.ll --config "$CONFIG" \
    --dump-stages "$OUT_SNAP" --dump-stage-bitcode
  ```
  之后即可按上面的 stage 命令复用 `$OUT_SNAP/001-stack-frame-rewrite-after.bc` 等快照。

## 5. 注意事项与避坑指南

### 5.1 Allocator 改变分配与时间行为

`LD_PRELOAD=/lib/x86_64-linux-gnu/libjemalloc.so.2` 会改变内存布局、RSS 与执行时间。
因此：

- **时间对比（before/after）必须在同一 allocator 下进行**，通常就是**不加**
  `LD_PRELOAD` 的默认 glibc malloc；
- 不要拿 jemalloc 跑出来的时间跟 glibc 跑出来的时间直接对比；
- 时间 profile 用默认 allocator 跑 `perf`；内存 profile 才用 jemalloc，两者分开跑。

### 5.2 先 build 再 profile，跑批/profile 时不要重链

- 先完成构建，再冻结不可变快照：
  `cp build/bin/notdec-native-llvm /tmp/notdec-native-llvm-<sha> && chmod 555 ...`；
- 跑批 / profile 期间不要重链 `notdec-native-llvm`（约 589 MB 的二进制）：
  一方面会争抢内存，另一方面二进制被覆盖会导致 `perf annotate` / `jeprof` 的符号解析
  失效或对不上同一版本；
- `.heap`、`perf.data`、`metrics.json` 都与冻结快照一一对应保存，不要混用不同 `<sha>`
  的二进制来分析旧 profile。

### 5.3 容器内存上限与并发约束

- `agy2` 容器 cgroup 内存上限为 **40 GiB**
  （实测 `/sys/fs/cgroup/memory.max` 为 `42949672960`）；
- `ffmpeg-libavfilter` / `ffmpeg-libavcodec` 单件峰值约 **24.3 GiB**；
- 因此大件 profile 必须**一次一个**（runner 对应参数 `--jobs 1`）：
  - 严禁与全量 `--sem-equiv` 同时运行；
  - 严禁与其他大件（另一个 ffmpeg 重件、`vim`、`python` 等）并发；
  - 严禁与并发构建（重链大二进制）同时运行；
  - 防止叠加 jemalloc profile、verify/audit 和 ddisasm 造成 OOM。

### 5.4 优化验收红线

- 纯性能 / 内存优化必须保证生成的 LLVM IR **逐字节不变**，或经过严格等价校验；
- 涉及算法 / 分析步骤增减的改动，禁止绕过流程，必须走架构审批流程；
- profile 只是定位手段，不能用“指标外观变好”或“时间下降”替代 IR 等价性验证。

**跨 allocator 产物一致性口径**（CPU vs Heap）：

- 宿主机 `fortune` 实测发现：`cpu/out.ll`（glibc）与 `heap/out.ll`（jemalloc）在函数内 SSA
  命名归一后 **3864 行逐行一致**（指令 / 块 / 常量 / 元数据零差异）；但受 allocator 与 ASLR
  指针序影响，部分 SSA 名称后缀（如 `%RAX.coalesced_ssa` 编号）会变化，导致 `sha256sum` 不同；
- 宿主机 `vim` 实测发现：除 `fortune` 观察到的 SSA 名称后缀变化外，大件 `vim` 还存在指针哈希
  容器遍历序导致的**全局常量声明顺序**互换（如 `@.str.354300` 与 `@.str.34db68` 互换），以及
  **独立并行 `extractvalue` 指令发射顺序**互换（如 `extractvalue %v4, 6` 与 `%v4, 10` 互换）
  两类纯顺序非确定性；其 `cpu/out.ll` 与 `heap/out.ll` 总行数完全一致（`1,415,271` 行），
  `metrics.json` 全部指标逐位一致，`verify.ok=true`，无语义差异；
- 因此，**跨 allocator（CPU glibc vs Heap jemalloc）profiling 验收不再要求逐行 SSA 归一一致**，
  统一改为：
  1. `cpu/metrics.json` 与 `heap/metrics.json` 均 `verify.ok=true`；
  2. `metrics.json` 关键计数（`module`、`unknown`、`register_reads`、`by_sink` 等）逐项一致；
  3. `out.ll` 总行数一致（必要时可做无序结构/语义抽检）；
- 同 allocator 下的纯性能 / 内存优化验收仍要求 `metrics.json` 一致、总行数一致，并在同
  allocator 下做前后对比（若消除顺序非确定性后可恢复逐字节一致）。

### 5.5 大件单次 profiling 用 detached 后台脚本

大件单次 profiling（CPU + Heap）耗时约 **15–55 min**，远超 `dsh` 单条命令的等待上限；
直接前台执行会触发超时。宿主机上应把录制、报告与产物归档写成脚本，用 detached 后台方式运行：

```bash
LOG=/tmp/host-profile.log
nohup bash /tmp/host-profile.sh > "$LOG" 2>&1 &
echo "pid=$! log=$LOG"
```

- 脚本按 §5.3 **一次只跑一个大件**：先跑 self-only `perf record` + `perf report --stdio
  --no-children -g none --percent-limit 0.5`（§2.1），再跑 jemalloc Heap profile
  （§3、§4.2），不要并行；
- 每件完成后自动把报告文本（CPU `perf report` 与 peak/`alloc_space` 的 `jeprof --text`）
  复制到共享目录 `/sn640/NotDec-bin2llvm-Bench/runs/host-profile-<sha>/<case>/`，
  便于容器侧直接查看；
- 通过 `tail -f /tmp/host-profile.log` 跟踪进度，避免在 `dsh` 会话里阻塞等待长命令。
