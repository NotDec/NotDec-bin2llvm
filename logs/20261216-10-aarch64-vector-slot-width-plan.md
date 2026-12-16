# AArch64 向量寄存器签名槽宽度收窄计划（修复 `z0`/`z1` `i256` 膨胀）

## 用户原始 Prompt
> 对，继续推进吧，按照你推荐的顺序来。同样只需要规划，让dsh执行

## 1. 归属判定与根因分析

- **归属**：静态分析接口槽宽计算 Bug（`lib/passes/register/RegisterSignatureSlots.cpp`，不增减 `Arch2.md` 阶段）。
- **现象**：AArch64 Wave 3 中 `z0=151, z1=104`（合计 **255 条读**，跨越 `dd`/`seq`/`numfmt`/`du`/`df`/`ls`/`dir`/`vdir`/`shred` 等 10+ 样本）均表现为 `%z0.arg.gap_read = call i128 @notdec.partial_read.i256.i128(ptr nonnull @z0, i64 128)`。
- **精确根因**（`lib/passes/register/RegisterSignatureSlots.cpp:33-97`）：
  1. `isVectorRegisterName`（line 33）仅识别 `XMM`/`YMM`/`ZMM`，不识别 AArch64 向量寄存器（`z0..z31`, `q0..q31`, `d0..d31`, `s0..s31`, `h0..h31`, `b0..b31`, `v0..v31`）；
  2. `resolveRegisterUnitByName`（line 38）与 `defaultSlotWidth`（line 65）仅处理 `XMM`/`YMM`/`ZMM`，未映射 AArch64 `q/d/s/h/b/v<n> -> z<n>` 与对应自然槽宽（`q/v=128, d=64, s=32, h=16, b=8, z=256`）；
  3. `naturalAbiWidth`（line 91）仅枚举 `{8u, 16u, 32u, 64u}`，缺少 `128u`！当 AArch64 `long double` 函数使用 `q0`/`q1`（高有效位 `high = 128`，寄存器总宽 `registerBits = 256`）时，循环未命中直接落回 `return registerBits;` = **256**，把本应是 `i128` 的形参膨胀为 `i256 %z0.arg`，导致所有只写低 128 位 `q0` 的调用点被迫补出高 128 位 `z0[128:128]` 的 `gap_read`！

## 2. 精确修改规格

### 允许修改的文件白名单
1. `lib/passes/register/RegisterSignatureSlots.cpp`
2. `tests/native_register_interface_test.cpp`

### 详细修改点
1. **`lib/passes/register/RegisterSignatureSlots.cpp`**：
   - 新增精确的 AArch64 向量寄存器判断（仅匹配单字母前缀 `z`/`q`/`d`/`s`/`h`/`b`/`v` 后紧跟 1–2 位数字且数值 `0..31`，绝不误伤 `sp`/`x0`/`w0` 等）；
   - `isVectorRegisterName`：在 `XMM`/`YMM`/`ZMM` 之外纳入 AArch64 向量寄存器；
   - `resolveRegisterUnitByName`：支持 AArch64 `q/d/s/h/b/v<n> -> z<n>` 映射；
   - `defaultSlotWidth`：支持 AArch64 `q/v -> 128, d -> 64, s -> 32, h -> 16, b -> 8, z -> 256`；
   - `naturalAbiWidth`（line 91）：将自然宽度列表扩展为 `{8u, 16u, 32u, 64u, 128u}`，使 128 位 `q0`/`q1`（`z0`/`z1` 低 128 位）自然收窄为 `128` 而非退回 `256`（对 x86-64 `ZMM` 同样正确：只用低 128 位 `XMM` 时也收窄为 `128`）。
2. **`tests/native_register_interface_test.cpp`**：
   - 新增单测：AArch64 函数仅使用 `z0`/`z1` 的低 128 位（`[0:128)`，模拟 `long double` `q0`/`q1`），确认 `shapeForInternalFunction` / 接口重建生成的形参类型为 `i128` 而非 `i256`，且调用点仅写低 128 位时不产生 `z0[128:128]` `gap_read`。

## 3. 轻量验收标准
1. `ninja -C build native_register_interface_test` 编译 0 错误（轻量验收，无需重链 `notdec-native-llvm`）；
2. `./build/bin/native_register_interface_test` 全部 PASS。

## 4. 实施与验收结果（2026-12-16）

- **改动文件**：
  - `lib/passes/register/RegisterSignatureSlots.cpp`（+95 / -6）：新增 `parseAArch64VectorRegisterName`（`z/q/d/s/h/b/v` + `0..31`，严格校验不误伤 `sp`/`x0`/`w0`），接入 `isVectorRegisterName`、`resolveRegisterUnitByName`（`q/d/s/h/b/v<n> -> z<n>`）与 `defaultSlotWidth`；`naturalAbiWidth` 纳入 `128u` 并新增 `shouldApplyNaturalAbiEnvelope`，使形参/返回两侧在最高被观察位 `<= 128` 时的稀疏向量掩码正确收口为 `i128` 而非退回整寄存器 `i256`。
  - `tests/native_register_interface_test.cpp`（+141）：新增 `testAArch64Low128VectorParamStaysI128`，验证 `z0`/`z1` 低 128 位稀疏被观察位生成 `i128` 形参且调用点无 `gap_read`。
- **二次审计与独立复验**：
  - `./build/bin/native_register_interface_test`：80/80 PASS（exit 0）。
