#pragma once

#include "notdec-bin2llvm/abi/NativeExternalPrototype.h"

#include "llvm/ADT/StringRef.h"

#include <cstdint>
#include <vector>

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
// 从而把同一个 8 字节槽上的寄存器 活跃性沿着调用链传播出去。
//
// 这个 pass 在 NativeStackFrameRewrite 之前把它们还原成纯 SP 算术：
//
// 这个 phase 是 NativeStackFrameRewrite 的附属功能（pad slot 识别），由
// frame rewrite 在 phase 0（runNativeFramePointerFold）之后、native frame
// 改写之前调用。它假设 RBP 帧基址已经折叠成 RSP 派生值，不再自己折叠。
//   phase：算 D、识别并改写补位 push/pop；Rewrite=false 只跳过 pad 改写。
//
// 仅支持 x86-64 SysV：要求 ABI 的栈指针是 RSP、StackShift=8、ExtraPop=0。
// 32 位/其它 ABI 直接跳过，避免把 4 字节 push/pop 或 callee 清栈当成 8 字节
// 补位槽处理。
//
//     %v = load @REG ; %n = sp - 8 ; store %n,@SP ; store %v,[%n]   ->   sp -= 8
//     %v = load [sp] ; sp += 8 ; store %v,@REG                      ->   sp += 8
//
// 判定以调用点为锚，用“到达定义”而不是“地址 + 同寄存器”：
//   - 对每个 D 已知、D ≡ 8 (mod 16) 的 call，补位地址 A = sp_before(call) + D；
//     从 call 沿 CFG 反向找 A 的到达定义。定义可以落在前驱块（编译器会把相同
//     的 call 提到合并块，push 留在各分支上），也可以是多个前驱各有一条。
//   - 只有所有到达定义都是“8 字节 push 到 A”时，才把它们标成补位 push；
//     有真实 call 截断、SP 未知、非 push 定义就整体放弃（不半改）。
//   - 回收侧从 pop 反向找最近的 call（遇到 push 或 call 就停），把这些
//     call 处该槽的到达定义取并集；有“同寄存器的非补位 push”就保留，否则
//     改写。补位 push 已标记，所以同寄存器的 pad push/pop 也能删。
//   - 回收侧的前提：这个 load 必须是**它自己到达的那个调用点的 outgoing 参数区**
//     里的槽（地址 ∈ [sp_before(call), sp_before(call)+alignTo(D,16))）。区外的
//     “栈顶 load → 寄存器”不是回收 pop，而是局部变量的重载（编译器把
//     scratch 放在当前 SP 上时很常见，如 `mov rdi,[rsp]`），删掉会让该寄存器
//     在调用后失去定义，进而被误判成“callee 必须返回它”。D=0 的调用点贡献
//     空区；D 未知（外部/间接/变参）的调用点不登记，回收侧保守保留。
//   - 补位 push 和回收 pop 用同一组到达定义，最后再做成对定点：有存活 load
//     的补位 push 取消，失去补位定义的 pop 也取消。
struct NativeStackPadSlotOptions {
  // false 时只统计 pad 判定，不改写 pad push/pop；phase 0 的帧指针归一化
  // 仍然执行（它是前置归一化，不是 pad 改写）。true 时补位 push 和回收 pop
  // 一起改写——没有“只改一半”的模式。
  bool Rewrite = true;
  bool PrintExamples = false;
  unsigned MaxExamples = 8;
  // 没有可靠 D 的外部 callee 是否也按启发式识别调用点补位。默认关闭。
  bool UnknownExternalCallee = false;
  // 逐调用点语义覆盖与外部原型表（供变参调用点栈实参字节数 D 推导）。
  std::vector<NativeCallsiteHint> CallsiteHints;
  NativeExternalPrototypeMap ExternalPrototypes;
};

struct NativeStackPadSlotSummary {
  uint64_t FunctionsSeen = 0;
  // 因为 ABI 不是 x86-64 SysV 而整体跳过的次数。
  uint64_t SkippedUnsupportedAbi = 0;
  uint64_t FunctionsWithPads = 0;
  uint64_t CallsSeen = 0;
  // 所有“store 到当前 SP”的 push 形态；RegisterPushesSeen 是其中值来自
  // load @REG 的子集。
  uint64_t StackPushesSeen = 0;
  uint64_t RegisterPushesSeen = 0;
  // 调用点：D ≡ 8 (mod 16)，该点必须有一个 8 字节补位槽。
  uint64_t PadSlotsFound = 0;
  // 补位槽上真的找到了 push 形态的到达定义（其余是 sub 形态，无需处理）。
  uint64_t PadPushesFound = 0;
  uint64_t PadPushesRewritten = 0;
  // 纯外部调用 clobber 的调用点对齐补位 push：寄存器值在到达 push 前已被
  // 标准外部调用破坏，push 写入的是 don't-care 值，可只删 store 保留 SP 算术。
  uint64_t ClobberedPadPushesFound = 0;
  uint64_t ClobberedPadPushesRewritten = 0;
  // 补位 push 的到达定义跨块 / 一个调用点有多个到达定义。
  uint64_t PadPushesCrossBlock = 0;
  uint64_t PadPushesSharedDefs = 0;
  // 调用点没有找到任何到达定义（sub 形态）或定义不合法。
  uint64_t PadDefsMissing = 0;
  uint64_t PadDefsNonPush = 0;
  uint64_t PadDefsUnresolved = 0;
  uint64_t SkippedOutgoingEscaped = 0;
  // 序言：callee-saved 区正下方那一格，且从没被读过。
  uint64_t ProloguePadsFound = 0;
  uint64_t ProloguePadsRewritten = 0;
  // 回收侧 pop 形态。
  uint64_t ReclaimLoadsFound = 0;
  uint64_t ReclaimLoadsRewritten = 0;
  uint64_t ReclaimSameRegisterSkipped = 0;
  // 到达定义或调用点 SP 无法确定，保守保留。
  uint64_t ReclaimUnresolvedKept = 0;
  // 候选 load 的槽不在任何已知调用点的 outgoing 区：它不是回收 pop，
  // 而是栈顶局部变量的重载（例如 `mov rdi,[rsp]`），必须保留。
  uint64_t ReclaimNonOutgoingKept = 0;
  // 成对定点：有存活 load 的补位 push 被取消 / 失去补位定义的 pop 被取消。
  uint64_t PairUnmarkedPushes = 0;
  uint64_t PairUnrewrittenPops = 0;
  uint64_t SkippedUnknownCallee = 0;
  // callee 里有无法解析的帧指针派生访存，D 不完整，保守跳过。
  uint64_t SkippedIncompleteStackInputs = 0;
  uint64_t SkippedNoStackPointer = 0;
  // 保留字段：旧实现用于“补位槽上还有别的读者”。新实现由成对定点处理，
  // 该计数恒为 0，保留是为了旧脚本兼容。
  uint64_t SkippedObservedPad = 0;
  // 当前只在 isVarArg()/!notdec.vararg 已设置时生效；pad stage 在
  // NativeVarArgRewrite 之前，pre-frame 变参检测尚未实现，所以现在通常为 0。
  uint64_t SkippedVariadicCallee = 0;
  uint64_t SkippedEscapedCallee = 0;
  uint64_t SkippedMultiUse = 0;
  uint64_t SkippedVolatile = 0;
  // 已经打印的样例条数（受 MaxExamples 限制）。
  uint64_t ExamplesPrinted = 0;
};

// pad phase：调用方必须先跑 runNativeFramePointerFold。不是独立 stage；
// NativeStackFrameRewrite 负责 phase 顺序。
NativeStackPadSlotSummary
runNativeStackPadSlotPhase(llvm::Module &module,
                           const NativeStackPadSlotOptions &options = {});

void printNativeStackPadSlotSummary(const NativeStackPadSlotSummary &summary,
                                    llvm::raw_ostream &os);

} // namespace notdec::bin2llvm
