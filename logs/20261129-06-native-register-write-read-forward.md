# lift 层寄存器"写后读回"前向（问题 A，2026-11-29）

## 用户原始 prompt

> 这几个问题依次来吧，现在只关注问题A，当前我还是没有太跟上，详细地介绍一下这部分，并且交互式地向我提问，确保我完全理解，但是只提选择题。

> 我的理解应该选的没问题吧，总之按照你推荐的方式来吧。直接按照方向1开始修吧，尽量直接从根本解决问题。现在时间非常紧迫，实现出来，IR形态正确之后，就直接先commit吧，然后再把其他的验证挂在后台。

问题 A 的定义见 `logs/20261129-04-native-liveness-origin-root-cause-review.md` §3.1：
Sleigh 的 register varnode 是可变存储，ALU 指令写完目的 varnode 后还会再读它算
SF/ZF/PF（`xor %r9d,%r9d` 有 5 条 p-code 读 R9D），lift 把"读回"落成了真正的
`partial_read` —— 原始汇编里根本不存在的寄存器读。

## 计划

1. lift 层按位区间前向：寄存器写把"写入值 + 区间"记下来，同块内后续读命中就
   直接返回写入值，只有未覆盖的位才回落 `load`/`partial_read`。
2. 换块 / 调用失效（块内作用域，不做跨块 SSA——跨块由 register-elimination 的
   range SSA 负责）。
3. 配套：`expandZeroExtensionRegisterWrites` 识别"前向后的 zext 形态"，省掉
   重复的低 32 位写。
4. 单指令形态 + scp A/B + ctest；hexx64/fortune 挂后台。

## 实现

`RegisterStorage`（`lib/core/RegisterStorage.cpp`、`include/.../RegisterStorage.h`）：

- 新增 `CachedRanges`：`global -> [{BitOffset, BitWidth, Value}]`。
  - `write()` 记写入值（整寄存器写记 global 全宽；部分写记 iN 值 + 位偏移），
    写入前删掉所有与写入区间重叠的旧条目（保守，不拆分）；
  - `read()` 命中覆盖区间就直接返回（同位宽精确匹配优先，否则取最窄覆盖条目
    并 `lshr`/`trunc`），并置 `forwarded=true`；
  - 读到的值也记进表里：同块内重复读不再因为"别的寄存器被写"而重发。
- 排除项（`shouldCacheRange`）：`RSP`/`RBP`（栈/帧指针分析依赖 `load @RSP` /
  `load @RBP` 的形态）、`ST0..ST7`（x87 窗口）、`FS_OFFSET`/`GS_OFFSET`。
- `clearCachedRanges()`：换块 / 调用时清空。

`PcodeLowerer`（`lib/core/PcodeLowererOps.cpp`、`PcodeToLLVMInternal.h`）：

- 新增 `syncRegisterCacheBlock()`：换块时同时清 `RegisterReadCache` 和位区间表；
  寄存器读、寄存器写两条路径都先调用它（写必须在记录前清）。
- 前向读不是 IR 指令，不进 `RegisterReads`（否则会被 `narrowMaskedRegisterReads`
  当成真读去收窄）。
- `Call/CallInd/CallOther` 除清 `RegisterReadCache` 外也清位区间表。
- 主 lowering 结束后、两个后处理 pass 之前清空两张表：后处理会在任意位置插入
  新读，表里的值可能不支配插入点。

`PcodeLowererCore.cpp`：

- `narrowMaskedRegisterReads()` 期间 `setRangeCacheEnabled(false)` 关掉前向表。这个 pass
  给每条已有读在**原位置**补一条收窄读：插入点可以在任何块、任何指令之前，而且它直接
  调 `Registers->read()`，绕过 `PcodeLowerer` 的换块检查 → 前向表会跨块命中，生成
  不支配的 use（第一版就是这样：hexx64 有 88 处跨块命中、137 个函数
  `Instruction does not dominate all uses!` 被跳过，最后 interface-pruning 崩在
  "live value uses a dropped argument"）。
- `lookupCachedRange()` 里保留一道支配性校验（同块 + `comesBefore`），作为前向表的
  自带不变量：命中值必须支配使用点，否则退回寄存器读。
- `expandZeroExtensionRegisterWrites()` 新增 `lowBitsWrittenBefore()`：
  zext 的操作数现在常是前一条 `[0:32)` partial_write 的写入值（而不是
  partial_read），此时低位已经在寄存器里，只发清零那条。扫描遇到普通调用或
  同寄存器的整存即放弃。

## 验证

单指令（`notdec-sleigh-llvm`，x86-64.sla）：

| 指令 | 改前 | 改后 |
|---|---|---|
| `xor %r9d,%r9d` | 3 条 `@R9` 读（SF/ZF/PF） | **0 条**，`store i64 0 @R9` |
| `and %ecx,%eax` | 2 条操作数读 + 3 条 flag 读回 | **2 条**（只有操作数） |
| `mov %ecx,%eax` | 1 读 + 重复低 32 位写 | 1 读 + 一条 `[0:32)` 写 + 一条清零写 |
| `movzx %cl,%eax` | 1 读 + 重复低写 | 1 读 + 一条 `[0:32)` 写 + 一条清零写 |
| `push %rbx` / `pop %rbx` | — | 不变（RSP 排除） |

scp（142 函数）RE 输入（`002-register-elimination-before`）：

| 项 | 改前 | 改后 |
|---|---:|---:|
| `partial_read` | 8,140 | **1,793** |
| `partial_write` | 6,158 | **4,682** |
| `load @REG` | 10,284 | **5,950** |

`FUN_1a5d0` 改后只剩两条真实操作数读（RDI/RSI），flag 直接用 `add` 结果，
`store @OF` 后不再 `load @OF`；最终 IR 25 条寄存器读（改前 26），
`llvm-as` + `opt -passes=verify` 通过。

ctest 24/24 通过（含 fortune x86_64/i386 realworld 冒烟）。

## 第一版踩到的坑（已修）

前向表只按 global 记值、不记"属于哪个块"，失效只靠 `PcodeLowerer` 的换块 hook。
但 `narrowMaskedRegisterReads()` 直接调 `Registers->read()`、且在原读的位置插指令，
不经过换块 hook：于是 A 块记下的值会被 B 块（任意位置）命中，`zext` 用了不支配的
值 → 每个受影响函数的 check module 都 verify 失败、被 `skip native function` 跳过
（hexx64 137 个），最终 interface-pruning 因为"被跳过的函数体是空的"而崩。

修法：① 窄化 pass 关掉前向表（`setRangeCacheEnabled(false)`）；② 前向命中前再校验
一次支配性。两条都属于"表只有块内作用域"这个不变量本身，不是绕过问题。

## 后续（本 commit 之后挂后台）

1. hexx64 全量：最终 IR 的 `register_reads.local/boundary`、`partial_read` 三段
   （`i24@8`/`i8@0`/`i32@32`）、`notdec.unknown`、IR 大小/耗时 A/B。
2. fortune x86_64 / i386 全量回归 + `llvm-as`/verify。
3. 已知遗留：`xor %r9d,%r9d` 这类零扩展零写会留下
   `partial_write [0:32)=0` + `store i64 0` 的重复写（语义正确，RE 的 range SSA
   会吃掉）；如要清掉，可在 `expandZeroExtensionRegisterWrites` 里加"整存常量
   包含前一条低 32 位写"的情形。
