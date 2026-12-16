# Win64 MSVC `__chkstk` 栈探测识别与折叠计划

## 用户原始 Prompt
> 阅读上面的，近期引入ARM和PE支持的进展。看看怎么进一步推进修复问题。依次选择问题分析并修复吧，参考workflow/Reviewer.md，只需要规划，具体执行交给dsh

## 1. 归属判定与根因分析

- **归属**：静态分析算法（已有 `NativeStackFrameRewrite` pass 内编译器模式匹配，不增减 `Arch2.md` 分析阶段）。
- **现象**：在 `O1/fp-convert`、`O2/fp-convert`、`O2/almabench` 等栈帧 > 4KB 的 MSVC PE 中，`O2/fp-convert` 残留 11 条读（`ZMM6..11=6, RSP=3, RAX=1, GS_OFFSET=1`）。
- **根因**：
  - MSVC CRT 对 > 4KB 栈帧在序言生成：
    ```asm
    mov eax, 0x4090       ; store i64 16528, ptr @RAX
    call __chkstk         ; call void @FUN_1400013f0()
    sub rsp, rax          ; %RAX = load @RAX; %6 = sub %RSP, %RAX; store %6, ptr @RSP
    ```
  - `__chkstk`（MSVC `amd64/chkstk.asm`）仅保存/恢复 `R10`/`R11`，读取 `GS:[0x10]`（TEB `StackLimit`），以 4096 字节（`-4096`）为步长循环触碰栈页，然后恢复 `R10`/`R11`/`RSP` 并返回，**保持 `RAX`、`RSP` 及所有其他非标志寄存器不变**。
  - `NativeStackFrameRewrite` 不认识 `__chkstk`，导致 `call __chkstk` 阻断 `RAX` 常量传播，`sub rsp, rax` 无法折成常量帧分配，进而整函数的 `ZMM6..11` 保存/恢复全部逃逸出 `notdec_stack.native`。

## 2. 精确修改规格

### 允许修改的文件白名单
1. `lib/passes/stack/NativeStackFrame.cpp`
2. `tests/native_pe_test.cpp`

### 详细设计（遵循 `docs/MatchingCompiler.md`）

1. **`lib/passes/stack/NativeStackFrame.cpp`**：
   - 仅在 `isX86_64Win64Abi(*abi)` 下启用，放在 `runNativeStackFrameRewrite` 遍历函数做栈帧重写**之前**（预处理模块级 `__chkstk` 识别与调用点折叠）：
   - **严格识别 `isWin64ChkstkHelper(const llvm::Function &fn)`**：
     1. 非声明、无参数、返回 `void`；
     2. 函数内不含任何非 `llvm.*` / `notdec.partial_*` 的 `call`；
     3. 存在读取 `@GS_OFFSET` 并加常量 `16` 后 `inttoptr`+`load`（即 `gs:[0x10]` `TEB.StackLimit`）；
     4. 存在读取 `@RAX`；
     5. 存在循环块（块是自身前驱或存在回边），其中有 `add i64 %..., -4096`（或 `sub i64 %..., 4096`）；
     6. 所有写入寄存器全局变量的 `store` / `partial_write` 仅限于 `{RSP, R10, R11, CF, OF, SF, ZF, PF, AF}`（绝不写 `RAX` 或其他通用/向量寄存器）；
     7. 入口有 `RSP - 16` 且返回前有 `RSP + 16`（或净 `RSP` 偏移平衡）。
   - **调用点折叠 `foldWin64ChkstkCalls(llvm::Module &module)`**：
     1. 对每个 `call void @chkstk()`：在同基本块内向前扫描至前一个写入 `@RAX` 的指令（遇其他 `call` 或写入 `@RSP` 之外的未知障碍则停止），若为常量 `C`（支持 `store i64 C, ptr @RAX` 或 32 位 `partial_write @RAX, C32, 0` + `partial_write @RAX, 0, 32`）；
     2. 在 `call @chkstk()` 之后同基本块内，把下次写入 `@RAX` 之前的 `load i64, ptr @RAX` 替换为 `ConstantInt::get(i64, C)`，并把直接使用该常量的 `sub i64 %rsp, C` 折叠为 `add i64 %rsp, -C`（方便 `NativeStackAddressAnalysis` 直接识别为常量栈帧分配）；
     3. 删除该 `call void @chkstk()` 指令；
     4. 模块遍历完成后，若某个被识别为 `internal` linkage 的 `__chkstk` 辅助函数已 `use_empty()`，将其从模块中删除（避免死函数中的 `@GS_OFFSET` 读残留）。

2. **`tests/native_pe_test.cpp`**：
   - 新增正例单测：构造 Win64 模块，包含符合 MSVC `chkstk.asm` 形态的 `internal` `@__chkstk_helper` 以及调用它的 `@large_frame_fn`（`store i64 16528, ptr @RAX; call @__chkstk_helper; sub rsp, rax; store [rsp+16512]`），运行 `runNativeStackFrameRewrite` 后验证：
     - `call @__chkstk_helper` 已被折叠且死 helper 已清理；
     - `notdec_stack.native` 成功创建且 `[rsp+16512]` 落入本地帧 alloca；
   - 新增负例单测：如果 helper 写入了 `@RCX`（不满足只写 `{RSP, R10, R11, flags}` 护栏），确认保守跳过不折叠。

## 3. 轻量验收标准

1. `ninja -C build native_pe_test notdec-native-llvm` 编译 0 错误；
2. `./build/bin/native_pe_test` 全部 PASS；
3. 对真实 PE 样本 `O2/fp-convert.exe`、`O1/fp-convert.exe`、`O2/almabench.exe` 运行 `notdec-native-llvm --all-confirmed`，验证 LLVM 22 `llvm-as` + `opt -passes=verify` 全部通过，且 `O2/fp-convert.exe` 的 `ZMM6..11`、`RSP`、`RAX`、`GS_OFFSET` 读数大幅下降（预期接近或达到 0 读）；
4. x86_64 Linux `fortune` 回归 0 reads / 0 unknown / verify OK。

## 4. 实施与验收结果（2026-12-16）

- **改动文件**：
  - `lib/passes/stack/NativeStackFrame.cpp`（+604）：在 `isX86_64Win64Abi(*abi)` 下新增 `isWin64ChkstkHelper` 与 `foldWin64ChkstkCalls`，于 `runNativeStackFrameRewrite` 遍历函数前识别 MSVC `__chkstk`（`GS:[0x10]` + `-4096` 页探测循环 + 仅写 `{RSP, R10, R11, flags}` + 平衡 `RSP`），兼容 64 位与 32 位 `partial_write` `@RAX` 常量初始化，折叠 `sub rsp, rax` 为 `add rsp, -C` 并清理无剩余调用者的 `internal` helper。
  - `tests/native_pe_test.cpp`（+325）：新增 Win64 `__chkstk` 64 位/32 位常量初始化正例及写入 `@RCX` 负例单测。
- **二次审计与独立复验**：
  - `./build/bin/native_pe_test`：81/81 PASS（exit 0）；
  - `O2/fp-convert.exe`：LLVM 22 verify OK，`reads 11 → 3`（`ZMM6..11`: 6 → **0**，`GS_OFFSET`: 1 → **0**，`main` 帧完整恢复为 `[16536 x i8]` 且自身 0 读）；
  - `O1/fp-convert.exe`：LLVM 22 verify OK，`reads 8 → 3`（`ZMM6..8`: 3 → **0**，`GS_OFFSET`: 1 → **0**）；
  - x86_64 `fortune` 回归：LLVM 22 verify OK，**0 reads / 0 unknown**。
