# P-code 移位超宽（`rhs >= bitWidth`）语义修复计划

## 用户原始 Prompt
> 对，继续推进吧，按照你推荐的顺序来。同样只需要规划，让dsh执行

## 1. 归属判定与根因分析

- **归属**：前端 P-code lowering 语义 Bug（`lib/core/PcodeLowererOps.cpp`，不涉及 `Arch2.md` 阶段增减）。
- **严重语义 Bug 与根因**（通过 `O1/dd` `FUN_fcc0` 反汇编 `0xfce4: ubfx x1, x7, #0, #48` 与 `000-instcombine-before.ll` 定位）：
  - AArch64 `ubfx x1, x7, #0, #48`（`immr = 0`）在 Sleigh 中展开为 `INT_RIGHT(x7, 0) | INT_LEFT(x7, 64)` 再与掩码 `0xffffffffffff` 相与。
  - `lib/core/PcodeLowererOps.cpp:784-792` 直接将 `PcodeOpcode::IntLeft` / `IntRight` / `IntSRight` lower 为 `Builder.CreateShl/LShr/AShr(lhs, rhs)`。
  - 在 LLVM IR 中，`shl i64 %x, 64` 是 **`poison`**（UB），导致 `000-instcombine` 将整条 `or` -> `and` -> **`store i64 %2, ptr @x1`** 当成死/UB 存储静默删除！
  - 后果：
    1. **静默语义破坏**：`ubfx`/`sbfx`/`bfxil`（`immr=0`）对目标寄存器的定值凭空消失；
    2. **大量假寄存器读放大**：目标寄存器（如 `x1`、`x7`、`x3`、`x12`）在后续指令中变成“未初始化入口读”，在 `O1/seq`（178 读）、`O1/numfmt`（151 读）、`O1/dd`、`O1/du`、`O1/df`、`O1/ls`、`O1/vdir`、`O1/dir`、`O1/shred` 中放大出数百条假读。
  - 按 Ghidra Sleigh P-code 规范（`INT_LEFT` / `INT_RIGHT` / `INT_SRIGHT`）：
    - 当移位量 `rhs >= bitWidth` 时，`INT_LEFT` 与 `INT_RIGHT` 结果为 `0`；
    - `INT_SRIGHT` 结果为符号位扩展（即 `ashr(lhs, bitWidth - 1)`）。

## 2. 精确修改规格

### 允许修改的文件白名单
1. `lib/core/PcodeLowererOps.cpp`
2. `tests/pcode_to_llvm_test.cpp`

### 详细修改点
1. **`lib/core/PcodeLowererOps.cpp:784-792`**：
   - 获取 `unsigned bitWidth = lhs->getType()->getIntegerBitWidth();`
   - 若 `rhs` 是 `llvm::ConstantInt` 且 `rhsConst->getValue().uge(bitWidth)`：
     - `PcodeOpcode::IntLeft` / `PcodeOpcode::IntRight`：`result = llvm::ConstantInt::get(lhs->getType(), 0);`
     - `PcodeOpcode::IntSRight`：`result = bitWidth > 1 ? Builder.CreateAShr(lhs, llvm::ConstantInt::get(lhs->getType(), bitWidth - 1)) : lhs;`
   - 若 `rhs` 是非常量（动态移位量）：保持现有逻辑或用 `select` 守卫（若非常量移位在已有单测中期望直接 `shl`/`lshr`/`ashr`，优先只对常量超宽移位做精确折叠以免影响已有 IR 形态单测——先检查 `tests/pcode_to_llvm_test.cpp` 是否断言具体指令）。
2. **`tests/pcode_to_llvm_test.cpp`**：
   - 新增单测覆盖 `IntLeft(i64, 64)` -> `0`、`IntRight(i64, 64)` -> `0`、`IntSRight(i64, 64)` -> `ashr(lhs, 63)`，确保不产生 `shl/lshr/ashr ..., 64` 的 `poison` 指令且验证通过。

## 3. 轻量验收标准
1. `ninja -C build pcode_to_llvm_test` 编译 0 错误（轻量验收，无需重链 `notdec-native-llvm`）；
2. `./build/bin/pcode_to_llvm_test` 全部 PASS。

## 4. 实施与验收结果（2026-12-16）

- **改动文件**：
  - `lib/core/PcodeLowererOps.cpp`（+27 / -6）：在 `lowerBinary` 中处理 `IntLeft`/`IntRight`/`IntSRight` 的常量超宽移位（`rhs >= bitWidth`）：`IntLeft`/`IntRight` 折叠为常量 `0`，`IntSRight` 折叠为 `ashr(lhs, bitWidth - 1)`（`bitWidth == 1` 返回 `lhs`），彻底消除 LLVM `poison` 导致 `InstCombine` 静默删除 `store` 的语义 Bug。
  - `tests/pcode_to_llvm_test.cpp`（+130）：新增 `testPcodeOvershiftSemantics`（覆盖 `IntLeft(i64,64)`、`IntRight(i64,64)`、`IntSRight(i64,64)`）。
- **二次审计与独立复验**：
  - `./build/bin/pcode_to_llvm_test`：90/90 PASS（exit 0）。
