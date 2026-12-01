#include "notdec-bin2llvm/intrinsics/NativeRegisterBoundary.h"

#include "llvm/ADT/Twine.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Type.h"
#include "llvm/Support/ModRef.h"

#include <string>

namespace notdec::bin2llvm {
namespace {

constexpr llvm::StringLiteral EntryPrefix("notdec.reg.entry.");
constexpr llvm::StringLiteral CallInPrefix("notdec.reg.call_in.");
constexpr llvm::StringLiteral CallOutPrefix("notdec.reg.call_out.");
constexpr llvm::StringLiteral ExitPrefix("notdec.reg.exit.");
constexpr llvm::StringLiteral CallsiteMetadata("notdec.callsite");

std::optional<uint32_t> parseWidth(llvm::StringRef text) {
  if (!text.consume_front("i")) {
    return std::nullopt;
  }
  uint32_t width = 0;
  if (text.empty() || text.getAsInteger(10, width) || width == 0) {
    return std::nullopt;
  }
  return width;
}

// entry：纯值节点。没有使用者时允许被 DCE 删掉；InstCombine 可以沿位切片
// 传播（边界本身是不透明的，但它的使用者是标准位运算）。
void markPureBoundaryAttributes(llvm::Function &function) {
  function.addFnAttr(llvm::Attribute::NoUnwind);
  function.addFnAttr(llvm::Attribute::WillReturn);
  function.addFnAttr(llvm::Attribute::NoSync);
  function.setMemoryEffects(llvm::MemoryEffects::none());
}

// call_out：读"调用后的寄存器状态"。它不是纯值：标成 readnone 会让
// InstCombine/EarlyCSE 把同一 pre 的两条 call_out 合并、或把它上提到调用前。
// 用 inaccessiblemem(read) 当屏障（call_in 是 inaccessiblemem(readwrite)），
// 同时保留 nounwind+willreturn，没有使用者时仍可被 DCE。
void markCallStateReadAttributes(llvm::Function &function) {
  function.addFnAttr(llvm::Attribute::NoUnwind);
  function.addFnAttr(llvm::Attribute::WillReturn);
  function.addFnAttr(llvm::Attribute::NoSync);
  function.setMemoryEffects(
      llvm::MemoryEffects::inaccessibleMemOnly(llvm::ModRefInfo::Ref));
}

// call_in / exit：锚点。只和同类锚点排序（inaccessiblemem），不阻挡普通
// 内存/算术优化；有副作用标记是为了让 DCE 保留"边界另一侧还要用的值"。
void markAnchorBoundaryAttributes(llvm::Function &function) {
  function.addFnAttr(llvm::Attribute::NoUnwind);
  function.addFnAttr(llvm::Attribute::WillReturn);
  function.addFnAttr(llvm::Attribute::NoSync);
  function.setMemoryEffects(
      llvm::MemoryEffects::inaccessibleMemOnly(llvm::ModRefInfo::ModRef));
}

llvm::MDNode *callsiteMetadataNode(llvm::LLVMContext &context, uint64_t id) {
  llvm::Metadata *fields[] = {llvm::ConstantAsMetadata::get(
      llvm::ConstantInt::get(llvm::Type::getInt64Ty(context), id))};
  return llvm::MDNode::get(context, fields);
}

} // namespace

llvm::StringRef nativeRegisterCallsiteMetadataName() { return CallsiteMetadata; }

uint64_t getNativeRegisterCallsiteId(const llvm::Instruction &instruction) {
  llvm::MDNode *node = instruction.getMetadata(CallsiteMetadata);
  if (node == nullptr || node->getNumOperands() != 1) {
    return 0;
  }
  auto *constant =
      llvm::dyn_cast_or_null<llvm::ConstantAsMetadata>(node->getOperand(0).get());
  if (constant == nullptr) {
    return 0;
  }
  auto *integer = llvm::dyn_cast<llvm::ConstantInt>(constant->getValue());
  return integer == nullptr ? 0 : integer->getZExtValue();
}

void setNativeRegisterCallsiteId(llvm::Instruction &instruction, uint64_t id) {
  if (id == 0) {
    instruction.setMetadata(CallsiteMetadata, nullptr);
    return;
  }
  instruction.setMetadata(
      CallsiteMetadata,
      callsiteMetadataNode(instruction.getContext(), id));
}

void removeNativeRegisterCallsiteMetadata(llvm::Module &module) {
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::Instruction &instruction : llvm::instructions(function)) {
      if (instruction.getMetadata(CallsiteMetadata) != nullptr) {
        instruction.setMetadata(CallsiteMetadata, nullptr);
      }
    }
  }
}

llvm::StringRef nativeRegisterBoundaryPrefix(NativeRegisterBoundaryKind kind) {
  switch (kind) {
  case NativeRegisterBoundaryKind::Entry:
    return EntryPrefix;
  case NativeRegisterBoundaryKind::CallIn:
    return CallInPrefix;
  case NativeRegisterBoundaryKind::CallOut:
    return CallOutPrefix;
  case NativeRegisterBoundaryKind::Exit:
    return ExitPrefix;
  }
  return {};
}

bool isNativeRegisterBoundaryName(llvm::StringRef name) {
  return name.starts_with(EntryPrefix) || name.starts_with(CallInPrefix) ||
         name.starts_with(CallOutPrefix) || name.starts_with(ExitPrefix);
}

std::optional<NativeRegisterBoundaryKind>
nativeRegisterBoundaryKindOf(llvm::StringRef name) {
  if (name.starts_with(EntryPrefix)) {
    return NativeRegisterBoundaryKind::Entry;
  }
  if (name.starts_with(CallInPrefix)) {
    return NativeRegisterBoundaryKind::CallIn;
  }
  if (name.starts_with(CallOutPrefix)) {
    return NativeRegisterBoundaryKind::CallOut;
  }
  if (name.starts_with(ExitPrefix)) {
    return NativeRegisterBoundaryKind::Exit;
  }
  return std::nullopt;
}

std::string nativeRegisterBoundaryName(NativeRegisterBoundaryKind kind,
                                       uint32_t bitWidth) {
  return (nativeRegisterBoundaryPrefix(kind) + "i" +
          llvm::Twine(bitWidth))
      .str();
}

llvm::Function *getOrInsertNativeRegisterBoundary(
    llvm::Module &module, NativeRegisterBoundaryKind kind,
    llvm::Type *pointerType, llvm::Type *valueType, uint32_t bitWidth) {
  llvm::LLVMContext &context = module.getContext();
  llvm::Type *offsetType = llvm::Type::getInt64Ty(context);
  llvm::Type *returnType = llvm::Type::getVoidTy(context);
  std::vector<llvm::Type *> params{pointerType, offsetType};
  switch (kind) {
  case NativeRegisterBoundaryKind::Entry:
    returnType = valueType;
    break;
  case NativeRegisterBoundaryKind::CallIn:
    params.push_back(valueType);
    params.push_back(offsetType);
    break;
  case NativeRegisterBoundaryKind::CallOut:
    returnType = valueType;
    params.push_back(valueType);
    params.push_back(offsetType);
    break;
  case NativeRegisterBoundaryKind::Exit:
    params.push_back(valueType);
    break;
  }
  auto *functionType =
      llvm::FunctionType::get(returnType, params, /*isVarArg=*/false);
  llvm::FunctionCallee callee = module.getOrInsertFunction(
      nativeRegisterBoundaryName(kind, bitWidth), functionType);
  auto *function = llvm::cast<llvm::Function>(callee.getCallee());
  switch (kind) {
  case NativeRegisterBoundaryKind::Entry:
    markPureBoundaryAttributes(*function);
    break;
  case NativeRegisterBoundaryKind::CallOut:
    markCallStateReadAttributes(*function);
    break;
  case NativeRegisterBoundaryKind::CallIn:
  case NativeRegisterBoundaryKind::Exit:
    markAnchorBoundaryAttributes(*function);
    break;
  }
  return function;
}

llvm::CallInst *createNativeRegisterBoundary(
    llvm::IRBuilderBase &builder, NativeRegisterBoundaryKind kind,
    llvm::GlobalVariable *global, llvm::Type *valueType, uint32_t bitWidth,
    uint64_t bitOffset, llvm::Value *value, llvm::StringRef name,
    uint64_t callsiteId) {
  llvm::Module *module = global->getParent();
  llvm::Function *callee = getOrInsertNativeRegisterBoundary(
      *module, kind, global->getType(), valueType, bitWidth);
  llvm::Value *offset = builder.getInt64(bitOffset);
  std::vector<llvm::Value *> args{global, offset};
  if (kind != NativeRegisterBoundaryKind::Entry) {
    args.push_back(value);
  }
  if (kind == NativeRegisterBoundaryKind::CallIn ||
      kind == NativeRegisterBoundaryKind::CallOut) {
    args.push_back(builder.getInt64(callsiteId));
  }
  llvm::CallInst *call = builder.CreateCall(callee, args);
  if (callsiteId != 0) {
    setNativeRegisterCallsiteId(*call, callsiteId);
  }
  if (call->getType()->isVoidTy()) {
    return call;
  }
  if (!name.empty()) {
    call->setName(name);
  }
  return call;
}

std::optional<NativeRegisterBoundaryInfo>
parseNativeRegisterBoundary(const llvm::CallBase &call) {
  llvm::Function *callee = call.getCalledFunction();
  if (callee == nullptr) {
    return std::nullopt;
  }
  std::optional<NativeRegisterBoundaryKind> kind =
      nativeRegisterBoundaryKindOf(callee->getName());
  if (!kind) {
    return std::nullopt;
  }
  llvm::StringRef suffix =
      callee->getName().drop_front(nativeRegisterBoundaryPrefix(*kind).size());
  std::optional<uint32_t> width = parseWidth(suffix);
  if (!width) {
    return std::nullopt;
  }
  const bool hasValue = *kind != NativeRegisterBoundaryKind::Entry;
  const bool hasCallsite = *kind == NativeRegisterBoundaryKind::CallIn ||
                           *kind == NativeRegisterBoundaryKind::CallOut;
  if (hasCallsite) {
    // 兼容没有 callsiteId 常量操作数的旧边界 IR。
    if (call.arg_size() != 3u && call.arg_size() != 4u) {
      return std::nullopt;
    }
  } else if (call.arg_size() != (hasValue ? 3u : 2u)) {
    return std::nullopt;
  }
  auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
      call.getArgOperand(0)->stripPointerCasts());
  auto *offset = llvm::dyn_cast<llvm::ConstantInt>(call.getArgOperand(1));
  if (global == nullptr || offset == nullptr) {
    return std::nullopt;
  }
  NativeRegisterBoundaryInfo info;
  info.Kind = *kind;
  info.Global = global;
  info.BitOffset = offset->getZExtValue();
  info.BitWidth = *width;
  if (hasValue) {
    info.Value = call.getArgOperand(2);
    if (info.Value == nullptr || !info.Value->getType()->isIntegerTy() ||
        info.Value->getType()->getIntegerBitWidth() != info.BitWidth) {
      return std::nullopt;
    }
  }
  if (hasCallsite) {
    if (call.arg_size() == 4u) {
      auto *callsite = llvm::dyn_cast<llvm::ConstantInt>(call.getArgOperand(3));
      if (callsite == nullptr || !callsite->getType()->isIntegerTy(64)) {
        return std::nullopt;
      }
      info.CallsiteId = callsite->getZExtValue();
    }
    if (info.CallsiteId == 0) {
      info.CallsiteId = getNativeRegisterCallsiteId(call);
    }
  }
  return info;
}

} // namespace notdec::bin2llvm
