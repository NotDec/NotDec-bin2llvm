# 20261211-02 Coreutils 外部原型表补齐（void 语义与常用 libc/gnulib 接口）

## 0. Dispatcher 分诊说明（问题归类与来源）

- **来源基准**：2026-12-11 的只读盘点（见 `logs/20261211-01-coreutils-entry-gap-closure-plan.md` 同批），以及 `lib/abi/NativeExternalPrototype.cpp` 内置表与 coreutils 调用面的交叉核对。
- **处理方式**：按用户指示，本单**不通过 agy 派发**，由当前会话以 Reviewer 身份在独立 worktree 中驱动 `dsh` 完成，与 `fix/entry-gap-closure` 并行。
- **问题类别**：内置 `defaultNativeExternalPrototypes()` 的覆盖缺口与 void 语义过近似：
  - 缺失常用接口：`error`/`error_at_line`、`warn`/`warnx`/`err`/`errx` 及 `v*` 变体、`gettext` 族（`dgettext`/`ngettext`/`dngettext`/`textdomain`/`bindtextdomain`）、`fnmatch`、`regcomp`/`regexec`/`regfree`、`iconv_open`/`iconv`/`iconv_close`、`openat`/`fstatat`/`unlinkat`/`renameat`/`readlinkat`、`getrandom`、`mbrtowc`、`wcwidth`。
  - 真 void 函数仍按“最多 1 个返回寄存器”处理：`free`、`perror`、`tzset`、`setbuf`、`closelog`、`endutxent`；`rewind`/`clearerr`/`flockfile`/`funlockfile` 未登记。
- **影响**：这些调用在 coreutils 里大量出现（`error`/`version_etc`/`mbrtowc`/`openat` 等），缺原型时只能按调用点证据推断固定前缀/返回槽，容易把无关寄存器算成参数证据或保留虚假返回槽。
- **建议分支名**：`fix/prototype-table`
- **不在本单范围**：
  - 不修改 `error`/`error_at_line` 的条件 noreturn 特判（`RegisterEliminationModel.cpp` 的 `isConditionalNonZeroStatusNoReturnCallee`）；新增原型必须 `NoReturn=false`。
  - 不改 ABI/接口重建算法，不处理栈变参、动态格式串、间接调用。
  - 不改动既有非 void 条目的返回语义，只改上列确证 void 的条目。

## 1. 问题现象与关键指标

- `grep` 内置表可见：`free {1,false}`、`perror {1,false}`、`tzset {0,false}`、`setbuf {2,false}`；`error`/`gettext`/`fnmatch`/`iconv_*`/`openat`/`mbrtowc`/`wcwidth` 不存在。
- 该表是编译期数据，不影响当前 `--register-read-audit` 读数，但会影响 `inferExternalCallShapes` / 返回槽构建的证据质量；属于“预防性 + 后续清理”的数据修复。

## 2. 精确复现方式

```bash
cd /sn640/NotDec/external/NotDec-bin2llvm
grep -n '"error"\|"gettext"\|"fnmatch"\|"iconv\|"openat"\|"mbrtowc"\|"wcwidth"\|"free"\|"perror"' lib/abi/NativeExternalPrototype.cpp

ninja -C build native_register_core_test
./build/bin/native_register_core_test
```

## 3. 验收要求

- 新增原型条目字段正确（`FixedArgs`/`VarArg`/`NoReturn`/`MaxReturnRegisters`/`TypedReturn`/`MaxArgs`），并有单测逐项断言。
- 既有 `native_register_core_test`、`native_pipeline_config_test` 全绿；不引入非 void 条目的返回语义变化。
- 若后续重链 `notdec-native-llvm`，抽 1 个使用 `error` 的 case（如 `Os/dd`）确认 audit 读数不增加、LLVM 22 verify 通过；未重链则在日志中明确标注“未做真实 case 复测”。

---

## 4. Reviewer 根因与修改规格（2026-12-11）

### 4.1 根因

`defaultNativeExternalPrototypes()` 是纯数据表，缺条目/缺 void 标记会让未知外部调用路径按“最多 1 个返回寄存器 + 调用点证据前缀”处理：
- 缺 `error`/`gettext`/`fnmatch`/`iconv_*`/`openat`/`mbrtowc`/`wcwidth` 等，调用点的固定前缀只能靠寄存器写证据猜；
- `free`/`perror`/`tzset`/`setbuf`/`closelog`/`endutxent` 是确证 void，却仍保留 1 个返回槽，可能在调用后保留虚假返回观察。

本单只补数据与单测，不改分析算法、不改 `error` 的条件 noreturn 特判（新增条目一律 `NoReturn=false`）。

### 4.2 允许修改的文件白名单

- `lib/abi/NativeExternalPrototype.cpp`
- `tests/native_register_core_test.cpp`

禁止修改其它任何文件；禁止 `git commit` / `git push`（由 Reviewer 审后提交）。

### 4.3 新增条目（插在 `defaultNativeExternalPrototypes()` 的 `};` 之前，L1006 `writev` 之后）

```cpp
      // gnulib/glibc 常用接口（2026-12-11 补齐）
      {"bindtextdomain", {2, false, false, 1, {}, ValueType::PointerSized}},
      {"dgettext", {2, false, false, 1, {}, ValueType::PointerSized}},
      {"dngettext", {4, false, false, 1, {}, ValueType::PointerSized}},
      {"err", {1, true, true, 0}},
      {"errx", {1, true, true, 0}},
      {"error", {3, true, false, 0}},
      {"error_at_line", {5, true, false, 0}},
      {"fnmatch", {3, false, false, 1, {}, ValueType::I32}},
      {"fstatat", {4, false, false, 1, {}, ValueType::I32}},
      {"getrandom", {3, false, false, 1, {}, ValueType::PointerSized}},
      {"gettext", {1, false, false, 1, {}, ValueType::PointerSized}},
      {"iconv", {5, false, false, 1, {}, ValueType::PointerSized}},
      {"iconv_close", {1, false, false, 1, {}, ValueType::I32}},
      {"iconv_open", {2, false, false, 1, {}, ValueType::PointerSized}},
      {"mbrtowc", {4, false, false, 1, {}, ValueType::PointerSized}},
      {"ngettext", {3, false, false, 1, {}, ValueType::PointerSized}},
      {"openat", {3, true, false, 1, {}, ValueType::I32, 4}},
      {"readlinkat", {4, false, false, 1, {}, ValueType::PointerSized}},
      {"regcomp", {3, false, false, 1, {}, ValueType::I32}},
      {"regexec", {5, false, false, 1, {}, ValueType::I32}},
      {"regfree", {1, false, false, 0}},
      {"renameat", {4, false, false, 1, {}, ValueType::I32}},
      {"textdomain", {1, false, false, 1, {}, ValueType::PointerSized}},
      {"unlinkat", {3, false, false, 1, {}, ValueType::I32}},
      {"verr", {3, false, true, 0}},
      {"verrx", {3, false, true, 0}},
      {"verror", {4, false, false, 0}},
      {"verror_at_line", {6, false, false, 0}},
      {"vwarn", {2, false, false, 0}},
      {"vwarnx", {2, false, false, 0}},
      {"warn", {1, true, false, 0}},
      {"warnx", {1, true, false, 0}},
      {"wcwidth", {1, false, false, 1, {}, ValueType::I32}},
      {"rewind", {1, false, false, 0}},
      {"clearerr", {1, false, false, 0}},
      {"flockfile", {1, false, false, 0}},
      {"funlockfile", {1, false, false, 0}},
```

### 4.4 既有条目改为 void（MaxReturnRegisters=0）

- L606 `{"free", {1, false}}` → `{"free", {1, false, false, 0}}`
- L734 `{"perror", {1, false}}` → `{"perror", {1, false, false, 0}}`
- L992 `{"tzset", {0, false}}` → `{"tzset", {0, false, false, 0}}`
- L887 `{"setbuf", {2, false}}` → `{"setbuf", {2, false, false, 0}}`
- L551 `{"closelog", {0, false}}` → `{"closelog", {0, false, false, 0}}`
- L566 `{"endutxent", {0, false}}` → `{"endutxent", {0, false, false, 0}}`

### 4.5 单测

在 `tests/native_register_core_test.cpp` 的 `testBuiltinMathExternalPrototypes()`（L2951–2987）之后新增 `testBuiltinLibcPrototypeTableGaps()`，逐项断言：

- `error`：`FixedArgs==3 && VarArg && !NoReturn && MaxReturnRegisters==0`；
- `error_at_line`：5/vararg/非 noreturn/0；
- `warn`：1/vararg/0；`err`：1/vararg/NoReturn/0；
- `gettext` 1 + PointerSized；`ngettext` 3 + PointerSized；
- `fnmatch` 3 + I32；`openat` 3 + vararg + `MaxArgs==4` + I32；`fstatat` 4 + I32；
- `iconv_open` 2 + PointerSized；`iconv` 5 + PointerSized；`iconv_close` 1 + I32；
- `mbrtowc` 4 + PointerSized；`wcwidth` 1 + I32；
- `free`/`perror`/`setbuf`/`regfree`：`MaxReturnRegisters==0`。

并在 `main()`（L7588 `ok &= testBuiltinMathExternalPrototypes();` 之后）注册 `ok &= testBuiltinLibcPrototypeTableGaps();`。

### 4.6 验收

```bash
cd "$WT"
ninja -C build native_register_core_test
./build/bin/native_register_core_test
```

要求 exit 0；不改动无关测试；不重链 `notdec-native-llvm`（真实 case 复测留给后续全量 run）。

---

## 5. 执行、审计与验收记录（2026-12-11）

### 5.1 dsh 工单

- 工单 1（`session-2615fbf4-0590-4aae-9b6f-be581cf8372b`，exit=0，completed）：在 `defaultNativeExternalPrototypes()` 追加 37 条新原型、删除 1 处重复 `__assert_fail`、把 `free/perror/tzset/setbuf/closelog/endutxent` 改为 `MaxReturnRegisters=0`，并新增 `testBuiltinLibcPrototypeTableGaps()`。
- 工单 2（`session-9274a280-d305-448e-aefa-733ee3240eda`，exit=0，completed）：按审计结论撤销上述 6 个既有条目的 void 改动（保留新增条目与 `regfree` 的 0 返回槽），同步删除对应单测断言。

### 5.2 审计发现（为什么撤销 6 个既有 void 改动）

首轮改动后重跑 `Os/dd,ls,cp,install`（run `verify-prototype-table`）发现 `cp` 1→4、`install` 2→5：`FUN_1334d` 在 `call error(0,...); call free(...)` 之后读取 `@RAX` 作为返回值（3 条 `range_entry` 读）。对照反汇编 `0x133f7` 可见该 RAX 是 epilogue 的 stack canary 值 / `pop %rax` 恢复值，IR 目前没有把这条栈来源正确接到返回值上；此前 `free` 按“最多 1 个返回寄存器”处理，恰好把这个缺口掩盖成 `free` 的返回槽。

这是**被 void 语义暴露出来的既有 epilogue 返回建模问题**，不是原型条目本身错误；本单不越界修 stack/epilogue，先撤销 6 个既有条目的 void 改动，保留纯新增条目（`error`/`err`/`warn`/`gettext`/`regfree` 等新条目仍按正确 void 语义登记）。该 epilogue 缺口另立后续单。

### 5.3 最终验收

- `ninja -C build native_register_core_test` → exit 0；`./build/bin/native_register_core_test` → exit 1，但与 `main` 既有二进制（2026-12-02 构建）完全相同的 2 条既有失败：`high partial read is missing after entry raw read fallback`、`mixed call boundary unknown was not attributed to the call`；新增 `testBuiltinLibcPrototypeTableGaps` 无失败输出。
- 重链 `notdec-native-llvm` 成功。
- 增量重跑（`--start-stage stack-frame-rewrite`，run `verify-prototype-table-2`，4/4 `verify=True`）：

| Case | 改动前 reads | 改动后 reads | 变化 |
|---|---:|---:|---|
| `Os/dd` | 2 | **0** | -2 |
| `Os/ls` | 3 | 3 | 0 |
| `Os/cp` | 1 | 1 | 0 |
| `Os/install` | 2 | 2 | 0 |
| 合计 | 8 | **6** | -2 |

- 未做：全量 107×4 回归、`native_pipeline_config_test`、其余 coreutils case；留待下一次全量 run。

### 5.4 变更清单

- `lib/abi/NativeExternalPrototype.cpp`：+37 条新原型（error/error_at_line、warn/warnx/err/errx 及 v* 变体、gettext 族、fnmatch、regcomp/regexec/regfree、iconv 族、openat/fstatat/unlinkat/renameat/readlinkat、getrandom、mbrtowc、wcwidth、rewind/clearerr/flockfile/funlockfile）；删除 1 处重复 `__assert_fail`。
- `tests/native_register_core_test.cpp`：新增 `testBuiltinLibcPrototypeTableGaps()` 并在 `main()` 注册。

---

## 6. 合流后回归与收敛（2026-12-11 14:4x）

### 6.1 回归现象

D 单（`69f3944`）合流后做独立回归检查，发现 `O2/install`、`O2/mv` 由 **0** 变为 **9** 条 `RAX.clobber_read`（`O2/cp` 17→8）。IR 形态一致：

```llvm
%31 = call i64 @dcgettext(i64 0, i64 125844, i64 5)
call void (i64, i64, i64, ...) @error(i64 0, i64 %RSI.arg.wide113, i64 %31, i64 %30)
%RAX.clobber_read = call i24 @notdec.partial_read.i64.i24(ptr nonnull @RAX, i64 8)
%RAX.clobber_read138 = call i8 @notdec.partial_read.i64.i8(ptr nonnull @RAX, i64 0)
br label %common.ret
```

### 6.2 归因

不是 D 的 LiveOut 判据，而是本单新增的 `{"error", {3, true, false, 0}}` / `{"error_at_line", {5, true, false, 0}}`：`error` 被登记为 `MaxReturnRegisters=0` 后，调用点不再有 RAX 返回槽，O2 代码路径在 `error` 之后读 RAX（epilogue 返回值/`common.ret`）就落成 honest 读。这与 §5.2 中 `free` 暴露的是同一类既有 epilogue/返回建模缺口；Os 路径没有触发，O2 触发。

### 6.3 收敛

在 epilogue 缺口修复前，`error`/`error_at_line` 暂时保留 `MaxReturnRegisters=1`（仍保留 `FixedArgs`/`VarArg` 与 `NoReturn=false`），避免把 O2 install/mv 从 0 打回 9；等 epilogue/返回建模单完成后再改回 0。单测同步断言 1。

验收：`O2/install`、`O2/mv` 恢复 0；`O3/[`/`test` 保持 D 单后的 17；`O2/cp` 不高于 8。

### 6.4 收敛验证（2026-12-11）

- `error`/`error_at_line` 改为 `MaxReturnRegisters=1`，`FixedArgs`/`VarArg`/`NoReturn=false` 不变；单测断言同步为 1。
- 重链工具后增量复跑：
  - `O2/install`、`O2/mv`：各 **0**（回归消除）；
  - `O2/cp`：**0**（此前 17→8，现归零）；
  - `O3/[`、`O3/test`：各 **17**（D 单的 RSI 改善保持，剩 RCX=15 + 2 条 honest 读）；
  - 5/5 `verify_ok=true`。
- 结论：`error` 的 void 返回语义等 epilogue/返回建模缺口修复后再改回 0；当前以 `MaxReturnRegisters=1` 保守表示，不影响参数/变参形状。
