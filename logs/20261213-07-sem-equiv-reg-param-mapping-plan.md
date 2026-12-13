# 修复 `scripts/sem_equiv/canonicalize.py` Wrapper 按寄存器名映射形参（解决跳过前序死参时错位绑定，覆盖 `rpl_fts_set` 28 + `get_permissions` 12 等 40+ 例）

- **日期**：2026-12-13
- **Reviewer 分支 / Worktree**：`fix-sem-equiv-reg-param-mapping`（`/sn640/NotDec/external/NotDec-bin2llvm/worktrees/NotDec-bin2llvm2`）
- **归属判定**：**验证器 Wrapper 构造 Bug**（仅改 `scripts/sem_equiv/canonicalize.py`，不改 C++ 代码与 `Arch2.md`）

## 1. 问题复现与精确根因

当函数的 GT 签名中前序参数为死参（函数体未使用）时，NotDec 按真实活跃性裁剪掉死参，保留的形参以 x86-64 SysV ABI 寄存器名命名：
- `O0/chcon/rpl_fts_set`（28 例）：GT 签名为 `(ptr %sp, ptr %p, i32 %instr)`，其中 `%sp`（`RDI`）为死参；Lifted 签名为 `define void @FUN_6350(i64 %RSI.arg, i32 %RDX.arg)`（对应 GT 参数 **1 和 2**）。
- `O0/cp/get_permissions`（12 例）：GT 签名为 `(ptr %name, i32 %desc, i32 %mode, ptr %ctx)`，其中 `%name`（`RDI`）、`%desc`（`RSI`）为死参；Lifted 签名为 `define i32 @FUN_16220(i32 %RDX.arg, i64 %RCX.arg)`（对应 GT 参数 **2 和 3**）。

**精确根因**：`canonicalize.py` 构造 ABI wrapper `@<gt_name>` 调用 `@<gt_name>_lifted(...)` 时，按**位置下标 `0, 1, ...`** 把 `%gt_arg0`、`%gt_arg1` 传给 `_lifted`，完全忽略了 Lifted 参数名携带的 SysV ABI 寄存器槽位（`RDI→0, RSI→1, RDX→2, RCX→3, R8→4, R9→5`，以及浮点 `XMM0..XMM7` 对应浮点参数序），导致 `get_permissions` 把 `name`/`desc` 错传给了 `mode`/`ctx`，`rpl_fts_set` 把 `sp`/`p` 错传给了 `p`/`instr`！

## 2. 修复规格

- **允许修改的文件白名单**：`scripts/sem_equiv/canonicalize.py`
- **核心修改**：
  1. 解析 GT 签名的整型/指针参数列表（按 SysV ABI 依次分配寄存器槽 `RDI, RSI, RDX, RCX, R8, R9`；超过 6 个则进入栈槽 `stack_0, ...`）与浮点参数列表（`XMM0..XMM7`）；
  2. 解析 Lifted 函数形参名（或 `!notdec.register.params` 元数据）中的寄存器名（匹配 `%?(RDI|RSI|RDX|RCX|R8|R9|XMM[0-7])(\.|$)`）：
     - 若所有 Lifted 形参均可唯一映射到 SysV 寄存器槽（且对应 GT 索引合法），wrapper 按**寄存器槽对应的 GT 参数下标**（例如 `%RDX.arg → %gt_arg2`、`%RCX.arg → %gt_arg3`）传递实参，而不是盲目按位置 `0, 1` 传递！
     - 若无法从参数名识别寄存器槽，则安全回退到原有按位置映射。
  3. Soundness 护栏：只做 ABI 寄存器到 GT 参数下标的精确绑定，绝不凭空编造实参或跳过非死参检查（若某非死参被 lifter 错误裁剪，Alive2 仍会如实报 `NEQ`）。

## 3. 验收标准

在 `/tmp/test-fix-reg-param-map/` 用本 worktree 的 `./scripts/native-sem-equiv-verify.py` 复测 `O0/chcon`、`O2/chcon`、`O0/cp`、`O2/cp`（输入取自 `runs/20261213-wave2-clang22-all107-sem-equiv`）：
1. 4 个 case 全部退出码 0、`VERIFY_FAIL=0`、**0 例 `EQ→NEQ` 退化**；
2. `O0/cp` 与 `O2/cp` 的 `get_permissions` 由 `NEQ` 转为 **`EQ`**；
3. `O0/chcon` 与 `O2/chcon` 的 `rpl_fts_set` 由 `NEQ` 转为 **`EQ`**！

## 4. 审计与验收结果

- **改动文件**：`scripts/sem_equiv/canonicalize.py`（+117/-5，新增 `_sysv_wrapper_arg_map` 等，按 x86-64 SysV ABI 寄存器名 `RDI..R9`/`XMM0..7`/`stack+8` 精确绑定 wrapper 参数，无法唯一映射时安全回退位置绑定）。
- **4-case 独立回归对比**（全部 `VERIFY_FAIL=0`，**0 例 `EQ→NEQ` 退化**）：
  - `O0/chcon`：`NEQ 4→3`（`rpl_fts_set` 消除错位 `NEQ`）；
  - `O2/chcon`：`EQ 32→33`、`NEQ 5→4`（`rpl_fts_set` `NEQ→EQ`）；
  - `O0/cp`：`EQ 95→96`、`NEQ 7→6`（`get_permissions` `NEQ→EQ`）；
  - `O2/cp`：`EQ 55→57`、`NEQ 6→5`（`get_permissions` `NEQ→EQ`）。
