# C2-5a 跳表 switch 索引化计划

## 用户原始 Prompt

> You are implementing Ticket C2-5a in `/sn640/NotDec/external/NotDec-bin2llvm/worktrees/NotDec-bin2llvm3` (branch `feat-c2-5a-jumptable-switch-index`).
>
> First, check `/sn640/NotDec/external/NotDec-bin2llvm/AGENTS.md` to follow all repo conventions.
>
> Goal: Recover direct index-based `switch` instructions from `.rodata` jump-table `switch` instructions in lifted native LLVM IR!
> For example, in `fortune` (`main::bb_2866` + `bb_2872`):
> ```llvm
> bb_2866:
>   %3 = add i32 %1, -120
>   %4 = icmp ult i32 %3, -23          ; equivalent to (%1 - 97) >= 23 (unsigned)
>   br i1 %4, label %bb_2efe, label %bb_2872
> bb_2872:
>   %idx = add nsw i32 %1, -97
>   %idx64 = zext i32 %idx to i64
>   %off = shl nuw nsw i64 %idx64, 2
>   %addr = add nuw nsw i64 %off, 25560
>   %ptr = inttoptr i64 %addr to ptr
>   %val = load i32, ptr %ptr, align 1
>   switch i32 %val, label %native_indirect_default_2872 [
>     i32 -15196, label %bb_287c
>     ...
>   ]
> ```
> Instead of switching on the loaded relative offset `%val` (`-15196`, `-15186`, ...), rewrite the `switch` to switch DIRECTLY on `%1` (with cases `97` (`'a'`), `99` (`'c'`), `101` (`'e'`), `102` (`'f'`), ..., `119` (`'w'`), mapping each index `k` in `[0, N)` through `table[k]` to the matching case destination or default), and clean up the dead jump-table `load`/`inttoptr`/`add`/`shl`/`zext` instructions!
>
> Instructions:
> 1. Inspect `lib/core/PcodeLowererCfg.cpp` (around line 1271) and `lib/passes/rodata/NativeRodataMaterialize.cpp` + `lib/core/NativePipeline.cpp` to understand how jump-table `switch`es are built and where late `.rodata`-backed passes run.
> 2. Implement a clean, sound transformation (either as a dedicated helper/pass invoked right before `rodata-materialize` in `NativePipeline.cpp`, or inside a dedicated `NativeJumpTableSwitchIndex` pass wired into `NativePipelineSpec` / `NativePipeline`):
>    - Match `SwitchInst` whose condition is `load i32` or `load i64` (non-volatile, non-atomic) from `inttoptr (add (shl/mul (zext/sext %idx), stride), TableVA)` (handling commutative `add`, `mul %idx, 4/8` or `shl %idx, 2/3`, `zext`/`sext` or direct `i64` `%idx`, and optional `add %baseVal, -Base` on `%idx`).
>    - Verify `TableVA` is in a non-relocated read-only segment via `NativeAddressResolver::readReadOnlyConstantBytes`.
>    - Determine the exact provable upper bound `N` (`0 <= idx < N`, capped e.g. at `<= 4096`) from a dominating predecessor branch condition (e.g. `br (icmp ult/ule %idx, Bound), label %inbounds, label %out` OR `br (icmp ugt/uge %idx, Bound), label %out, label %inbounds` OR the InstCombine-folded pattern `add %baseVal, -(Base + N); icmp ult ..., -N` where `Base` matches `%idx = add %baseVal, -Base`!).
>      - **CRITICAL soundness check**: Verify algebraically that on the edge reaching the `SwitchInst` block, `0 <= idx < N` holds for ALL possible values of `%baseVal` (including wraparound!). For example:
>        - If `%3 = add i32 %x, C1` and `%4 = icmp ult i32 %3, C2` branches to `%switchBB` on the **false** edge (`!ult` = `uge`), then `(uint32_t)(%x + C1) >= C2` iff `(uint32_t)(%x + C1 - C2) < (0 - C2)` = `N`! Check `C1 - C2 == -Base` (mod 2^W) and `N = (uint32_t)(0 - C2)`! In `fortune`: `C1 = -120`, `C2 = -23`, so `C1 - C2 = -97 = -Base` and `N = 0 - (-23) = 23`! So `%x - 97 < 23` holds EXACTLY iff `%4` is false!
>        - Also support standard `icmp ule %idx, N-1` (true edge) / `icmp ult %idx, N` (true edge) / `icmp ugt %idx, N-1` (false edge) / `icmp uge %idx, N` (false edge).
>    - Read all `N` entries `table[0..N-1]` from `TableVA + k * stride` via `readReadOnlyConstantBytes` (bail out if any entry is out of read-only bounds or overlaps a relocated slot!).
>    - Build a map from loaded `APInt` entry value -> destination `BasicBlock *` from the original `SwitchInst` cases (defaulting to `SI->getDefaultDest()` if not in cases).
>    - Also check that if multiple indices map to the same destination (e.g. `bb_2efe` for invalid option chars `'b'`, `'d'`, `'g'`, ...), or if the most frequent destination is `default`, we keep `SI->getDefaultDest()` (or the original out-of-bounds target if identical) and add cases for every `k in [0, N)` whose destination != default (or map `Base + k` directly when switching on `%baseVal`!).
>    - Replace `SI`'s condition with `%baseVal` (if `%idx = add %baseVal, -Base` and `Base + k` fits without ambiguity in `%baseVal`'s type) or `%idx` otherwise, rebuild the `SwitchInst` cases, preserve PHI nodes in all successor blocks (CRITICAL: if a successor `BasicBlock` has `PHINode`s with incoming values from `SI->getParent()`, ensure each unique successor still appears cleanly and dead edges remove their PHI incoming entries!), and erase dead jump-table `load`/`inttoptr`/`add`/`shl`/`zext` instructions!
> 3. Add targeted unit tests (`tests/native_jumptable_switch_test.cpp`) covering:
>    - Standard `icmp ult %idx, N` + `load i32 (table + idx*4)` -> rewrites to `switch i32 %idx` and erases dead table load.
>    - `fortune`-style InstCombine-folded guard (`add %ch, -120; icmp ult ..., -23` false edge + `idx = add %ch, -97`) -> rewrites to `switch i32 %ch` with exact ASCII case values (`97`, `99`, ...).
>    - Soundness negative tests: no dominating bound guard -> NOT rewritten; wraparound mismatch (`C1 - C2 != -Base`) -> NOT rewritten; relocated slot in table -> NOT rewritten; `load` with another live user -> `switch` rewritten but `load` preserved.
>    - PHI node preservation in successor blocks when a former case destination becomes unreachable or remains reachable.
> 4. Build (`native_jumptable_switch_test`, `native_rodata_materialize_test`, `native_pipeline_config_test`, `notdec-native-llvm`), run all tests, and verify on `fortune` x86_64:
>    - `opt -passes=verify` PASS;
>    - `--register-read-audit` `reads=0`;
>    - Inspect `main::bb_2872` in lifted `fortune` IR: confirm `switch i32 %1` directly on `getopt`'s return character with ASCII cases (`97`, `99`, `101`, `102`, `105`, `108`, `109`, `110`, `111`, `115`, `117`, `118`, `119`) and NO jump-table `load`!
> 5. Do NOT commit. Report concise summary of modified files, functions, and verification results.

## 设计要点

- 新增 stage `jumptable-switch-index`（`NativeStageKind::JumpTableSwitchIndex`、
  `NativeJumpTableSwitchIndexConfig{Enable=true}`），默认顺序位于
  `post-rewrite-peephole` 之后、`rodata-materialize` 之前；IR 快照输入没有
  `AddressResolver` 时安全跳过。
- pass 匹配 `switch (load i32/i64 (inttoptr (add (shl/mul (zext/sext idx), stride), TableVA)))`：
  支持交换律 `add`/`mul`、`shl 2/3`、`mul 4/8`、`zext`/`sext`/直接指针宽度索引、
  以及可选的 `idx = add/sub base, const` 偏移剥离（新 switch 直接切 `base`，
  用例值平移 `-IndexOffset`）。
- 边界证明只接受沿严格支配边到达 switch block 的无符号比较，全部用同宽度
  `APInt` 模 2^W 代数验证：上界（`ult/ule` 真边、`ugt/ule` 假边等）要求
  `guardOffset == indexOffset`；下界平移（`uge/ugt` 真边、`ult/ule` 假边等）
  要求 `guardOffset - start == indexOffset` 且 `N = 0 - start`。`fortune` 折叠
  守卫 `add -120; ult -23` 假边因此严格推出 `idx = ch - 97 in [0, 23)`，
  对所有 `ch`（含 32 位回绕）成立。
- 读取 `[0, N)` 全部表项：逐项按实际地址公式（含 extension 与模回绕）调用
  `readReadOnlyConstantBytes(addr, sizeof_entry)`；任一项越界或落在 relocated slot
  即整体放弃。表项值经原 switch case 映射到目标块，缺失则落到原 default。
- 选择出现次数最多的目标块作为新 default（并列时优先原 `SI->getDefaultDest()`，
  其次支配守卫的另一分支目标），只为其余索引发射 case。
- 原地重建 switch（清 `MD_prof` 避免权重失配）；对被丢弃的后继块，从 PHI
  移除来自 switch 父块的 incoming（零输入 PHI 自动删除）；随后按
  load→inttoptr→add→scaled→cast→index-op 顺序仅删除 `use_empty()` 的
  纯算术/cast/简单 load 链（load 有其他活跃用户时整条链保留）。

## 实施与验证结果（2026-12-18）

- **改动文件**：
  - `include/notdec-bin2llvm/passes/rodata/NativeJumpTableSwitchIndex.h`、
    `lib/passes/rodata/NativeJumpTableSwitchIndex.cpp`：新 pass
    `runNativeJumpTableSwitchIndex` / `printNativeJumpTableSwitchIndexSummary`，
    匹配函数 `matchJumpTableSwitch`、边界证明 `proveGuardCondition` /
    `edgeDominatesBlock` / `findBoundsProof`、表项读取 `readTableDestinations`、
    默认目标选择 `chooseDefaultDestination`、PHI 更新与死链清理
    `JumpTableSwitchIndexer::processFunction`。
  - `include/notdec-bin2llvm/core/NativePipelineSpec.h`、
    `lib/core/NativePipelineSpec.cpp`、`lib/core/NativePipeline.cpp`、
    `lib/CMakeLists.txt`：注册 `JumpTableSwitchIndex` stage/config/默认顺序/
    options 解析打印与 `runJumpTableSwitchIndexStage`。
  - `tests/native_jumptable_switch_test.cpp`、`CMakeLists.txt`：新增
    `native_jumptable_switch_test`（10 个测试：标准边界+死链清理、
    `fortune` 折叠守卫 ASCII 用例、无支配守卫、错误分支边、回绕偏移不匹配、
    relocated 表项、live load 保留、PHI 保留/删除、i64 表 + `mul 8` +
    `uge` 假边、pipeline/config 集成）。
- **验证命令与结果**：
  - `cmake --build build --target native_jumptable_switch_test native_rodata_materialize_test native_pipeline_config_test notdec-native-llvm -j 8`：通过。
  - `./build/bin/native_jumptable_switch_test`：`native jumptable switch tests passed`（exit 0）。
  - `./build/bin/native_rodata_materialize_test`：exit 0。
  - `./build/bin/native_pipeline_config_test`：exit 0。
  - fortune x86_64：
    `./build/bin/notdec-native-llvm /sn640/NotDec-bin2llvm-Bench/binaries/bench2-large/fortune --all-confirmed --skip-runtime --gtirb /sn640/NotDec-bin2llvm-Bench/snapshots/bench2-large/fortune/fortune.gtirb -o /tmp/fortune-c2-5a.ll`
    exit 0；LLVM 22 `llvm-as` + `opt -passes=verify` PASS；
    `notdec-native-llvm /tmp/fortune-c2-5a.ll --register-read-audit` 输出
    `reads=0 entry=0 range_entry=0 post_call=0 placeholders=0 unobserved=0`。
  - `main::bb_2872` 现为 `switch i32 %1, label %bb_2efe`，case 精确为
    `97, 99, 101, 102, 105, 108, 109, 110, 111, 115, 117, 118, 119`
    且指向对应块；跳表 `zext/shl/add/inttoptr/load` 全部消失，`bb_2866`
    守卫 `add -120; icmp ult -23; br` 保留。

## Review 修复记录（2026-12-18）

- **Review 补齐**：按 review 意见修复 PHI incoming 重数更新与表项上限，
  并补充回归测试；未提交 commit。
- **实现**：
  - `lib/passes/rodata/NativeJumpTableSwitchIndex.cpp`
    - `JumpTableSwitchIndexer::processFunction`（当前 28 行新增
      `HardMaxTableEntries = 65536`，656–657 行把有效
      `MaxTableEntries` 钳制为 `std::min<uint64_t>(options.MaxTableEntries, 65536)`）。
    - 685–750 行先统计 `oldEdgeCounts`（default + 所有 case 边）与
      `newEdgeCounts`（newDefault + 所有新 case 边），对并集中边数变化的后继块
      以 `updateSuccessorPhis` 更新 PHI：捕获旧 incoming 值，按
      `DeletePHIIfEmpty=false` 移除父块全部 incoming，再按新边数补入
      `(IncomingVal, parent)`；新边数为 0 且 PHI 变空时按 LLVM 语义替换残余
      使用并删除该 PHI。
  - `tests/native_jumptable_switch_test.cpp`
    - 新增 `testPhiEdgeMultiplicityUpdates`（755 行：A 块 1→2 边、B 保持 1 边、
      default 兼 case 的 D 块 2→0 边，校验 PHI incoming 数与 switch 边数一致）。
    - 新增 `testPhiDefaultAlsoCaseCollapse`（888 行：default 兼 case 的 D 块
      2→1 边，PHI 折叠为单个 sw incoming）。
    - 新增 `testUleUgtGuardsAndZeroBoundRejection`（974 行：`ule` 真边、
      `ugt` 假边写法重写；`ult 0`、`ule all-ones`、`uge 0` 拒绝重写）。
- **验证命令与结果**：
  - `cmake --build build --target native_jumptable_switch_test native_rodata_materialize_test native_pipeline_config_test notdec-native-llvm -j 8`：通过。
  - `./build/bin/native_jumptable_switch_test`：`native jumptable switch tests passed`（exit 0）。
  - `./build/bin/native_rodata_materialize_test`：exit 0。
  - `./build/bin/native_pipeline_config_test`：`native pipeline config tests passed`（exit 0）。
  - fortune x86_64：`notdec-native-llvm ... --all-confirmed --skip-runtime --gtirb ... -o /tmp/fortune-c2-5a-fix.ll` exit 0；
    `llvm-22.1.0.obj/bin/llvm-as` + `opt -passes=verify` PASS；
    `notdec-native-llvm /tmp/fortune-c2-5a-fix.ll --register-read-audit` 输出
    `reads=0 entry=0 range_entry=0 post_call=0 placeholders=0 unobserved=0 (dead=0 cycle=0)`。
