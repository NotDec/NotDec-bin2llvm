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
class Instruction;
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
//   call_in :      call void @notdec.reg.call_in.iW(ptr @REG, i64 bitOffset, iW %pre, i64 callsiteId)
//   call_out: %post = call iW @notdec.reg.call_out.iW(ptr @REG, i64 bitOffset, iW %pre, i64 callsiteId)
//   exit    :      call void @notdec.reg.exit.iW(ptr @REG, i64 bitOffset, iW %val)
//
// call_in/call_out 末尾的 callsiteId 是该函数内真实调用点的唯一编号（从 1
// 起步），同时以 !notdec.callsite 元数据挂在真实 call 与边界节点上。显式
// callsiteId 让跨块下沉后的 call_out 仍能精确归属调用点；作为常量操作数它还
// 天然阻止了不同调用点、参数相同的 call_out 被 CSE 合并。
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
  // call_in / call_out 绑定的调用点编号；其它节点或旧 IR 为 0。
  uint64_t CallsiteId = 0;
};

// call_in / call_out 与真实调用共享的调用点编号元数据：!notdec.callsite !{i64 id}。
llvm::StringRef nativeRegisterCallsiteMetadataName();

// 读取节点上的 !notdec.callsite；没有或格式不对返回 0。
uint64_t getNativeRegisterCallsiteId(const llvm::Instruction &instruction);

// 绑定调用点编号；id 为 0 时清除元数据。
void setNativeRegisterCallsiteId(llvm::Instruction &instruction, uint64_t id);

// 接口重建完成后清掉临时调用点元数据。
void removeNativeRegisterCallsiteMetadata(llvm::Module &module);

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
    llvm::StringRef name = {}, uint64_t callsiteId = 0);

std::optional<NativeRegisterBoundaryInfo>
parseNativeRegisterBoundary(const llvm::CallBase &call);

} // namespace notdec::bin2llvm
