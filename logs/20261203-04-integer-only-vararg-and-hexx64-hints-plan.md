# 纯整型 SysV 变参序言识别与 hexx64 全量语义提示收口规划（2026-12-03）

## 0. 用户原始 prompt

> 阅读Arch2.md，充分理解代码。当前架构已经改进成了新的三阶段模式，旧的链路已经清理掉了。
> 当前在hexx64.so上还剩下一点寄存器访问没有消除掉，继续找问题分析，然后看看怎么修复合适。之前修复的都是代码自身的问题，如果还存在这种问题的话，就继续找到原因修复。对于这最后一点寄存器访问，还可能是有一些语义信息从外界之中恢复不出来。
> 我们的项目本身就是希望它能够和 AI 交互，其实也就是提供一些命令行的人工接口，去输入一些代码自身的语义信息。比如说函数、外部函数的参数数量、调用约定，以及变参函数的每个调用点的具体参数量等。从这个角度可以去分析一下hexx64里面的二进制语义，然后针对这种分析不出来的情况，可以输入一些信息进去。
> 最新的日志logs/20261202-08-native-semantic-hints-cli-and-3stage-wiring-plan.md底部提到了，hexx64 墙钟耗时从 ~126s 增至 ~252s（集中在 local-register-ssa），主要来自 captureCallsiteStackPointerOffsets
> 在未简化前对超大函数（如 6 万行 FUN_2b3900）额外跑了一遍 NativeStackAddressAnalysis，这个也看看怎么降低耗时。
>
> 找hexx64.so上残留的根源问题再分析思考怎么解决。因为一个问题可以会导致对某个寄存器的需求透传出去，导致大量其他的寄存器读。所以不能随便找到一个寄存器读就开始分析，大概率分析不到根因，注意要使用AGENTS.md里面介绍的RegisterReadProvenance的--register-read-audit --register-read-trace功能。其次，当前时间比较紧迫，因此需要加快迭代的速度，参考AGENTS.md里面的分级验收和多worktree并行。
> logs/20261201-01-local-ssa-deferred-interface-plan.md 里面很多的修复都挤在一起，不要这样，这次开始每次修复都创建新的单独的log文件。
> 只需要分析问题并规划怎么修复，不要实际去做，而是将规划的修复步骤分解，写个独立的规划文件到log/下，再交由dsh去执行。阅读DSH-AGENT.md了解dsh的用法。

## 1. 现状、编译器模式分析与剩余不可静态恢复语义

### 1.1 纯整型 SysV `va_start` 序言（`FUN_2b3900:%RSP.entry`，1 条读）
- **编译器行为依据**（遵守 `docs/MatchingCompiler.md` 原则）：
  - 在 GCC x86-64 SysV（`gcc/config/i386/i386.cc` `ix86_setup_incoming_varargs` / `ix86_gimplify_va_arg`）中，当变参函数体内仅以整型/指针类型调用 `va_arg`（`cfun->va_list_fpr_size == 0`）时，编译器省略 `test %al, %al` 浮点守卫、省略 `XMM0..7` 保存区，并且死代码消除会删掉 `va_list.fp_offset = 48` 写入；
  - 生成的固定序言精确为：
    1. 连续保存剩余的 SysV GP 变参寄存器（`k..5`，如 `FUN_2b3900` 保存 `RSI..R9` 到 `notdec_stack.native+152..184`，`SaveAreaOffset = 144`）；
    2. 同一块内初始化 `va_list` 结构体：
       - `va + 0`：`store i32 (8 * k)`（`gp_offset = 8`）；
       - `va + 8`：`store i64 (EntrySP + 8)`（`overflow_arg_area = RSP_entry + 8`）；
       - `va + 16`：`store i64 ptrtoint(frame + SaveAreaOffset)`（`reg_save_area`）。
- **已有 native 状态**：`lib/passes/vararg/NativeVarArgRewrite.cpp` L361–409 与 L565–601 强制要求 `fp_offset = 48` 与 `alTest` 非空，因此漏掉 60,000 行变参函数 `FUN_2b3900`，既丢失了它的 `...` 签名，又残留了 `%RSP.entry`（用于写 `overflow_arg_area`）。
- **不做什么**：不放宽到无 `overflow_arg_area` 或无 `reg_save_area` 的弱模式；不猜测单 GP 槽；要么完整命中三元组 `(gp_offset = 8k, overflow_arg_area = EntrySP+8, reg_save_area = &frame[SaveAreaOffset])` + 连续 `>= 2` GP 保存槽，要么整体保守跳过。

### 1.2 `hexx64.so` 中真正无法从二进制静态恢复的外部/动态语义（经 `--semantic-hints` 交互输入）
在完成 Plan 1–3 与 §1.1 的纯代码修复后，`hexx64.so`（6,187 个函数）仅剩的 **2 条**非 `.cold` 残留读全部属于真正的二进制外部/动态语义缺口，均可直接通过既有 `--semantic-hints` 命令行接口输入：
1. **`FUN_2ad560:%RSP.entry`（1 条）**：`FUN_2ad560` 是 `va_start` 变参包装函数，内部通过间接函数指针 `%2` 转发到 `callui(obj, code, va_list)`（3 个参数：`RDI`, `RSI`, `RDX`）。静态 `inferIndirectCallInputs` 把 `va_start` 残留的 `RCX = RSP + 8` 误判为第 4 个实参；通过 `callsites[]` 指定 `{"caller": "FUN_2ad560", "indirect": true, "occurrence": 0, "params": [{"register":"RDI","width":64},{"register":"RSI","width":64},{"register":"RDX","width":64}]}` 即可精确收口；
2. **`FUN_cfa80:%R15.entry.gap_read`（1 条）**：`FUN_cf5c0` 第 3 参数是 `bool`（`DL`，8 位），但编译器在写逃逸局部结构体时用 `mov [rsp+...], r13` 把高 56 位结构体 padding 一并写入，静态无法区分有效字段与 padding；通过 `functions[]` 钉死 `FUN_cf5c0` 的第 3 参数为 `RDX:8` 即可收口；
3. 其余 **4 条** `%RSP.entry` 为 GCC `-freorder-blocks-and-partition` 拆分出的 `.cold` 碎片函数（`FUN_2975a`、`FUN_328ec`、`FUN_34bd2`、`FUN_3b37e`），本质属于前端函数边界切分范畴而非寄存器消除缺陷。

## 2. 修复方案（`lib/passes/vararg/NativeVarArgRewrite.cpp`）

1. 在 `analyzeSysVVarArg`（L361–409）中：
   - 保留现有 `{gp_offset=8k, fp_offset=48}` 主路径不变；
   - 若主路径未找到任何 `vaListWindows`，且 `plan.GpSaves.size() >= 2`（且 `plan.GpSaves` 连续覆盖 `[firstIdx..5]`）：
     - 查找同块内的精确三元组：
       - `gp_offset`：`store i32 (8 * firstIdx)` 到 `frame + vaOff`；
       - `overflow_arg_area`：`store i64 <val>` 到 `frame + vaOff + 8`，其中 `<val>` 经 `NativeStackAddressAnalysis` 或 `add(load(@RSP), const)` 指向 `EntryStackPointer + 8`（兼容在 `stack-frame-rewrite` 之后 `RSP` 已减 `frameSize` 后的 `add(RSP_after_sub, frameSize + 8)`，用 `NativeStackAddressAnalysis::addressForIntegerValue` 统一解析为 `EntryStackPointer + 8`！）；
       - `reg_save_area`：`store i64 <val>` 到 `frame + vaOff + 16`，其中 `<val>` 解析为 `ptrtoint(gep(plan.Frame, plan.Info.SaveAreaOffset))`（允许经单一临时 register store/load 中转，或直接 `ptrtoint`）；
     - 完整命中三元组时，记录 `fixedGp = firstIdx` 与 `VaListWindow`，标记 `bool integerOnlyPrologue = true`；
2. 在 FP 保存区与 AL 测试阶段（L438–568）：
   - 当 `integerOnlyPrologue == true` 且 `plan.XmmSaves.empty()` 时，跳过 `if (alTest.empty()) return std::nullopt;`；若发现任何非空/不匹配 XMM 写则仍整体保守放弃；
3. 在窗口字段校验阶段（L595–601）：
   - `integerOnlyPrologue` 窗口同样已有 3 个字段 store（`gp_offset` + `overflow_arg_area` + `reg_save_area`），自然满足 `FieldStores.size() >= 2`，并连带被删除、在窗口开头插入 `@llvm.va_start.p0`。

## 3. 分解实施步骤（Wave 2，交由 `dsh` 在副 worktree `/sn640/NotDec-bin2llvm2` 执行，与 Plan 3 零文件冲突并行！）

- **范围**：仅允许修改 `lib/passes/vararg/NativeVarArgRewrite.cpp` 与 `tests/native_register_vararg_test.cpp`；禁止修改 `logs/`、禁止 `git commit`/`git push`、禁止重链 `notdec-native-llvm`、禁止跑全量 `ctest`。
- **步骤**：
  1. 阅读 `lib/passes/vararg/NativeVarArgRewrite.cpp` L320–635（与 `frameSlot` / `NativeStackAddress` 头部定义）；
  2. 按 §2 实现纯整型 SysV `va_start` 序言精确三元组匹配（严格遵循“要么完整命中、要么整体放弃”）；
  3. 在 `tests/native_register_vararg_test.cpp` 新增 2 项单测：
     - 正例：保存 `RSI..R9` + 初始化 `(gp_offset=8, overflow_arg_area=EntrySP+8, reg_save_area=frame+saveOff)` 无 `fp_offset`/无 `test al,al` 的函数，成功改写为 `llvm.va_start` 并标记 `!notdec.vararg`（且删除 `RSP+8` 存储）；
     - 负例：缺少 `overflow_arg_area=EntrySP+8` 或 `reg_save_area` 偏移不匹配时，必须整体保守跳过不改写；
  4. 轻量验收：`ninja -C build native_register_vararg_test && build/bin/native_register_vararg_test` 退出码 0。

### 里程碑统一验收（编排者在 Plan 1–4 全部审计合流至 `main` 后执行）
- 在 `fortune`（x86_64/i386）与 `hexx64.so`（从 `/tmp/phase0-base-snap/001-stack-frame-rewrite-after.bc` `--start-stage local-register-ssa` 起跑）分别测量：
  1. **纯静态默认三阶段**（无 `--semantic-hints`）的墙钟耗时、reads 分布与 LLVM 22 `llvm-as` + `opt -passes=verify`；
  2. **AI/CLI 交互模式**（扩充后的 `--semantic-hints` JSON：6 条 `libida64.so` 外部原型 + 4 条根 `bool` 回调 + `FUN_cf5c0` `RDX:8` + `FUN_2ad560` 间接调用 3 参提示）的墙钟耗时、reads 分布（预期除 4 个 GCC `.cold` 块外全部归零！）与 LLVM 22 verify。

## 4. 实测与验收记录

### 4.1 实施提交
- **`679209a`**（副 worktree `dsh` 执行，审计后线性 rebase 快进合流）：
  - `lib/passes/vararg/NativeVarArgRewrite.cpp`：保留原有 `{gp_offset, fp_offset=48}` + XMM + AL 主路径不变，新增 `matchIntegerOnlyPrologue`（精确三元组 `gp_offset=8k`、`overflow_arg_area=EntrySP+8`、`reg_save_area=ptrtoint(frame+SaveAreaOffset)` + 连续 `>=2` GP 保存槽）、`VaListWindow::IntegerOnly` 精确字段删除与死 `overflow_arg_area` 计算链清理；
  - `tests/native_register_vararg_test.cpp`：新增正例 `testIntegerOnlyVarArgPrologueBecomesVaStart` 与负例 `testIntegerOnlyVarArgPrologueRejectsIncompleteTriple`。

### 4.2 全量里程碑验收对比（`679209a`，LLVM 22 `llvm-as` + `opt -passes=verify` 全部通过）

`fortune` 双架构回归：
- `fortune x86_64`：`0.58 s`，`reads=0`，`unknowns=0`，verify OK；
- `fortune i386`：`0.63 s`，`reads=11`（上轮 `14`，-3），`unknowns=0`，verify OK。

`hexx64.so`（6,187 函数，从 `/tmp/phase0-base-snap/001-stack-frame-rewrite-after.bc` `--start-stage local-register-ssa` 起跑）：

| 模式 | 墙钟 s | 总 reads（entry/range） | unknowns / poison | 主要寄存器分布 | verify |
|---|---:|---:|---:|---|---|
| 初始三阶段基线（`09d1781`） | 113.15 | 306 (266/40) | 0 / 0 | FS_OFFSET=73, RAX=49, RDX=39, RSP=30, RBX=17, ... | OK |
| 上轮纯静态（`e1f7dfa`） | 256.83 | 86 (62/24) | 0 / 0 | RSP=14, RDX=11, R8=9, RCX=9, RBX=8, RSI=8, R12=6, RAX=5, ... | OK |
| 上轮 `--semantic-hints` v1（`e1f7dfa`） | 251.74 | 48 (32/16) | 0 / 0 | RSP=14, RAX=13, RBX=7, R12=6, RCX=2, RDX=2, RSI=1, R13=1, R15=1, FS_OFFSET=1 | OK |
| **本轮纯静态（`679209a`，无 hints）** | **108.92** | **58 (32/26)** | **0 / 0** | **RSP=5**, RDX=10, R8=9, RCX=7, RSI=7, RDI=5, RAX=4, R10=3, R9=3, RBX=1, RBP=1, R11=1, R15=1, FS_OFFSET=1；**R12/R13/R14/ZMM/vararg 全归零**（其中 46 条为 `@interr` noreturn） | **OK** |
| **本轮 `--semantic-hints` v2（`679209a`）** | **104.89** | **7 (5/2)** | **0 / 0** | **仅剩 RSP=4（4 个 GCC `.cold` 块）+ RDX=2（`FUN_cf5c0` 结构体 padding、`FUN_161400` 虚调用）+ FS_OFFSET=1（`FUN_32f150`）；其余全部 GPR/向量/vararg 归零！** | **OK** |

真实 IR 核验确认：
- `FUN_2b3900` 成功恢复为 `define internal i64 @FUN_2b3900(i32 %RDI.arg, ...) !notdec.vararg`，`%RSP.entry` 彻底消除；
- `FUN_2ad560` 经 `--semantic-hints` 的 `callsites[]` 间接调用 3 参提示后，`%RSP.entry` 彻底消除；
- `hexx64` 全部 9 个常规栈参数 / 变参函数的 `%RSP.entry` 全部归零（仅余 4 个 GCC `.cold` 拆分块）。
