# 2026-12-24 迭代日志：全量 Clean 基线钉死、宿主机 Profiling 方案与 bench2-large 残留 Reads 分诊

## 原始 Prompt

> 本轮你是 bin2llvm 的 Reviewer：先规划，具体执行全部交给 dsh，可并行使用最多 6 个 worktree；dsh 的改动要独立只读复审，简单修复评审后合流 main，算法/分析步骤增减、架构类改动不合并，登记到 worktrees/messages.md。不要中途停下来问是否继续；把需要用户拍板的问题攒到 messages（约 4–8 条真实条目）或遇到严重阻塞时再收尾汇报。先检查当前 main / worktrees / runs 状态再分派。
>
> 当前状态（请自己核对）：
> - main = fa11fa5，worktrees/messages.md 为空；上轮 C9 Route 1a（187ee71）与 sem-equiv B4/B1（2601431）已合流。
> - 静态基线口径问题：此前 x86 静态跑都用 `--start-stage local-register-ssa` 增量复用旧快照，得到 355 reads / 400 个 0-read；`20261224-clean-gcc13-all107-cfb353c` 首次 full clean（start_stage=null）得到 1300 reads / 391 个 0-read（35 个非零 case）。同时 `configs/default-pipeline.json` 在 12-23 17:24 从 sha 9767306e 变为 9e157245（与当前 `--print-config` 一致）。
> - 语义干净基线仍是 71ad9c8 的 428 case / 16 NEQ（旧 13 = 路线 B 10 + C9 3；3 个 N4 回归已修）；`cfb353c` 的 clean 语义 run 只到 6/428 就停了，且已落后于 main，需要重跑。
> - bench2-large 18/18 verify OK（含 fortune），但残留 reads 71,430、0-read 5/18：vim 58,977、python 4,850、libavfilter 4,741、wolfssl 1,226、libavcodec 742。大件耗时/内存：libavfilter 1564s / 峰值 24.3GB，libavcodec 860s / 24.3GB，vim 393s / 7.9GB，python 276s / 8.5GB。
>
> 本轮任务（按优先级）：
> A. 基准钉死（后台，可与只读工作并行）
> 1. 在最新 main 重建 notdec-native-llvm 快照。
> 2. 三套静态基准（x86 gcc13、AArch64、MSVC）全部改为 full clean（不传 --start-stage；保留旧 run），刷新 runs/latest 与 PROGRESS.md。
> 3. 重跑 clang22 428 全量 sem-equiv clean（无 hints、默认 unroll=2、smt 15000，默认开启 B4 cache；单独跑 --jobs 6~8），完成后更新 runs/latest-clang22 与 PROGRESS.md，并对照原 16 NEQ 看收敛。
> 4. 查清 355→1300：同一二进制分别 full 与 `--start-stage local-register-ssa`；核对 9767306e→9e157245 改了什么（旧二进制 --print-config 或 git 历史 / option stage 差异），结论写进 logs/ 和 PROGRESS.md。结论出来前不要把 1300 直接当回归，也不要再用 355 作主口径。
>
> B. profiling 与文档（并行，但大件实验避开内存高峰）
> 1. 在 agy2 容器安装 libjemalloc2 libjemalloc-dev（提供 libjemalloc.so.2 与 jeprof）并验证可用。
> 2. 新增 docs/performance-profiling.md。
> 3. 首批 profile libavfilter、libavcodec、vim、python 四件，产出 CPU 热点与峰值分配点报告；之后只做 IR 逐字节不变的纯性能/内存优化（走复审合流）；算法/分析步骤改动进 messages。
>
> C. 大件残留 reads 只读分诊（并行）：按寄存器/寄存器类/sink 聚类 vim、python、libavfilter、libavcodec 的残留，区分 lifter 缺陷与设计边界；低风险修复走复审合流，算法级进 messages。是否对 large 跑 Agent semantic override 先评估成本，暂不实施。
>
> D. 暂不扩更大 binary：先不加 20MB+ 的 stress binary，等内存优化有结论后再评估。
>
> 补充环境事实：宿主机 `/usr/bin/perf` 可用（`perf_event_paranoid=1`，已实测 `perf record` 正常），宿主机也已装好 `libjemalloc2`/`libjemalloc-dev`（`/lib/x86_64-linux-gnu/libjemalloc.so.2`、`/usr/bin/jeprof`）；`/tmp/notdec-native-llvm-fa11fa5` 已复制到宿主机同名路径（sha256 `197c87d6…`）。容器内 `perf_event_open` 被 seccomp 拒绝时，时间 profiling 必须继续用 `perf`，不要改用其他采样器；先用 `fortune` 验证 `perf + jeprof` 能出可读报告，再依次单件跑 `vim`、`python`、`ffmpeg-libavcodec`、`ffmpeg-libavfilter`，两件 24 GiB 级与全量 `sem-equiv` 错峰。

---

## 1. 本轮规划与当前进度

| 阶段 | 任务 | 状态 | 备注 / 产物 |
|---|---|---|---|
| A1 | 重建 `fa11fa5` 不可变快照 | ✅ 完成 | `/tmp/notdec-native-llvm-fa11fa5`（589M，mode 555，sha256 `197c87d63a1ce05c808c4ccccba1cf6ebfa053f1315967fb8e608960ea6fdf52`，已同步宿主机同名路径） |
| A2 | 三套静态基准 full clean | ✅ 完成 | `gcc13` 428/428 OK (`reads=1300`, `unknown=4`, `runs/latest` & `PROGRESS.md` 已更新)；`gcc13-aarch64` 106/106 OK (`reads=25`, `unknown=0`)；`msvc2022-x64` 165/165 OK (`reads=8`, `unknown=0`) |
| A3 | `clang22` 428 全量 sem-equiv clean | 🔄 运行中 | `20261224-clean-clang22-all107-sem-equiv-fa11fa5`（`--jobs 6 --sem-equiv-workers 4 --sem-equiv-smt-to 15000`，默认 B4 cache 开启） |
| A4 | 查清 355→1300 与 `9767306e→9e157245` | ✅ 完成 | 见下文 §3（完整报告 `/tmp/triage-355-vs-1300.md`）：**非 12-24 回归**；config 影响精确为 `0`；+945 全部来自旧增量模式复用 12-11 (`a8e1b7f`) 陈旧 001 快照（`d81b684` pad 护栏 +960、`a70d7b1` BSF/BSR +15、其它 −30） |
| B1 | 容器安装并验证 `libjemalloc2`/`libjemalloc-dev` | ✅ 完成 | jemalloc `5.3.0-2build1` + `jeprof` 已在 `fortune` 实测通过（验证必须加 `prof_accum:true` 才能出 `--alloc_space`） |
| B2 | 新增 `docs/performance-profiling.md` | ✅ 合流 | 独立只读复审 `APPROVE`，线性快进合流 `main` (`8fa1cfe`) |
| B3 | 宿主机 profiling（`fortune` 验证 + 四大件） | 📋 清单就绪 | 见下文 §2 宿主机可直接执行命令清单 |
| C1/C2 | `vim`/`python`/`libavfilter`/`libavcodec` 残留 reads 分诊 | ✅ 完成 | 报告 `/tmp/triage-large-vim-python.md` 与 `/tmp/triage-large-ffmpeg.md`；低风险外部返回槽多数投票 + libc/FFmpeg/libstdc++ 原型修复已合流 `main` (`8166955`) |

---

## 2. 宿主机 Profiling 可直接执行命令清单（`fa11fa5`）

### 2.1 通用前提与共享变量

- **工具快照**（宿主机与容器同路径，不可变）：`/tmp/notdec-native-llvm-fa11fa5`（sha256 `197c87d63a1ce05c808c4ccccba1cf6ebfa053f1315967fb8e608960ea6fdf52`）
- **Pipeline 配置**：`/sn640/NotDec-bin2llvm-Bench/configs/default-pipeline.json`（sha256 `9e157245...`）
- **输出根目录**：`/tmp/host-profile-fa11fa5`（每个 case 分 `cpu/` 与 `heap/` 两个子目录，**CPU `perf` 在默认 glibc malloc 下跑，Heap 在 `LD_PRELOAD=libjemalloc.so.2` 下单独跑，严禁混测**）
- **执行顺序与内存错峰约束**：
  1. `fortune`（验证 `perf` + `jeprof` 端到端可读报告，预计 ~1s / ~87 MiB）→ **可立即执行**
  2. `vim`（预计 CPU ~400s + Heap ~420s，峰值 ~7.9 GiB）→ 确认 `free -h` 可用内存 `>= 16 GiB` 后**单件执行**
  3. `python`（预计 CPU ~280s + Heap ~300s，峰值 ~8.5 GiB）→ 确认 `free -h` 可用内存 `>= 16 GiB` 后**单件执行**
  4. `ffmpeg-libavcodec`（预计 CPU ~860s + Heap ~920s，峰值 **~24.3 GiB**）→ **必须等容器内 `clang22` 全量 `sem-equiv` 结束、且宿主机 `available >= 32 GiB`、无其他重任务/构建时单件执行**
  5. `ffmpeg-libavfilter`（预计 CPU ~1565s + Heap ~1650s，峰值 **~24.3 GiB**）→ **同上，必须错峰且 `available >= 32 GiB` 时单件执行**

通用环境变量（先在宿主机 shell 中 export）：

```bash
export TOOL=/tmp/notdec-native-llvm-fa11fa5
export BENCH=/sn640/NotDec-bin2llvm-Bench
export CONFIG="$BENCH/configs/default-pipeline.json"
export PROF_ROOT=/tmp/host-profile-fa11fa5
export JEMALLOC_SO=/lib/x86_64-linux-gnu/libjemalloc.so.2

# 前置核对（预期：sha256 以 197c87d6 开头、perf 6.8.1、paranoid=1、libjemalloc.so.2 与 jeprof 存在）
sha256sum "$TOOL"
perf --version && cat /proc/sys/kernel/perf_event_paranoid
ls -l "$JEMALLOC_SO" "$(which jeprof)"
free -h
```

### 2.2 Step 0：`fortune` 端到端验证（先跑通 `perf` + `jeprof` 可读报告）

- **输入 ELF**：`/sn640/NotDec-bin2llvm-Bench/binaries/bench2-large/fortune`（31 KiB）
- **GTIRB**：`/sn640/NotDec-bin2llvm-Bench/snapshots/bench2-large/fortune/fortune.gtirb`（400 KiB）
- **采样参数**：CPU `perf record -F 99 -g --call-graph dwarf,16384`；Heap `lg_prof_sample:16,lg_prof_interval:27,prof_accum:true,prof_final:true`（小件加密采样）
- **预计耗时 / 峰值内存**：单次 < 1s / ~87 MiB（`jeprof` 符号化约 20–35s）
- **验收标准**：
  1. `cpu/perf.data` 非空，且 `perf report --stdio --children` 与 `--no-children` 输出解析出 `notdec::` / `llvm::` 可读函数名（非纯 `[unknown]` / 裸地址）；
  2. `heap/jeprof.out.*.heap` 非空，且 `jeprof --text --cum --alloc_space` 输出 `Total:` 非零与可读符号名；
  3. `cpu/metrics.json` 与 `heap/metrics.json` 均显示 `"verify": {"ok": true}` 且关键计数（`definitions`/`blocks`/`instructions`/`unknown`/`register_reads`）一致，且**函数内 SSA 归一后两份 `out.ll` 逐行结构一致**（跨 glibc vs jemalloc 不要求原始 `sha256sum` 逐字节一致，原因见 §4.1）。

```bash
CASE=fortune
BIN="$BENCH/binaries/bench2-large/$CASE"
GTIRB="$BENCH/snapshots/bench2-large/$CASE/$CASE.gtirb"
OUT="$PROF_ROOT/$CASE"
mkdir -p "$OUT/cpu" "$OUT/heap"

# 1) CPU perf（默认 glibc malloc，不加 LD_PRELOAD）
/usr/bin/time -v -o "$OUT/cpu/lift.time.txt" \
  perf record -F 99 -g --call-graph dwarf,16384 -o "$OUT/cpu/perf.data" -- \
    "$TOOL" "$BIN" --all-confirmed --gtirb "$GTIRB" \
      --register-ssa-summary --metrics-json "$OUT/cpu/metrics.json" \
      -o "$OUT/cpu/out.ll" --config "$CONFIG"

perf report --stdio --no-children --percent-limit 0.5 -i "$OUT/cpu/perf.data" > "$OUT/cpu/perf-flat.txt"
perf report --stdio --children --percent-limit 1.0 -i "$OUT/cpu/perf.data" > "$OUT/cpu/perf-cum.txt"

# 2) Heap jemalloc prof（单独跑）
/usr/bin/time -v -o "$OUT/heap/lift.time.txt" \
  env LD_PRELOAD="$JEMALLOC_SO" \
      MALLOC_CONF="prof:true,prof_active:true,prof_accum:true,lg_prof_sample:16,lg_prof_interval:27,prof_final:true,prof_prefix:$OUT/heap/jeprof.out" \
    "$TOOL" "$BIN" --all-confirmed --gtirb "$GTIRB" \
      --register-ssa-summary --metrics-json "$OUT/heap/metrics.json" \
      -o "$OUT/heap/out.ll" --config "$CONFIG"

FINAL_HEAP=$(ls -1 "$OUT/heap"/jeprof.out.*.f.heap | tail -n 1)
jeprof --text --cum --alloc_space "$TOOL" "$FINAL_HEAP" | head -n 60 > "$OUT/heap/jeprof-alloc-cum.txt"
jeprof --text --cum --inuse_space "$TOOL" "$FINAL_HEAP" | head -n 60 > "$OUT/heap/jeprof-inuse-final.txt"

# 3) 验收检查
sha256sum "$OUT/cpu/out.ll" "$OUT/heap/out.ll"
head -n 35 "$OUT/cpu/perf-cum.txt"
head -n 35 "$OUT/heap/jeprof-alloc-cum.txt"
```

### 2.3 Step 1–4：四大件逐件 Profiling 通用函数与执行清单

大件统一参数：
- **CPU**：`NOTDEC_TIMING=1` + `/usr/bin/time -v` + `perf record -F 99 -g --call-graph dwarf,16384`（默认 glibc allocator）
- **Heap**：`/usr/bin/time -v` + `LD_PRELOAD=/lib/x86_64-linux-gnu/libjemalloc.so.2` + `MALLOC_CONF="prof:true,prof_active:true,prof_accum:true,lg_prof_sample:19,lg_prof_interval:30,prof_final:true,prof_prefix:<dir>/jeprof.out"`
  - 每 ~512 KiB 采样一次，每累计分配 ~1 GiB 落盘一次 `.i<N>.heap`；通过扫描所有 `.i*.heap` 第 2 行 `t*: <objs>: <inuse_bytes>` 锁定真实峰值快照 `PEAK_HEAP`，分别产出 `inuse` 峰值报告（`--cum` + flat）与 `alloc_space` 累计 churn 报告（`--cum` + flat）。

先定义通用单件函数（宿主机粘贴一次，然后按序逐件调用）：

```bash
profile_large_case() {
  local CASE="$1"
  local BIN="$BENCH/binaries/bench2-large/$CASE"
  local GTIRB="$BENCH/snapshots/bench2-large/$CASE/$CASE.gtirb"
  local OUT="$PROF_ROOT/$CASE"
  mkdir -p "$OUT/cpu" "$OUT/heap"

  echo "=== [$CASE] pre-check memory ==="
  free -h
  ls -lh "$BIN" "$GTIRB"

  echo "=== [$CASE] 1/2 CPU perf (glibc malloc) ==="
  /usr/bin/time -v -o "$OUT/cpu/lift.time.txt" \
    env NOTDEC_TIMING=1 \
    perf record -F 99 -g --call-graph dwarf,16384 -o "$OUT/cpu/perf.data" -- \
      "$TOOL" "$BIN" --all-confirmed --gtirb "$GTIRB" \
        --register-ssa-summary --metrics-json "$OUT/cpu/metrics.json" \
        -o "$OUT/cpu/out.ll" --config "$CONFIG" \
        2> "$OUT/cpu/lift.stderr"

  perf report --stdio --no-children --percent-limit 0.5 -i "$OUT/cpu/perf.data" > "$OUT/cpu/perf-flat.txt"
  perf report --stdio --children --percent-limit 1.0 -i "$OUT/cpu/perf.data" > "$OUT/cpu/perf-cum.txt"
  echo "[$CASE] CPU done; top 25 cum:"
  head -n 35 "$OUT/cpu/perf-cum.txt"

  echo "=== [$CASE] 2/2 Heap jemalloc prof ==="
  /usr/bin/time -v -o "$OUT/heap/lift.time.txt" \
    env NOTDEC_TIMING=1 \
        LD_PRELOAD="$JEMALLOC_SO" \
        MALLOC_CONF="prof:true,prof_active:true,prof_accum:true,lg_prof_sample:19,lg_prof_interval:30,prof_final:true,prof_prefix:$OUT/heap/jeprof.out" \
      "$TOOL" "$BIN" --all-confirmed --gtirb "$GTIRB" \
        --register-ssa-summary --metrics-json "$OUT/heap/metrics.json" \
        -o "$OUT/heap/out.ll" --config "$CONFIG" \
        2> "$OUT/heap/lift.stderr"

  # 扫描所有周期 dump 定位 inuse 峰值快照
  awk 'FNR==2 {print $3, FILENAME}' "$OUT/heap"/jeprof.out.*.i*.heap | sort -nr > "$OUT/heap/inuse-by-interval.txt"
  local PEAK_HEAP FINAL_HEAP
  PEAK_HEAP=$(head -n 1 "$OUT/heap/inuse-by-interval.txt" | awk '{print $2}')
  FINAL_HEAP=$(ls -1 "$OUT/heap"/jeprof.out.*.f.heap | tail -n 1)
  echo "PEAK_HEAP=$PEAK_HEAP" | tee "$OUT/heap/peak-info.txt"
  head -n 5 "$OUT/heap/inuse-by-interval.txt" >> "$OUT/heap/peak-info.txt"

  jeprof --text --cum --inuse_space "$TOOL" "$PEAK_HEAP" | head -n 80 > "$OUT/heap/jeprof-peak-inuse-cum.txt"
  jeprof --text --inuse_space "$TOOL" "$PEAK_HEAP" | head -n 80 > "$OUT/heap/jeprof-peak-inuse-flat.txt"
  jeprof --text --cum --alloc_space "$TOOL" "$FINAL_HEAP" | head -n 80 > "$OUT/heap/jeprof-alloc-cum.txt"
  jeprof --text --alloc_space "$TOOL" "$FINAL_HEAP" | head -n 80 > "$OUT/heap/jeprof-alloc-flat.txt"

  echo "=== [$CASE] verify IR parity (SSA-normalized across allocators) & summary ==="
  sha256sum "$OUT/cpu/out.ll" "$OUT/heap/out.ll" | tee "$OUT/ir-sha256.txt"
  python3 - "$OUT/cpu/out.ll" "$OUT/heap/out.ll" <<'PY' | tee "$OUT/ir-norm-parity.txt"
import re, sys
def norm(path):
    out, cur, idx = [], {}, 0
    tok = re.compile(r'%(?:"[^"]+"|[-a-zA-Z$._0-9]+)')
    with open(path) as f:
        for line in f:
            if line.startswith("define "):
                cur, idx = {}, 0
            def repl(m):
                nonlocal idx
                k = m.group(0)
                if k not in cur:
                    cur[k] = f"%v{idx}"; idx += 1
                return cur[k]
            out.append(tok.sub(repl, line) if cur or line.startswith("define ") else line)
            if line.strip() == "}":
                cur, idx = {}, 0
    return out
a, b = norm(sys.argv[1]), norm(sys.argv[2])
if a == b:
    print(f"SSA_NORMALIZED_PARITY=OK lines={len(a)}")
else:
    print(f"SSA_NORMALIZED_PARITY=DIFF lines_a={len(a)} lines_b={len(b)}")
    sys.exit(1)
PY
  grep -E "User time|System time|Elapsed|Maximum resident" "$OUT/cpu/lift.time.txt" "$OUT/heap/lift.time.txt"
  grep "\[timing\]" "$OUT/cpu/lift.stderr" || true
}
```

#### 四大件逐件参数与排期表

| 顺序 | Case | 输入 ELF / GTIRB | 预计单次墙钟 (CPU / Heap) | 预计峰值 RSS | 内存准入条件 | 执行命令 |
|---:|---|---|---:|---:|---|---|
| 1 | `vim` | `binaries/bench2-large/vim` (4.0M) / `vim.gtirb` (79M) | ~395s / ~420s | ~7.9 GiB | `available >= 16 GiB` | `profile_large_case vim` |
| 2 | `python` | `binaries/bench2-large/python` (8.7M) / `python.gtirb` (92M) | ~280s / ~300s | ~8.5 GiB | `available >= 16 GiB` | `profile_large_case python` |
| 3 | `ffmpeg-libavcodec` | `binaries/bench2-large/ffmpeg-libavcodec` (16M) / `ffmpeg-libavcodec.gtirb` (148M) | ~860s / ~920s | **~24.3 GiB** | **等 `sem-equiv` 结束，`available >= 32 GiB`，单件独跑** | `profile_large_case ffmpeg-libavcodec` |
| 4 | `ffmpeg-libavfilter` | `binaries/bench2-large/ffmpeg-libavfilter` (13M) / `ffmpeg-libavfilter.gtirb` (177M) | ~1565s / ~1650s | **~24.3 GiB** | **等 `sem-equiv` 结束，`available >= 32 GiB`，单件独跑** | `profile_large_case ffmpeg-libavfilter` |

- **每件验收标准**：
  1. `cpu/metrics.json` 与 `heap/metrics.json` 均 `"verify": {"ok": true}` 且 `module`/`unknown`/`register_reads` 指标一致，且 `ir-norm-parity.txt` 显示 `SSA_NORMALIZED_PARITY=OK`（**跨 glibc vs jemalloc 不要求原始 `sha256sum` 逐字节一致**）；
  2. `cpu/perf-cum.txt`、`cpu/perf-flat.txt` 正常解析出 Top 热点符号及占比，`cpu/lift.stderr` 包含 `[timing]` 阶段耗时；
  3. `heap/inuse-by-interval.txt` 含多份 `.i*.heap` 周期快照，峰值 `inuse` 接近 `Maximum resident set size` 量级，`heap/jeprof-peak-inuse-cum.txt` 与 `heap/jeprof-alloc-cum.txt` 均解析出清晰调用栈。
- **产物回收**：宿主机跑完后，容器与宿主机共享 `/sn640`；若 `/tmp` 不共享，请将 `/tmp/host-profile-fa11fa5` 下的报告文本（`*.txt`、`metrics.json`、`lift.stderr`、`ir-sha256.txt`，不含大体积 `out.ll`/`perf.data`）复制到 `/sn640/NotDec-bin2llvm-Bench/runs/host-profile-fa11fa5/` 供容器内 Reviewer 与 `dsh` 直接读取分析。

---

## 3. A4 根因结论：355→1300 与 `default-pipeline.json` (`9767306e→9e157245`)

完整控制变量实验与 27-case 拆解报告见 `/tmp/triage-355-vs-1300.md`。核心结论：

1. **1300 不是 12-24 新代码或 config 变更造成的回归**：它是当前 `main`（`cfb353c` 与 `fa11fa5` 均为 `1300 reads`、`393` 个 0-read case、其中 `391` 个 0-read 且 0-unknown）做**真正 full clean** 的真实基线；此前的 `355 reads / 400 个 0-read` 是 `--start-stage local-register-ssa` 复用 **2026-12-11 03:07 UTC (`a8e1b7f`) 生成的陈旧 `001-stack-frame-rewrite-after.bc` 快照**得到的口径（`resolve_stage_input()` 不校验快照新鲜度）。
2. **config `9767306e → 9e157245` 对 `reads_total` 净影响精确为 `0`**：
   - 精确 diff 仅在 `post-rewrite-peephole` 与 `final-cleanup` 之间新增 `jumptable-switch-index` 与 `rodata-materialize` 两个后置 stage；
   - 同一 `/tmp/notdec-native-llvm-cfb353c` 二进制在全部 27 个读数变化 case 上分别跑旧/新 config，full clean 读数逐 case 完全相等（子集均 `1016`）；所有 12-21 后编译的 `/tmp/notdec-native-llvm-*` 快照 `--print-config` 内置默认早已是 `9e157245`。
3. **+945 reads（27 个变化 case，毛增 +975 / 毛减 −30）精确拆解**：
   - **+960（15 个 case）**：`d81b684`（12-14，`NativeStackPadSlot` 新增 `padStoreCarriesLiveValue()` / `hasPushAbovePadInOutgoingRun()` 保守护栏），将内存 load 值对应的 callsite pad push 判为 `pad_defs_nonpush` 跳过消除，残留栈槽在后续阶段放大为 `R10/R11/RCX/RDX` 读（`Os/date` +229、`Os/touch` +229、`O2/df` +123、`O3/df` +91、`Os/ls|dir|vdir` 各 +52、`Os/stat` +45、`Os/pr` +45、`Os/install` +20、`Os/cp` +11、`Os/mv` +5、`Os/comm|join|split` 各 +2）。
   - **+15（3 个 factor case）**：`a70d7b1`（12-15，`PcodeLowererCfg.cpp` 的 BSF/BSR `ctlz/cttz` 零源保留旧目的 lowering，`O2/factor` +4、`O3/factor` +3、`Os/factor` +8）。
   - **−30（9 个 case）**：12-11 后其他 prologue/reclaim/pair/lift 修复的毛减少（如 `O2/mkdir` −19、`O2/O3/Os/numfmt` 合计 −5、`Os/basenc` −2 等）。
4. **主口径决定**：今后统一以 **full clean（`start_stage=null`）** 的 `1300 reads` 为 x86 gcc13 主基线（不再使用基于 12-11 陈旧快照的 355 口径）；若需继续降低这 +960 reads，应针对 `NativeStackPadSlot` 精确判定“真正 padding 槽且值来自内存 load”的 don't-care 语义，而非回退 `d81b684` 安全护栏。

---

## 4. B3 宿主机 Profiling 进展与发现

### 4.1 `fortune` 端到端验证结果（通过，更新跨 allocator 验收口径）

报告位置：`/sn640/NotDec-bin2llvm-Bench/runs/host-profile-fa11fa5/fortune/report-host-dsh.md`。

- **工具链验证通过**：
  - CPU `perf`：74 samples（1.197 MiB），符号完整可读（`notdec::`、`llvm::`、`ghidra::`）；elapsed `1.57s`，RSS `599.5 MiB`（glibc malloc）。
  - Heap `jemalloc` + `jeprof`：elapsed `0.78s`，RSS `111.7 MiB`；峰值 `i2.heap` 估算 `inuse = 18.4 MB`，累计 `alloc = 493.1 MB`，符号完整可读。
  - **早期热点线索**：即使在 `fortune` 上，`jeprof` 峰值 `inuse` 中 `runNativeRegisterSummary → Analyzer::run / runBottomUp / solveFunction → DenseMap::allocateBuckets / DenseMapBase::copyFrom / State::State` 已占 **67.3%（12.4/18.4 MB）**，值得在四大件报告出来后重点对照验证。
- **IR 命名随 allocator/ASLR 变化（非确定性发现与评估）**：
  - `cpu/out.ll`（glibc）与 `heap/out.ll`（jemalloc）两份 `metrics.json` 均 `verify.ok=true`、`unknown=0`、`reads=0`；
  - 函数内 SSA 归一后 **3,864 行逐行完全一致**（指令、基本块、常量、元数据零差异），唯一差异是 `%RAX.coalesced_ssa` / `%RBX.coalesced_ssa` 等 SSA 变量编号后缀不同（由指针哈希容器遍历顺序受 allocator/ASLR 地址影响导致）。
  - **口径调整**：跨 allocator（glibc vs jemalloc）profiling 验收更新为 `verify.ok=true` + 指标一致 + **函数内 SSA 归一后 `out.ll` 逐行结构一致**（已同步更新 `docs/performance-profiling.md` 与本文 §2）；`fortune` 按新口径判定**验证通过**，宿主机可继续执行 `vim`、`python`。
  - **是否作为待决策条目评估**：该现象本质是 `coalesced_ssa` 等处的指针序遍历非确定性（不影响语义、不涉及 `Arch2.md` 分析阶段增减），**不构成需要拍板的架构决策**，因此暂不占 `worktrees/messages.md` 架构审批位；记录为低优先级确定性清理项（若后续同 allocator 优化需要逐字节 sha 对比，可随时单开小工单改 `MapVector`/`SetVector` 消除）。

### 4.2 宿主机 `vim` 与 `python` 完整 Profiling 结论（`fa11fa5`）

- **方法调整（已同步至 `docs/performance-profiling.md`）**：
  1. 大件时间 profiling 默认 **self-only**（`perf record -F 99` + `perf report --stdio --no-children -g none --percent-limit 0.5`，`vim` 报告耗时由 >7 min 超时降至 **3s**）；
  2. 宿主机改用 **detached 后台脚本**，且 `jeprof` 先落完整文件再 `head`（规避 `set -o pipefail` 下 `SIGPIPE`）；
  3. **跨 allocator 验收口径更新**：`vim` 与 `python` 跨 glibc vs jemalloc 均出现指针哈希容器遍历序导致的纯顺序非确定性（全局常量声明互换、并行 `extractvalue` 互换、`%*.coalesced_ssa` 后缀不同），但 `metrics.json` 全指标逐位一致、总行数完全一致（`vim` `1,415,271`、`python` `1,258,794`）、`verify.ok=true`。跨 allocator 验收统一为 `verify.ok=true` + `metrics.json` 关键指标逐项一致 + 总行数一致。

| 指标 | `vim` (`fa11fa5`) | `python` (`fa11fa5`) | 共同指向 |
|---|---:|---:|---|
| CPU elapsed / RSS (glibc) | `13m42.7s` / `7,881 MiB` | `14m04.6s` / `8,184 MiB` | glibc 分配器严重抖动（jemalloc 仅 ~6m45s，快 2×） |
| Heap elapsed / RSS (jemalloc) | `6m49.4s` / `7,649 MiB` | `6m44.6s` / `8,177 MiB` | 同上 |
| `[timing] local-register-ssa summary` | `490.89 s` / `537.83 s` (91.3%) | `278.74 s` / `328.18 s` (84.9%) | `NativeRegisterSummary` 主导阶段耗时 |
| **CPU self Top 热点** | glibc 分配器 **44.85%**；`joinState` **2.16%**；`APInt::initSlowCase` **1.74%**；`functionContaining` **1.39%**；`nativeFrameOrigin` **0.74%** | glibc 分配器 **34.21%**；`nativeFrameOrigin` **8.70%** + `entrySlotToNativeFrameKey` **2.86%** = **11.56%**；`functionContaining` **5.40%**；`SlotTracker` 4.40%；`joinState` **0.68%** | 分配 churn + 线性扫描 + 重复扫描 alloca |
| **Peak `inuse` (`jeprof`)** | **7,068.3 MB**：`runBottomUp`/`solveFunction` (`StableFlows`) **81.1%**、`StackAddressAnalyses` **8.7%**、`DenseMap::allocateBuckets` 53.2%、`joinState` 33.3%、`APInt::initSlowCase` 25.7% | **7,616.0 MB**：`runBottomUp` (`StableFlows`) **81.7%**、`DenseMap::allocateBuckets` 52.3%、`operator new[]` 43.3%、`joinState` 32.9%、`APInt` 27.1% | **~82% 峰值内存来自 `StableFlows` 跨 SCC 驻留** |
| **累计 `alloc_space` (`jeprof`)** | **350.1 GB**：`runNativeRegisterSummary` **198.7 GB (56.8%)**、`SleighInstructionDecoder::decode` **47.2 GB (13.5%)**、`NativeAddressResolver::operator=` **22.5 GB (6.4%)** | **250.0 GB**：`runNativeRegisterSummary` **73.4 GB (29.4%)**、`NativeAddressResolver::operator=` **58.4 GB (23.4%)**、`SleighInstructionDecoder::decode` **50.3 GB (20.1%)** | 三大热点解释 73%–77% 累计分配 churn |

> 宿主机 `ffmpeg-libavcodec` 与 `ffmpeg-libavfilter`（峰值 24.3 GiB）按错峰要求仍待容器内 `clang22` 428 `sem-equiv` 结束后单件执行（且建议同时用新快照验证内存压降收益）。

---

## 5. C1/C2 四大件残留 Reads 分诊与本轮已合流修复清单

### 5.1 聚类与定性总览（详见 `/tmp/triage-large-vim-python.md`、`/tmp/triage-large-ffmpeg.md`）

| Case | 总 reads / unknown | 低风险静态修复（可直接合流） | 架构/算法级（已进 `worktrees/messages.md`） | 设计边界 / 静态不可判定 | Agent 评估 |
|---|---:|---|---|---|---|
| `vim` | 58,977 / 0 | **157 个外部声明误判 `double` 返回**（`dcgettext`/`free`/`strlen`/`memmove`/`strcmp` 等 ~13.5k 调用点）：直接错误 RAX 重建 **21,068–21,865（35.7–37.1%）** | 内部全寄存器多返回槽（`FUN_53561` 11 字段、`FUN_82d00` 9 字段）+ `emitLocalExitAnchors` (`use_live_out_facts=false`) 透传放大（覆盖 54,158 clobber） | 11 个内部 vararg consumer、959 variadic + 613 indirect hints；跳转表/`setjmp` 非主因 | **不建议**：`run_agent_override.py` 不适配 bench2-large；静态修原型直接拿 36%+ |
| `python` | 4,850 / 3 | 无主静态修复 | **57 个内部函数多返回 struct 含 214 个未使用死字段 → `unobserved=3,712`（76.5%）**；observed 1,138 中 ~92% 为 `RSI` 跨调用/phi 保守传播 | 7 条 hint 理论上限 ≤4.7%；`unknown=3` 为 `FUN_39d530` `.rodata` SHA3 rate 表动态除零 UB 路径 | **不建议**：76.5% 为无 sink 死读 hint 无法触及 |
| `ffmpeg-libavfilter` | 4,741 / 0 | **F1（2,346 / 49.5%）** `av_calloc`/`av_pix_fmt_desc_get` 等同源误判 `double`；**F2（204 / 4.3%）** `_M_need_rehash` 缺 RAX+RDX pair 返回；**F4（164 / 3.5%）** void 跳板返回传播 | **F3（~2,027 / 42.8%）** 间接 vtable 调用过参数化（假 RSI 实参/返回槽沿调用图放大） | 125 非 void 回调返回歧义、34 unobserved dead/cycle | **不建议**：静态修复直接拿 50–58%，Agent 单轮 18–21 min / 24.9 GB |
| `ffmpeg-libavcodec` | 742 / 2 | **C5（`unknown=2→0`）** `vaMapBuffer` 缺 3 参原型致 out-pointer 栈槽 poison；**C4（17 / 2.3%）** `FS_OFFSET` canary 残留候选 | **C1（496 / 66.8%）** 路径相关性/内存等价丢失导致未定义临时 `R10/R8/R9` 升格为形参/返回槽跨函数传播 | **C2（198 / 26.7%）** RSP 栈参数/tail-call thunk；**C3（30 / 4.0%）** 手写 MMX/SSE/AVX/x87 asm | **不建议**：54 hints 几乎全为伪关联，预期收益接近 0 |

### 5.2 本轮已合流 `main` 修复与零 IR 变更优化清单（均通过独立只读 `dsh` 复审 `APPROVE` + 独立单测）

| Commit | 分类 | 改动摘要 | 独立复审与测试 |
|---|---|---|---|
| `8fa1cfe` / `c4e0f1e` / `cd3c7ac` | 文档 | 新增并迭代 `docs/performance-profiling.md`（宿主机 `perf` self-only、jemalloc `lg_prof_interval` + `prof_accum:true`、detached 脚本、跨 allocator 口径） | 独立复审 `APPROVE` |
| `8166955` | 低风险静态修复 | `appendObservedExternalReturns` 多调用点整型/浮点多数投票 + 补齐 `_M_need_rehash`（`{RAX,RDX}`）、`vaMapBuffer`（3 参 `I32`）、FFmpeg API 及高频 libc/POSIX `TypedReturn`/void 原型 | 独立复审 `APPROVE`；`native_register_interface_test` 124/124 PASS |
| `8d001d2` | 零 IR 性能优化 | `NativeProgramState::functionContaining` 惰性排序区间索引（$O(N_{\text{funcs}}\times N_{\text{blocks}})\to O(\log N)$，`MaxEndPrefix` 严格保重叠序；消除 `python` 5.40% / `vim` 1.39% CPU self） | 独立复审 `APPROVE`；`native_analysis_facts_test` 25/25 PASS |
| `b22d856` | 零 IR 内存优化 | `NativeRegisterSummary` 按 SCC 流式收集 `ExternalCallsites`（按 `Functions` 原序拼接）并即时释放 `StableFlows` 与 `!RunTopDownLiveness` 时的 `StackAddressAnalyses`（直击 `vim`/`python` ~82%–90% 峰值内存） | 独立复审 `APPROVE`；3 个 register 单测二进制全 PASS |
| `e3a881b` | 零 IR 性能/内存优化 | `RegisterSummarySupport.cpp` 原地 `APInt`（`isSubsetOf` + `&=`/`|=`/`clearAPIntMaskInPlace`/`orAndAPIntInPlace`）与有序双指针 map 交集，消除 `joinState`/`joinCell`/`setRegisterOrigin`/`readRegister`/`writeRegister` 中 512-bit `ZMM` 临时堆分配 | 独立复审 `APPROVE`；2 个 register 单测二进制全 PASS |
| `918e0b6` | 零 IR 性能/内存优化 | `SleighInstructionDecoder::decode` 增加 `includeMetadata=false` 跳过 discovery 未读的 `Registers`/`UserOpNames` 深拷贝（`vim` 47.2 GB / `python` 50.3 GB）+ `PcodeLoweringConfig::AddressResolverPtr` 借用指针消除每函数拷贝（`vim` 22.5 GB / `python` 58.4 GB） | 独立复审 `APPROVE`；`pcode_to_llvm.cfg`/`native_analysis.facts`/`native_linker` 3/3 PASS |
| `bdd9a12` | 零 IR 性能/内存优化 | `Analyzer::solveFunction` 仅从入口块起跑工作队列、非入口块 `In` 全字段（含 `EntryCopies`/`ConsumedLocals` `samePtrSet`）未变跳过 `transferBlock`、返回前释放无用 `flow.Out` | 一轮复审拦下 `EntryCopies`/`ConsumedLocals` 遗漏并修复；二轮复审 `APPROVE`；3 个 register 单测二进制（237 项）全 PASS |
| `b47413a` | 零 IR 性能优化 | `Analyzer` 按函数缓存 `nativeFrameOrigin`（`FrameOriginCache`），消除 `python` 8.70%–11.56% CPU 热点 | 独立复审 `APPROVE`；3 个 register 单测二进制全 PASS |

---

## 6. 待人工拍板 / 架构审批条目（已同步登记 `worktrees/messages.md`）

### 6.1 内部函数全寄存器多返回槽与未使用返回字段裁剪（`vim` 58k 主放大器、`python` 3,712 / 76.5% `unobserved`）
- **根因**：`emitLocalExitAnchors`（`use_live_out_facts=false`）为所有 `MayBeDefined` 寄存器发出口锚点，`shapeForInternalFunction` 允许 caller-saved 寄存器进入返回 struct，导致 `vim` 2,207/4,618 个内部函数返回多字段 struct（`FUN_53561` 11 字段、`FUN_82d00` 9 字段，汇编均只返 EAX），`python` 57 个函数含 214 个从未被 caller `extractvalue` 的死返回字段（直接造成 3,712/4,850 = 76.5% `unobserved`）。
- **需拍板**：是否审批在 Phase 2/3 新增“未使用返回字段裁剪”或评估切换 `use_live_out_facts=true`（涉及 `Arch2.md` 分析/接口语义，需大面 sem-equiv 回归验证）。

### 6.2 间接调用接口过参数化与假 RSI 实参/返回槽跨函数传播（`ffmpeg-libavfilter` F3 ~2,027 reads / 42.8%）
- **根因**：`addIndirectCallsiteShapes` 将 forwarded-entry `RSI` 与 loaded `RDX` 当间接调用实参并把 `RSI/R10` 纳入返回槽（如 `FUN_620250` 真实 vtable getter 只读 `RDI`），假参数沿调用图放大（Top 7 indirect hints 覆盖 2,566 聚合读）。
- **需拍板**：是否审批调整间接调用输入/输出证据收集语义（涉及 `Arch2.md` Phase 1/2/3 接口边界）。

### 6.3 路径相关性 / 内存等价丢失导致非 ABI 临时寄存器升格为形参/返回槽（`ffmpeg-libavcodec` C1 496 reads / 66.8%）
- **根因**：典型 `FUN_2225b0` 对 `*(rdi+36)` 两次 load 之间缺少内存等价/路径相关性，不可行路径上未定义临时 `R10` 成为 entry gap read，随后升格为第 7 形参/第 2 返回槽沿 5+ 函数链扩散（与 C9 `prime_p` 同源）。
- **需拍板**：是否审批在 Phase 1/2 引入有界内存等价/路径可行性或非 ABI caller-saved 寄存器升格约束。

### 6.4 `d81b684` `NativeStackPadSlot` 保守 live-value 护栏（coreutils full-clean +960 reads）
- **根因**：A4 查明 `355→1300` 的 +960 全部来自 `d81b684` 新增的 `padStoreCarriesLiveValue()` 护栏将内存 load 值的 callsite pad push 判为 `pad_defs_nonpush` 跳过消除（15 个 coreutils case）。
- **需拍板**：维持当前保守 `1300 reads` 作为 full-clean 基线，还是审批设计更精确的 padding don't-care 判定规则以回收这 +960 reads。

### 6.5 跨 allocator/ASLR 的 IR 顺序非确定性（全局常量声明、并行 `extractvalue`、`coalesced_ssa` 后缀）
- **现象**：宿主机 `fortune`/`vim`/`python` 实测确认，glibc vs jemalloc 产出的 `out.ll` 语义与 `metrics.json` 全指标完全一致、总行数完全一致，但受指针哈希容器遍历序影响存在纯顺序与编号差异。
- **需拍板**：是否立项统一将 `NativeRodataMaterialize`、`NativeRegisterInterfaceRewrite`、`coalesced_ssa` 处的指针哈希容器改为有序容器（如 `MapVector`/`SetVector`）以恢复跨运行逐字节确定性，还是暂保持 `verify.ok + metrics + 行数一致` 的校验口径。

---

## 7. `vim` 在 `bdd9a12` 上的实测收益（`fa11fa5` → `bdd9a12`，glibc malloc）

| 指标 | `fa11fa5` 基线 | `bdd9a12` 实测 | 变化 |
|---|---:|---:|---:|
| **Peak RSS** | `7,881.3 MiB` (`8,070,452 KB`) | **`3,731.1 MiB`** (`3,820,688 KB`) | **`-52.7%` (`-4,150 MiB`, 2.11× 压降)** |
| **Residual reads** | `58,977` | **`38,602`** | **`-20,375` (`-34.5%`)** |
| 其中 `RAX` reads | `22,218` | **`478`** | **`-21,740` (`-97.8%`)** |
| `control` / `intrinsic` / `vararg` sinks | `21,774` / `4,034` / `15,748` | **`8,796` / `102` / `8,377`** | `-59.6%` / `-97.5%` / `-46.8%` |
| Wall time（注：容器内叠加 24-worker `clang22` CPU 争抢） | `822.7 s` | **`773.3 s`** | `-6.0%`（无争抢下预计降幅更大，且尚不含 `b47413a`） |
| LLVM 22 `llvm-as` + `opt -passes=verify` | OK | **OK** | 通过 |

> 说明：剩余 `38,602` reads 几乎全部是 `R9=9736`/`ZMM1=8745`/`R8=3985`/`R11=3801`/`R10=3482`/`RSI=2419`/`RCX=2043`/`ZMM0=1944`/`RDI=1642`，与 §6.1 登记的“内部函数全寄存器多返回槽 + `emitLocalExitAnchors`”架构审批条目 100% 吻合。

---

## 8. 后续待回填项

- `clang22` 428 全量 `sem-equiv` 最终汇总与 16 NEQ 收敛对比：后台运行中（`20261224-clean-clang22-all107-sem-equiv-fa11fa5`）
- 宿主机 `ffmpeg-libavcodec`、`ffmpeg-libavfilter` 错峰 profiling：待 `clang22` `sem-equiv` 结束后单件执行
