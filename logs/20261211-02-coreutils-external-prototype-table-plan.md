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
