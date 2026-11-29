# 32 位 GPR 写的表示：从「zext + 整存」改成两条部分写（2026-11-29）

## 用户原始 prompt

> 现在时间非常紧迫，先把这个改成写法 A这个实现出来，IR形态正确之后，就直接先commit吧，
> 其他的耗时的验证挂在后台跑。最好是找到所有这种隐式的高32位清零语义都改成这个写法。
> 然后再继续讨论后面拆分和证明部分的细节怎么做。

> （上一轮结论）原始的清零语义这种 zext 再 store 的模式不太对，就应该直接生成 partial
> write 清理高 32 位就可以了，后面就不需要考虑清零语义这件事情了。

## 计划

- [x] 定位清零语义在 IR 里的表示，确认它属于 lifting 层
- [x] 在 lifting 尾部实现 `expandZeroExtensionRegisterWrites`（写法 A：两条显式部分写）
- [x] 覆盖 `mov r32` / `and r32,r32` / `movzx r32` / `setcc + and` 等形状的形态检查
- [x] ctest（24/24）、`llvm-as` + `opt -passes=verify`
- [ ] hexx64 全量 A/B（后台）：寄存器读、`notdec.unknown`、中段掩码/中段返回字段
- [ ] 残余形状清理：`collapseZeroExtensionMaterialization` / `isX64Low32GprWrite` 目前都
      变成冗余路径，等 hexx64 数据确认没有残余 `store i64 (zext i32 ...)` 后再删

## 背景

x86-64 里写 32 位子寄存器（`mov eax, ...`、`and eax, ecx`）会把高 32 位清零。Sleigh 把
这件事展开成第二条 p-code（`RAX = INT_ZEXT(EAX)`），`RegisterStorage` 之前按“数据流”
落地：

```llvm
call void @notdec.partial_write.i64.i32(ptr @RAX, i32 %v, i64 0)   ; EAX = v
%r = call i32 @notdec.partial_read.i64.i32(ptr @RAX, i64 0)        ; 回读 EAX
%e = zext i32 %r to i64                                            ; 清零语义
store i64 %e, ptr @RAX                                             ; RAX = zext(EAX)
```

hexx64 的 RE 输入里这种 `store i64 (zext i32 ...)` 有 59,200 处。它把一次“状态写”变成
了一条 64 位数据流：zext 横在中间，后面所有按位段做的窄化/拆分都要绕开它。

## 实现

`PcodeLowerer::expandZeroExtensionRegisterWrites()`（`lib/core/PcodeLowererCore.cpp`，
在 `narrowMaskedRegisterReads()` 之后、`EliminateUnreachableBlocks` 之前调用）：

- 匹配 `store i64 (zext i32 v), @GPR64`（`!notdec.register` 元数据 + x64 GPR 名单）；
- 改写成
  ```llvm
  call void @notdec.partial_write.i64.i32(ptr @G, i32 %v, i64 0)   ; [0:32)
  call void @notdec.partial_write.i64.i32(ptr @G, i32 0,  i64 32)  ; [32:64) = 0
  ```
- 第二条是常量写，不产生数据流，也不带 `!notdec.register.float_write`；
- 标准形态（`%v` 就是同一寄存器 `[0:32)` 的读、同块、读与写之间没有对同一寄存器的写）：
  低位写等于把刚读到的值写回去，直接省掉，只留清零那条，并删掉回读。hexx64 的
  `and eax, ecx` 就是这一种。

不动的部分：8/16 位部分写（keep-high，不清零）、整寄存器写、x87/向量。

## 验证

- 形态（`notdec-sleigh-llvm`，单条指令）：
  - `mov eax, ecx` / `and eax, ecx` / `add eax, 1` / `movzx eax, cl` / `setne al; and eax, ecx`
    → 全部 `partial_write.i32 @0` + `partial_write.i32 0 @32`；
  - `mov ax, 1` → 仍然只有 `partial_write.i16`（不清零，正确）；
  - `mov eax, 1` → `store i64 1`（p-code 直接给 64 位常量，本来就没有 zext）。
- `scp`（142 函数）全量：RE 输入里 `store i64 (zext i32)` 形状 0 处，清零写 2,937 处；
  最终 IR `llvm-as` + `opt -passes=verify` 通过，`notdec.unknown` 0，寄存器读 26。
- ctest 24/24（含 fortune x86_64/i386 realworld）。

## 后续（本条不涉及）

1. hexx64 全量 A/B 结果出来后，确认中段掩码（R9 266 / R8 2 / R11 2）和中段返回字段
   （109 个）没有恶化；
2. 确认没有残余 zext-store 形状后，退休 `collapseZeroExtensionMaterialization` 与
   `isX64Low32GprWrite`；
3. 根 A 的拆分 + 证明：切点用“窄写宽度/观察位边界”，证明用 `demandedBits`（位级）+
   `observedWidthUntilNextWrite`（窗口）+ `flagValueIsRead`（CFG 前向），删除复用
   `eraseDeadFlagValue` / `isRemovableFlagChainNode`。
