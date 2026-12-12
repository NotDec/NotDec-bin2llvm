# 20261211-17 `Os/ln` 与 `Os/cp` 高 16-bit（`offset=16`）`RCX/RDX` `clobber_read` 残留

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：`/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave7-gcc13-all107-6fee5c4`（commit `6fee5c4`；其中 `Os/ln` 的 `FS_OFFSET` 残留已在 `bbad555` / `20261211-11` 修复）
- **问题类别**：`-Os` 下 caller-saved 寄存器（`RCX`/`RDX`）的 16-bit 偏置读 `notdec.partial_read.i64.i16(ptr nonnull @REG, i64 16)` `clobber_read`（`range_entry=1, store=1`）
- **受影响范围**：2 个 case（`Os/ln`、`Os/cp`），各剩 1 条同形态 `i16` `offset=16` `clobber_read`（共 2 条残留读）
- **Agent 工作流现状**：2 个 case 均已运行 Agent 语义覆盖工作流，该类 `i16` `clobber_read` 均未消除：
  - `gcc13/Os/ln`：`25 -> 2`（`improved=True`, `verify_ok=True`, `wall_sec=656.707`，其中 `FS_OFFSET=1` 已于 `bbad555` 修复，现仅剩 `RCX=1`），见 `cases/gcc13/Os/ln/agent/status.json`
  - `gcc13/Os/cp`：`1 -> 1`（`improved=False`, `verify_ok=True`, `wall_sec=551.625`），见 `cases/gcc13/Os/cp/agent/status.json`
- **建议分支名**：`fix/os-ln-cp-i16-clobber-read`

## 1. 问题现象与关键指标

- 受影响 case 的 `agent/audit.txt` 摘要与残留读位置：
  - `gcc13/Os/ln`：
    - `agent/audit.txt`: `reads=2 entry=1 range_entry=1`（`FS_OFFSET=1` 已修），剩余 `sinks: store=1 | units: RCX=1`
    - `FUN_6acd`: `%RCX.clobber_read = call i16 @notdec.partial_read.i64.i16(ptr nonnull @RCX, i64 16)`
    - `semantic override hints`: `variadic_callsite caller=FUN_6acd block=bb_793e callee=fpathconf occurrence=0 reads=1`
  - `gcc13/Os/cp`：
    - `agent/audit.txt`: `reads=1 entry=0 range_entry=1 post_call=0 placeholders=0 unobserved=0`
    - `sinks: store=1` | `units: RDX=1`
    - `FUN_b470`: `%RDX.clobber_read = call i16 @notdec.partial_read.i64.i16(ptr nonnull @RDX, i64 16)`
    - `semantic override hints`: `variadic_callsite caller=FUN_b470 block=bb_b908 callee=fpathconf occurrence=0 reads=1`

## 2. 精确复现方式

```bash
TOOL=/sn640/NotDec/external/NotDec-bin2llvm/build/bin/notdec-native-llvm
RUN=/sn640/NotDec-bin2llvm-Bench/runs/20261211-wave7-gcc13-all107-6fee5c4

# 1. 查看 Agent 产物审计与追踪
"$TOOL" "$RUN/cases/gcc13/Os/ln/agent/out.ll" --register-read-audit --register-read-trace 'FUN_6acd:%RCX.clobber_read'
"$TOOL" "$RUN/cases/gcc13/Os/cp/agent/out.ll" --register-read-audit --register-read-trace 'FUN_b470:%RDX.clobber_read'

# 2. 复现单 case 增量 lifting（从缓存快照快速重跑）
python3 /sn640/NotDec-bin2llvm-Bench/scripts/run_coreutils_bench.py \
  --compiler gcc13 --opts Os --cases cp ln \
  --run-id repro-os-ln-cp-i16-clobber --jobs 1 --start-stage stack-frame-rewrite
```


---

## 3. Reviewer 阶段 A 归属判定与根因分析

### 3.1 归属判定

- **判定结果**：**路径 1 — 静态分析算法问题（纯 Bug/精度修复，不涉及 `Arch2.md` 分析阶段增减）**。
- **Agent 工作流复盘（为何此前 2 个 case 均未能靠 `--semantic-hints` 消除）**：
  - `gcc13/Os/ln`（`wall_sec=656.7s`, `25 -> 2`，`FS_OFFSET` 已于 `bbad555` 修复，现剩 `RCX[16:16]=1`）与 `gcc13/Os/cp`（`wall_sec=551.6s`, `1 -> 1`，无 hint 基线亦为 `1`，带 hint 仍剩 `RDX[16:16]=1`）的 Agent 会话均已准确定位到汇编根因：
    - GCC `-Os` 为节省 `0x66` 前缀字节，对仅需暂存 2 字节（`mov (%r14), %dx` / `%cx`）的栈 spill/reload 生成了 32-bit 访存（`mov %edx, -0x64(%rbp)` → 调 `__errno_location()` + `pathconf()` → `mov -0x64(%rbp), %edx; mov %dx, (%r14)`）；高 16 位来自上一次调用 clobber 的垃圾值，从未被可观察地使用。
  - `--semantic-hints` 仅能标注函数签名与调用点栈实参/变参个数，无法消除函数体内「向逃逸帧上的局部 spill 槽写 32 位、重读后仅 `trunc` 低 16 位」产生的假被观察位（demanded bits）；强行修改外部或内部签名既无效又不 sound。

### 3.2 精确代码根因

在最新 `main`（`cd0db44`）上实测复现：
- `Os/cp`（无 hint）：`reads=1 entry=1 (units: RDX=1, sinks: store=1)` — `FUN_b470` 对 `RDX[16:16]` 的假被观察位逆向传播入 `FUN_7dc1`，迫使 `FUN_7dc1` 多出假 `RDX` 返回槽并在 `FUN_7dc1` 落出 `RDX.clobber_read`；
- `Os/cp`（带 agent hint 固定 `FUN_7dc1` 仅返回 `RAX`）：`reads=1 range_entry=1 (units: RDX=1, sinks: store=1)`，位于 `FUN_b470` `bb_b8cd`；
- `Os/ln`（带 agent hint）：`reads=1 range_entry=1 (units: RCX=1, sinks: store=1)`，位于 `FUN_6acd` `bb_78f5`。

造成这两处高 16 位被误拉活的原因由 `lib/passes/register/NativeRegisterDemandAnalysis.cpp` 中两处叠加缺口共同导致：

1. **未逃逸帧槽 load 反向传播缺少按位投影（`observeFrameLoad`，第 1312–1335 行）**：
   - `observeFrameLoad(llvm::LoadInst &load, const llvm::APInt &bits)` 在把到达写 `store` 纳入使用闭包时，直接调用 `enqueue(store->getValueOperand(), fullMaskFor(store->getValueOperand()))`，完全忽略了 `load` 的实际被观察位 `bits`（如 `trunc i32 to i16` 对应的 `0x0000FFFF`）。
2. **逃逸帧一刀切，导致安全低区局部 spill 槽无法进入帧槽使用闭包（`indexFrameAccesses` 第 1134 行、`initializeObservations` 第 2135 行）**：
   - `FUN_6acd`（`notdec_stack.native` 逃逸偏移最小值为 `168`，spill 槽 `ptr11` 位于 `[112, 116)`）与 `FUN_b470`（逃逸偏移最小值为 `112`，spill 槽 `ptr19` 位于 `[76, 80)`）均因其他局部变量取址（如 `struct stat`、`&fd`）触发 `nativeFrameObjectEscapes(function) == true`，整帧被排除在 `NonEscapingFrames` 之外；
   - 于是 `initializeObservations()` 将该帧上除 `isProvenCalleeSavedFrameStore` 外的所有 `store`（包括 `[112, 116)` 与 `[76, 80)` 的 32-bit spill `store`）直接按 `fullMaskFor` 全 32 位作为初始观察值，把 `or (shl (zext clobber_read), 16), (zext low16)` 的高 16 位拉活。

## 4. 修复规划与 Soundness 护栏

### 4.1 允许修改的文件白名单与参考行号段

- `lib/passes/register/NativeRegisterDemandAnalysis.cpp`：
  - `nativeFrameEscapes` 附近（约第 100–225 行）：补充按偏移追踪的 `computeFrameEscapeInfo`；
  - `nonEscapingFrameAddress` / `indexFrameAccesses` / `observeFrameLoad`（约第 685–765、1116–1186、1309–1336 行）；
  - `initializeObservations`（约第 2127–2147 行）及成员变量区（约第 5400–5415 行）。
- `tests/native_register_demand_test.cpp`（尾部约第 4350–4405 行）：新增正/负例单元测试。

### 4.2 具体改动规格

1. **按字节偏移精确投影帧槽 `load` 被观察位（`projectFrameLoadDemandBits` + `observeFrameLoad`）**：
   - 小端字节序且 `load`、`store->getValueOperand()` 均为标量整型、`loadBits.getBitWidth() == loadSize * 8`、`valueBitWidth(storeVal) == storeSize * 8` 时，计算两者的重叠字节区间 `[ovBegin, ovEnd)`，将 `loadBits` 中对应位段提取并左移对齐到 `storeVal` 的位坐标后再 `enqueue`（重叠投影为 0 则不入队）；
   - 非小端、非标量整型、非字节对齐或无法解析 `store` 常量偏移时，保守退回 `fullMaskFor(storeVal)`。
2. **逃逸帧安全低区（`SafeLowBound`）计算与局部 spill 槽使用闭包**：
   - 新增 `computeFrameEscapeInfo(llvm::AllocaInst &frame, const llvm::DataLayout &DL)`：
     - 沿与 `nativeFrameEscapes` 一致的派生链做 worklist，同时追踪每个值相对 `frame` 的唯一已知常量偏移 `std::optional<int64_t>`（多路径冲突、非指针宽 `trunc`、非常量 GEP、`or` 常量等均降级为 `std::nullopt`）；
     - 存在任意未知偏移逃逸、动态偏移 `load`（可能读任意槽位）或动态偏移 `store`（可能覆盖任意槽位）时，标记 `HasSafeLowBound = false`（保守放弃按槽分析）；
     - 若存在至少一个逃逸点且全部逃逸点都有精确常量偏移、且 `minEscapedOffset > 0`，记录 `SafeLowFrameBounds[frame] = minEscapedOffset`；
     - 在 `indexFrameAccesses()` 中将具备 `SafeLowBound` 的逃逸帧 `frame` 加入 `FrameBases[&function]` 并调用 `indexFrameStoresForBase(frame)`，使其常量偏移 `store` 同时参与 `collectReachingFrameStores` 与 `initializeOutgoingStackArguments`。
   - **Soundness 护栏（`isSafeLowLocalFrameStore(llvm::StoreInst &store)`）**：
     - 逃逸帧上某条 `store` 仅在同时满足以下 3 条时，才跳过 `initializeObservations()` 的全位宽初始观察值（转由 `observeFrameLoad` 按位投影与 `initializeOutgoingStackArguments` 驱动）：
       1. `frameAddress(store, ptr)` 落在 `SafeLowFrameBounds[base]` 且 `offset >= 0 && offset + size <= SafeLowBound`（严格低于所有逃逸指针偏移，排除任意逃逸对象正向访问）；
       2. `frameSlotHasOverlappingLoad(*function, base, offset, size)` 为 `true`（函数内存在重叠同帧 `load`，绝不误杀无 `load` 的纯传出栈实参 `store`，例如 `__printf_chk` 的 `push` 栈实参）；
       3. 该 `store` 所在基本块内、位于 `store` 之后的任意可分析 `call` 均不是「未知栈参调用」（即不存在同块后继的间接调用、未知外部调用、或无 `stack_arg_bytes == 0` 证明的变参外部调用），防止复用的局部槽被同块紧邻未知/变参调用作为栈实参读走时失去初始观察值。
   - `observeFrameLoad` 同时接受 `NonEscapingFrames` 与 `SafeLowFrameBounds` 内满足 `offset >= 0 && offset + size <= SafeLowBound` 的帧 `load`（注意：若 `load` 区间本身跨越 `SafeLowBound`，保守不走安全低区）。

### 4.3 单元测试规格（`tests/native_register_demand_test.cpp`）

1. **正例 1（未逃逸帧按位投影）**：未逃逸帧 `store i32 (or (shl (zext rcx_hi16), 16), (zext low16))` 后同槽 `load i32` + `trunc i32 to i16` 写回内存，验证 `RCX[16:16]` 不被需求（`CallOutObserved` / `EntryDemanded` 为 0），而 `low16` 正常被需求。
2. **正例 2（逃逸帧安全低区局部 spill 按位投影）**：帧内 `offset=112` 发生 `ptrtoint` 传给外部调用（帧逃逸），低区 `offset=76` 发生 `store i32 (or (shl (zext rdx_hi16), 16), (zext low16))` → 调已知固定原型非变参外部函数 → `load i32` + `trunc i32 to i16` 写回，验证 `RDX[16:16]` 不被需求且 `low16` 被需求。
3. **负例 1（逃逸偏移及以上的槽位必须保守保留）**：与正例 2 相同结构，但 spill 槽位于 `offset=112`（`>= SafeLowBound`），验证 `RDX[16:16]` 仍被保守需求。
4. **负例 2（无 load 的低区传出栈实参槽必须保守保留）**：逃逸帧低区 `offset=0` 只有 `store` 无同帧 `load`，后接变参外部调用，验证该 `store` 的值仍被保守需求。
5. **负例 3（同块紧邻未知/变参调用的低区槽必须保守保留）**：逃逸帧低区 `offset=16` 有 `store` 紧接同块变参外部调用（即使别处有同槽 `load`），验证该 `store` 的值仍被保守需求。
6. **负例 4（动态偏移逃逸或动态偏移 load 禁用安全低区）**：帧存在 `add(ptrtoint(frame), dynamic_arg)` 逃逸或动态偏移 `load`，验证低区槽的高 16 位仍被保守需求。

### 4.4 工单拆解

- **单工单 `T1`**：在 `$WT` 中完成上述 `NativeRegisterDemandAnalysis.cpp` 实现与 `tests/native_register_demand_test.cpp` 6 组正/负例单测，增量编译 `native_register_demand_test` 与 `notdec-native-llvm`，运行单测并对 `Os/cp`（无 hint + 带 agent hint）与 `Os/ln`（带 agent hint）做增量重跑、LLVM 22 verify 与 `--register-read-audit` 验收。


---

## 5. 实现摘要与验收结果

### 5.1 实现摘要

- **`lib/passes/register/NativeRegisterDemandAnalysis.cpp`**：
  - 新增 `computeFrameEscapeInfo`：双轨追踪帧派生值的指针精确偏移（`exact`）与位段来源偏移（`origin`，适配局部 range SSA 将 `ptrtoint(frame+off)` 拆分为 `trunc`/`lshr`/`shl`/`and`/同源 `or` 后传入 `call_in` 的情形）；遇到动态偏移逃逸、动态偏移 `load`/`store`、非常量算术混合或算术运算（`Add`/`Sub`/`Mul`/`Xor` 等）丢失精确偏移时一律保守降级；全部逃逸点有精确/同源偏移且最小值 `> 0` 时记录 `SafeLowFrameBounds[frame] = minEscapedOffset`。
  - 扩展 `indexFrameAccesses`：函数级逃逸时为具备 `SafeLowBound` 的帧建立 `FrameBases` 与 `FrameStores` 索引。
  - 新增 `isSafeLowLocalFrameStore` 三重护栏（位于 `[0, SafeLowBound)`、函数内有同帧重叠 `load`、同块后继无间接/未知外部/变参外部调用），在 `initializeObservations` 中跳过满足护栏的局部 spill `store` 全位宽初始观察。
  - 新增 `projectFrameLoadDemandBits` 并改造 `observeFrameLoad`：同时支持未逃逸帧与逃逸帧安全低区 `load`，在小端标量整型字节对齐条件下按重叠字节区间精确投影 `load` 的被观察位至到达 `store` 的值坐标，非整型/非小端/无法解析偏移时保守退回 `fullMaskFor`。
- **`tests/native_register_demand_test.cpp`**：
  - 新增 7 组正/负例单测覆盖：未逃逸帧按位投影、逃逸帧安全低区局部 spill 按位投影、逃逸边界及以上槽位保守保留、无 load 低区传出栈实参槽保守保留、同块紧邻变参调用低区槽保守保留、动态偏移逃逸与动态偏移 load 禁用安全低区、算术派生（反向 `Sub` 与 `Mul`）降级来源偏移。

### 5.2 验收结果

- **目标单元测试**：
  - `build/bin/native_register_demand_test`：EXIT 0（全部通过，含新增 7 组）
  - `build/bin/native_register_interface_test`：EXIT 0
- **代表性 Bench case 增量重跑（`000-instcombine-after.bc` + `--start-stage stack-frame-rewrite`）与 LLVM 22 verify**：

| Case | 基线（`cd0db44`） | 修复后 | LLVM 22 `llvm-as` / `opt -passes=verify` |
|---|---|---|---|
| `gcc13/Os/cp`（无 hint） | `reads=1 (entry=1, RDX=1)` | **`reads=0`** | 0 / 0 |
| `gcc13/Os/cp`（带 agent hint） | `reads=1 (range_entry=1, RDX=1)` | **`reads=0`** | 0 / 0 |
| `gcc13/Os/ln`（带 agent hint） | `reads=1 (range_entry=1, RCX=1)` | **`reads=0`** | 0 / 0 |
| `gcc13/Os/ln`（无 hint） | `reads=24 (RCX=1 + __printf_chk 23)` | `reads=23`（`RCX=1` 消除，变参栈实参未误杀） | 0 / 0 |
| `fortune x86_64` | `reads=0` | **`reads=0`** | 0 / 0 |

- **真实 IR 语义抽检**：
  - `Os/cp`（无 hint）：`@FUN_7dc1` 自动从 `{ i64, i32 }` 收窄为 `define internal i64 @FUN_7dc1(i64 %RDI.arg)`，消除假 `RDX` 返回分量；`FUN_b470/bb_b8cd` 中 `load i16 -> store i16 46 -> zext i16 to i32 -> store i32 -> __errno_location()/pathconf() -> load i32 -> trunc i32 to i16 -> store i16` 语义完整，无 `@RDX` 残留读。
  - `Os/ln`（带 agent hint）：`FUN_6acd/bb_78f5` 同构语义完整，无 `@RCX` 残留读。
