#pragma once

#include "llvm/ADT/StringRef.h"

#include <cstdint>

namespace llvm {
class Module;
class raw_ostream;
}

namespace notdec::bin2llvm {

// 栈对齐补位槽（stack pad slot）识别与消除。
//
// x86-64 SysV 要求 `call` 时 RSP ≡ 0 (mod 16)。序言把函数体的 RSP 固定成 16 对齐，
// 于是每个调用点的 outgoing 区必须是 16 的倍数：
//
//     pad = alignTo(D, 16) - D   ∈ {0, 8}
//     D ≡ 8 (mod 16) 时补位存在，槽地址 = [sp_call + D]（紧贴最后一个实参之上）
//
// 编译器把这个 8 字节写成 `push %rxx` 时，lifter 会把它落成一次寄存器读 + 一次栈槽
// store；回收侧的 `pop %rxx` 又会落成一次栈槽 load + 一次寄存器写。这些访问没有语义，
// 却会被 register summary 当成真实的数据流（store 是 sink，load 是入口依赖的来源），
// 从而把同一个 8 字节槽上的寄存器 Demand 沿着调用链传播出去。
//
// 这个 pass 在 NativeStackFrameRewrite 之前把它们还原成纯 SP 算术：
//
//     %v = load @REG ; %n = sp - 8 ; store %n,@SP ; store %v,[%n]   ->   sp -= 8
//     %v = load [sp] ; sp += 8 ; store %v,@REG                      ->   sp += 8
//
// 判定不依赖寄存器活性：
//   - 补位槽按“位置 + 槽不可观察”判定（D 已知时精确）；
//   - 回收侧按“槽里存的不是该寄存器自己的旧值 ⇒ 该寄存器必死”判定。这个判据
//     目前是局部的（当前块 + 直接前驱），会漏掉非 entry block 的同寄存器 push；
//     FUN_100ec0 这类 shrink-wrapped 序言因此会误删真实的 callee-saved 恢复。
//     这是已知问题，修判定之前不要把它当成“补位 pop 一定可删”的证据。
struct NativeStackPadSlotOptions {
  // false 时只统计不改写，用于在真实二进制上量收益。true 时补位 push 和回收
  // pop 一起改写——没有“只改一半”的模式：它们本来就是同一个假内存往返的两端。
  bool Rewrite = true;
  bool PrintExamples = false;
  unsigned MaxExamples = 8;
  // 没有可靠 D 的外部 callee 是否也按启发式识别调用点补位。默认关闭。
  bool UnknownExternalCallee = false;
};

struct NativeStackPadSlotSummary {
  uint64_t FunctionsSeen = 0;
  uint64_t FunctionsWithPads = 0;
  uint64_t CallsSeen = 0;
  uint64_t RegisterPushesSeen = 0;
  // 调用点：D ≡ 8 (mod 16)，该点必须有一个 8 字节补位槽。
  uint64_t PadSlotsFound = 0;
  // 补位槽上真的有一条 register push（其余形态是 sub，无需处理）。
  uint64_t PadPushesFound = 0;
  uint64_t PadPushesRewritten = 0;
  // 序言：callee-saved 区正下方那一格，且从没被读过。
  uint64_t ProloguePadsFound = 0;
  uint64_t ProloguePadsRewritten = 0;
  // 回收侧 pop 形态。
  uint64_t ReclaimLoadsFound = 0;
  uint64_t ReclaimLoadsRewritten = 0;
  uint64_t ReclaimSameRegisterSkipped = 0;
  uint64_t SkippedUnknownCallee = 0;
  uint64_t SkippedNoStackPointer = 0;
  // 补位槽上还有别的读者（不是可删除的 reclaim），保守跳过。
  uint64_t SkippedObservedPad = 0;
  uint64_t SkippedVariadicCallee = 0;
  uint64_t SkippedEscapedCallee = 0;
  uint64_t SkippedMultiUse = 0;
  uint64_t SkippedVolatile = 0;
  // 已经打印的样例条数（受 MaxExamples 限制）。
  uint64_t ExamplesPrinted = 0;
};

NativeStackPadSlotSummary
runNativeStackPadSlot(llvm::Module &module,
                      const NativeStackPadSlotOptions &options = {});

void printNativeStackPadSlotSummary(const NativeStackPadSlotSummary &summary,
                                    llvm::raw_ostream &os);

} // namespace notdec::bin2llvm
