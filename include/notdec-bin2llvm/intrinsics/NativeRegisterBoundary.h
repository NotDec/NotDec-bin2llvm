#pragma once

#include "llvm/ADT/StringRef.h"

#include <cstdint>
#include <optional>
#include <string>

namespace llvm {
class CallBase;
class CallInst;
class Function;
class GlobalVariable;
class IRBuilderBase;
class Module;
class Type;
class Value;
} // namespace llvm

namespace notdec::bin2llvm {

// 符号边界节点（symbolic boundary node）：函数内局部 Range SSA 完成后，
// 函数接口签名还没确定之前，跨函数寄存器交互的唯一显式表示。
//
// 见 logs/20261201-01-local-ssa-deferred-interface-plan.md §2.2。
//
//   entry   : %v = call iW @notdec.reg.entry.iW(ptr @REG, i64 bitOffset)
//   call_in :      call void @notdec.reg.call_in.iW(ptr @REG, i64 bitOffset, iW %pre)
//   call_out: %post = call iW @notdec.reg.call_out.iW(ptr @REG, i64 bitOffset, iW %pre)
//   exit    :      call void @notdec.reg.exit.iW(ptr @REG, i64 bitOffset, iW %val)
//
// `iW` 是这一段位宽的整数类型；位段在寄存器里的起点由 bitOffset 给出。<=64 位
// 的 GPR/标志位总是用整寄存器一段（offset 0、width = 寄存器宽度），因此常用
// 形态就是计划里的 `notdec.reg.entry.i64(@REG)`。
//
// 语义与属性：
// - entry / call_out 是纯值节点（readnone、willreturn、nosync）：没有使用者时
//   标准 DCE 可以直接删掉，InstCombine 也能沿 trunc/lshr 看它的位切片。
// - call_in / exit 是"锚点"（inaccessiblemem readwrite）：它们只和同类锚点排序，
//   不会挡住普通算术/内存优化；标成有副作用是为了让 DCE 不能把"边界另一侧
//   需要的值"提前删掉。
// - 这些节点只承载"寄存器值流"，不读写真实内存；最终的接口重建阶段会全部
//   替换成形参 / 调用实参 / 调用返回值 / 寄存器读。
enum class NativeRegisterBoundaryKind {
  Entry,
  CallIn,
  CallOut,
  Exit,
};

struct NativeRegisterBoundaryInfo {
  NativeRegisterBoundaryKind Kind = NativeRegisterBoundaryKind::Entry;
  llvm::GlobalVariable *Global = nullptr;
  uint64_t BitOffset = 0;
  uint32_t BitWidth = 0;
  // call_in / call_out 的调用前值、exit 的出口值；entry 为 nullptr。
  llvm::Value *Value = nullptr;
};

bool isNativeRegisterBoundaryName(llvm::StringRef name);

std::optional<NativeRegisterBoundaryKind>
nativeRegisterBoundaryKindOf(llvm::StringRef name);

llvm::StringRef
nativeRegisterBoundaryPrefix(NativeRegisterBoundaryKind kind);

std::string nativeRegisterBoundaryName(NativeRegisterBoundaryKind kind,
                                       uint32_t bitWidth);

llvm::Function *getOrInsertNativeRegisterBoundary(
    llvm::Module &module, NativeRegisterBoundaryKind kind,
    llvm::Type *pointerType, llvm::Type *valueType, uint32_t bitWidth);

// 发出一个边界节点调用。pointer 是寄存器全局地址，value 对 entry 之外的三类
// 是必需的。返回值：entry/call_out 是值调用，call_in/exit 是 void 调用。
llvm::CallInst *createNativeRegisterBoundary(
    llvm::IRBuilderBase &builder, NativeRegisterBoundaryKind kind,
    llvm::GlobalVariable *global, llvm::Type *valueType, uint32_t bitWidth,
    uint64_t bitOffset, llvm::Value *value = nullptr,
    llvm::StringRef name = {});

std::optional<NativeRegisterBoundaryInfo>
parseNativeRegisterBoundary(const llvm::CallBase &call);

} // namespace notdec::bin2llvm
