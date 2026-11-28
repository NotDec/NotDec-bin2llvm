# 去掉 register-elimination 的 rewrite 开关（2026-11-28）

## 用户原始 prompt

> 先改一下那个rewrite逻辑吧，要不直接去掉rewrite开关，必须rewrite。不需要考虑不 rewrite 只给出分析的情况？

## 决定

`rewrite` 恒开，删掉开关本身（options 结构、pipeline config、JSON schema、
`--print-config` 输出、测试、DEBUG.md 同步）。理由：

1. `rewrite:false` 只省 ~40 s（summary 223 s vs 全量 240 s），但它会静默跳过
   vararg 恢复、spill/reload 前向替换、签名重写，导致 summary-only 跑出来的
   活跃性源头报告口径失真（见 `20261128-03-native-liveness-origins-report.md` §2）。
2. “只分析不改写”仍有出口：`--register-ssa-summary` 在 rewrite 恒开后照样打印
   活跃性源头报告；`NOTDEC_DUMP_PRE_NARROW` / `NOTDEC_DUMP_POST_NARROW` 仍可
   导出中间 IR。所以不需要一个会改变分析结果的开关。

## 改动

- `NativeRegisterEliminationOptions::EnableRewrite`、
  `NativeRegisterEliminationConfig::Rewrite` 删除；所有 `if (options.EnableRewrite)`
  门控展开为无条件执行。
- `varArgOptions.RewriteVarArgs` 只由 `EnableVarArgRecovery` 决定。
- `NativePipelineSpec` 的 allowed key / 解析 / 打印去掉 `rewrite`。
- 两个 planner 测试去掉 `EnableRewrite=false`；签名重写会用同名新函数替换旧
  函数对象，测试改为按名字重新取函数再读 `range_segments_planned` 元数据。
- DEBUG.md 去掉 `"rewrite": true` 的说法。

## 验证

- `ninja` + `ctest`：**24/24 通过**。
- hexx64 从 `000-stack-pad-slot-before.bc` 经当前 `stack-frame-rewrite` 得到
  `frame.bc`，再从 `--start-stage register-elimination` 全量跑：246 s。
  metrics 与改前逐项一致：
  `local_register_reads=2407 boundary_register_reads=337 unknowns=23`；
  活跃性源头报告行（R9/R8/… 的 nodes/sources/pass_through）一致。
- 最终 IR 归一化（`%N`/`!M`）后与改前只差一条死 store
  （`FUN_e11e0` 的 `common.ret` 里 `store i64 0, ptr @RAX`，紧接 `ret i64 0`），
  属清理遍的遗留，语义无关。
- `llvm-as` + `opt -passes=verify` 通过。

## 兼容性

旧 config 里带 `"rewrite": true/false` 的会被 `checkKeys` 拒绝，需要删掉该键。
