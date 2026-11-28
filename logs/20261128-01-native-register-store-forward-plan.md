# native：同块寄存器常量前递 + 预检查分支折叠（CF/ZF 假活跃性修复）

## 用户原始 prompt

> 阅读 Arch2.md，深入理解代码架构。阅读下面的内容，分析下面提到的 CF 和 ZF 两个根因，
> 看说的对不对，是不是这个问题，并思考该怎么修复？
>
> （后面附 commit 17a6a43 的活跃性源头追踪报告：CF sources=4
> FUN_2fe470/FUN_3198b0/FUN_17fec0/FUN_29e3b0，ZF sources=3，以及
> "用追踪结果替代寄存器读数量作为指标"的讨论。）

> 对按照这个方式修一下吧。当前时间紧迫，确认正确之后就可以，没有时间跑全量了。不要做顺带的小修部分，
> 不要"把 walk 的 return 初始状态改成 Liveness[F].LiveOut、load 只在被观察位非空时记 origin"。
> 不要太在意指标，关键是 IR 形态按照期望的方式变成正确的就可以。

## 结论（讨论阶段，已和用户对齐）

CF/ZF 的活跃性图不是四个函数对 flag 的读造成的，而是这些函数里 `repz cmpsb`
展开循环的"零次预检查"路径不可行却仍被当成可行：

```llvm
store i64 16, ptr @RCX          ; repz 之前的 mov ecx,0x10
%RCX.old = load i64, ptr @RCX
%.old = icmp eq i64 %RCX.old, 0
br i1 %.old, label %exit, label %loop   ; exit 不可行
```

出口块读 CF/ZF（`seta`/`sbb`），Summary 没有寄存器常量传播，于是把这条边当成
入口可达，把出口的 flag load 记成入口读（`MayUseEntry=1`），再经
`callee(MayUseEntry)→caller` 反向边扩散成整张活跃性图。

实验（只在 /tmp 的 IR 文本上做，不改代码）：把全模块 159 个可证明恒假的预检查
分支折成无条件后重跑 summary，CF/ZF 报告整体消失（22/8 节点 → 0），其余 15 个
寄存器报告逐字不变；159 个折叠落在 CF/ZF 图里的函数恰好只有 4 个
（FUN_17fec0 2、FUN_2fe470 7、FUN_3198b0 1、FUN_29e3b0 1），即报告点名的四个
source。结论：source 定位是对的，但修复点在这些函数（以及同类函数）的预检查，
不在 flag 读本身。

## 计划

1. 在 `NativeRegisterPreSummaryPeephole` 里加"同块寄存器常量 store→load 前递"：
   同一基本块内 `store <常量>, @REG` 之后、没有对 @REG 的写/partial_write、没有
   真实 call 的 `load @REG`，直接用常量替换并删掉 load。
2. 前递后折 `icmp` 等纯常量运算，再 `ConstantFoldTerminator` 折常量分支；
   带 `indirectbr`/`callbr`/`blockaddress` 的函数不做不可达块删除。
3. 计数器 + 单测（同块常量前递 / 跨 call 不前递 / partial_write 失效 /
   非恒定值不前递）。
4. 验证：peephole 单测 → pad 快照 summary A/B（CF/ZF 报告应消失，
   R10/R11/R8/R9/RCX 不变）→ hexx64 产物 verify + fortune 快速回归。
5. 不做：活跃性源头追踪的归因小修（seed LiveOut / load 按活跃性记 origin），
   按用户要求这次只修 IR。

## 实现

`lib/passes/register/NativeRegisterPreSummaryPeephole.cpp`（在
`runNativeRegisterPreSummaryPeephole` 最前面）：

1. `forwardConstantRegisterStores`：逐函数逐块维护 `@REG -> ConstantInt`。
   - 同块 `store <ConstantInt>, @REG` 且类型等于 global 类型时记下；
   - 之后的全宽 `load @REG` 直接 RAUW 成常量并删 load；
   - 失效：真实 call（内部/外部/间接）清空整表；`notdec.partial_write` 只清
     对应寄存器；非恒定值 store / volatile / atomic 清对应项；`RSP` 不参与；
     `notdec.partial_read.*` 和 `llvm.*` intrinsic 不失效。
2. `foldConstantBranches`：把操作数全常量的 `icmp` 折成常量
   （`ConstantFoldInstruction`），再 `ConstantFoldTerminator` 折分支；
   含 `indirectbr`/`callbr`/`blockaddress` 的函数跳过不可达块删除，
   其余 `removeUnreachableBlocks`。
3. 计数器：`ConstantStoreLoadForwards`、`ConstantBranchesFolded`、
   `UnreachableBlocksRemoved`（打印在 peephole summary 行）。
4. 单测 4 个：repz 预检查折叠（含出口块删除、store 保留）、跨 call 不前递、
   非恒定值不前递、partial_write 失效。

## 验证结果

- `native_register_peephole_test`：全绿（含新增 4 个用例）。
- hexx64 pad 快照 summary A/B（`register-elimination`、`rewrite:false`）：
  - peephole：`constant_store_load_forwards=5774`、`constant_branches_folded=159`、
    `unreachable_blocks_removed=0`；
  - **CF / ZF 的 `Native register liveness:` 报告整体消失**（基线 22/23/4 与
    8/6/3）；R10/R11/R8/R9/RCX/RAX 的 nodes/edges/sources 逐字不变；
  - `read_entry` 18,774 → 18,763；`loads` 348,449 → 343,966；
    `stores` 392,552 → 391,456；`range_read_events` 876,163 → 867,409。
  - IR 形态抽查 `FUN_17fec0`：
    `store 16,@RCX; %v=load @RCX; icmp eq %v,0; br 出口/循环` 变成
    `store 16,@RCX; br 循环`，出口块只剩循环回边一个前驱；循环体里
    `seta/sbb` 依赖的 CF/ZF load 保留（由循环体自己的 flag store 供给）。
- summary 产物 `/tmp/re_new.ll`：`llvm-as` + `opt -passes=verify` 通过。
- `ctest`：22/24 通过，仍只剩既有的 `native_pipeline_config` 与
  `register_elimination.stack` 两个失败。

### 测试清理（2026-11-28）

按用户要求删掉这两个失败用例（其余用例保留）：

- `tests/native_pipeline_config_test.cpp`：删 `testDefaultPipeline()`。它把默认
  pipeline 的长度/下标硬编码成 9/8 个 stage；`stack-pad-slot` 插到 index 1 之后
  全部错位。roundtrip/errors/paths/selector 用例保留。
- `tests/native_register_stack_test.cpp`：删
  `testStackAdjustmentPushDoesNotCreateEntryParam()`。它锁的是 2026-09-24
  `collectStackAdjustmentSlots` 判据 4 的旧行为，11-26 全量重建后一直失败，
  代码路径已经变化，先移除、后续如需再按新契约重写。

两个测试二进制重新构建后各自通过。
- fortune x86_64 / i386 回归脚本：通过（0.75 s / 0.81 s）。
- 全量 hexx64 pipeline（`/tmp/new_final.ll`，与 `/tmp/base_final.ll` 同输入同参数）：
  - `llvm-as` + `opt -passes=verify` 通过；
  - `--register-read-audit`：reads 6,667 两边一样，`unobserved` 138 → 69
    （`dead` 136 → 69，`cycle` 2 → 0），unknown 两边都是 28，
    `@CF/@ZF` 残留两边都是 0；
  - 逐函数 diff：3,850 个函数只是 SSA 编号位移（指令条数不变），42 个函数
    大小变了、总共 +1,243 行。最大一处是 FUN_112e30（35 → 785 行）：两边
    summary IR 的 CFG 完全一样（84 个块），是 rewrite 阶段的 DCE/接口裁剪
    决策不同（前递把一个 `load @RAX` 变成常量，常量指针存进参数缓冲后
    escape 判定更保守），不是折叠本身产出的代码。最终 IR verify 通过，
    register read 总量不变，先按"少裁了"记录；是否要收敛这 42 个函数的
    裁剪，另开一轮评估。
  - 确定性对照：同一二进制再跑一次，6,187 个函数逐函数文本完全相同（0 个
    差异），所以上面的对比是这次改动造成的，不是流水线噪声。
  - 42 个变大的函数里，FUN_112e30（35 → 785 行）是 rewrite 的裁剪变少：新
    IR 保留了 summary CFG 的完整函数体（79 个块），其中包含 FUN_112de0、
    FUN_dfd90 等调用；基线只保留了入口检查 + `call FUN_e1320` + `ret 0`。
    即新产物在"保留可观察调用"这个方向上更保守，不是丢代码；最终 IR 仍
    verify 通过、register read 总量不变。
