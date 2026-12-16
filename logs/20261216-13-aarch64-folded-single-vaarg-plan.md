# AArch64 GCC `-O1` 单次 `va_arg` 折叠形态变参识别与重写计划

## 用户原始 Prompt
> 对，这些都按照推荐的方式来吧，开始推进吧，另外，之前的 agentic 交互式流程里面，模型配置也统一改成 opencode-go 的 deepseek（deepseek-v4.1-flash）

## 1. 归属判定与根因分析

- **归属**：静态分析算法（已有 `NativeVarArgRewrite` pass 扩展，不增减 `Arch2.md` 分析阶段）。
- **现象**：AArch64 Wave 4 剩余 247 条读中，`x2=58, x3=19`（合计 **77 条读**）集中在 `O1/df`（16）、`O1/ln`（13）、`O1/chcon`（8）、`O1/install`/`cp`/`mv`（6~8）、`O1/tail`/`chown`/`shred`（3~4）等样本的 `open_safer` / `openat_safer` 调用点。
- **精确根因**（通过 `O1/df::open_safer` `0xfb10` 反汇编与 `out.ll` 定位）：
  - 对于只消费 1 个整型变参的条件变参函数（`if (flags & O_CREAT) { va_list ap; va_start(ap, flags); mode = va_arg(ap, mode_t); va_end(ap); }`），GCC `-O1` `tree-stdarg` 生成：
    1. 序言仅保存 1 个 GP 寄存器到帧顶：`str x2, [sp, #0x48]`（`gpStart = 72`, `gpTop = 80 = frameSize`）；
    2. 条件块 `bb_fb6c` 初始化 32 字节 `va_list` 全部 5 个字段：`__stack = sp+0x50`、`__gr_top = sp+0x50`、`__vr_top = sp+0x40`、`__vr_offs = 0`，并将 `va_start(-8)` + `va_arg(+= 8)` 折叠为 **`__gr_offs = 0`**；
    3. 紧接其后直接从 `__gr_top - 8`（即 `frame + 72`）加载标量 `ldr w2, [x2]`（经 `000-instcombine` 折叠为 `load i32, ptr (frame + 72)`）。
  - 现有 `analyzeAArch64Function`（`lib/passes/vararg/NativeVarArgRewrite.cpp:2673-2677`）在 `grOffs == 0 && vrOffs == 0` 时直接放弃，且第 2839–2858 行拒绝任何对保存区偏移的直接静态 `load`，导致 `open_safer` / `openat_safer` 未被识别为变参函数，被分配了固定 `x2`/`x3` 形参，迫使所有 2 参/3 参调用点补出大量假读。

## 2. 精确修改规格（严格遵循 `docs/MatchingCompiler.md`）

### 允许修改的文件白名单
1. `lib/passes/vararg/NativeVarArgRewrite.cpp`
2. `tests/native_register_vararg_test.cpp`

### 详细设计

1. **数据结构扩展（`AArch64VaListWindow` / `AArch64FunctionPlan`）**：
   - 在 `AArch64VaListWindow` 中新增 `llvm::LoadInst *FoldedSingleGpVaArgLoad = nullptr;`（以及可选的待清理中间指令，如读取 `va_list + 8` 的死 `load`）。

2. **精准匹配逻辑（`analyzeAArch64Function`，第 2645–2880 行）**：
   - 保持现有 `savedGpCount > 0 || savedFpCount > 0` 路径完全不变；
   - 仅当**所有** `va_list` 窗口均满足 `grOffs == 0 && vrOffs == 0` 时，进入“GCC `-O1` 单 GP `va_arg` 折叠形态”分支：
     1. 令 `effectiveSavedGpCount = 1`，`effectiveSavedFpCount = 0`；
     2. 复用 `findAArch64SaveSegmentCandidates(entrySaves->GpByIndex, /*count=*/1, /*stride=*/8, frameSize)`，并要求与所有窗口的 `__gr_top` 存在**唯一**匹配段（得到唯一的 `fixedGp = k`、`gpStart = gpTop - 8`、`plan.GpSaves` 含且仅含 `x_k` 一条保存）；
     3. `__vr_top` 与 `__stack` 沿用与既有路径相同的帧/栈地址校验，且保存区 `[gpStart, gpTop)` 不与任何 `va_list` 窗口重叠；
     4. 对每个 `va_list` 窗口 `window`（位于基本块 `B`），在 `B` 中 `window.Anchor` 之后扫描，查找访问 `[gpStart, gpTop)` 的标量整数 `LoadInst`（支持 `i8`/`i16`/`i32`/`i64`，且偏移精确等于 `gpStart`）：
        - 地址既支持 `frameSlot(load->getPointerOperand()) == (frame, gpStart)`，也支持 `stackAddresses.addressForPointer(load->getPointerOperand())` 解析为 `(NativeFrame, frame, gpStart)`，以及 `load(va_list + 8) + (-8)`（未折叠的 `ldr x2, [sp+0x10]; sub x2, x2, #8; ldr w2, [x2]`）；
        - 要求每个窗口恰好匹配 **1** 条这样的 `LoadInst`，且除该地址计算外，该 `va_list` 区域（`[vaListOffset, vaListOffset + 32)`）在函数内**无其他 `load` 或逃逸取址**（防止误伤后续还会继续 `va_arg` 或传给 `vprintf` 的 `va_list`）；
     5. 在第 2839–2858 行的全函数保存区 `load` 护栏中：仅放行上述已登记的 `FoldedSingleGpVaArgLoad` 集合；若函数内存在任何其他重叠 `[gpStart, gpTop)` 的 `load`，整体保守跳过！

3. **原子完整重写（`applyAArch64Plan`，第 2900 行起，绝不半改）**：
   - 按既有逻辑：删除 `plan.GpSaves` 的 `store`（及死寄存器读链），在每个 `window.Anchor` 处插入 `call void @llvm.va_start.p0(ptr %va_list_ptr)` 并删除 5 条 `va_list` 字段 `store`；
   - 若 `window.FoldedSingleGpVaArgLoad != nullptr`：
     - 在该 `LoadInst` 处用 `IRBuilder` 构造 `va_arg ptr %va_list_ptr, <LoadType>`（`Builder.CreateVAArg(vaListPtr, load->getType())`）；
     - `load->replaceAllUsesWith(vaArgInst)` 并删除原 `load`（以及若存在未折叠的 `load(va_list + 8)` 等死地址链，经 `eraseDeadValueChain` 清理）；
   - 挂载 `!notdec.vararg`（`fixed_gp = k, fixed_fp = 8, saved = x_k`）。

4. **正/反例单元测试（`tests/native_register_vararg_test.cpp`）**：
   - **正例**：`testAArch64FoldedSingleGpVaArgIsRewritten`（构造 `open_safer` 形态：入口 `store x2 -> frame+72`，条件块写 5 字段 `va_list` 其中 `__gr_offs=0, __vr_offs=0` 后直接 `load i32, ptr frame+72`；验证 `runNativeVarArgRewrite` 成功重写为 `fixed_gp=2`、`saved=x2`、`llvm.va_start.p0` + `va_arg ptr ..., i32`，删掉 `store x2` 与 5 字段 store，且模块 `verifyFunction` 通过）；
   - **负例**：`testAArch64FoldedZeroOffsWithoutMatchingLoadIsSkipped`（`__gr_offs=0, __vr_offs=0` 但没有对应的单 GP 保存区标量 `load`，或 `va_list` 还有其他外部使用，验证保守跳过不改写）。

## 3. 轻量验收标准

1. `ninja -C build native_register_vararg_test` 编译 0 错误；
2. `./build/bin/native_register_vararg_test` 全部退出 0；
3. 禁止重链 `notdec-native-llvm` 或跑全量 `ctest`。

## 4. 实施与验收结果（2026-12-16）

- **改动文件**：
  - `lib/passes/vararg/NativeVarArgRewrite.cpp`（+458 / -11）：在 `analyzeAArch64Function` 新增 `foldedSingleGpVaArgMode`（所有窗口 `__gr_offs == 0 && __vr_offs == 0` 时，唯一匹配单 GP 保存段与 `__gr_top`，严格校验每个窗口后恰好 1 条访问 `gpStart` 的标量整数 `LoadInst` 且 `va_list` 区域无其他读取/逃逸）；在 `applyAArch64Plan` 中原子插入 `llvm.va_start.p0` + `va_arg` 替换原 `load` 并清理死地址链与保存 store。
  - `tests/native_register_vararg_test.cpp`（+303）：新增 `testAArch64FoldedSingleGpVaArgIsRewritten`、`testAArch64FoldedSingleGpVaArgViaGrTopLoadIsRewritten`（正例）与 `testAArch64FoldedZeroOffsWithoutMatchingLoadIsSkipped`（3 组负例）。
- **二次审计与独立复验**：
  - `git diff` 审计通过（无越界文件，支配关系与健全性护栏完备）；
  - `./build/bin/native_register_vararg_test`：70/70 PASS（exit 0）。

### 补充修正 P3b（2026-12-16）：放行折叠地址计算后的死寄存器 store
- **实测发现**：在真实 `O1/df::open_safer` `001-stack-frame-rewrite-after.ll` 中，`%unique_6780_8 = add %gr_top, -8` 除喂给 `inttoptr` 外，还写了一次死寄存器 `store i64 %unique_6780_8, ptr @x2`（紧随 `load i32` 后即被 `partial_write(@x2, 0, 32)` + `partial_write(@x2, 32, 32)` 完全覆盖），触发了 `!binary->hasOneUse()` 误拒。
- **改动**：`lib/passes/vararg/NativeVarArgRewrite.cpp`（+163/-5）新增 `isDeadFoldedAddressRegisterStore` 严格证明同块满宽覆盖前无任何读/调用/终结符，并在 `applyAArch64Plan` 中先删该死 store 再清地址链；`tests/native_register_vararg_test.cpp`（+97/-8）新增正/反例单测（72/72 PASS）。
