# Win64 MSVC `/GS` Stack Cookie 清理计划

## 用户原始 Prompt
> Unobserved 读是什么意思？继续按照同样流程规划并推进吧

## 1. 归属判定与根因分析

- **归属**：静态分析算法（已有 `NativeStackCanaryCleanup` pass 扩展，不增减 `Arch2.md` 分析阶段）。
- **现象**：Win64 MSVC PE Wave 2 全量 165 个 PE 仅剩 **50 条读**（分布在 29 个 case），其中 `RSP=29, RAX=12` 合计 **41 / 50（82%）**。
- **精确根因**（通过 `O2/fp-convert` 与 `Od/huffbench` IR 定位）：
  - MSVC `/GS` 编译保护函数时：
    - 序言：`%c = load i64, ptr inttoptr (i64 C_cookie to ptr)` -> `%x = xor i64 %c, %frame_or_rsp` -> `store i64 %x, ptr %slot`；
    - 尾声：`%s = load i64, ptr %slot` -> `%v = xor i64 %s, %frame_or_rsp` -> `store i64 %v, ptr @RCX` -> `call void @__security_check_cookie()`（`Od` 下可能经过 1 块 `jmp` thunk）。
  - `__security_check_cookie`（如 `O2/fp-convert` `FUN_140001450`）：
    - 从同一常量地址 `C_cookie` 加载 `i64` 并与 `@RCX` 比较相等；
    - 用 `llvm.fshl.i64(%RCX, %RCX, 16)`（`rol rcx, 16`）检查高 16 位为 0（`trunc i64 to i16`, `icmp eq i16, 0`）；
    - 通过则直接返回，失败则 `tail call` / `call` 至 `__report_gsfailure`（如 `.L_140001718` / `FUN_1400026a8`，内含 `IsProcessorFeaturePresent(23)` + `notdec.register.userop.swi.i64.i8(i8 41)` 即 `int 0x29` fastfail）。
  - 未清理 `/GS` 检查导致 `__security_check_cookie` 残留 `RAX.entry.gap_read`、`__report_gsfailure` 残留 `RSP.entry`（读取返回地址构造异常上下文）！

## 2. 精确修改规格

### 允许修改的文件白名单
1. `lib/passes/stack/NativeStackCanaryCleanup.cpp`
2. `tests/native_pe_test.cpp`

### 详细设计（遵循 `docs/MatchingCompiler.md`）

1. **`lib/passes/stack/NativeStackCanaryCleanup.cpp`**：
   - 仅在 `isX86_64Win64Abi(*abi)` 下于 `runNativeStackCanaryCleanup` 中增加 MSVC `/GS` 清理阶段（`cleanupWin64GsStackCookies(module)`）：
   - **严格识别 `isMsvcReportGsFailure(const llvm::Function &fn)`**：
     - 非声明、无参数（在 SSA 前）或任意签名；
     - 函数内包含对 `IsProcessorFeaturePresent` 的调用（参数或前序写 `@ECX`/`@RCX` 为 `23`）以及 `notdec.register.userop.swi.i64.i8(i8 41)`（`int 0x29` `__fastfail`），或直接调用已知的 `isMsvcReportGsFailure` 包装。
   - **严格识别 `matchMsvcSecurityCheckCookie(const llvm::Function &fn)` -> `std::optional<MsvcCookieCheckInfo>`**：
     - 支持 1 跳薄 thunk（仅含单个 `call`/`tail call` + `ret` 的 `internal` 包装）；
     - 主体函数：
       1. 在入口块从常量地址 `C_cookie`（`load i64, ptr inttoptr (i64 C_cookie to ptr)`）或全局指针读取 64-bit cookie，并与 `load i64, ptr @RCX` 做 `icmp eq`；
       2. 存在 `llvm.fshl.i64(..., 16)`（或 `icmp ult %RCX, 281474976710656`）高 16 位零检查；
       3. 仅有一处非 helper 的外部/内部调用，且目标满足 `isMsvcReportGsFailure`（允许通过 1 跳 thunk）；
       4. 除写 `@RCX` 与标志寄存器 `{CF, OF, SF, ZF, PF, AF}` 外，不写任何内存或其他通用/向量寄存器；
       - 返回 `{CookieAddr = C_cookie, ReportFn = reportFn}`。
   - **清理调用方与死辅助函数**：
     1. 对每个调用 `checkFn`（或其 thunk）的 `call void @checkFn()`：
        - 在同基本块内向前找紧邻的 `store i64 %v, ptr @RCX`（中间只允许不写 `@RCX` 的栈/寄存器指令，不跨越其他普通 `call`）；
        - 验证 `%v` 是 `xor i64 %loaded, %salt`（或直接 `%loaded`，其中 `%loaded` 来自局部帧槽 `%slot` 的 `load i64`），且在函数内该 `%slot` 的写来自 `xor i64 %cookieLoad, %salt2`（或 `%cookieLoad`），其中 `%cookieLoad` 是从同一 `C_cookie` 地址加载的 `i64`；
        - 确认 `%slot` 无其他逃逸用途后：删除 `call @checkFn()`、删除死 `store @RCX` / `xor` / `%loaded` 以及序言的 `store %slot` / `xor` / `%cookieLoad`（递归清理平凡死指令）。
        - （注：即使个别 CRT 启动函数以非常规方式调用 `__security_check_cookie`，只要调用点验证不通过就保守保留该调用点，绝不误删！）
     2. 全部调用点处理完毕后，按顺序清理已 `use_empty()` 的 `internal` 函数：先删 thunk，再删 `checkFn`，最后删 `reportFn`（仅当 `hasInternalLinkage() && use_empty()`）。

2. **`tests/native_pe_test.cpp`**：
   - 新增正例：`testWin64MsvcGsCookieCleanupRemovesCheckAndHelpers`（构造 Win64 模块含 `internal` `@report_gsfailure`、`@security_check_cookie` 和 `@protected_fn`，验证 `runNativeStackCanaryCleanup` 清理调用、序言/尾声 XOR 与死辅助函数，且模块 verify OK）；
   - 新增负例：`testWin64MsvcGsCookieCleanupSkipsNonMatchingHelper`（若 helper 额外写入外部内存或未调用 `report_gsfailure`，确认保守跳过）。

## 3. 轻量验收标准

1. `ninja -C build native_pe_test notdec-native-llvm` 编译 0 错误；
2. `./build/bin/native_pe_test` 全部 PASS；
3. 对真实 PE 样本 `O2/fp-convert.exe`、`O1/fp-convert.exe`、`Od/fp-convert.exe`、`O2/huffbench.exe` 运行 `notdec-native-llvm --all-confirmed`，验证 LLVM 22 `llvm-as` + `opt -passes=verify` 全部通过，且 `O2/fp-convert.exe`、`O1/fp-convert.exe` 残留读降至 **0**（或极低）；
4. x86_64 Linux `fortune` 回归 0 reads / 0 unknown / verify OK。

## 4. 实施与验收结果（2026-12-16）

- **改动文件**：
  - `lib/passes/stack/NativeStackCanaryCleanup.cpp`（+1177）：在 `isX86_64Win64Abi(*abi)` 下新增 `cleanupWin64GsStackCookies`，实现 `isMsvcReportGsFailure`、`matchMsvcSecurityCheckCookie`（支持 1 跳 `internal` thunk）、调用点前向 cookie 槽校验与序言/尾声清理，以及按 `thunk -> checkFn -> reportWrapper -> reportFn` 顺序删除已 `use_empty()` 的 `internal` 辅助函数。
  - `tests/native_pe_test.cpp`（+298）：新增 `testWin64MsvcGsCookieCleanupRemovesCheckAndHelpers`（正例）与 `testWin64MsvcGsCookieCleanupSkipsNonMatchingHelper`（负例：额外写外部内存、缺少 `report_gsfailure` 调用）。
- **二次审计与独立复验**：
  - `./build/bin/native_pe_test`：100/100 PASS（exit 0）；
  - `O2/fp-convert.exe`：LLVM 22 verify OK，`reads 3 → 0`（`main` 尾声清理为直接 `call printf + ret i64 0`）；
  - `O1/fp-convert.exe`：LLVM 22 verify OK，`reads 3 → 0`；
  - `O2/huffbench.exe`：LLVM 22 verify OK，`reads 7 → 0`；
  - `Od/fp-convert.exe`：LLVM 22 verify OK，`reads 4 → 1`（仅剩 `Od` thunked `__chkstk` 1 条 `GS_OFFSET`）；
  - x86_64 `fortune` 回归：LLVM 22 verify OK，**0 reads / 0 unknown**。
