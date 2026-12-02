# 标准 C++/libgcc 外部原型与逃逸帧死 callee-saved 保存清理规划（2026-12-02）

## 0. 用户原始 prompt

> 阅读Arch2.md，充分理解代码。当前架构已经改进成了新的三阶段模式，旧的链路已经清理掉了。
> 当前在hexx64.so上依然还有不少寄存器读没有消除掉，继续找例子分析，然后看看怎么修复合适。
> 找hexx64.so上残留的根源问题再分析思考怎么解决。因为一个问题可以会导致对某个寄存器的需求透传出去，导致大量其他的寄存器读。所以不能随便找到一个寄存器读就开始分析，大概率分析不到根因，注意要使用AGENTS.md里面介绍的RegisterReadProvenance的--register-read-audit --register-read-trace功能。其次，当前时间比较紧迫，因此需要加快迭代的速度，参考AGENTS.md里面的分级验收和多worktree并行。
> logs/20261201-01-local-ssa-deferred-interface-plan.md 里面很多的修复都挤在一起，不要这样，这次开始每次修复都创建新的单独的log文件。
> 只需要分析问题并规划怎么修复，不要实际去做，而是将规划的修复步骤分解，写个独立的规划文件到log/下，再交由dsh去执行。阅读DSH-AGENT.md了解dsh的用法。

## 1. 根因定位与语义影响

1. **根因 R6b（标准 C++ runtime 与 libgcc 128 位算术原型缺失 + `MaxReturnRegisters == 0` 门控缺失）**：
   - **6 条 `__udivti3` `RDX.clobber_read`**（`FUN_da7a0`）：GCC libgcc 128 位无符号除法 `__udivti3(u128, u128)`（以及 `__divti3`/`__umodti3`/`__modti3`）在 SysV x86_64 下接收 4 个 64 位整数实参、在 `{RAX, RDX}` 返回 128 位结果；内置原型表缺失导致保守外部返回规则排除 `RDX`，产生 6 条 `RDX.clobber_read`；
   - **C++ `operator delete`（`_ZdlPv`/`_ZdlPvm`/`_ZdaPv`/`_ZdaPvm`）缺失**：未知外部推断把 `void operator delete(...)` 推断成返回 `i64`，进而给调用它的 `std::_Rb_tree::_M_erase` 与析构函数注入虚假 `RAX` 返回路径；
   - **Phase 3 门控缺口**：`lib/passes/register/NativeRegisterInterfaceRewrite.cpp` L667–685 `buildKnownExternalReturnSlots` 仅在 `prototype->TypedReturn || !prototype->ReturnSlots.empty()` 时跳过 `addConservativeUnknownReturnSlots`，未检查 `prototype->MaxReturnRegisters == 0 || prototype->NoReturn`，导致显式声明为 `void`（`MaxReturnRegisters == 0`）的已知外部函数仍会被补出 `i64` 返回槽。

2. **根因 R7b（Phase 3 `eraseDeadNativeFrameSaves`：`ICmpInst` 误判逃逸 + 逃逸帧上未删已证保留 callee-saved 死保存）**：
   - `lib/passes/register/NativeRegisterInterfaceRewrite.cpp` L148–319 `eraseDeadNativeFrameSaves`：
     - worklist 遇到 `ICmpInst`（如 `FUN_270b80` 死 `add rsp` 标志比较）直接 `escaped = true`，放过全部 5 条死 callee-saved `store`；
     - 当局部缓冲区逃逸（如 `FUN_1f95f0` 的 `ptrtoint(frame + 32)`）时，整帧跳过清理，导致帧顶部已无任何读者的 `store (load @RBX/@RBP/@R12..@R15), ptr %frame[hi]`（约 30+ 条）连同其 `entry.gap_read` 残留到最终 IR。

## 2. 修复方案

1. **补全标准 C++/libgcc 内置原型（`lib/abi/NativeExternalPrototype.cpp`）**：
   - 在 `defaultNativeExternalPrototypes()` 中补充标准 C++ Itanium ABI 内存释放/分配与 libgcc 128 位整除/取模函数（不硬编码任何应用私有符号如 `interr`/`qfree`）：
     - `{"_ZdlPv", {1, false, false, 0}}`
     - `{"_ZdlPvm", {2, false, false, 0}}`
     - `{"_ZdaPv", {1, false, false, 0}}`
     - `{"_ZdaPvm", {2, false, false, 0}}`
     - `{"_Znwm", {1, false, false, 1, {ValueType::PointerSized}, ValueType::PointerSized}}`
     - `{"_Znam", {1, false, false, 1, {ValueType::PointerSized}, ValueType::PointerSized}}`
     - `{"__udivti3", {4, false, false, 2, {ValueType::I64, ValueType::I64, ValueType::I64, ValueType::I64}, std::nullopt, 0, {{"RAX", 64}, {"RDX", 64}}}}`
     - 同形补充 `__divti3`、`__umodti3`、`__modti3`。
2. **修复 `void` 已知外部原型返回门控（`lib/passes/register/NativeRegisterInterfaceRewrite.cpp` L667–685）**：
   - 在跳过 `addConservativeUnknownReturnSlots` 的条件中增加 `prototype->MaxReturnRegisters == 0 || prototype->NoReturn`。
3. **升级 `eraseDeadNativeFrameSaves`（`lib/passes/register/NativeRegisterInterfaceRewrite.cpp` L148–319 及调用点 L2650/L2660）**：
   - worklist 中遇到 `llvm::ICmpInst` 直接 `continue`（不标 `escaped`）；
   - 将 `eraseDeadNativeFrameSaves` 扩展为同时接收 `Units`、`Abi`、`Demand`（或函数→`SummaryFacts`），即使同帧其他子对象逃逸（`escaped == true`，只要全帧的常量偏移 `loadRanges` 与 `stores` 收集完整）：
     - 对每条没有被任何非死 `loadRanges` 重叠读到的常量偏移 `store`：
       - 若 `!escaped`：按原逻辑直接删除；
       - 若 `escaped`：仅当 `store->getValueOperand()` 是读取 `Abi.Unaffected` 中某寄存器全局 `@CS_REG` 的 `LoadInst`（且该函数在 `Demand` 中对 `@CS_REG` 满足已证保留：`MayUseEntry` 为空/0 且 `MayBeDefined` 为空/0，并且该槽位范围未被帧内任何 `ptrtoint` 直接取址）时，安全删除该死 callee-saved 序言 `store`，并调用 `llvm::RecursivelyDeleteTriviallyDeadInstructions(storedValue)` 使级联死读立刻死亡！
   - 注意：保留 `while (changed)` 定点循环，确保像 `FUN_2655b0` 这类两层保存/恢复链可连续清理干净。

## 3. 分解实施步骤（交由 `dsh` 在副 worktree `/sn640/NotDec-bin2llvm2` 执行）

- **范围**：仅允许修改 `lib/abi/NativeExternalPrototype.cpp`、`lib/passes/register/NativeRegisterInterfaceRewrite.cpp`、`tests/native_register_interface_test.cpp`；禁止修改 `logs/`、禁止 `git commit`/`git push`、禁止重链 `notdec-native-llvm`、禁止跑全量 `ctest`。
- **步骤**：
  1. 阅读 `lib/abi/NativeExternalPrototype.cpp` L315–350 与 L510–530、`lib/passes/register/NativeRegisterInterfaceRewrite.cpp` L145–325、L660–695、L2645–2670；
  2. 补齐标准 C++/libgcc 原型与 `MaxReturnRegisters == 0` 门控；
  3. 升级 `eraseDeadNativeFrameSaves`（放行 `ICmpInst` + 逃逸帧上安全删已证保留 callee-saved 死保存）；
  4. 在 `tests/native_register_interface_test.cpp` 新增 3 项回归单测并接入 `main()`：
     - `testKnownVoidExternalDeleteStaysVoid`（`_ZdlPv` 在调用后 `RAX` 即使有 `call_out` 也不补出 `i64` 返回槽，保持 `void`）；
     - `testUdivti3ReturnsRaxAndRdxPair`（调用 `__udivti3` 后同时读 `RAX`/`RDX`，重写为 `{ i64, i64 }` 返回且无 `RDX.clobber_read`）；
     - `testEraseDeadCalleeSavedStoreOnEscapedAndICmpFrame`（(a) 帧有 `icmp` 死比较时删死保存；(b) 帧低偏移经 `ptrtoint` 逃逸给外部调用、高偏移存已证保留 `RBX.entry` 且无读者时删该 `store` 与 `load @RBX`，但绝不删逃逸低偏移槽上的普通 `store`！）。
  5. 编译并运行：`ninja -C build native_register_interface_test && build/bin/native_register_interface_test`。

## 4. 实测与验收记录

### 4.1 实施提交
- **`852bfb8`**：
  - `lib/abi/NativeExternalPrototype.cpp`：补充标准 C++ Itanium ABI（`_ZdlPv`/`_ZdlPvm`/`_ZdaPv`/`_ZdaPvm`/`_Znwm`/`_Znam`）与 libgcc 128 位算术（`__udivti3`/`__divti3`/`__umodti3`/`__modti3`，`{RAX, RDX}`）内置原型；
  - `lib/passes/register/NativeRegisterInterfaceRewrite.cpp`：`buildKnownExternalReturnSlots` 补齐 `prototype->MaxReturnRegisters == 0 || prototype->NoReturn` 门控；`eraseDeadNativeFrameSaves` 放行 `ICmpInst` 并在逃逸帧上安全删除无读者的已证保留 callee-saved 序言 `store` 及级联死读；
  - `tests/native_register_interface_test.cpp` 新增 3 项回归单测。

### 4.2 验收结果（合流 `c65bf7e`）
- **单测**：`native_register_interface_test` 退出 0；12 项核心 `ctest` 12/12 通过。
- **`hexx64` 里程碑对比**（基线 `09d1781` `/tmp/t11-hexx.bc` → `c65bf7e` `/tmp/w3-hexx.bc`，LLVM 22 `llvm-as` + `opt -passes=verify` 通过，`HEXX64_WALL=126.67s`）：
  - 总残留寄存器读：**`306 → 177`（-129，下降 42.2%）**，`unknowns=0`、`partial_writes=0`、`poison_operand_instructions=0`；
  - `RDX` 残留读：**`39 → 29`（-10）**，`intrinsic` sink **`12 → 6`（-6）**，`FUN_da7a0` 的 6 条 `__udivti3` `RDX.clobber_read` 全部消除（0 reads）；
  - `FUN_270b80` 全部 5 条 callee-saved 读消除（0 reads）；
  - `_ZdlPvm`/`_ZdlPv` 恢复标准 `void` 签名（配合 Plan 3 `c65bf7e` 根函数门控，158 个 deleting destructor 与 `_M_erase` 全部恢复 `void` 且 0 reads）。
- **已知遗留小项**：
  - `FUN_1f95f0`（6 条 callee-saved 读）因帧指针参与非常量 `sub i64 (add frame+32, 1024), %cur`，`eraseDeadNativeFrameSaves` 保守标 `hasUnknownEscape = true` 未清理，留待下轮处理。
