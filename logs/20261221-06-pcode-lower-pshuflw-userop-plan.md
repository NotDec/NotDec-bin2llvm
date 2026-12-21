# PcodeLowerer：实现 x86 SSE2 `pshuflw` (Sleigh userop 155) 语义降级（2026-12-21）

## 1. 背景与根因

最新 clang22 语义等价基线中，`clang22/O2/basenc :: base2msbf_encode`（`FUN_3490`）与 `clang22/O3/basenc :: base2msbf_encode`（`FUN_35f0`）2 处 `external_call_ub` NEQ 共享同一 C++ 根因：

- 机器码在 `0x34ce`（O2）/ `0x362e`（O3）执行 `f2 0f 70 db 00`（`pshuflw $0x0, %xmm3, %xmm3`），将低 16-bit word 广播到低 64-bit 的 4 个 16-bit lane，高 64-bit 保留源操作数高 4 个 word。
- `lib/core/PcodeLowererOps.cpp:1612-1671`（`PcodeLowerer::lowerCallOther`）未建模 `pshuflw`（Sleigh userop 155），落入 `lowerUnknownUserOp`，发出外部占位声明 `@notdec.register.userop.pshuflw.i128.i128.i128.i64`，Alive2 将未知外部调用判为 UB。

## 2. 修复方案与 Soundness 护栏

- **白名单文件**：
  - `lib/core/PcodeLowererOps.cpp`（`lowerCallOther`，`:1612-1671`）
  - `tests/pcode_to_llvm_test.cpp`（参照 `:907-980` 的 `packssdw`/`packsswb` 测试）
- **降级规则**：
  - 在 `lowerCallOther` 增加 `isUserOp(op, "pshuflw", 155)` 分支。
  - **形状与常量校验**：
    - `op.Output` 存在且宽度为 16 字节（128-bit XMM）；
    - `op.Inputs.size() == 4`：`Inputs[0]` 为 userop id，`Inputs[1]` 为旧 dst（16 字节，不参与结果），`Inputs[2]` 为 src（16 字节），`Inputs[3]` 为**常量** imm8（优先检查 `op.Inputs[3].Space == PcodeSpace::Constant` 或 `llvm::ConstantInt`）；
    - 若形状不符（非 16 字节、操作数数量不对、或 imm8 非编译期常量），保守回退 `lowerUnknownUserOp(op, errorMessage)`。
  - **硬件精确语义**：
    - 将 `src`（`i128`）`bitcast` 为 `<8 x i16>`；
    - 构造 8 元素 shuffle mask：`[imm & 3, (imm >> 2) & 3, (imm >> 4) & 3, (imm >> 6) & 3, 4, 5, 6, 7]`（低 4 lane 按 `imm8` 每 2 位从 `src` 低 4 word 选择，高 4 lane 原样取 `src` 高 4 word）；
    - 生成 `shufflevector <8 x i16> %src_vec, <8 x i16> poison, <8 x i32> mask`，再 `bitcast` 回 `i128` 写入 `*op.Output`。
- **单元测试（`tests/pcode_to_llvm_test.cpp`）**：
  - 正例 1：`pshuflw` 广播 `imm8 = 0x00` 与非平凡排列（如 `imm8 = 0xe4` / `0x1b` / `0xb1`），验证输出不再含 `notdec.register.userop.pshuflw`、生成精确 `<8 x i16>` `shufflevector` 且常量折叠/位语义精确（高 64-bit 来自 `src` 而非旧 `dst`）；
  - 负例：非常量 `imm8` 或错误操作数宽度/个数时回退 `lowerUnknownUserOp`。

## 3. 验收与复审记录
- **复审修订**：首轮独立只读复审发现 `else if (dyn_cast<ConstantInt>(read(op.Inputs[3])))` 在非常量回退路径上会投机发射死 `@notdec.unknown` 调用；已修正为仅接受 `op.Inputs[3].Space == "const"`，并补齐 `imm8=0xb1` 高 2-bit 通道选择、无多余 `notdec.unknown`、以及 AArch64 `NEON_fcmgt`（userop 155）跨架构负例测试。
- **单元测试**：`ninja -C build pcode_to_llvm_test && build/bin/pcode_to_llvm_test` → **102/102 passed，0 failed**（退出码 0）。
- **定向语义复验（`clang22/O2/basenc` 与 `clang22/O3/basenc :: base2msbf_encode`）**：
  - `lift.stderr` 中 `pshuflw` 告警 **0 条**；`out.ll` 通过 LLVM 22 `opt -passes=verify`。
  - `O2/basenc :: base2msbf_encode`（`FUN_3490`）：`NEQ (external_call_ub)` → **EQ**（15.42s，`/tmp/wt1-pshuflw-verify/O2/sem_equiv/sem_equiv.json`）。
  - `O3/basenc :: base2msbf_encode`（`FUN_35f0`）：`NEQ (external_call_ub)` → **EQ**（15.04s，`/tmp/wt1-pshuflw-verify/O3/sem_equiv/sem_equiv.json`）。

## 4. 对称扩展：x86 SSE2 `pshufhw` (Sleigh userop 154)

- **背景**：Group D 调研发现 `clang22/Os/od :: print_float` (`FUN_477a`) 与 `print_double` (`FUN_4844`) 同时使用 `pshuflw`(155) 与 `pshufhw`(154) 进行 16-bit word 重排（`Os/od/lift.stderr`：`unsupported Sleigh userop 154 (pshufhw)`）。
- **语义**：与 `pshuflw` 严格对称：低 4 个 16-bit lane 原样取 `src` 的 `[0, 1, 2, 3]`，高 4 个 lane 按 `imm8` 从 `src` 高 4 个 word 选择：`[0, 1, 2, 3, 4 + (imm & 3), 4 + ((imm >> 2) & 3), 4 + ((imm >> 4) & 3), 4 + ((imm >> 6) & 3)]`。同样仅接受 `op.Inputs[3].Space == "const"`，形状不符或非常量保守回退 `lowerUnknownUserOp`。
- **白名单**：`lib/core/PcodeLowererOps.cpp`、`tests/pcode_to_llvm_test.cpp`。
