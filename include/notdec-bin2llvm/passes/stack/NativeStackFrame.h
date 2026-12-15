#pragma once

#include "notdec-bin2llvm/passes/stack/NativeStackPadSlot.h"

#include <cstdint>
#include <set>
#include <string>

namespace llvm {
class Module;
class raw_ostream;
} // namespace llvm

namespace notdec::bin2llvm {

struct NativeFramePointerFoldSummary {
  uint64_t FunctionsSeen = 0;
  uint64_t FunctionsFolded = 0;
  uint64_t LoadsFolded = 0;
};

// Phase 0 of stack-slot normalization: fold `load @RBP` that are provably the
// frame base (`mov %rsp, %rbp`) into the RSP-derived value, without building
// the native frame.  After this, a callee's `RBP + 16` argument read is
// visible to NativeStackAddressAnalysis as `RSP + 16`.
NativeFramePointerFoldSummary
runNativeFramePointerFold(llvm::Module &module);

struct NativeStackFrameRewriteOptions {
  bool PrintSummary = false;
  // 附属功能：pad slot 识别/改写。frame rewrite 本身（FP 折叠 + native
  // frame 改写）总是执行；这里只控制 pad push/pop 是否改写。
  bool RewritePadSlots = true;
  bool UnknownExternalCallee = false;
  bool PrintPadExamples = false;
  unsigned MaxPadExamples = 8;
  // 逐调用点语义覆盖与外部原型表，透传给 pad slot 子功能。
  std::vector<NativeCallsiteHint> CallsiteHints;
  NativeExternalPrototypeMap ExternalPrototypes;
};

struct NativeStackFrameRewriteSummary {
  uint64_t FunctionsSeen = 0;
  uint64_t FunctionsRewritten = 0;
  uint64_t AccessesRewritten = 0;
  uint64_t FramePointerLoadsReplaced = 0;
  // pad slot 子功能的统计。
  NativeStackPadSlotSummary PadSlots;
  std::string StackPointerRegister;
  // Only registers whose complete semantics are handled by the stack rewrite
  // belong here.  A frame-register load can be rewritten locally without
  // making that register ignorable in unrelated code.
  std::set<std::string> IgnoredRegisters;
};

struct NativeStackFrameCleanupOptions {
  bool PrintSummary = false;
  std::string StackPointerRegister;
  std::set<std::string> Registers;
};

struct NativeStackFrameCleanupSummary {
  uint64_t FunctionsSeen = 0;
  uint64_t AccessesRewritten = 0;
  uint64_t FramePointerLoadsReplaced = 0;
  uint64_t RegisterLoadsRemoved = 0;
  uint64_t RegisterStoresRemoved = 0;
  uint64_t StackAllocaLoadsRemoved = 0;
  uint64_t StackAllocaStoresRemoved = 0;
  uint64_t StackAllocasRemoved = 0;
  // 严格不逃逸的扁平 native frame 中拆出的独立标量/指针槽数量，以及其中
  // 通过 PromoteMemToReg 成功提升为 SSA 值/PHI 的数量。
  uint64_t SplitNonEscapingSlots = 0;
  uint64_t PromotedSplitSlots = 0;
  // Native frames whose address escapes (a pointer into the frame is passed to
  // a call, converted to an integer, stored, ...).  Stores into those frames
  // are never treated as dead.
  uint64_t EscapedStackObjects = 0;
  uint64_t EscapedFrameStoresKept = 0;
};

// Summary chain stack handling.  It only localizes fixed negative offsets from
// the ABI stack pointer.  It does not model caller stack arguments, aliases, or
// general memory.
NativeStackFrameRewriteSummary runNativeStackFrameRewrite(
    llvm::Module &module, const NativeStackFrameRewriteOptions &options = {});

NativeStackFrameCleanupSummary runNativeStackFrameCleanup(
    llvm::Module &module, const NativeStackFrameCleanupOptions &options = {});

void printNativeStackFrameRewriteSummary(
    const NativeStackFrameRewriteSummary &summary, llvm::raw_ostream &os);

void printNativeStackFrameCleanupSummary(
    const NativeStackFrameCleanupSummary &summary, llvm::raw_ostream &os);

} // namespace notdec::bin2llvm
