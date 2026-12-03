# 20261203-08 hexx64 最终 IR 调用实参缺失问题记录

## 用户原始 Prompt

> 创建一个logs/下的文件，简洁地记录问题，但是不要记录任何分析和解决方法

## 问题

对 `hexx64.so` 最终 IR（`/tmp/m7-hexx-hints-v3.ll`，6,187 个函数，`--semantic-hints` v3，`reads=5`）抽样对照汇编，发现两类调用实参在 IR 中缺失。

### 1. `FUN_29a660`（`jmp qalloc_or_throw@plt` 的本地转发函数）

thunk（本地转发函数：函数体只有一条到外部函数的尾调用）。

- IR 定义：`define internal i64 @FUN_29a660()`，0 形参；函数体为 `call i64 (...) @qalloc_or_throw()`，0 实参。
- IR 中有 412 处 `call i64 @FUN_29a660()`，均无实参。
- 这些调用点在汇编里都在调用前设置 `EDI`（分配大小）；其中 354 处在调用前紧邻 `movl $imm, %edi`：
  - `FUN_4b950`：`0x250`（592）、`0x318`（792）
  - `FUN_e0450`：`0x20`（32）
  - `FUN_1d8100`：`0x20`（32）
- 最终 IR 中这些 size 不存在；`FUN_4b950` 里出现的 `592` 是分配结果加偏移，不是实参。

### 2. 6 个 0 实参间接调用

分布在 5 个函数：`FUN_215660`、`FUN_332f80`、`FUN_2fffe0`、`FUN_300250`、`FUN_31b970`（后者 2 处）。

- 汇编均为虚调用形态：`movq (%rdi)` 或 `movq (%rsi), %rax` 后 `callq *off(%rax)` / `jmpq *off(%rax)`，`RDI`/`RSI` 是对象指针。
- IR 为 `call void %fn()` / `tail call void %fn()`，对象指针未作为实参表达。

## 观察

- 以上 412 个 thunk 调用点与 6 个间接调用点均能定位到对应汇编；IR 的 `verify` 通过，`unknown=0`、`poison=0`。
- `--register-read-audit` 的 `reads=5`（4 条 `entry` + 1 条 `range_entry`）不包含这些实参：它们不是寄存器读，而是未进入 IR 的调用点实参。
- 纯静态 IR 为 `reads=51`；v3 hints 下为 `reads=5`，上述缺失在两种 IR 中都存在。
- 抽样对照中，`FUN_2975a`、`FUN_328ec`、`FUN_34bd2`、`FUN_3b37e`（EH 落地块）、`FUN_cf5c0`、`FUN_e0450`、`FUN_318f60`、`FUN_f5bf0` 的寄存器、内存与控制流与汇编一致；`FUN_e0450`、`FUN_1d8100` 同时存在上述 size 缺失。

## 产物

- 最终 IR：`/tmp/m7-hexx-hints-v3.ll`
- 纯静态 IR：`/tmp/m7-hexx-static.ll`
- hints v3：`/tmp/hexx64-semantic-hints-v3.json`
- 寄存器消除前快照：`/tmp/phase0-base-snap/001-stack-frame-rewrite-after.bc`
- 全量反汇编：`/tmp/hexx.full.asm`

## 状态

未修复；仅记录问题。
