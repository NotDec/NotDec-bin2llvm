# 8 位写+宽读残余形态与标准库外部原型补全规划（2026-11-29）

## 用户原始 prompt

> 先不急着修复具体问题，修复一下第一点里面LivenessOriginReports的问题吧。然后，针对三个具体的问题，分别在log/写出修复的规划文档，我用其他便宜的模型去修复。

## 计划总览

本规划聚焦两个低耦合、高收益的“源头语义补齐”子任务，可按顺序独立落地并逐一验证：

1. **阶段 1（`PreSummaryPeephole` 同块常量 `partial_write -> sub-range partial_read` 转发）**：在 [NativeRegisterPreSummaryPeephole.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/register/NativeRegisterPreSummaryPeephole.cpp#L1303-L1310) 的 `splitWideBitwiseRegisterOps` 之后，把同块内已知常量的 `partial_write`（尤其是 `xor eax, eax` 产生的 `partial_write.i32(@RAX, 0, 0)`）转发给后续子区间 `partial_read`（如 `partial_read.i24(@RAX, 8)`），使 `and i24 0, %RCX_hi` 在进入 `NativeRegisterSummary` 之前就折叠为 `0`（直接消除 `FUN_1ef7d0` / `FUN_e9a20` 的 `RCX` reach=42、`R9` reach=1129 虚假活跃性源头）。
2. **阶段 2（`setcc r8` + `mov r32, r32` 拆分）**：扩展 [NativeRegisterPreSummaryPeephole.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/register/NativeRegisterPreSummaryPeephole.cpp#L955) 对“同块 8 位前缀写后的 32 位纯寄存器拷贝”（如 `FUN_8fd00`：`setne cl; mov ebx, ecx; and bl, al`）按 `[0:8)` 与 `[8:32)` 拆段，避免 GCC 规避 partial-register stall 生成的 32 位 `mov` 把死高位带活。
3. **阶段 3（内置标准库外部原型补全）**：在 [NativeExternalPrototype.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/abi/NativeExternalPrototype.cpp#L735-L806) 补全缺失的标准 `<math.h>` 纯浮点函数（`floor`/`ceil`/`round`/`trunc`/`fabs`/`fmod`/`pow`/`exp`/`log` 等，消除 `FUN_326470` 的 12 条虚假 `RDI` `call_effect_read`）以及标准 libstdc++ `void` 析构/释放函数（`_ZdlPv`/`_ZdaPv`/`_ZdlPvm`/`_ZdaPvm`，消除 `FUN_64800` 等 `void` 函数被误推返回 `i64` 导致的 `RAX` 入口读）。

---

## 1. 已有 native 状态与问题复现

### 1.1 `xor + setcc + and` 常量未前向（`FUN_1ef7d0`、`FUN_e9a20`）
- `FUN_1ef7d0`（`1ef859`）：
  ```asm
  xor eax, eax        ; partial_write.i32(@RAX, 0, 0) + partial_write.i32(@RAX, 0, 32)
  cmp r13, rbp
  setne al            ; partial_write.i8(@RAX, %al, 0)
  and eax, ecx        ; splitWideBitwiseRegisterOps 拆成 [0:8) 和 [8:32)
  ```
- `splitWideBitwiseRegisterOps` 拆出的 `[8:32)` 段为：
  ```llvm
  %rax_hi = call i24 @notdec.partial_read.i64.i24(ptr @RAX, i64 8)
  %rcx_hi = call i24 @notdec.partial_read.i64.i24(ptr @RCX, i64 8)
  %and_hi = and i24 %rax_hi, %rcx_hi
  call void @notdec.partial_write.i64.i24(ptr @RAX, i24 %and_hi, i64 8)
  ```
- 因为 `%rax_hi` 没从同块前面的 `partial_write.i32(@RAX, 0, 0)` 折叠成 `i24 0`，`NativeRegisterSummary` 认为 `RCX[8:32)`（`FUN_e9a20` 里是 `R9[8:32)`）被使用，于是扩散到 42 / 1,129 个函数，直到最终 BDCE 才删掉。

### 1.2 `setcc` + `mov r32, r32`（`FUN_8fd00`）
- `FUN_8fd00`（`8fd2c`）：
  ```asm
  setne cl            ; partial_write.i8(@RCX, %cl, 0)
  setne al
  mov   ebx, ecx      ; partial_read.i32(@RCX, 0) -> partial_write.i32(@RBX, ..., 0) + partial_write.i32(@RBX, 0, 32)
  and   bl, al        ; 只读 RBX[0:8)！
  ```
- 现有 `splitWideBitwiseRegisterOps` 只处理 `and` 二元指令，不处理纯 32 位拷贝 `partial_read.i32(@SRC, 0)` → `partial_write.i32(@DST, %v, 0)`，导致 `RCX[8:32)` 被整块拷进 `RBX[8:32)` 并污染 `RCX` 活跃性（`reach=17`，最终 IR 残留 `partial_read.i24(@RCX, 8)`）。

### 1.3 标准库外部原型缺失（`floor`、`_ZdlPv`）
- [NativeExternalPrototype.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/abi/NativeExternalPrototype.cpp#L740) 已有 `sqrt`/`sqrtl`，但缺少 `floor`/`ceil`/`round`/`trunc`/`fabs` 等基础 libm 函数；
- `FUN_326470` 中 `floor` 被 `inferExternalCallShapes` 误推为 `double (i64, ...)`（因为其中一次 `call floor` 前恰好算了无关的 `EDI`），在其余所有 `call floor` 后制造 **12 条虚假 `RDI` `call_effect_read`**；
- `_ZdlPv`（`void operator delete(void*)`）不在内置表，被误推为返回 `i64`，导致 `FUN_64800`（`std::_Rb_tree::_M_erase`）等 `void` 函数变成 `i64 @FUN_64800` 并在早返回路径上读入口 `@RAX`。

---

## 2. Ghidra 对照与策略取舍

- Ghidra 源码参考：
  - 常量传播与 subpiece 折叠：`/sn640/ghidra/Ghidra/Features/Decompiler/src/decompile/cpp/ruleaction.cc`（`RuleSubZext`、`RuleAndMask`、`RulePiece2Zext`）；
  - 外部原型库：`/sn640/ghidra/Ghidra/Features/Decompiler/src/decompile/cpp/fspec.cc` 与 `Ghidra/Processors/x86/data/languages/` 下的 cspec/clib 原型库。
- **复刻策略**：
  - 阶段 1 只做**同块内**的常量区间追踪与折叠（不跨块、不做通用值编号），遇到 `call` / 非常量写对应位即失效；
  - 阶段 2 只在“源寄存器同块最近一次写是低位前缀写 `[0, k)`（`k ∈ {8, 16}`）且 `partial_read.iW(@SRC, 0)` 唯一使用者是 `partial_write.iW(@DST, %v, 0)`”时拆成 `[0, k)` 和 `[k, W)` 两段；
  - 阶段 3 只加 C99/POSIX `<math.h>` 与 Itanium C++ ABI 标准释放函数（签名跨平台固定、无歧义）。
- **保守暂缓**：
  - `FUN_deca0` 的“root `bool` 函数 `AL` 返回 + `mov eax, 1` 宽 `LiveOut` 窄化”依赖调用者/ABI 启发式，暂不混入本轮；
  - 目标二进制专有 `noreturn` 函数（如 IDA 的 `interr`）通过 `--external-prototypes` JSON 提供，不写进通用内置表。

---

## 3. 具体实现步骤

### 阶段 1：同块常量 `partial_write -> partial_read` 转发与 `and 0` 折叠

在 [NativeRegisterPreSummaryPeephole.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/register/NativeRegisterPreSummaryPeephole.cpp) 新增 `forwardSameBlockConstantPartialReads(llvm::Module &module, ...)`，放在 `splitWideBitwiseRegisterOps` **之后**调用：

1. 对每个基本块正向扫描，为每个通用整数寄存器全局维护 `(KnownMask: APInt(W), KnownVal: APInt(W))`：
   - 遇到 `store ConstantInt C, @G`：`KnownMask = allOnes`, `KnownVal = C`；
   - 遇到 `store non-const, @G`：`KnownMask = 0`；
   - 遇到 `partial_write(@G, val, off, w)`：
     - 若为 x64 低 32 位 GPR 写（`off == 0 && w == 32 && W == 64`），先将 `[32:64)` 置为已知 `0`；
     - 若 `val` 是 `ConstantInt`：置 `[off, off+w)` 的 `KnownMask = 1`、`KnownVal = val`；
     - 否则：清除 `[off, off+w)` 的 `KnownMask`；
   - 遇到任意非 helper/非 intrinsic `CallBase`：清空所有寄存器状态（保守处理 clobber）。
2. 遇到 `partial_read(@G, off, w)`：
   - 若 `[off, off+w)` 在 `KnownMask` 中**全部为 1**，直接把该 `partial_read` 替换为 `ConstantInt(KnownVal.extractBits(w, off))` 并删除该 `partial_read`！
3. 对本块中因此产生的新常量操作数，做极简本地折叠：
   - `and %x, 0` / `and 0, %x` → 替换为 `0`，删除 `and`；若 `and` 的唯一操作数 `%x` 是死 `partial_read`（`use_empty()`），一并删除！
   - 注意：只删除 `use_empty()` 的纯 `partial_read` 和 `and`，不动 `partial_write`（`partial_write(@RAX, 0, 8)` 留给后续摘要/SSA，它不产生读）。

### 阶段 2：`setcc` 后 32 位纯拷贝拆段

在 [NativeRegisterPreSummaryPeephole.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/passes/register/NativeRegisterPreSummaryPeephole.cpp) 的 `splitWideBitwiseRegisterOps` 中（或紧随其后的小 phase `splitNarrowWriteWideCopy`）：

1. 匹配固定形态：
   - `r = partial_read.i64.iW(@SRC, 0)`（`W ∈ {16, 32, 64}`），`@SRC` 是通用整数寄存器且本块最近一次写是低位前缀写 `[0, k)`（`0 < k < W`）；
   - `r` 有唯一使用者 `w = partial_write.i64.iW(@DST, r, 0)`（`@DST` 也是通用整数寄存器，`@DST != @SRC`）。
2. 改写：
   - 拆成两对：
     - `lo = partial_read.i64.ik(@SRC, 0)` → `partial_write.i64.ik(@DST, lo, 0)`
     - `hi = partial_read.i64.i(W-k)(@SRC, k)` → `partial_write.i64.i(W-k)(@DST, hi, k)`
   - 复制原 `!notdec.register.access` 元数据，删除原 `w` 和 `r`；若 `W == 32` 且后续原本有一条紧跟的 `partial_write.i64.i32(@DST, 0, 32)`，保持不变。
   - **安全检查**：先在 `hexx64.so` 上跑 A/B，核对 `unknown.calls` 与 `call_effect_mixed` 不能上升（吸取 commit `d92e36e` 对 `or`/`xor` 的教训：若出现 `call_effect_mixed` 上升，检查原因或收窄条件到 `k == 8 && W == 32`）。

### 阶段 3：补全内置标准库外部原型

在 [NativeExternalPrototype.cpp](file:///sn640/NotDec/external/NotDec-bin2llvm/lib/abi/NativeExternalPrototype.cpp#L735-L806) 补充：

1. **标准 `<math.h>`（纯浮点入参/返回，`intArgCount = 0`）**：
   - 单 `double` → `double`：`floor`, `ceil`, `round`, `trunc`, `fabs`, `exp`, `exp2`, `log`, `log2`, `log10`, `sin`, `cos`, `tan`, `asin`, `acos`, `atan`, `sinh`, `cosh`, `tanh`, `cbrt`, `rint`, `nearbyint`
   - 双 `double` → `double`：`fmod`, `pow`, `atan2`, `hypot`, `copysign`, `fmin`, `fmax`, `remainder`
   - 单 `float` → `float`：`floorf`, `ceilf`, `roundf`, `truncf`, `fabsf`, `sqrtf`, `expf`, `logf`, `sinf`, `cosf`, `tanf`
   - 双 `float` → `float`：`fmodf`, `powf`, `atan2f`, `hypotf`, `fminf`, `fmaxf`
2. **标准 Itanium C++ ABI 内存释放（`void` 返回，先核实 `NativeExternalPrototype` 结构体中 `ReturnType = ValueType::Void` 的字段写法）**：
   - `_ZdlPv`（1 int arg, void）
   - `_ZdaPv`（1 int arg, void）
   - `_ZdlPvm`（2 int args, void）
   - `_ZdaPvm`（2 int args, void）
   - 注意核对 `NativeExternalPrototype.cpp` 中已有 `free` 的写法，保持完全一致！

---

## 4. 判断标准与验证命令

### 4.1 单元测试
1. `tests/native_register_peephole_test.cpp`：
   - 用例 A：`partial_write.i32(@RAX, 0, 0)` + `partial_write.i8(@RAX, %al, 0)` + `and i32 (partial_read.i32 @RAX), (partial_read.i32 @RCX)` → 经 `splitWideBitwiseRegisterOps` + `forwardSameBlockConstantPartialReads` 后，模块中**不再存在**对 `@RCX` 偏移 `8` 的 `partial_read`！
   - 用例 B：`partial_write.i8(@RCX, %cl, 0)` + `partial_read.i32(@RCX, 0)` → `partial_write.i32(@RBX, ..., 0)` → 拆成 `i8@0` 和 `i24@8` 两段。
2. `tests/native_external_prototype_test.cpp`（或现有原型/summary 测试）：
   - 验证 `lookupNativeExternalPrototype` 能命中 `floor`（0 int args, 1 double arg, double return）与 `_ZdlPv`（1 int arg, void return）。

### 4.2 `hexx64.so` 快照验证

```bash
# 从 002-register-elimination-before.bc 起跑端到端（跳过 lift 和 stack-frame-rewrite）
build/bin/notdec-native-llvm /tmp/hexx-p2-snap/002-register-elimination-before.bc \
  --start-stage register-elimination --register-ssa-summary \
  --metrics-json /tmp/const-proto.metrics.json -o /tmp/const-proto.ll 2> /tmp/const-proto.err

/sn640/NotDec/llvm-22.1.0.obj/bin/llvm-as /tmp/const-proto.ll -o /tmp/const-proto.bc
/sn640/NotDec/llvm-22.1.0.obj/bin/opt -passes=verify /tmp/const-proto.bc -o /dev/null
build/bin/notdec-native-llvm /tmp/const-proto.ll --register-read-audit
grep -A 8 "Native register liveness:" /tmp/const-proto.err
```

**预期效果**：
- `FUN_1ef7d0`、`FUN_e9a20` 从 `LivenessOriginReports` 的 `RCX` / `R9` 源头中消失；
- `FUN_8fd00` 的 `RCX i24@8` 读消除；
- `FUN_326470` 的 12 条 `RDI` `call_effect_read` 归零；
- `FUN_64800` 等调用 `_ZdlPv` 的 `void` 函数不再返回 `i64`，入口 `@RAX` 读消除；
- `unknown.calls` 不恶化，`llvm-as` + `opt -passes=verify` 通过。

---

## 5. 风险与不做什么

- **风险**：阶段 2 拆 `mov r32, r32` 时，如果某个函数在多条路径中只有一条路径做了 8 位写+32 位拷，拆开后可能把高 24 位从 Preserve 变成 mixed；因此阶段 2 必须单独做一次 `hexx64.so` A/B，确认 `unknown.calls` / `register_reads` 为净收益后再合入。
- **不做什么**：
  - 不做跨块常量传播（交给 LLVM/SSA）；
  - 不往通用内置原型表里硬编码 IDA/hexx64 专有函数（如 `interr`、`qfree`、`get_func`）。

---

## 6. 实现与实测结果（2026-11-30）

三个阶段的代码都落地了，**默认生效的是阶段 1（同块常量前递）和阶段 3 的
`<math.h>` 原型**；阶段 2（`setne` + 32 位拷贝拆段）和阶段 3 的
`_ZdlPv`/`_ZdaPv` 族（void 释放函数）都实现了但**默认不开**，原因是 hexx64
上的 A/B 显示它们是负优化（数据见 6.3 / 6.4）。计划 §5 要求阶段 2 单独做一次
A/B 再决定，这里就是那次 A/B 的结论。

### 6.1 阶段 1：同块常量 `partial_write` → 子区间 `partial_read` 前递

`NativeRegisterPreSummaryPeephole.cpp` 新增 `forwardSameBlockConstantPartialReads`，
在 `splitWideBitwiseRegisterOps` **之后**调用：

- 每个基本块维护"每个通用整数寄存器哪些位已知、值是多少"（`KnownPartialBits`
  的 `Mask`/`Value`）：整寄存器 `store` 常量 = 全已知，`store` 非恒量 = 全清；
  `partial_write` 按 `[off, off+w)` 置/清；真实调用整表作废（`partial_read`/
  intrinsic 不清）。
- `partial_read` 的整个读区间已知时直接折成 `ConstantInt`。
- 之后把 `and/or/xor` 的"单侧常量即吸收"折掉（`and X, 0`、`or X, -1`、
  `xor X, 0`）。**注意**：第一版图省事用了
  `ConstantFoldBinaryInstruction(op, 常量, undef)`，结果 `and %x, 255` 被折成 0
  （undef 当另一个操作数），hexx64 上折了 9 657 条、误删参数；已改成显式的
  吸收律判断（7 条）。
- 只删"这次折叠搬空的 `partial_read`"，不扫全块的死读：`partial_read` 是声明
  函数、没读者的 call 不会被 DCE，但"死读"有自己的计数口径
  （summary SSA 的 `DeadLoadsRemoved`），提前扫会把口径改掉
  （`native_register_core_test` 有一条用例就是断言这个计数）。

### 6.2 阶段 3：`<math.h>` 内置原型

`NativeExternalPrototype.cpp` 的内置表新增 73 个原型（`TypedParams` +
`TypedReturn`，`intArgCount = 0`）：单/双 `double`→`double`（`floor`/`ceil`/
`round`/`trunc`/`fabs`/`exp`/`log`/`sin`…/`fmod`/`pow`/`atan2`/`hypot`/
`copysign`/`fmin`/`fmax`/`remainder`/`nextafter`/`fdim`），以及对应的 `float`
版本（`floorf`…`fmodf`/`powf`/…）。`native_register_core_test` 新增
`testBuiltinMathExternalPrototypes` 校验 `floor`（1 double、0 个整数形参、
double 返回）、`pow`（2 double）、`floorf`。

效果（计划预期的那条）：`FUN_326470` 的 **12 条虚假 `RDI` `call_effect_read`
归零**（全模块 `RDI` 读 21 → 7）。

### 6.3 阶段 2：`setne` + 32 位拷贝拆段（实现，默认关）

`splitNarrowWriteWideCopy`：`r = partial_read.i64.iW(@SRC,0)` 唯一使用者是
`partial_write.i64.iW(@DST, r, 0)`、且 `@SRC` 同块最近一次写是低位前缀写
`[0,k)`（`0<k<W`）时，拆成 `[0,k)`/`[k,W)` 两次读+两次写；新读插在原读位置、
新写插在原写位置（中间即使有对 `@SRC` 的写也不会读错值）。

hexx64 A/B（同一输入，只差这个 phase，`NOTDEC_ENABLE_COPY_SPLIT` 控制）：

| 指标 | 不开 | 开 |
|---|---:|---:|
| 最终寄存器读 | 494 | **484** |
| R8 单元读 | 75 | **65** |
| R8 活跃性 | `nodes=139 sources=4` | `nodes=446 sources=6` |
| R8 新源头 | — | `FUN_12c5a0 bb_12c5f8[8:32) reg_copy(partial_write@R14)` reach=361 |
| `notdec.unknown` | 19 | **29**（`qfree:R8=10`）|

即：省下 10 条读，但把高 24 位从"保留入口值"变成显式定义，活跃性图涨 3 倍、
多 10 条 unknown。按 AGENTS.md 的"unknown 不能恶化"和 Arch2.md §10.3 的
"中段位段传播大于物化"，判为负优化，**默认关**，等中段收口后再开。
单测 `testNarrowWriteWideCopySplitsIntoHalves` 里用
`setenv("NOTDEC_ENABLE_COPY_SPLIT", ...)` 显式打开来覆盖这段代码。

### 6.4 阶段 3 的 void 释放函数（实现后回退）

`_ZdlPv`/`_ZdaPv`/`_ZdlPvm`/`_ZdaPvm` 按 `MaxReturnRegisters = 0`（void）加进
内置表后实测：

| 指标 | 不加 | 加 |
|---|---:|---:|
| 最终寄存器读 | 507 | **616** |
| `post_call` | 168 | **280** |
| `RAX` 单元读 | 75 | **205** |
| `RDI` 单元读 | 21 | 9 |

原因：hexx64 里这批 `<deleting destructor>` 形 thunk（`FUN_c7bf0` 这种
`tail call @_ZdlPvm; %1 = load @RAX; ret %1`）的 `RAX` 活出**来自它们的调用者**，
不是来自 delete 调用。把 callee 声明成 void 之后，原来"编造出来的返回槽"变成
调用点的 `call_effect_read`（130 条），按"接口值 > 寄存器读"的准则这是降级；
计划里预期的 `FUN_64800` 收益也没有出现（它照样返回 `i64`，`RAX` 读 1 → 1）。
所以回退了这 4 条原型，只在日志里留下结论：`void` 原型本身没错，但要先修
"RAX 活出向下传"这条链才划算。

### 6.5 端到端（`sfr-final.bc` 起跑 `register-elimination`，A/B）

| 指标 | 基线 | 本次 |
|---|---:|---:|
| 最终寄存器读（`--register-read-audit`） | 507 | **496** |
| `post_call` / `range_entry` | 168 / 154 | **160 / 151** |
| `RDI` 单元读 | 21 | **9** |
| `R8` / `RDX` 单元读 | 75 / 61 | **73 / 61** |
| `R9` 单元读 | 61 | 64 |
| `local_register_reads` | 349 | **338** |
| `boundary_register_reads` | 131 | 131 |
| `notdec.unknown` | 19 | **19** |
| R9 活跃性 | `nodes=1241 sources=4`（含 `FUN_e9a20` reach=1129） | **`nodes=139 sources=2`** |

计划目标对照：
- ✅ `FUN_e9a20`（`bb_e9ad3[8:32) partial_read(and)`，reach=1129）从 R9 源头
  消失，R9 的活跃性图从 1 241 个节点掉到 139；
- ✅ `FUN_326470` 的 12 条 `RDI` `call_effect_read` 归零；
- ❌ `FUN_1ef7d0` 本来就是干净的（它在最终 IR 里只剩 72 行，没有 `RCX` 读）；
- ❌ `FUN_8fd00` 的 `RCX i24@8` 读没消掉：它已经变成
  `!notdec.register.summary_ssa.range_entry` 的入口读并进了 phi，属于
  "中段位段不建形参"（Arch2.md §10.1 第 2 条）的已知形态，不是死拷贝；
- ❌ `_ZdlPv` 族按 6.4 回退。

`llvm-as` + `opt -passes=verify` 通过；fortune x86_64（0 寄存器读）/i386 回归
通过；全量 CTest 只有既有的 `notdec.register_elimination.core`
（`mixed call boundary unknown`）失败。

### 6.6 期间发现并修掉的一个既有 bug

改阶段 1 之后 materializer 报 `live value uses a dropped argument` 崩溃：
`FUN_92c90` 的 `%RSI.arg` 被裁掉，但同一函数里 `call @FUN_2a21b0(i64, i64, i32,
i8, ...)`（**内部 vararg callee**）仍然引用它。根因在
`InterfacePruning.cpp` 的使用闭包：内部 vararg callee 的固定形参一个都不会
被裁（vararg 形参表是 ABI 的一部分），调用点重建时按 kept params 原样取实参，
但闭包从来没把这些实参当根——只有 `vararg_tail` 那条 sink 管了尾参。
基线没崩只是因为那条实参碰巧还有别的用处。现在补了
`vararg_fixed:` 这条 sink（`initializeSinkSet` 里），把内部 vararg callee 的
固定实参也当根。顺带给 `materializeMissingOperands` 的 fatal error 加了函数名/
形参号/使用指令的打印，下次能直接定位。

---

## 7. 追加：中段位段只留寄存器读（2026-11-30 下午）

§6 里把「拷贝拆段」判为负优化时，取舍建立在"unknown 不能恶化"这条口径上。事后
把根因拆开看，真正不对的地方不是拆段，而是**中段位段被物化成了接口**。这一节
按"语义优先"重做了三件事，默认配置改成 A + B + C，拷贝拆段常驻开启。

### 7.1 先把"残留"定位清楚

`FUN_12c5a0` 这个新出现的 `R8[8:32)` 源头，最终 IR 里**一条 `@R8`/`@R14` 读都
没有**——死段确实被寄存器消除吃掉了（函数体是按位区间 SSA 重建的）。留下的
不是指令，而是它**制造的 Demand 进了签名**：qfree 的返回 shape 从
`{RAX[0:64) RCX[8:32) RDX[8:32)}` 长成 5 个字段，多出 `R8[8:32)`、`R9[8:32)`
两个中段槽；调用点凑不出那几位，就落成 `range_return_rewrite_missing_value`
（10 条 `notdec.unknown`）。

根因是**中段位段的处理在形参侧和返回侧不一致**：形参侧拒绝中段
（`Arch2.md` §10.1 第 2 条，因为会逼所有调用点凑位），返回侧却接受中段。
而拷贝拆段做的事，恰好是把"可物化的前缀读 `i32@0`"改写成"不可物化的中段读
`i24@8`"。

### 7.2 A：`range_return_rewrite_missing_value` 的回退改成寄存器读

[FunctionBuilderSignature.cpp](../../lib/passes/register/FunctionBuilderSignature.cpp)
里"返回槽声称带这几位、但取不出来"的分支原来落 `notdec.unknown`（丢掉寄存器/
位段/位置三条信息），现在落该位区间的 `notdec.partial_read`，并保留
`call_value` 元数据指向该调用点。新增计数
`range_return_register_read_fallbacks`。这条是"接口值 > 寄存器读 > unknown"
准则在返回槽重写里的落地点。

### 7.3 B：拷贝拆段只在"目标高段没人读"时拆，并常驻开启

[NativeRegisterPreSummaryPeephole.cpp](../../lib/passes/register/NativeRegisterPreSummaryPeephole.cpp)
的 `splitNarrowWriteWideCopy` 增加判据：**目标寄存器的高段 `[k,W)` 在本函数内
没有任何读者**（整宽 load 或重叠 `partial_read`）才拆；有读者说明高段是真需求，
拆开只是把前缀读换成中段读。新增计数
`narrow_copy_high_seg_read_skipped`。原来的 `NOTDEC_ENABLE_COPY_SPLIT` 开关
去掉，默认开启。

hexx64：49 个候选里 **40 个被挡掉**，只剩 9 个真正"高段是死的"站点——这就是
"8~32 位为什么之前消不掉"的直接答案：那 40 处的高段本来就有人读。

### 7.4 C：返回槽起点必须在 bit 0（默认模式）

[RegisterSignatureSlots.cpp](../../lib/passes/register/RegisterSignatureSlots.cpp)
的 `shapeForInternalFunction` 里，返回 mask 起点不在 bit 0 就不建返回槽，与
形参侧同一条判据（`allowMidRegisterParams`）。中段位段留在调用点当寄存器读
（`call_effect_read`），不落 unknown。

**sound 模式例外**：`sound = true` 时中段返回槽照建（与 §10.2 的"中段位段也
建形参"一致）。单测 `testNarrowReturnSlotKeepsRangeCoordinates`（窄 `i24@8`
返回槽的相对坐标不能被二次移位）改成 sound 模式运行。

试过但**不采纳**的做法：把中段 mask 沿 `MayBeDefined` 向下**扩到 bit 0** 再建槽。
它会让 callee 多背一段没人要的低位（hexx64 上 +10 条 RDX 读，`ret` 处补读），
和"只有起点在 0 才建槽"是相反方向。

### 7.5 实测（同一 stage 输入 `sfr-final.bc`，A/B 同下游）

| 指标 | 基线 | 本次（A+B+C） |
|---|---:|---:|
| 最终寄存器读 | 496 | **487** |
| `notdec.unknown` | 19 | **18**（`range_return_rewrite_missing_value` 一类归零） |
| `R8[8:32)`/`RDX[8:32)` 等**中段返回槽** | 22 | **0** |
| 返回字段总数 | 4 855 | 4 833 |
| `RDX` 单元读 | 61 | **51** |
| `post_call` / `range_entry` | 160 / 151 | **153 / 147** |
| 拷贝拆段站点 | 0（关） | **9**（挡掉 40） |
| `range_return_register_read_fallbacks` | — | 0 |

对照：同一份代码只把中段返回槽"扩到 bit 0"时是 506 读 / 18 unknown，多要的
10 条读全在 RDX —— 这就是"扩"和"拒绝"的方向差异。
