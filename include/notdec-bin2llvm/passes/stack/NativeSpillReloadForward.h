#pragma once

#include "llvm/ADT/StringRef.h"

#include <cstdint>

namespace llvm {
class GlobalVariable;
class Module;
class raw_ostream;
template <typename T> class ArrayRef;
}

namespace notdec::bin2llvm {

// 固定栈槽的 spill/reload 前向替换。
//
// 编译器对 caller-saved 值跨调用使用寄存器分配器的 spill/reload：
//   store V, [slot] ... call ... %T = load [slot] ... store %T, @REG
// 这里把 %T 直接替换成 V，让后续 register summary 看到普通 SSA 值，而不是
// 一个调用后的寄存器读。只处理 notdec_stack.native 帧内、同基本块、整槽、
// 帧对象未逃逸的访问；其他情况保守跳过。
struct NativeSpillReloadForwardSummary {
  uint64_t FunctionsSeen = 0;
  uint64_t StoresSeen = 0;
  uint64_t LoadsSeen = 0;
  uint64_t Forwards = 0;
  uint64_t SkippedEscapedFunctions = 0;
  uint64_t SkippedTypeMismatch = 0;
  uint64_t SkippedVolatile = 0;
};

NativeSpillReloadForwardSummary
forwardNativeSpillReloads(
    llvm::Module &module, llvm::StringRef stackPointerName,
    llvm::ArrayRef<llvm::GlobalVariable *> registerGlobals,
    // 跨块保存/恢复前向（callee-saved prologue/epilogue）：默认关闭，旧
    // register-elimination 路径保持原行为；新的 local-register-ssa 打开。
    bool forwardCrossBlockSaves = false);

void printNativeSpillReloadForwardSummary(
    const NativeSpillReloadForwardSummary &summary, llvm::raw_ostream &os);

} // namespace notdec::bin2llvm
