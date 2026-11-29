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
