# 栈 Canary 清理残余 `xor` / 寄存器写消除规划（2026-12-02）

## 0. 用户原始 prompt

> 阅读Arch2.md，充分理解代码。当前架构已经改进成了新的三阶段模式，旧的链路已经清理掉了。
> 当前在hexx64.so上依然还有不少寄存器读没有消除掉，继续找例子分析，然后看看怎么修复合适。
> 找hexx64.so上残留的根源问题再分析思考怎么解决。因为一个问题可以会导致对某个寄存器的需求透传出去，导致大量其他的寄存器读。所以不能随便找到一个寄存器读就开始分析，大概率分析不到根因，注意要使用AGENTS.md里面介绍的RegisterReadProvenance的--register-read-audit --register-read-trace功能。其次，当前时间比较紧迫，因此需要加快迭代的速度，参考AGENTS.md里面的分级验收和多worktree并行。
> logs/20261201-01-local-ssa-deferred-interface-plan.md 里面很多的修复都挤在一起，不要这样，这次开始每次修复都创建新的单独的log文件。
> 只需要分析问题并规划怎么修复，不要实际去做，而是将规划的修复步骤分解，写个独立的规划文件到log/下，再交由dsh去执行。阅读DSH-AGENT.md了解dsh的用法。

## 1. 根因定位与语义影响

在当前三阶段基线 `hexx64`（`09d1781`，`/tmp/t11-hexx.ll`，总计 306 条残留寄存器读）上，对全部 73 条 `FS_OFFSET` 读做全量归类：

- **73 / 73 条**全部是 `add i64 %FS_OFFSET.entry.gap_read, 40`（x86_64 glibc `fs:0x28` 栈 canary），且全部 73 个函数中 `__stack_chk_fail` 已被删除；
- **70 / 73 个函数**（代表：`FUN_44750`、`FUN_4adb0`、`FUN_5cc50` 等）都是 **P0 语义破坏**：原本是 `void` 函数，因为 `NativeStackCanaryCleanup` 清理不完整，函数体末尾残留：
  ```llvm
  %unique_df00_851 = load i64, ptr %notdec_stack.native.ptr84, align 1
  %unique_6500_853 = add i64 %FS_OFFSET.entry.gap_read, 40
  %notdec_ram_ptr54 = inttoptr i64 %unique_6500_853 to ptr
  %unique_df00_856 = load i64, ptr %notdec_ram_ptr54, align 1
  %4 = xor i64 %unique_df00_851, %unique_df00_856
  ret i64 %4
  ```
- **源码根因**（`lib/passes/stack/NativeStackCanaryCleanup.cpp` L1222–1316 `eraseStackCanaryPredecessor`）：
  x86_64 GCC 在 `void` 函数尾声生成的 canary 检查指令序列为：
  ```asm
  mov rax, [rsp + 0x18]    ; %saved = load ptr %canary_slot; store %saved, ptr @RAX
  xor rax, fs:0x28         ; %tls = load (FS_OFFSET + 40); %diff = xor %saved, %tls; store %diff, ptr @RAX; store flags
  jne __stack_chk_fail     ; %eq = icmp eq %saved, %tls; br %eq, %ok, %fail
  add rsp, ...
  ret                      ; void 返回：成功路径不读 RAX
  ```
  `eraseStackCanaryPredecessor` 擦除了序言保存 `store`（`eraseSavedCanaryStore(*savedLoad)`）、条件分支、`__stack_chk_fail` 块和 `@ZF` flag store，**但没有擦除同块里 `xor`/`sub(savedLoad, tlsCanaryLoad)` 写回 scratch 寄存器（如 `store %diff, ptr @RAX`）、紧邻其前被该 store 覆盖的 `store %saved, ptr @RAX`、以及由 `%diff` 派生的死 flag stores（`@SF`/`@PF`/`@CF`/`@OF`）**。
  结果：
  1. 序言 `store` 已被删，但尾声 `savedLoad` 仍被 `xor` 吊住，变成读**未初始化栈槽**；
  2. `store %diff, ptr @RAX` 存活至 Phase 1/2，对于根函数或被根函数尾调用的函数，`initializeAbiReturnLive` 把 `RAX` 标为 `LiveOut`，把 70 个 `void` 函数错误变成返回 `i64 (uninit ^ fs:0x28)` 的函数，并吊住全部 70 条 `FS_OFFSET` 读。

## 2. 编译器模式原则与修复方案（对照 `docs/MatchingCompiler.md`）

1. **只清理已被证实为栈 canary 检查（`savedLoad` + `tlsCanaryLoad` + `__stack_chk_fail` 分支匹配成功）的同块副产物**：
   - 在 `eraseStackCanaryPredecessor`（`lib/passes/stack/NativeStackCanaryCleanup.cpp` L1286–1315）中，在确定 `savedLoad` 与 `tlsCanaryLoad` 后：
     1. 收集 `checkBlock` 中所有以 `{savedLoad, tlsCanaryLoad}`（任意顺序）为两个操作数的 `BinaryOperator`（`Instruction::Xor` 或 `Instruction::Sub`），记作 `canaryDiffs`；
     2. 对每个 `diff` 的所有用户，若它是同块内将 `diff` 写入某寄存器全局 `@REG` 的 `StoreInst`（`store %diff, ptr @REG`）：
        - **安全护栏（必须满足才删）**：从该 `store` 之后到 `checkBlock` 末尾不能读取 `@REG`；且沿 `success` 块出发（有界前向 BFS，与 `registerValueDiesAfter` 类似：遇到覆盖写 `@REG` 或 `ret` 时该路径安全结束；若遇到对 `@REG` 的显式读或可分析调用——即非死写——则放弃删除！注：x86_64/i386 尾声 `xor rax, fs:0x28; jne fail; pop ...; ret` 的 `success` 块只做 `add rsp`/`pop callee-saved`/`ret`，不读 `@RAX` 也不再调用函数，故安全满足！）；
        - 当上述护栏满足时，删除 `store %diff, ptr @REG`；并检查同块内此前是否存在 `store %savedLoad, ptr @REG`（在该 `store` 与 `store %diff, ptr @REG` 之间无任何读/调用消费 `@REG`），若有则一并删除；
        - 对同块内仅由 `diff` 经纯算术/位运算/比较/ctpop 派生的标志寄存器 store（`SF`/`PF`/`CF`/`OF`/`ZF`/`AF`，且标志寄存器在之后不被显式读取或仅到 `ret`），一并安全删除（并递归清理死指令）。
     3. 随后再执行 `RecursivelyDeleteTriviallyDeadInstructions` 清理 `diff`、`savedLoad`、`tlsCanaryLoad` 及其地址链；
     4. **避免留悬空未初始化栈读**：仅当 `savedLoad` 确实已变为死指令（`use_empty()` 或将被删除）时才调用 `eraseSavedCanaryStore(*savedLoad)`（先清理同块死副产物与分支条件，再检查 `savedLoad` 是否无剩余用户，若是则同时擦除序言保存 `store` 与 `savedLoad`；否则保守保留序言 `store`，绝不破坏语义）。

## 3. 分解实施步骤（交由 `dsh` 在主 worktree 执行）

- **范围**：仅允许修改 `lib/passes/stack/NativeStackCanaryCleanup.cpp`、`tests/native_register_stack_test.cpp`；禁止修改 `logs/`、禁止 `git commit`/`git push`。
- **步骤**：
  1. 阅读 `lib/passes/stack/NativeStackCanaryCleanup.cpp` L55–120 与 L1165–1360；
  2. 实现有界安全护栏辅助函数（判断寄存器全局 `@REG` 从 `checkBlock` 中 `store %diff, ptr @REG` 之后经 `success` 块出发是否完全不被读且不流向调用）与 canary `xor`/`sub` 副产物清理逻辑；
  3. 调整 `eraseStackCanaryPredecessor` 删除顺序：先改分支并清条件、`flagStore`、`canaryDiffs` 对应的安全寄存器/标志 store，再在确认 `savedLoad` 已无剩余用户时擦除 `eraseSavedCanaryStore(*savedLoad)` 与 `savedLoad`/`tlsCanaryLoad`；
  4. 在 `tests/native_register_stack_test.cpp` 新增 2 个回归单测：
     - **正向用例**（复刻 `FUN_4adb0` / `FUN_5cc50`）：x86_64 `void` 函数序言存 `FS_OFFSET+40` 到 `notdec_stack.native`，尾声 `mov rax, [slot]; xor rax, fs:0x28; store flags; jne __stack_chk_fail; pop rbx; ret`，断言清理后 0 条 `FS_OFFSET` load、0 条 `xor`、0 条 `store @RAX`、0 条 `__stack_chk_fail`；
     - **负向用例**：若 `success` 块在 `ret` 之前显式读了 `@RAX`（非死写），断言不误删 `store %diff, ptr @RAX` 且不删除序言保存 `store`。
- **轻量验收**：
  - `ninja -C build native_register_stack_test && build/bin/native_register_stack_test`（必须退出 0）；
  - 不跑全量 `ctest`、不重链 `notdec-native-llvm`（留给编排者合流后里程碑验收）。

## 4. 实测与验收记录

### 4.1 实施提交
- **`81e1b04`**：在 `NativeStackCanaryCleanup.cpp` 清理 canary `xor`/`sub` 写回 scratch 寄存器及死标志 store，并改为仅在 `savedLoad->use_empty()` 时擦除序言 canary `store`；`tests/native_register_stack_test.cpp` 新增 2 项正/负向单测。
- **`01f58a1`**（Wave 3 回归修复）：验收 `fortune_x86_64` 时暴露 `sub reg, fs:0x28` 形态（`FUN_3eb0`/`FUN_5270`/`FUN_5040`/`FUN_3470`）会发出 3 条独立 TLS canary load，分别经 `icmp ult` 写 `@CF`、经 `llvm.ssub.with.overflow` 的 `extractvalue 1` 写 `@OF`；扩展 `eraseStackCanaryPredecessor` 收集 `checkBlock` 内全部 TLS canary load 与 `ICmpInst`/`ssub_with_overflow`/`usub_with_overflow` 根，在 `registerStoreIsDeadAfterCheck` 守卫下同步清理死 `CF`/`OF` store 并擦除全部死 TLS load；新增回归单测 `testStackCanarySubWithCfOfFlagsIsFullyRemoved`。

### 4.2 验收结果（合流 `c65bf7e`）
- **单测**：`ninja -C build native_register_stack_test && build/bin/native_register_stack_test` 退出 0；12 项核心 `ctest` 全部通过（12/12，`1.57s`）。
- **`fortune` 双架构**：
  - `fortune_x86_64`：`0.69s`，`--register-read-audit` `reads=0`（4 条 `FS_OFFSET` 回归全部消除）；
  - `fortune_i386`：`0.77s`，`--register-read-audit` `reads=19`（与基线持平）。
- **`hexx64` 里程碑对比**（基线 `09d1781` `/tmp/t11-hexx.bc` → `c65bf7e` `/tmp/w3-hexx.bc`，LLVM 22 `llvm-as` + `opt -passes=verify` 通过）：
  - `FS_OFFSET` 残留读：**`73 → 3`（-70）**，70 个被 canary `xor` 污染返回 `(uninit ^ fs:0x28)` 的函数全部消除 canary 读与未初始化栈槽读（抽检 `FUN_4adb0`/`FUN_5cc50`/`FUN_44750` 均为 0 条寄存器读、0 条 `unknown`）。
  - 剩余 3 条 `FS_OFFSET` 均非 `xor`/`sub` canary 形态（属独立 TLS 用法）。
