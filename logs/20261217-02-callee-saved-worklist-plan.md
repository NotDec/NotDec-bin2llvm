# 共享单调反向 Worklist 替代 Callee-Saved 保存链递归 DFS 重构计划

## 用户原始 Prompt
> 1. 2. 80216fc 指数级 DFS 风险：
>       • lib/passes/register/NativeRegisterDemandAnalysis.cpp:1185-1204（depth 上限提到 32）与
>       lib/passes/register/NativeRegisterInterfaceRewrite.cpp:355-368（无 depth 上限）均在返回时
>       visiting.erase(value) 且无已证/失败缓存，遇到较深菱形 DAG（PHI/Select/Or/多前驱 frame
>       load）最坏复杂度为指数级。
> 当前的处理
>       • lib/passes/register/NativeRegisterInterfaceRewrite.cpp：isPurePreservedCalleeSavedSaveValue
>       补齐与 Phase 2 对称的 maxObservedBits 跟踪、回边校验与深度/步数上限
>
> 深入理解代码架构，思考有没有更好的从根本上解决问题的方式。
> 2. 对，按照这个方向推进吧，只需要规划，把具体的执行交给dsh

## 1. 归属判定与根因分析

- **归属**：既有静态分析算法重构（不增减 `Arch2.md` 分析阶段，属于 Reviewer 阶段 D 情况 1）。
- **根因**：
  1. **算法范式错配**：`NativeRegisterDemandAnalysis.cpp:1185-1445`（`provenPreservedCalleeSavedGlobalImpl`）与 `NativeRegisterInterfaceRewrite.cpp:246-585`（`frameLoadReadsPureReachingStores` + `isPurePreservedCalleeSavedSaveValue`）均采用无缓存回溯 DFS（返回时 `visiting.erase(value)`）求解带状态 `(Value, maxObservedBits)` 的协同归纳问题。在菱形 DAG（`PHI`/`Select`/`Or`/多前驱 `reachingStores`）上最坏复杂度为 $O(2^d)$；`9981783` 增加的 `depth > 32` 与 `visitedSteps >= 512` 仅是硬截断兜底，会在合法深/宽 DAG 上静默误拒。
  2. **双份实现漂移与语义不一致**：Phase 2 与 Phase 3 各自维护一份 ~200 行同构递归逻辑，已在 `80216fc`/`ad690fb`/`9981783` 三次重复同步修补；且 Phase 3 目前仅检查 `bool &sawBase`，未像 Phase 2 那样校验整条子图归结到唯一 `GlobalVariable*`（混入两个不同 preserved 寄存器的 `select`/`phi` 会被 Phase 3 放行）。
  3. **Phase 3 到达写收集与值证明强耦合**：`frameLoadReadsPureReachingStores` 将递归证明直接嵌在 CFG `scanBlock` 回调中，无法解耦复用。

## 2. 根本解决方案与精确修改规格

### 允许修改的文件白名单
1. `lib/passes/register/CalleeSavedSaveAnalysis.h`（新增）
2. `lib/passes/register/CalleeSavedSaveAnalysis.cpp`（新增）
3. `lib/CMakeLists.txt`（注册 `passes/register/CalleeSavedSaveAnalysis.cpp`）
4. `lib/passes/register/NativeRegisterDemandAnalysis.cpp`
5. `lib/passes/register/NativeRegisterInterfaceRewrite.cpp`
6. `tests/native_register_demand_test.cpp`
7. `tests/native_register_interface_test.cpp`

### 详细设计

#### 2.1 新增共享求解器 `lib/passes/register/CalleeSavedSaveAnalysis.{h,cpp}`
- 提供统一的单一入口：
  ```cpp
  enum class CalleeSavedLeafMatchKind {
    NotALeaf,
    ValidLeaf,
    InvalidLeaf,
  };

  struct CalleeSavedLeafMatch {
    CalleeSavedLeafMatchKind Kind = CalleeSavedLeafMatchKind::NotALeaf;
    llvm::GlobalVariable *Global = nullptr;
  };

  llvm::GlobalVariable *provePreservedCalleeSavedSaveGlobal(
      llvm::Value *root,
      llvm::function_ref<CalleeSavedLeafMatch(llvm::Value *value,
                                              unsigned maxObservedBits)>
          matchLeaf,
      llvm::function_ref<bool(llvm::LoadInst &load,
                              llvm::SmallVectorImpl<llvm::StoreInst *> &out)>
          collectFrameReachingStores);
  ```
- **核心算法（单调反向 Worklist + 良基性校验）**：
  1. 维护 `llvm::DenseMap<const llvm::Value *, unsigned> requiredBits`（整型归一化到 `[1, typeWidth]`，非整型用 `0` 表示全宽）、`llvm::SmallVector<llvm::Value *, 32> worklist`、`llvm::DenseMap<const llvm::Value *, llvm::SmallVector<const llvm::Value *, 4>> dependents`（记录正向边 `predecessor -> user`，用于良基性检验）、`llvm::SmallVector<const llvm::Value *, 8> baseNodes` 与 `llvm::GlobalVariable *resolvedGlobal = nullptr`。
  2. `require(llvm::Value *v, unsigned bits, const llvm::Value *user)`：
     - 若 `v == nullptr` 或 `llvm::isa<llvm::Constant>(v)`，返回 `false`；
     - 归一化 `bits`：若 `v->getType()->isIntegerTy()`，取 `w = v->getType()->getIntegerBitWidth()`，若 `w == 0` 返回 `false`，若 `bits == 0 || bits > w` 则 `bits = w`；
     - 若 `user != nullptr`，记录正向边 `dependents[v].push_back(user)`；
     - 查询 `requiredBits.try_emplace(v, bits)`：
       - 新节点：入队 `worklist.push_back(v)`；
       - 已有节点且 `old == 0 || (bits != 0 && bits <= old)`：已覆盖，直接返回 `true`（不重复入队）；
       - 已有节点且 `bits == 0 || bits > old`：更新 `it->second = bits`，重新入队。
  3. 主循环弹出 `v`，读取当前最新 `unsigned w = requiredBits[v]`：
     - 先调用 `matchLeaf(v, w)`：
       - `InvalidLeaf` → 返回 `nullptr`；
       - `ValidLeaf` → 校验 `match.Global != nullptr` 且 `resolvedGlobal == nullptr || resolvedGlobal == match.Global`；置 `resolvedGlobal = match.Global`，加入 `baseNodes`，`continue`；
       - `NotALeaf` → 按指令类型展开：
         - `PHINode`：若 `getNumIncomingValues() == 0` 返回 `nullptr`；所有 incoming 调用 `require(incoming, w, v)`；
         - `SelectInst`：`trueVal` 与 `falseVal` 调用 `require(..., w, v)`；
         - `ZExtInst` / `TruncInst`：`Trunc` 以结果整型位宽收窄 `w`，`ZExt` 以操作数整型位宽收窄 `w`，调用 `require(op0, nextW, v)`；
         - `BinaryOperator`:
           - `Or`：仅跳过 `llvm::ConstantInt`（不跳过其他 `Constant`，防 `undef`/`poison`/`ConstantExpr`），要求至少存在一个非 `ConstantInt` 操作数，对每个非 `ConstantInt` 操作数调用 `require(op, w, v)`；
           - `And`：要求恰好一侧为 `ConstantInt`，`activeBits = maskConst->getValue().getActiveBits()`，若 `activeBits == 0` 返回 `nullptr`，否则 `nextW = capObservedBits(w, activeBits)`，调用 `require(operand, nextW, v)`；
           - `Shl`：要求 `op1` 为 `ConstantInt`，`shift = limitedValue`；若 `op0` 为整型且 `shift >= op0Width` 返回 `nullptr`；若 `w != 0 && w <= shift` 返回 `nullptr`；`nextW = (w != 0) ? (w - shift) : 0`，调用 `require(op0, nextW, v)`；
           - `LShr`：要求 `op1` 为 `ConstantInt`，`shift = limitedValue`；若 `op0` 为整型且 `shift >= op0Width` 返回 `nullptr`；`nextW = (w != 0) ? clamp(w + shift, op0Width) : 0`，调用 `require(op0, nextW, v)`；
           - 其余 opcode → 返回 `nullptr`；
         - `LoadInst`：调用 `collectFrameReachingStores(*load, reachingStores)`，若返回 `false` 或 `reachingStores.empty()` 返回 `nullptr`；对每个 `store` 调用 `require(store->getValueOperand(), w, v)`；
         - 其余指令/值 → 返回 `nullptr`。
  4. **良基性（无独立无基例纯环）与唯一基例收尾检查**：
     - 若 `resolvedGlobal == nullptr` 或 `baseNodes.empty()`，返回 `nullptr`；
     - 从 `baseNodes` 出发沿 `dependents` 做正向 BFS 标记 `reachableFromBase`；若 `reachableFromBase.size() != requiredBits.size()`（存在无法从真实基例到达的孤立纯环），返回 `nullptr`；
     - 否则返回 `resolvedGlobal`。
  5. 不再使用 `depth > 32` 或 `visitedSteps >= 512` 截断；菱形 DAG 复杂度严格近线性 $O(|V_{sub}| + |E_{sub}|)$。

#### 2.2 Phase 2 接入（`lib/passes/register/NativeRegisterDemandAnalysis.cpp`，约 L1179–L1605）
- 删除 `provenPreservedCalleeSavedGlobalImpl` 递归 DFS；
- 简化 `provenPreservedCalleeSavedGlobal(value, function, frame, allowLowByteUsed)`，直接调用 `provePreservedCalleeSavedSaveGlobal`：
  - `matchLeaf`：匹配 `notdec.reg.entry` `CallInst`（保留全部原有 `Unaffected` / `UnaffectedMasks` / `MayBeDefined` / `lowByteUsed` 校验；若解析出 `Entry` 边界但校验失败返回 `InvalidLeaf`，非 `Entry` 边界返回 `NotALeaf`）；
  - `collectFrameReachingStores`：当 `frame != nullptr` 时复用 `frameAddress`、`frameSlotHasPtrToIntEscape`、`collectReachingFrameStores`。
- 更新 `isProvenCalleeSavedFrameStore` 中的 3 处调用（移除无用的 `depth`/`visiting`/`visitedSteps` 实参）。

#### 2.3 Phase 3 接入（`lib/passes/register/NativeRegisterInterfaceRewrite.cpp`，约 L230–L586, L865–L885）
- 将 `frameLoadReadsPureReachingStores` 解耦为纯到达写收集函数 `collectFrameLoadReachingStores(load, loadOffset, loadSize, frame, storesByBlock, outReachingStores)`（保留 `loadSize == 0 || loadSize > 64`、每条到入口路径必须完全覆盖字节掩码、256 块 CFG 预算等全部 soundness 护栏，但不再在 `scanBlock` 内递归验证 `store->getValueOperand()`）；
- 删除 `isPurePreservedCalleeSavedSaveValue` 递归 DFS；
- 在 `eraseDeadNativeFrameSaves`（约 L865–L885）直接调用 `provePreservedCalleeSavedSaveGlobal(storedValue, matchLeaf, collectReaching)`：
  - `matchLeaf`：
    - 对 `LoadInst`：若 `isVolatile() || isAtomic()` 返回 `InvalidLeaf`；若指针 strip 后为 `GlobalVariable*` 且在 `units` 中，按 `preserved` 与 `maxObservedBits` 校验，通过返回 `{ValidLeaf, global}`，不通过返回 `InvalidLeaf`；其他 `LoadInst` 返回 `NotALeaf`（交由帧槽收集器处理）；
    - 对 `CallBase`：若解析出 `parseNativeRegisterPartialRead(*call)`，按 `BitOffset == 0`、`preserved` 与 `maxObservedBits` 校验，通过返回 `{ValidLeaf, partial->Global}`，不通过返回 `InvalidLeaf`；
    - 其余返回 `NotALeaf`。
  - `collectFrameReachingStores`：复用 `constantAllocaOffset`、`storeRangeContainsEscapedPointer`、`collectFrameLoadReachingStores`。
  - 顶层要求返回 `GlobalVariable* != nullptr`（自动对齐 Phase 2 的唯一寄存器约束，修复原 `sawBase` 漏判多寄存器混杂问题）。

#### 2.4 新增正/负例单元测试
- `tests/native_register_demand_test.cpp`：
  1. **正例（深菱形 DAG，如 40 层 `select`/`phi` 菱形链）**：旧实现 `depth > 32` / `steps >= 512` 会拒绝甚至指数爆炸，新单调 Worklist 毫秒级通过且正确识别为 preserved callee-saved 保存；
  2. **负例（带基例主链旁挂独立不可达纯环）**：验证良基性检查拒绝独立纯环。
- `tests/native_register_interface_test.cpp`：
  1. **正例（深菱形 DAG 死保存清理）**：40 层菱形 `select` 链写入逃逸帧槽，验证 `eraseDeadNativeFrameSaves` 毫秒级清理且无残留寄存器读、`verifyOk` 通过；
  2. **负例（混入两个不同 preserved 寄存器，如 `select %cond, (load @x23), (load @x24)`）**：验证 Phase 3 现已与 Phase 2 对齐，拒绝误删该帧保存。

## 3. 轻量验收标准

1. `ninja -C build native_register_demand_test native_register_interface_test` 编译 0 错误；
2. `./build/bin/native_register_demand_test` 退出 0；
3. `./build/bin/native_register_interface_test` 退出 0；
4. 禁止重链 `notdec-native-llvm` 或跑全量 `ctest`；禁止 `git commit` / `git push`。

## 4. 实施与验收结果（2026-12-17）

- **改动文件**：
  - `lib/passes/register/CalleeSavedSaveAnalysis.h`（新增，43 行）与 `lib/passes/register/CalleeSavedSaveAnalysis.cpp`（新增，340 行）：实现共享单调反向 Worklist + 正向良基性 BFS 求解器 `provePreservedCalleeSavedSaveGlobal`。
  - `lib/CMakeLists.txt`（+1）：注册 `passes/register/CalleeSavedSaveAnalysis.cpp`。
  - `lib/passes/register/NativeRegisterDemandAnalysis.cpp`（+83/-279）：删除 `provenPreservedCalleeSavedGlobalImpl` 递归 DFS，改为薄适配调用共享求解器。
  - `lib/passes/register/NativeRegisterInterfaceRewrite.cpp`（+111/-276）：解耦 `collectFrameLoadReachingStores`，删除 `isPurePreservedCalleeSavedSaveValue`，改为调用共享求解器并统一校验唯一 `GlobalVariable*`。
  - `tests/native_register_demand_test.cpp`（+214/-11）、`tests/native_register_interface_test.cpp`（+192/-8）：新增 40 层菱形 DAG 正例、独立无基例纯环负例、Phase 3 多寄存器混杂负例；同时将原两个依赖旧 DFS 假阴性拒绝的 `loop-lshr` 测试改为 PHI 直接接收 `i256 @z8` 的真负例。
- **独立复测结果**：
  - `ninja -C build native_register_demand_test native_register_interface_test`：exit 0；
  - `./build/bin/native_register_demand_test`：exit 0（89/89 PASS）；
  - `./build/bin/native_register_interface_test`：exit 0（88/88 PASS，`remaining_boundary_nodes=0`）。
- **提交前独立只读 `dsh` 复审**：
  - 结论：**APPROVE**（无 P0/P1 阻断问题），确认了单调位宽归一化、多寄存器冲突检测、良基性正向 BFS、终止性与复杂度、Phase 2/3 回调边界及 `loop-lshr` 负例修改均健全。
  - 非阻断 P2 备忘（后续按需跟进）：补一条旧 `low64→zext→shl64` 形态正例以锁定单调固定点精度、放宽或去墙钟化 `elapsedMs < 1000` 断言、以及既有帧 load/store volatile/atomic 拦截单独立项。
