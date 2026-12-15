# 20261215-05 有符号比较 `SF ^ OF` 折叠与常量 `ptrtoint` 拆拼化简规划

## 用户原始 Prompt

> 接口位宽与布尔/外部调用类型粗糙这个可以先不管。第一点可以先修复一下，参考Reviewer.md的方式，只需要规划，具体的执行交给dsh去做。指针与常量数据仍以裸整数 i64 流通没关系，这个不管。被 range 拆分后未化简的残留这个也可以修一下

---

## 一、归属判定与根因分析

- **归属**：后置 IR 规整 / 局部代数化简（不涉及 `Arch2.md` 分析阶段的增减，归入既有 `post-rewrite-peephole` 阶段）。
- **根因 1（`SF ^ OF` 有符号比较标志位残留）**：
  - x86 `cmp a, b` / `sub a, b` 后的有符号条件跳转（`jl`/`jge`/`jle`/`jg`）由 lifter 展开为 `SF = ((a - b) <s 0)` 与 `OF = sborrow(a, b)`（`llvm.ssub.with.overflow` 的第 1 项），再以 `xor i1 %sf, %of`（或 `icmp eq/ne i1`）求值。
  - 当 `b = C` 为非零常量时，`InstCombine` 会把 `sub a, C` 规整为 `add a, (-C)`，并把 `ssub.with.overflow(a, C).1` 化简为单个常量比较（如 `icmp eq i32 %a, -2147483648`、`icmp slt i32 %a, -2147483518`、`icmp sgt i32 %a, -2147483647`），但 `InstCombine` 不会把 `SF ^ OF` 进一步折叠回 `icmp slt/sge %a, C`。
  - 当 `b` 为非常量时，`InstCombine` 同样不折叠 `(sub a, b <s 0) ^ ssub.with.overflow(a, b).1`（或 `sgt -1 ^ of`），在 `echo`、`wc`、`basename` 等真实 coreutils 二进制中高频残留。
- **根因 2（常量 `ptrtoint` 经 range 拆分后未化简残留）**：
  - 函数指针/全局变量地址（如 `@FUN_4ef0`、`@stdout`、`@FUN_93c0`）在 range SSA 中被按 8/16/32 位切片写入再拼装时，生成：
    ```llvm
    %lo = zext i8 ptrtoint (ptr @FUN_4ef0 to i8) to i64
    %hi = and i64 ptrtoint (ptr @FUN_4ef0 to i64), -256
    %full = or disjoint i64 %hi, %lo
    ```
    （或 32 位 `-4294967296` + `zext i32 ptrtoint(@G to i32) to i64`，以及多层 `or`/`shl`/`lshr`/`trunc` 变体）。
  - 因为 `ptrtoint (ptr @G to iK)` 对 LLVM `InstCombine` 不透明，`InstCombine` 无法证明 `(P & M1) | (P & M2) == P`，导致此类 3 条一组的伪拆拼大量残留。

---

## 二、修复规划与精确规格

### 修改文件白名单
1. `include/notdec-bin2llvm/passes/register/NativeRegisterPostRewritePeephole.h`（新增两项统计计数）
2. `lib/passes/register/NativeRegisterPostRewritePeephole.cpp`（实现两项折叠并接入 `runNativeRegisterPostRewritePeephole`）
3. `tests/native_register_peephole_test.cpp`（新增正/负例单元测试）

### 规格详情

#### 1. `foldSignedComparisonFlags(llvm::Function &function, summary)`
- **数学等价性证明（对任意位宽 $W \ge 2$，二补数语义）**：
  - 令 $d = a - b$（`sub iW %a, %b`，或当 $b = C \ne 0$ 时 `add iW %a, (-C)`）。
  - $SF \equiv (d <_s 0)$（用 `ConstantRange(SMIN, 0)` 匹配任意等价 `icmp` 如 `slt 0` / `sle -1`，反面 `!SF` 用 `ConstantRange(0, SMIN)` 匹配 `sge 0` / `sgt -1`）。
  - $OF \equiv \text{sborrow}(a, b)$：
    - **非常量 `sub iW %a, %b`**：匹配 `extractvalue (call {iW, i1} @llvm.ssub.with.overflow.iW(%a, %b)), 1`（或对其 `xor i1 ..., true` 取反得 `!OF`）。
    - **常量 `b = C`（$C \ne 0$，来自 `sub %a, C` 或 `add %a, K` 且 $C = -K$）**：
      - 当 $C >_s 0$：$a - C$ 有符号溢出 $\iff a \in [SMIN, SMIN + C)$，即 `expectedOfRange = ConstantRange(SMIN, SMIN + C)`；
      - 当 $C <_s 0$：$a - C$ 有符号溢出 $\iff a \in [SMAX + C + 1, SMAX + 1) = [SMAX + C + 1, SMIN)$，即 `expectedOfRange = ConstantRange(SMAX + C + 1, SMIN)`（包含 $C = SMIN$ 时 `SMAX + SMIN + 1 == 0`，即 $[0, SMIN) \equiv a \ge_s 0$）；
      - 将另一侧操作数（`ICmpInst` 比较 `%a` 与常量 `K`，允许交换操作数）用 `ConstantRange::makeExactICmpRegion(pred, K)` 转为精确区间 `actualRange`：
        - 若 `actualRange == expectedOfRange` → 命中 `OF`（`ofNegated = false`）；
        - 若 `actualRange == expectedOfRange.inverse()` → 命中 `!OF`（`ofNegated = true`）；
        - 否则不匹配（保守跳过）。
  - **折叠结论**：
    - 对 `xor i1 %lhs, %rhs`（或 `icmp ne i1 %lhs, %rhs`）：令 `wantSlt = (sfNegated == ofNegated)`；
    - 对 `icmp eq i1 %lhs, %rhs`：令 `wantSlt = (sfNegated != ofNegated)`；
    - 生成 `icmp slt iW %a, %b`（若 `wantSlt`）或 `icmp sge iW %a, %b`（若 `!wantSlt`）替换根指令。
  - **联动清理**：
    - 仅允许匹配 `sub` / `add-const`（绝不误匹配非常量 `add` / `sadd.with.overflow`）。
    - 替换后递归删除变为 `use_empty()` 的纯指令（原 `SF` `icmp`、原 `OF` `icmp` / `extractvalue` / `llvm.ssub.with.overflow` 调用、原 `sub`/`add`）。注：若后续存在 `or i1 (icmp eq %d, 0), (icmp slt %a, %b)`，可同步在 `foldSignedComparisonFlags` 中把 `or i1 (icmp eq %a, %b), (icmp slt %a, %b)`（含 `icmp eq %d, 0` 形式）折叠为 `icmp sle %a, %b`，并让后续 `instcombine` 进一步收尾。
  - **统计字段**：`SignedComparisonFlagsFolded`。

#### 2. `foldSplitPtrToIntOrs(llvm::Function &function, summary)`
- **数学等价性证明**：
  - 对目标整数位宽 $W$（典型 `i64` / `i32`），递归函数 `matchMaskedConstantPtrToInt(Value *V, unsigned W, unsigned depth)` 返回 `std::optional<std::pair<Constant *Ptr, APInt Mask>>`，不变式为：`V == (ptrtoint(Ptr to iW)) & Mask`（掩码外位恒为 0）：
    - `ConstantExpr` `ptrtoint (ptr @G to iW)` → `{@G, APInt::getAllOnes(W)}`；
    - `zext (ptrtoint (ptr @G to iK) to iW)`（指令或 `ConstantExpr`，`0 < K < W`）→ `{@G, APInt::getLowBitsSet(W, K)}`；
    - `and X, C`（指令或 `ConstantExpr`，`C` 为 `ConstantInt`）→ 递归 `X`，返回 `{Ptr, Mask & C}`；
    - `shl (zext (trunc (lshr X, S) to iK) to iW), S`（允许 `S == 0` 时无 `shl`/`lshr`，支持指令或 `ConstantExpr`）→ 递归 `X`，若 `S + K <= W`，返回 `{Ptr, Mask & (APInt::getLowBitsSet(W, K).shl(S))}`；
    - `or A, B`（指令或 `ConstantExpr`）→ 分别递归 `A`、`B`，若两者命中**同一个** `Constant *Ptr`（指针相等），返回 `{Ptr, MaskA | MaskB}`。
  - **折叠结论**：
    - 对函数内每个 `BinaryOperator::Or`（含 `or disjoint`），若 `matchMaskedConstantPtrToInt(orInst, W)` 返回 `{Ptr, Mask}` 且 `Mask.isAllOnes()`，将 `orInst` 直接替换为 `ConstantExpr::getPtrToInt(Ptr, orInst->getType())`！
    - 随后清理变为 `use_empty()` 的纯操作数指令（`and`/`zext`/`shl`/`lshr`/`trunc`/`or`）。
  - **调用顺序**：放在 `runNativeRegisterPostRewritePeephole` 中 `coalesceRegisterSlicePhis` 之后、**`recoverPtrToIntChains` 之前**（让折叠后的 `ptrtoint(ptr @G to i64)` 还能继续参与 `recoverPtrToIntChains`）。
  - **统计字段**：`SplitPtrToIntFolded`。

### 单元测试规格（`tests/native_register_peephole_test.cpp`）
1. **正例 1（常量 `SF ^ OF`：`echo` 形态 `add %x, -2` + `sgt -2147483647`）**：验证折叠为 `icmp sge i32 %x, 2`（且死 `add`/旧 `icmp` 清理干净）。
2. **正例 2（常量 `C=1` 特例 `eq SMIN` + `or ZF`：`echo` `bb_2517` 形态）**：`icmp eq %x, -2147483648` ^ `(add %x, -1 <s 0)` | `(add %x, -1 == 0)`，验证折叠为 `icmp sle i32 %x, 1`。
3. **正例 3（非常量 `sub` + `llvm.ssub.with.overflow`：`wc` 形态）**：覆盖 `SF ^ OF` → `icmp slt %a, %b` 与 `(!SF) ^ OF`（`icmp sgt %d, -1`）→ `icmp sge %a, %b`，并验证死 `ssub.with.overflow` 调用被清理。
4. **正例 4（`i8` 负常量 / 高偏移常量 `C=125`：`wc bb_6eee` 形态 `add i8 %x, -125` + `sgt -4`）**：验证折叠为 `icmp sge i8 %x, 125`。
5. **负例 1（错误偏移常量不折叠）**：`add i32 %x, -2` 配 `icmp sgt i32 %x, -2147483646`（边界差 1），验证不折叠（`SignedComparisonFlagsFolded == 0`）。
6. **正例 5（`ptrtoint` 低 8 位 + 高 56 位 `and -256`、`echo`/`sort` 形态）**：验证折叠为 `ptrtoint (ptr @G to i64)`。
7. **正例 6（`ptrtoint` 低 32 位 + 高 32 位 `and -4294967296`，以及 3 片 `i8+i24+i32` 拆拼）**：验证均折叠为 `ptrtoint (ptr @G to i64)`。
8. **负例 2（不同全局符号 / 掩码未全覆盖不折叠）**：`@G1` 与 `@G2` 混合，或 `and -512` + `zext i8`（缺 bit 8），验证 `SplitPtrToIntFolded == 0`。

### 工单拆分
- **单工单 `T1`**：在 `$WT`（branch `feat/fold-sf-of-and-ptrtoint-split`）完成实现与 8 个单测，编跑 `native_register_peephole_test` 验收，再用 `gcc13/O2/echo` 或 `fortune` 轻量验证 `llvm-as` + `opt -passes=verify` 与真实 IR 折叠效果。

---

## 三、工单执行、审计与验收记录（2026-12-15）

### 1. 执行概况
- **Worktree**：`worktrees/NotDec-bin2llvm2`（分支 `feat/fold-sf-of-and-ptrtoint-split`，基线 `a034ccf`）
- **执行者**：`dsh`（`0.2.3-alpha.4`，`/tmp/dsh-sf-of-ptrtoint-t1.jsonl`，`exit=0`，`final.reason.kind == "completed"`）
- **改动文件**（全部在白名单内）：
  - `include/notdec-bin2llvm/passes/register/NativeRegisterPostRewritePeephole.h`：新增 `SignedComparisonFlagsFolded` 与 `SplitPtrToIntFolded` 统计字段；
  - `lib/passes/register/NativeRegisterPostRewritePeephole.cpp`：新增 `foldSignedComparisonFlags()` 与 `foldSplitPtrToIntOrs()`，在 `runNativeRegisterPostRewritePeephole()` 中位于 `coalesceRegisterSlicePhis()` 之后、`recoverPtrToIntChains()` 之前调用；
  - `tests/native_register_peephole_test.cpp`：新增 8 个正/负例单元测试（覆盖常量 `SF^OF`、`C=1` + `or ZF` → `sle`、非常量 `sub + llvm.ssub.with.overflow`、`i8` 高偏移常量、错误偏移负例、`ptrtoint` 8+56 / 32+32 / 3 片拆拼、以及异符号/缺位掩码负例）。

### 2. Reviewer 独立复测与审计结论
- **Diff 审计**：全量审阅新增逻辑，`ConstantRange::makeExactICmpRegion` 校验精确覆盖 `C >s 0` / `C <s 0`（含 `C = 1` / `-1` / `SMIN`）及反面，`ssub.with.overflow` 严格检查操作数顺序不误匹配非常量 `add`，`matchMaskedConstantPtrToInt` 严格校验同源 `Constant*` 与 `Mask.isAllOnes()` 且带递归深度上限 32；死指令清理仅删除 `use_empty()` 纯指令与无副作用 intrinsic 调用，全部 sound。
- **目标单测**（独立复跑）：`native_register_peephole_test` 58/58 PASS（exit 0）。
- **真实二进制验证（`gcc13/O2/echo`）**：
  - `post-rewrite-peephole` 命中：`signed_comparison_flags_folded=17`、`split_ptrtoint_folded=3`；
  - LLVM 22 `llvm-as` + `opt -passes=verify` 退出 0；
  - `--register-read-audit`：`reads=0`、`unobserved=0`（无回归）；
  - 最终 IR 中 `xor i1` 降至 **0**（`bb_2517` 由 6 条 `SF^OF|ZF` 指令折叠为单条 `icmp slt i32 %RDI.arg, 2`），`@FUN_4ef0` / `@stdout` 的纯常量 `and -256 + zext + or` 拆拼降至 **0**（直接折叠为 `ptrtoint (ptr @FUN_4ef0 to i64)`）。
