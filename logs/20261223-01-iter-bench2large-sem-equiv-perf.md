# 2026-12-23 迭代记录：71ad9c8 全量复验、bench2-large 18 件拓展、C9 根因调研与性能优化

## 用户原始 Prompt（摘要）
> 1. **A1**：在最新 `main`（`71ad9c8`）重建 `notdec-native-llvm` 并生成不可变快照；刷新三套静态基准（x86_64 `gcc13` 428 / AArch64 106 / MSVC x64 165），更新 `runs/latest` 与 `PROGRESS.md`。
> 2. **A2**：新建干净全量 `clang22` 428 Alive2 语义等价 run（主口径无 hints、默认 `unroll=2`），保留历史 run，更新 `runs/latest-clang22` 与 `PROGRESS.md`；与 `4cca985` 的 34 NEQ 做逐函数对比，核验 21 处收敛、检查零回归（含 `ERROR +59` / `SKIP -74` 来源核查），新暴露项按流程分诊/修复。
> 3. **B3**：使用已有 `bench2-large` 资产（18 件大二进制），现场生成并缓存缺失 ddisasm GTIRB，跑一次全量 large 基准，汇报每 case verify/reads/unknown/耗时与 Top 慢点，修简单明确缺陷、记录复杂项。
> 4. **B4**：只读调查 C9 拆分后的第一步：`Os/factor::prime_p` 为何多出第 2 返回槽，给出精确根因与结论（涉及算法/分析步骤的走 `messages.md`）。
> 5. **C5**：对耗时最长环节做 profiling（`bench2-large` 大件 ddisasm/lift/audit 与 `clang22` sem-equiv 耗时分布），低风险不改算法/oracle 口径的优化走“独立只读复审 → APPROVE → 合流”并做前后对比；涉及算法/oracle 口径的写入规划并登记 `worktrees/messages.md`。

---

## 一、A1：`main` (`71ad9c8`) 快照与三套静态基准刷新（699/699 零回归）

- **不可变快照**：`/tmp/notdec-native-llvm-71ad9c8`（`615,900,856` B，SHA-256 `1a06be9993c772d3f23a3939f1885af3d5d34e5796999de56168a434cc14649b`）。
- **已更新**：`runs/latest -> 20261223-clean-gcc13-all107-71ad9c8` 与 `/sn640/NotDec-bin2llvm-Bench/PROGRESS.md`。

| 基准 | Run ID | wall(s) | cases | verify_ok | unknown | 0-read | total_reads | unobserved | 与 `4cca985` 对比 |
|---|---|---:|---:|---:|---:|---:|---:|---:|---|
| x86_64 `gcc13` | `20261223-clean-gcc13-all107-71ad9c8` | 32.88 | 428 | 428 | 0 | 400/428 | 355 | 0 | 0 case 变化，零回归 |
| AArch64 | `20261223-clean-aarch64-all106-71ad9c8` | 28.66 | 106 | 106 | 0 | 91/106 | 25 | 0 | 0 case 变化，零回归 |
| MSVC x64 | `20261223-clean-msvc2022-x64-all55-71ad9c8` | 8.47 | 165 | 165 | 0 | 159/165 | 8 | 0 | 0 case 变化，零回归 |

---

## 二、A2：干净全量 `clang22` 428 Alive2 语义等价基准与回归收口

- **Run ID**：`20261223-clean-clang22-all107-sem-equiv-71ad9c8`（`428/428` cases OK，`verify_fail=0`；已更新 `runs/latest-clang22` 与 `PROGRESS.md`；保留历史 `de452b0`/`e29577a`/`4cca985`/`2f52fc5`）。
- 完整逐函数对比：`/tmp/clang22-71ad9c8-vs-4cca985-triage.md`；完整 5×5 状态转移矩阵：`/tmp/clang22-71ad9c8-error-skip-delta.md`。

### 2.1 完整 5×5 状态转移矩阵（`4cca985` → `71ad9c8`，28,226 函数 1-to-1 匹配）

| 旧 \ 新 | EQ | NEQ | TIMEOUT | ERROR | SKIP | 旧合计 |
|---|---:|---:|---:|---:|---:|---:|
| **EQ** | 12,522 | **3** | 51 | **0** | 0 | 12,576 |
| **NEQ** | 20 | 13 | 1 | 0 | 0 | 34 |
| **TIMEOUT** | 73 | 0 | 14,125 | 0 | 1 | 14,199 |
| **ERROR** | 0 | 0 | 0 | 292 | 0 | 292 |
| **SKIP** | 0 | 0 | 16 | **59** | 1,050 | 1,125 |
| **新合计** | **12,615** (+39) | **16** (-18) | **14,193** (-6) | **351** (+59) | **1,051** (-74) | **28,226** |

### 2.2 旧 34 NEQ 去向（目标 21 处 100% 收敛）
- **R4 (`filemodestring`)**：12/12 EQ；
- **R5 (`careadlinkat`)**：1/1 EQ；
- **N1 (`chroot::umaxtostr`)**：3/3 EQ；
- **C7 (`secure_zero_memory`)**：2/2 EQ；
- **C8 (`screen_columns` / `date_relative`)**：3/3 非 NEQ（2 EQ + `O0/stty::screen_columns` TIMEOUT）；
- **旧 NEQ 剩余精确 13 处**：路线 B 10 处（`O0/od::print_*` ×7 + `O2/O3/Os du::call_addfn` ×3）+ C9 3 处（`O2/O3/Os factor::factor_using_pollard_rho`）。

### 2.3 `ERROR +59` 与 `SKIP -74` 来源核查（正常解禁转移，零回归）
- **`EQ → ERROR = 0`、`TIMEOUT → ERROR = 0`、`NEQ → ERROR = 0`**，旧 292 条 ERROR 原样保留（160 `alive_crash` + 132 `x86_fp80`）。
- 全部 **+59 ERROR** 均为 **`SKIP(verify_failed_all_levels(base)) → ERROR(Unsupported type: x86_fp80)`**，且 100% 为 `vasnprintf`（O0:11 / O2:16 / O3:16 / Os:16）；另 16 条 `SKIP → TIMEOUT` 为 `cp/df/stat` 含 `@RSP` 函数（另有 1 条 `Os/comm::compare_files` `TIMEOUT → SKIP`，净变化 `-75 + 1 = -74`）。
- 原因：`canonicalize.py` 修复使这 75 个此前在 base verify 门禁被 SKIP 的函数首次通过 canonicalize 送入 Alive2，暴露出 Alive2 原生不支持 `x86_fp80`，属于评估面扩大的正常转移，非语义回归。

### 2.4 3 处新回归（N4：`O2/df::umaxtostr`、`Os/df::umaxtostr`、`Os/sort::uinttostr`）定位与修复合流（`e9c31e7`）
- **根因**：`525b8de` 在 `lib/passes/register/RegisterEliminationModel.cpp:666-700, 954-956` 引入的 `loadIsHoistableWithinBlock` 无条件拒绝任意 `mayReadOrWriteMemory()`，导致 merge 块中 `load(phi ptr @R14, @R15)` 之前存在对**不相交寄存器全局**（如 `@RDI/@RSI/@RDX`）的 `store` 时被跳过规范化，局部 SSA 随后删掉 `@R14/@R15` 写并将 callee 返回值错剪为 `void`（Alive2 报 `value_mismatch_counterexample`）。
- **修复**（commit `e9c31e7`，经独立只读 `dsh` 复审 **APPROVE** 线性合流）：为 `allDirectRegisterGlobals == true` 新增 `loadIsHoistableWithinBlockForRegisterPhi`，放行非 atomic/非 volatile `LoadInst` 与目标为不相交直接寄存器全局的 `StoreInst`（仍严格拒绝 `CallBase`/`fence`/atomic/volatile/未知指针 store/冲突 incoming store/trap/mayThrow）；`mixed` PHI 完全保留原保守护栏。
- **验收**：`native_register_localssa_test` 54/54 pass、`native_register_interface_test` 122/122 pass；定向 Alive2 复验 **3/3 回归恢复 `i64` 返回且 EQ**（`O2/df::umaxtostr` 0.502s、`Os/df::umaxtostr` 0.517s、`Os/sort::uinttostr` 0.313s），且 N1 `O2/O3/Os chroot::umaxtostr` **3/3 保持 EQ**。

---

## 三、B3：`bench2-large` 18 件大二进制基准与 `ffmpeg-libswscale` 崩溃修复

- **Run ID**：`20261223-bench2large-all18-71ad9c8`（详报 `/tmp/bench2large-71ad9c8-report.md`，全部新生成 GTIRB 已缓存至 `snapshots/bench2-large/`）。
- **基线（`71ad9c8`）结果**：**15/18 `verify_ok=True`**（含 `python` 9.0M / `vim` 4.1M / `ffmpeg-libavformat` 2.8M / `wolfssl` 2.0M / `tmux` 1.1M）、**5 个 0-read**（`fortune`/`php-calendar`/`php-sockets`/`vsftpd`/`wrk`）、**14/15 `unknown=0`**（仅 `python` `FUN_39d530` 有 3 条 unknown）。

| Binary | Size (B) | Funcs | Verify | Status | Reads | Unk | Unobs | ddisasm (s) | lift (s) | audit (s) | Total (s) |
|---|---:|---:|---|---|---:|---:|---:|---:|---:|---:|---:|
| `ffmpeg-libavcodec` | 16,550,936 | — | false | `ddisasm_fail` (-9 OOM) | — | — | — | 1737.9 | — | — | 1737.9 |
| `ffmpeg-libavfilter` | 13,549,208 | — | false | `timeout` (1800s ddisasm) | — | — | — | 1802.1 | — | — | 1802.1 |
| `python` | 9,056,904 | 6,920 | true | ok | 4,850 | 3 | 3,712 | 456.4 | 343.0 | 5.0 | 806.8 |
| `vim` | 4,126,480 | 4,618 | true | ok | 58,977 | 0 | 707 | 227.2 | 492.1 | **500.2** | 1222.8 |
| `ffmpeg-libavformat` | 2,844,824 | 2,882 | true | ok | 556 | 0 | 29 | (cached) | 393.9 | 1.5 | 398.8 |
| `wolfssl` | 2,062,200 | 4,133 | true | ok | 1,226 | 0 | 299 | 175.6 | 81.0 | 0.5 | 82.4 |
| `tmux` | 1,102,608 | 1,283 | true | ok | 34 | 0 | 0 | 73.2 | 127.4 | 0.6 | 202.7 |
| `ffmpeg-libavutil` | 1,087,520 | 1,235 | true | ok | 82 | 0 | 0 | 64.7 | 234.3 | 0.4 | 300.7 |
| `ffmpeg-libswscale` | 636,920 | — | **false → true** | `lift_crash` → **已修 `ba13043`** | **106** | **0** | **0** | 47.0 | 40.9 | — | 89.8 |
| `memcached` | 262,344 | 236 | true | ok | 5 | 0 | 0 | 13.6 | 26.7 | 0.3 | 41.1 |
| `libuv` | 211,032 | 427 | true | ok | 2 | 0 | 0 | 9.4 | 15.1 | 0.2 | 25.0 |
| `php-ffi` | 178,440 | 260 | true | ok | 72 | 0 | 5 | 12.2 | 15.7 | 0.2 | 28.4 |
| `vsftpd` | 160,232 | 174 | true | ok | 0 | 0 | 0 | 8.3 | 10.7 | 0.1 | 19.3 |
| `ffmpeg-libswresample` | 133,112 | 139 | true | ok | 37 | 0 | 0 | 5.9 | 10.0 | 0.1 | 16.2 |
| `php-sockets` | 108,808 | 133 | true | ok | 0 | 0 | 0 | 3.9 | 5.6 | 0.1 | 9.7 |
| `wrk` | 80,760 | 87 | true | ok | 0 | 0 | 0 | 1.1 | 1.8 | 0.0 | 3.0 |
| `php-calendar` | 39,176 | 36 | true | ok | 0 | 0 | 0 | 0.7 | 1.3 | 0.0 | 2.1 |
| `fortune` | 30,952 | 12 | true | ok | 0 | 0 | 0 | 0.2 | 1.0 | 0.1 | 1.2 |

- **`ffmpeg-libswscale` `lift_crash`（SIGSEGV）定位与修复合流（`ba13043`）**：
  - **根因**：`lib/passes/register/RegisterSummaryFlow.cpp:725`（由 `2f74472` 引入）在跨位宽部分写拷贝（如 `sws_getDefaultFilter` 中 `movd %xmm2, %r15d`，源 `@ZMM2` 512-bit、目的 `@R15` 64-bit）时直接执行 `copyOrigin->Mask & writeMask`，因 `APInt` 位宽不匹配进入 `andAssignSlowCase` 触发 SIGSEGV。
  - **修复**（commit `ba13043`，独立只读 `dsh` 复审 **APPROVE** 线性合流）：在 `writeMask.getBitWidth() != 0 && copyOrigin->Mask.getBitWidth() != 0` 下先做 `copyOrigin->Mask.zextOrTrunc(writeMask.getBitWidth())` 归一化，补 512→64 与 64→512 双向单测（`native_register_summary_test` 49/49 pass）。
  - **验收**：`ffmpeg-libswscale` 从 `SIGSEGV (-11)` 恢复为 **lift 退出 0、LLVM 22 `verify OK`、`unknown=0`、`unobserved=0`、`reads=106`**（40.9s）。至此全部 16 个产出 GTIRB 的大件 100% `verify OK`。
- **复杂/超大件限制记录**：`ffmpeg-libavcodec` (16M) 与 `ffmpeg-libavfilter` (13M) 均卡在外部 `ddisasm` 阶段（`>1800s` 超时或并发 OOM -9），非 `notdec-native-llvm` 缺陷。

---

## 四、B4：C9 第一步只读调研——`Os/factor::prime_p` 多出第 2 返回槽（待架构审批）

- **结论**：`prime_p`（`FUN_47a2`）多出的第 2 返回槽是 **`RCX[0:32)`（`i32`）**，**非真实硬件寄存器复用**，而是 **Phase 1 位扫描零源伪依赖经 Phase 2 跨函数传播形成的闭合假活跃**。
- **精确因果链**：
  1. **根种子（Phase 1）**：`lib/core/PcodeLowererCfg.cpp:966-1002`（`lowerBitScan`）对 `bsf`/`bsr` 建模为 `select(isZero, oldDestination, newDestination)`。在 `prime2_p`（`0x36c0`）的 `0x373a: bsf rcx, [rsp+0xf8]` 路径上，支配分支已保证源 `n1 != 0`，但 Phase 2 不做路径可行性裁剪，将 `%RCX.entry` 记为 `MayUseEntry/EntryDemanded=0xFFFFFFFF`，使 `prime2_p` 凭空多出入口形参 `p:[RCX=32]`。
  2. **跨函数回流（Phase 2）**：`FUN_3fe1` 调用 `prime2_p` 处从前一次 `factor_using_pollard_rho`（`FUN_3c27`）的 `call_out` 喂 `RCX`，`lib/passes/register/NativeRegisterDemandAnalysis.cpp:6617-6665`（`processCallOut`）将 `RCX=32` 注入 `FUN_3c27` 的 `LiveOut`（`nonAbiFakeReturn` 护栏因环内 `prime_p` 对 `RCX` 有真实计算残留值 `%25 = mul ...` 未触发），进而沿 `FUN_3c27` 的 `exit` 节点回流至 `prime_p`（`FUN_47a2`），最终由 `RegisterSignatureSlots.cpp:906-974` 建成 `r:[RAX=8, RCX=32]`。
- **架构边界与候选路线（已登记 `worktrees/messages.md` 待审批）**：
  - **涉及 `Arch2.md` 分析语义**（Phase 1 BSF/BSR 零源语义建模 + Phase 2 非 ABI caller-saved 返回槽规则），绝不直接合流：
  - **路线 1（推荐，源头治理）**：在 Phase 1 / 局部规整中消除已由支配分支保证非零的 `bsf/bsr` 零源 `oldDestination` 依赖，或为位扫描零源未定义语义引入不污染跨函数入口活跃性的专门占位（严守“接口值 > 寄存器读 > unknown”与禁用 poison/undef 准则）。
  - **路线 2（防御性收紧 Phase 2）**：在 `NativeRegisterDemandAnalysis` 中对非 ABI caller-saved 返回槽增加真实非环消费者证明，或默认仅对 ABI 输出寄存器建返回槽（需评估对既有 699 静态基准的影响）。

---

## 五、C5：性能 Profiling、低风险优化落地与 B 类待决策方案

### 5.1 热点定位
1. **`clang22` 428 sem-equiv（`4cca985` 基线，总 wall `4h23m52s` = 15,832s，详报 `/tmp/profile-clang22/report.md`）**：
   - **Alive2 TIMEOUT**：占 Alive2 任务时间 **96.36%**（351,626 / 364,917 pair-s），折合 **~69.4% run wall（~3h03m）**。
   - **pre-Alive2（分析扫描 + canonicalize）**：占 `sem_equiv` wall **21.7%**（~55 min）。分析侧全量调用 **164 万次**子进程（`llvm-dis` 96 万 + `opt mem2reg,dce` 68 万），83.5% 为同一 `.bc` 重复扫描；canonicalize 内 `opt -passes=verify` 重复率 **52.5%–62.3%**（~18 万次可缓存消除）。
   - **外层调度 straggler**：字母序提交导致尾部 `Os/vdir` 独跑 551s，LPT 降序提交可省 **~507s（~8.4 min）**。
2. **`bench2-large` 大件（详报 `/tmp/bench2large-71ad9c8-report.md`）**：
   - **`--register-read-audit`（`vim` 500.2s，比 4.1M `vim` 整个 lift 492.1s 还慢！）**：解析与图构造仅 **4.45s**，其余 **495.8s（99.1%）** 全在 `RegisterReadProvenance.cpp:1230-1339` 对 58,977 条 read 逐条 `std::set`+`std::deque` 全图 BFS（560,841 节点）且无缓存重复扫描 `findNearestCallAfterStore`/`occurrence`。
   - **大件 lift stage 分布（`tmux` standalone 34.8s，peak RSS 1,192 MiB）**：`local-register-ssa` 占 **36.2% wall / 53.7% stage-only**（其中 `NativeRegisterSummary` 6.55s 占 53.9%、`builder` 3.35s 占 27.6%），`register-interface-rewrite` 占 **15.5% / 23.0%**，初始 decode/load 占 22.4%，其余 7 stage 合计 <2s。

### 5.2 已落地并通过独立只读复审 APPROVE 的低风险工程优化

| 优化项 | Commit / 位置 | 改动要点 | 实测前后对比与等价性校验 |
|---|---|---|---|
| **A1+A2+A3** | `30378b2` (`scripts/sem_equiv/{align,canonicalize}.py`) | 有界 LRU + single-flight 共享 GT `.bc` `llvm-dis` / `mem2reg,dce`；`opt -passes=verify` 内容哈希缓存（失败/超时绝不缓存）；热路径文本 helper memoize + regex 预编译 | `O2/stty` pre-Alive2 **114.5s → 69.9s (-39.0%)**，subprocess **4,616 → 1,109 (-76.0%)**；`O0/paste` **100.9s → 56.5s (-44.0%)**，subprocess **4,820 → 1,232 (-74.4%)**；366/366 与 481/481 产物 **SHA-256 逐字节 0 diff**；单测 171/171 pass |
| **A4** | `/sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py` | 外层 `dispatch_cases` 按二进制大小降序稳定 LPT 调度，保持 `run_meta.json` 与 `summarize_run.py` 输出顺序不变 | 模拟全量 428 run wall 省 **~507s (~8.4 min)**；`py_compile` 与端到端微测通过，独立复审 APPROVE |
| **RegisterReadProvenance SCC 位图** | `77adc42` (`lib/passes/register/RegisterReadProvenance.cpp`) | 预缓存 `StoreInst*` nearest call 与单遍 call occurrence；以迭代式 Tarjan SCC 凝缩 + 逆拓扑 `uint64` 位图传播替代逐 read 全图 BFS（`K > 8192` 回退至 generation-stamped vector） | `bench2-large/vim` audit **500.213s → 2.949s（169.6× 加速）**；`vim` 与 `python`（含 `BITMAP_LIMIT=0` 回退路径）输出与原版 **`cmp` 逐字节 0 diff**；单测 7/7 pass |

### 5.3 待决策的 B 类性能优化（涉及 oracle/timeout 口径，已登记 `worktrees/messages.md`）
- **B1（调整 `smt_to`/`wall_timeout`）**：预算减半（15s/30s → 7.5s/15s）预计省 ~35% run wall（~1h33m），但会把当前 287 个 >15s EQ（2.3%）与 32/34 个 >15s NEQ 判为 TIMEOUT。
- **B2（廉价语法预检跳过 Alive2）**：无零误杀阈值（`instr>=25` 覆盖 91.1% TIMEOUT 时间但错杀 1,747 个 EQ）。
- **B3（调整 canonicalize/Alive2 unroll 参数）**：91.6% TIMEOUT 函数无环，单改 unroll 收益有限且改 oracle 口径。
- **B4（跨 case 复用等价 canonical pair 的 Alive2 结果）**：Top 50 唯一函数名占 TIMEOUT 时间 56.5%（14,199 实例 / 1,294 唯一名），按完整 canonical GT+lifted IR 文本 hash 跨 case 去重潜力极大，但需拍板是否允许在 benchmark 口径下启用跨 case 确定性结果缓存（含 TIMEOUT 缓存策略）。
- **B5（后续 C++ lift 深度提速方向）**：`tmux` profiling 显示 `NativeRegisterSummary`（53.9%）与 `local-register-ssa builder`（27.6%）占大件 lift 核心耗时，后续可单独立项对 `NativeRegisterSummary` 做热点采样与纯数据结构优化。

---

## 六、阶段二：B5 大件 Lift 纯数据结构优化与 `bench2-large` 超大件突破（2026-12-24）

### 6.1 `bench2-large` 超大件 `ddisasm` 排查（非外部工具限制）与 runner 增强
- **排查结论**：`ffmpeg-libavfilter` (13.5M) 与 `ffmpeg-libavcodec` (16.5M) 此前失败并非外部 `ddisasm` 限制，而是 `run_bench2_large_bench.py` 硬编码 `--threads 1` 且此前并发叠加触发 40G 容器 OOM。
- **单件 `--threads 4` 受控实测**（内存相对 `--threads 1` 仅增加 **+1.0%**，compute 提速 **1.8–1.9×**，`gtirb-pprinter` 汇编输出逐字节一致）：
  - **`ffmpeg-libavfilter` (13.5M)**：**666.0s**，峰值 RSS **15.49 GiB**，成功产出 176.3 MiB 有效 GTIRB；
  - **`ffmpeg-libavcodec` (16.5M)**：**408.7s**，峰值 RSS **18.43 GiB**，成功产出 147.8 MiB 有效 GTIRB；
  - 两个 GTIRB 已归档缓存至 `/sn640/NotDec-bin2llvm-Bench/snapshots/bench2-large/`（**18/18 全部大件现已具备 GTIRB 缓存**）。
  - 注：`ffmpeg-libavfilter` 的单线程 `notdec-native-llvm` lift 超过 900s（900s 时 RSS 仅 1.81 GiB，正常持续运行无崩溃），后续可用更大超时预算或配合 B5 提速后全量复跑。
- **Runner 改进（`/sn640/NotDec-bin2llvm-Bench/scripts/run_bench2_large_bench.py`）**：新增 `--ddisasm-threads`（默认 `4`），并在缺少 `/usr/bin/time` 时通过 `/proc/<pid>/status` `VmHWM` 后台采样线程补齐 `ddisasm` 与 lift 峰值 RSS 采集（`fortune` 实测 `ddisasm_threads=4`、`max_rss_kb=88456`）。

### 6.2 `bench2-large/python` 唯一 3 条 `notdec.unknown` 分诊结论
- `FUN_39d530`（`python_hashlib_Hacl_Hash_SHA3_update`）中的 3 条 `notdec.unknown`（`poison_phi_incoming=2`、`poison_terminator_value=1`）全部落在 `rate == 0` 后的不可达除零陷阱死路径（`39db2c: div %ebx`，前序 `39d5bc: div %rbx` 及全非零 rate 表保证可达路径 `rate != 0`）。
- 局部 SSA 正确合并了 `%EBX` 值，LLVM 22 `InstCombine` 依据支配条件 `rate == 0` 将 `udiv/urem` 合法折叠为 `poison`，`NativeRegisterFinalCleanup` 按既有策略将其替换为 `notdec.unknown`。**非 lifter 缺陷，归档为死/陷阱路径 UB 表示边界，无需补丁。**

### 6.3 B5 大件 Lift 热点剖析与 4 项纯数据结构优化合流（零算法改动、输出 IR 逐字节一致）
- **Profiling 方法**：500Hz `SIGPROF` + `backtrace` 采样（详报 `/tmp/profile-lift/report.md`），在 `bench2-large/tmux` 与 `ffmpeg-libavutil` 快照上锁定 `local-register-ssa`（`summary` + `builder`）与 `register-demand-analysis` 核心纯数据结构热点。
- **4 项已通过独立只读复审 `APPROVE` 并线性 `ff-only` 合流至 `main` 的优化**：

| 序号 | Commit | 模块 / 优化要点 | 实测前后对比（clean 快照隔离） | 等价性校验 |
|---:|---|---|---|---|
| 1 | `10c3856` | `FunctionBuilderRanges.cpp` / `FunctionBuilderSsa.cpp`：用双向交替 `ilist` 步进 `sameBlockComesBefore` 替代 `Instruction::comesBefore`，彻底消除大基本块反复触发 `BasicBlock::renumberInstructions()` | `ffmpeg-libavutil` `builder` **5.145s → 2.985s (-42.0%)**；`tmux` `builder` **3.095s → 2.920s (-5.7%)** | `ffmpeg`/`tmux` `.ll` SHA-256 **逐字节 0 diff**，`localssa_test` 全绿 |
| 2 | `bbd106a` | `RegisterSummary*.{h,cpp}`：`Analyzer::entryValueOrigin` 空表早退 + 非指针跳过 `stripPointerCasts` + 全局单调 `ValueOriginsVersion` 驱动的迭代 DFS 记忆化 | `ffmpeg-libavutil` `summary` **8.42s → 5.25s (-37.6%)**，`lrssa total` **25.13s → 21.64s (-13.9%)** | `ffmpeg`/`tmux` `.ll` SHA-256 **逐字节 0 diff**，`summary_test` 60/60 pass |
| 3 | `4f8e426` | `NativeRegisterDemandAnalysis.cpp`：`indexFrameAccesses` 帧访问索引化（`FramePtrToInts`/`FrameLoads` 含 `HasUnresolvedLoad`）+ per-block 可达性位图缓存 + `isProvenCalleeSavedFrameStore` / `provenPreservedCalleeSavedGlobal` 记忆化 | `tmux` `register-demand-analysis` **1.20s → 0.80s (-33.3%)**（rewrite stage **3.06s → 2.72s, -11.1%**）；`ffmpeg-libavutil` demand **1.08s → 0.76s (-29.6%)** | `tmux`/`ffmpeg` `.ll` SHA-256 **逐字节 0 diff**，`demand_test` 全绿 |
| 4 | `367a3c6` | `RegisterSummary*.{h,cpp}`：`State` 热容器 `std::map`/`std::set` 换标准 `llvm::DenseMap`/`llvm::SmallPtrSet` + `joinState` 消除 `originGlobals` 临时 set 与默认 `Cell`/`RegisterOriginBits` 构造 + `solveFunction`/`collectExternalCallsiteEvidence` 跳过无用拷贝 | **叠加（1+2+4）相对初始基线**：`ffmpeg-libavutil` `summary` **8.42s → 3.76s (-55.3%，2.24×)**，`lrssa total` **25.13s → 17.09s (-32.0%)**；`tmux` `summary` **5.14s → 3.52s (-31.5%)**，`lrssa total` **10.30s → 8.22s (-20.2%)** | `tmux`/`ffmpeg` 完整 `.ll` 与基线 **逐字节 0 diff**，LLVM 22 `verify OK`，`summary_test` 全绿 |

---

## 七、阶段三：B5 候选 4 合流、`ffmpeg-libavcodec` 支配修复与 `bench2-large` 18/18 满贯（2026-12-24）

### 7.1 B5 候选 4 合流（`233f777`，全部 5/5 B5 纯数据结构优化收口）
- **Commit**：`233f777`（`perf(local-ssa): use block-tiered DenseMaps, reuse DominatorTree, and cache plannedRangesCovering`，独立只读复审拦下并修复 `FunctionBuilderSsa.cpp:487-491` `RangeLossCauses` DenseMap 迭代器失效后获 **APPROVE** 线性合流）。
- **实测效果（clean 快照）**：
  - `tmux` `builder`：**3.00s → 1.65s (-45.0%)**，`local-register-ssa total` **8.48s → 7.22s (-15.0%)**；
  - `ffmpeg-libavutil` `builder`：**2.87s → 1.86s (-35.2%，相对初始 5.47s 累计 2.94× 加速)**；
  - `tmux` 与 `ffmpeg-libavutil` 完整输出 `.ll` 与基线 **SHA-256 逐字节 0 diff**，LLVM 22 `verify OK`。

### 7.2 `ffmpeg-libavcodec` 支配错误定位与修复合流（`dc0c8a3`）
- **现象**：16.5M `ffmpeg-libavcodec` 在 `5765f61` 下 `local-register-ssa` 报 15 条 `Instruction does not dominate all uses!`，全部集中在单函数 `@FUN_5e2220`。
- **根因（既有缺陷，由 `70dfbef` 引入，非 B5 引入）**：`lib/passes/register/NativeLocalRegisterSSA.cpp:903-977`（`correlatedApplyThreading`）对 `S → D1 → DA` 执行 jump-threading 时未检查 `takenBB`（`DA`）沿后继会回边到达 `chainSet`（`D1`），将原本仅由 `D1` 支配的单前驱循环体 `DA` 变成多入口不可约环，破坏了 `D1` 内自引用/环路 PHI 的支配关系（单函数 `/tmp/triage-libavcodec/fn_pre.ll` 在 `71ad9c8` 与 `5765f61` 上均秒级复现一致的 16 条报错）。
- **修复**：`dc0c8a3`（独立只读复审 **APPROVE** 线性合流）在 `correlatedApplyThreading` 开头增加迭代 BFS 守卫——若 `takenBB` 沿后继可达 `chainSet` 则拒绝线程化（对 DAG 正向线程化零误杀），补回边自引用 PHI 回归单测（`native_register_localssa_test` 全绿），`/tmp/triage-libavcodec/fn_pre.ll` 由 exit 1 恢复 **exit 0 + LLVM 22 `verify OK` (0.169s)**。

### 7.3 `bench2-large` 18/18 满贯 `verify OK` 与 B5 端到端前后对比
- **最终合并 Run**：`runs/20261224-bench2large-all18-dc0c8a3`（快照 `/tmp/notdec-native-llvm-dc0c8a3` + `5765f61` 17 件；已刷新 [PROGRESS.md](file:///sn640/NotDec-bin2llvm-Bench/PROGRESS.md) 的 `## bench2-large` 章节，`gcc13` 与 `clang22` 章节逐字节不变；详报 `/tmp/bench2large-dc0c8a3-report.md`）。
- **最终 18/18 满贯汇总**：
  - **`verify_ok`**：**18/18（100% 满贯，全部 `error_class=ok`）**；
  - **0-read**：**5/18**（`fortune`、`php-calendar`、`php-sockets`、`vsftpd`、`wrk`）；
  - **`unknown`**：全 18 件仅 **5 条**（`python` 3 条不可达除零死路径 + `ffmpeg-libavcodec` 2 条 `poison_terminator_value`），其余 **16/18 均为 `unknown=0`**；
  - **两大超大规模库实测指标**：
    - **`ffmpeg-libavcodec` (16.5M)**：**11,278 函数**、252,695 blocks、**3,612,849 指令**，`verify_ok=true`，`reads=742`，`unobserved=0`，`unknown=2`，`lift=859.8s`，`audit=3.59s`，峰值 RSS `24.28 GiB`；
    - **`ffmpeg-libavfilter` (13.5M)**：**10,497 函数**、260,622 blocks、**2,338,200 指令**，`verify_ok=true`，`reads=4,741`，`unobserved=34`，**`unknown=0`**，`lift=1,564.5s`，`audit=2.56s`，峰值 RSS `24.35 GiB`。
- **B5 + `77adc42` 端到端总提速（旧 15 成功 case，`71ad9c8 → 5765f61`）**：
  - **lift 合计**：`1,759.5s → 945.1s`（**-46.3%**，其中 `tmux` `-77.7%`、`ffmpeg-libavutil` `-77.6%`、`ffmpeg-libavformat` `-75.4%`、`vim` `-20.1%`、`python` `-19.5%`）；
  - **audit 合计**：`509.3s → 8.3s`（**-98.4%**，`vim` `500.2s → 2.18s` = **230× 加速**）；
  - **端到端 `case_wall`**：`3,160.2s → 962.9s`（**-69.5%**）。

---

## 八、阶段四：两项待决策事项审批落地（C9 路线 1a 与 sem-equiv B4/B1 并行实施与合流，2026-12-24）

用户确认按推荐方案推进 `worktrees/messages.md` 中的两项决策，由 Reviewer 编排两路独立 worktree 并行委派 `dsh` 实施、二次审计、独立只读 `dsh` 复审 `APPROVE` 并线性 `ff-only` 合流至 `main`，已清空 `worktrees/messages.md` 中对应待决项：

| 项目 | Commit / 位置 | 改动要点 | 复审拦截与加固 | 验收结果 |
|---|---|---|---|---|
| **sem-equiv B4 跨 case 缓存 + B1 `--fast-timeout`** | `2601431`（`scripts/sem_equiv/{verify_alive2,report}.py`、`scripts/native-sem-equiv-verify.py`、`tests/sem_equiv_verify_alive2_test.py`；配套更新 `/sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py`） | 实现单次 run 内（`<run_dir>/alive2_cache/<key[:2]>/<key>.json`）无锁原子分桶 canonical pair 缓存（含 `TIMEOUT`，拒缓 `alive_invocation_failed`），默认在 `run_coreutils_bench.py --sem-equiv` 开启并提供 `--no-sem-equiv-cache`；新增非默认 `--fast-timeout`（`7500ms / 15s`，主口径默认 `15000ms / 30s` 100% 不变） | 独立只读复审拦下并修复：`run_coreutils_bench.py` `--sem-equiv-smt-to` 默认改 `None` 使 `--sem-equiv-fast-timeout --sem-equiv-smt-to 15000` 保留显式 15000；`--no-sem-equiv-cache` 透传 `--alive2-cache-dir ""` 阻断 `SEM_EQUIV_ALIVE2_CACHE_DIR` 绕过；缓存键改独立 `gt_sha256`/`lifted_sha256` JSON header；二轮复审 **APPROVE** | `tests/sem_equiv_verify_alive2_test.py` **18/18 PASS**，`tests/sem_equiv_canonicalize_test.py` **171/171 PASS**，`py_compile` 全过 |
| **C9 路线 1a：支配条件驱动位扫描零源守卫化简** | `187ee71`（`lib/passes/register/NativeLocalRegisterSSA.cpp`、`tests/native_register_localssa_test.cpp`） | 在 `runLocalSimplification` 中新增 `simplifyDominatedBitscanZeroGuards`，沿 `DominatorTree` 收集单前驱条件分支边事实（含 `add/sub` 模运算精确反解与有界深度求值），仅替换已证条件恒定为常量的 `select(icmp eq/ne X, 0, old, new)`，彻底消除 `Os/factor::prime2_p` 对 `%RCX.entry` 的假活跃 | 独立只读复审拦下无候选 `select` 时无条件构造 `DominatorTree`（改为先筛选候选、为空立即返回，并加 `kMaxDomWalkDepth = 64` 上限）；Reviewer 二次审计拦下 `Candidate::subject` 缓存潜在悬垂指针（改为只存 `SelectInst*` 每轮重读条件）；二轮复审 **APPROVE** | `native_register_localssa_test` **61/61 PASS**（含 5 项新增正/负例与共享 `cmp`/循环头测试） |
