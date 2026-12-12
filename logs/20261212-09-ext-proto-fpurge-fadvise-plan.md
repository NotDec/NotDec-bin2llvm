# 补全缺失的 POSIX/glibc 外部函数原型（`__fpurge`、`posix_fadvise` 等）修复静默丢参语义偏差

- **日期**：2026-12-12
- **Reviewer 分支 / Worktree**：`fix-ext-proto-fpurge-fadvise`（`/sn640/NotDec/external/NotDec-bin2llvm/worktrees/NotDec-bin2llvm2`）
- **归属判定**：**静态分析算法问题 — 默认外部原型表缺失**（纯 bug 修复，不涉及 `Arch2.md` 分析阶段增减）

## 1. 问题复现与根因分析

通过 `NotDec-bin2llvm-Bench` 语义等价验证（run `20261212-clang22-pilot6-sem-equiv`），在 `clang22/O2/base64` 与 `clang22/O2/cut` 中捕获到 4 例**0 残留寄存器读且 `opt -passes=verify` 通过、但语义明显错误**的静默丢参问题：

1. **`fpurge`（`FUN_38e0 @ 0x38e0`，`O2/base64`、`O2/cut`）**
   - 反汇编：`push %rax; call __fpurge@plt; xor %eax,%eax; pop %rcx; ret`（透传 `%rdi` 即 `FILE *fp` 给 `__fpurge`）。
   - 当前 lifted IR：`define internal void @FUN_38e0() { call void @__fpurge(); ret void }`——完全丢掉了参数 `%rdi`！
   - 根因：`lib/abi/NativeExternalPrototype.cpp` 默认外部原型表缺失 `"__fpurge"`（`<stdio_ext.h>`，`void __fpurge(FILE *)`，1 整型/指针参、无返回值），导致未知外部函数按 0 参处理，入口 `%rdi` 活跃性为 0 被静默裁剪。

2. **`fadvise`（`FUN_3800 @ 0x3800`，`O2/base64`、`O2/cut`）**
   - 反汇编：`mov %esi,%ebx; call fileno@plt; mov %eax,%edi; xor %esi,%esi; xor %edx,%edx; mov %ebx,%ecx; pop %rbx; jmp posix_fadvise@plt`（尾调用 4 参 `posix_fadvise(fd, 0, 0, advice)`）。
   - 当前 lifted IR：`define internal void @FUN_3800(i64 %RDI.arg) { ... call i64 (...) @posix_fadvise(i64 %fd, i64 0, i64 0, i64 0) }`——丢掉了第 2 形参 `%esi`（`advice`），传给 `posix_fadvise` 的第 4 实参变成常量 `0`！
   - 根因：`lib/abi/NativeExternalPrototype.cpp` 默认外部原型表缺失 `"posix_fadvise"`（`<fcntl.h>`，`int posix_fadvise(int fd, off_t offset, off_t len, int advice)`，4 参、返回 `int`），回退到变参/启发式签名导致第 4 参丢失。

同时顺手核对并补齐同属 `<stdio_ext.h>` / `<fcntl.h>` 在 coreutils 中常见的同类缺失原型：
- `"__fpurge"`：1 参（`FILE*`），非变参，非 noreturn，0 返回值（`ReturnCount = 0`）
- `"__fpending"`：1 参（`FILE*`），返回 `size_t`
- `"__fbufsize"` / `"__flbf"` / `"__freadable"` / `"__fwritable"` / `"__freading"` / `"__fwriting"`：1 参（`FILE*`），返回整型
- `"posix_fadvise"` / `"posix_fadvise64"`：4 参（`int, off_t, off_t, int`），返回 `I32`
- `"posix_fallocate"` / `"posix_fallocate64"`：3 参（`int, off_t, off_t`），返回 `I32`
（注：添加前须检查表中是否已存在，避免重复 key。）

## 2. 允许修改的文件白名单与参考行号

- `lib/abi/NativeExternalPrototype.cpp`（参考第 595–625 行、740–755 行及同文件其他 `ReturnCount = 0` 的 void 原型写法）
- `tests/native_register_interface_test.cpp`（参考第 2777–2810 行，补充针对 `__fpurge`、`posix_fadvise` 等默认原型的断言，以及一个最小正例验证调用 `__fpurge(rdi)` / `posix_fadvise(fd, 0, 0, advice)` 时不会丢参）

## 3. Soundness 护栏与验收规格

- 只添加 POSIX / glibc 标准库中签名固定、跨版本稳定的 C ABI 原型，绝不猜测非标准或平台歧义原型。
- **轻量单测验收**：
  1. `ninja -C build native_register_interface_test && ./build/bin/native_register_interface_test`（必须 100% pass）；
  2. 增量重编 `ninja -C build notdec-native-llvm` 后，在 `/tmp/test-fix-fpurge-fadvise/` 对 `/sn640/NotDec-bin2llvm-Bench/binaries/coreutils/clang22/O2/base64` 复跑 `notdec-native-llvm`（复用既有 `.gtirb` 快照 `/sn640/NotDec-bin2llvm-Bench/snapshots/coreutils/clang22/O2/base64.gtirb`），检查：
     - `opt -passes=verify` 通过，`--register-read-audit` 残留读仍为 `0`；
     - `FUN_38e0`（`fpurge`）恢复为 1 参并调用 `@__fpurge(i64 %RDI.arg)`；
     - `FUN_3800`（`fadvise`）恢复为 2 参并把第 2 参正确传给 `@posix_fadvise` 第 4 参；
     - 用 `scripts/native-sem-equiv-verify.py` 复测 `O2/base64` 确认 `fpurge` 与 `fadvise` 由 `NEQ` 转为 `EQ`！

## 4. 审计与验收结果

- **改动文件**：`lib/abi/NativeExternalPrototype.cpp`（+16，新增 `<stdio_ext.h>` 8 项与 `posix_fadvise`/`posix_fallocate` 4 项原型）、`tests/native_register_interface_test.cpp`（+49，新增 `testStdioExtAndPosixFadvisePrototypes` 断言全部 12 项原型）。
- **独立复跑单测**：`./build/bin/native_register_interface_test` 退出码 `0`。
- **代表 case 复跑（`clang22/O2/base64`）**：
  - `opt -passes=verify` 通过，`--register-read-audit` 残留读 `0`；
  - `FUN_38e0`（`fpurge`）：从 0 参恢复为 `define internal void @FUN_38e0(i64 %RDI.arg)` 并调用 `@__fpurge(i64 %RDI.arg)`；
  - `FUN_3800`（`fadvise`）：从 1 参恢复为 `define internal void @FUN_3800(i64 %RDI.arg, i32 %RSI.arg)` 并将 `%RSI.arg` 正确传入 `@posix_fadvise` 第 4 实参；
  - Alive2 语义等价：`fpurge` 与 `fadvise` 均由 `NEQ` 转为 `EQ`，`O2/base64` 整体从 `EQ=13 / NEQ=3` 提升至 `EQ=16 / NEQ=1`。
