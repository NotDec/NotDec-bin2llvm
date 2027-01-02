#include "notdec-bin2llvm/passes/stack/NativeFrameUtils.h"

#include "core/NotDecMetadata.h"

#include "notdec-bin2llvm/intrinsics/NativeRegisterBoundary.h"
#include "notdec-bin2llvm/passes/stack/NativeStackAddress.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalIFunc.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"

#include <functional>
#include <limits>
#include <map>
#include <optional>
#include <utility>

namespace notdec::bin2llvm {

namespace {

constexpr size_t kAddressSpaceTypeNodeBudget = 4096;
constexpr size_t kAddressSpaceFunctionNodeBudget = 16384;
constexpr size_t kAddressSpaceValueExpressionNodeBudget = 4096;

bool typeUsesOnlyAddressSpace(llvm::Type *rootType, unsigned addressSpace) {
  if (rootType == nullptr) {
    return true;
  }
  llvm::SmallVector<llvm::Type *, 32> worklist;
  llvm::SmallPtrSet<llvm::Type *, 32> visited;
  worklist.push_back(rootType);
  while (!worklist.empty()) {
    llvm::Type *type = worklist.pop_back_val();
    if (type == nullptr || !visited.insert(type).second) {
      continue;
    }
    if (visited.size() > kAddressSpaceTypeNodeBudget) {
      return false;
    }
    if (auto *pointerType = llvm::dyn_cast<llvm::PointerType>(type)) {
      if (pointerType->getAddressSpace() != addressSpace) {
        return false;
      }
      continue;
    }
    if (auto *arrayType = llvm::dyn_cast<llvm::ArrayType>(type)) {
      worklist.push_back(arrayType->getElementType());
      continue;
    }
    if (auto *structType = llvm::dyn_cast<llvm::StructType>(type)) {
      if (!structType->isOpaque()) {
        for (llvm::Type *elementType : structType->elements()) {
          worklist.push_back(elementType);
        }
      }
      continue;
    }
    if (auto *vectorType = llvm::dyn_cast<llvm::VectorType>(type)) {
      worklist.push_back(vectorType->getElementType());
      continue;
    }
    if (auto *functionType = llvm::dyn_cast<llvm::FunctionType>(type)) {
      worklist.push_back(functionType->getReturnType());
      for (llvm::Type *parameterType : functionType->params()) {
        worklist.push_back(parameterType);
      }
      continue;
    }
    for (llvm::Type *subtype : type->subtypes()) {
      worklist.push_back(subtype);
    }
  }
  return true;
}

// LLVM 常量种类中，以下几类在 IR 定义上永远是纯叶数据：不携带任何子
// ConstantExpr / GlobalValue 操作数，因此也不可能隐藏 AddrSpaceCast 或
// AddrSpaceCastOperator。它们的类型仍须先经 typeUsesOnlyAddressSpace 检查
// （例如 ConstantPointerNull 可以带 ptr addrspace(1) 类型），通过后即可
// O(1) 跳过，既不消耗常量工作表预算也不漏检非叶常量。
bool isLeafConstantWithoutAddrSpaceCast(const llvm::Constant *constant) {
  if (constant == nullptr) {
    return false;
  }
  return llvm::isa<llvm::ConstantDataSequential>(constant) ||
         llvm::isa<llvm::ConstantAggregateZero>(constant) ||
         llvm::isa<llvm::ConstantInt>(constant) ||
         llvm::isa<llvm::ConstantFP>(constant) ||
         llvm::isa<llvm::UndefValue>(constant) ||
         llvm::isa<llvm::PoisonValue>(constant) ||
         llvm::isa<llvm::ConstantPointerNull>(constant);
}

bool attributeListUsesOnlyAddressSpace(const llvm::AttributeList &attrs,
                                       unsigned addressSpace) {
  for (const llvm::AttributeSet &set : attrs) {
    for (const llvm::Attribute &attr : set) {
      if (attr.isTypeAttribute() &&
          !typeUsesOnlyAddressSpace(attr.getValueAsType(), addressSpace)) {
        return false;
      }
    }
  }
  return true;
}

} // namespace

bool isNativeFrameKeepIntrinsicName(llvm::StringRef name) {
  return name == NativeFrameKeepIntrinsicName;
}

bool isNativeFrameKeepCall(const llvm::CallBase &call) {
  const llvm::Function *callee = call.getCalledFunction();
  return callee != nullptr &&
         isNativeFrameKeepIntrinsicName(callee->getName());
}

bool functionUsesOnlyAddressSpace(const llvm::Function &function,
                                  unsigned addressSpace) {
  if (!typeUsesOnlyAddressSpace(function.getReturnType(), addressSpace)) {
    return false;
  }
  if (llvm::FunctionType *functionType = function.getFunctionType();
      functionType != nullptr &&
      !typeUsesOnlyAddressSpace(functionType, addressSpace)) {
    return false;
  }
  for (const llvm::Argument &argument : function.args()) {
    if (!typeUsesOnlyAddressSpace(argument.getType(), addressSpace)) {
      return false;
    }
  }
  if (!attributeListUsesOnlyAddressSpace(function.getAttributes(),
                                         addressSpace)) {
    return false;
  }
  // 常量表达式工作表：遍历所有非叶指令级常量（ConstantExpr /
  // ConstantStruct / ConstantArray 等）。对 GlobalValue 做精确健全性检查：
  // 检查指针与值类型，沿 GlobalAlias 的 aliasee 和 GlobalIFunc 的 resolver
  // 检查隐藏 cast，并检查有初始化器的 GlobalVariable（无论值类型是否含
  // 指针）。纯叶常量经类型检查后由 isLeafConstantWithoutAddrSpaceCast 在
  // O(1) 内跳过，不消耗工作表预算。
  llvm::SmallPtrSet<const llvm::Constant *, 32> visited;
  llvm::SmallVector<const llvm::Constant *, 64> constWorklist;
  auto enqueueConstant = [&](const llvm::Constant *constant) -> bool {
    if (constant == nullptr) {
      return true;
    }
    // 调用方已先检查该常量的类型；纯叶常量不可能隐藏 AddrSpaceCast，
    // 跳过入队以免消耗 visited 预算。
    if (isLeafConstantWithoutAddrSpaceCast(constant)) {
      return true;
    }
    if (!visited.insert(constant).second) {
      return true;
    }
    if (visited.size() > kAddressSpaceFunctionNodeBudget) {
      return false;
    }
    constWorklist.push_back(constant);
    return true;
  };
  llvm::SmallPtrSet<const llvm::GlobalValue *, 32> visitedGlobals;
  std::function<bool(const llvm::GlobalValue *)> inspectGlobalValue;
  inspectGlobalValue = [&](const llvm::GlobalValue *gv) -> bool {
    if (gv == nullptr) {
      return true;
    }
    if (!visitedGlobals.insert(gv).second) {
      return true;
    }
    if (visitedGlobals.size() > kAddressSpaceFunctionNodeBudget) {
      return false;
    }
    if (!typeUsesOnlyAddressSpace(gv->getType(), addressSpace) ||
        !typeUsesOnlyAddressSpace(gv->getValueType(), addressSpace)) {
      return false;
    }
    if (auto *alias = llvm::dyn_cast<llvm::GlobalAlias>(gv)) {
      const llvm::Constant *aliasee = alias->getAliasee();
      if (aliasee == nullptr) {
        return true;
      }
      if (!typeUsesOnlyAddressSpace(aliasee->getType(), addressSpace)) {
        return false;
      }
      if (auto *aliaseeGV = llvm::dyn_cast<llvm::GlobalValue>(aliasee)) {
        return inspectGlobalValue(aliaseeGV);
      }
      return enqueueConstant(aliasee);
    }
    if (auto *ifunc = llvm::dyn_cast<llvm::GlobalIFunc>(gv)) {
      const llvm::Constant *resolver = ifunc->getResolver();
      if (resolver == nullptr) {
        return true;
      }
      if (!typeUsesOnlyAddressSpace(resolver->getType(), addressSpace)) {
        return false;
      }
      if (auto *resolverGV = llvm::dyn_cast<llvm::GlobalValue>(resolver)) {
        return inspectGlobalValue(resolverGV);
      }
      return enqueueConstant(resolver);
    }
    if (auto *gvar = llvm::dyn_cast<llvm::GlobalVariable>(gv)) {
      if (!gvar->hasInitializer()) {
        return true;
      }
      const llvm::Constant *init = gvar->getInitializer();
      if (init == nullptr) {
        return true;
      }
      if (!typeUsesOnlyAddressSpace(init->getType(), addressSpace)) {
        return false;
      }
      if (!isLeafConstantWithoutAddrSpaceCast(init)) {
        return enqueueConstant(init);
      }
      return true;
    }
    // Function 的签名类型已由 getValueType() 覆盖，不爬函数体。
    return true;
  };
  for (const llvm::Instruction &instruction : llvm::instructions(function)) {
    if (!typeUsesOnlyAddressSpace(instruction.getType(), addressSpace)) {
      return false;
    }
    if (llvm::isa<llvm::AddrSpaceCastInst>(instruction)) {
      return false;
    }
    if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&instruction)) {
      if (!typeUsesOnlyAddressSpace(alloca->getAllocatedType(),
                                    addressSpace)) {
        return false;
      }
    }
    if (auto *gep = llvm::dyn_cast<llvm::GEPOperator>(&instruction)) {
      if (!typeUsesOnlyAddressSpace(gep->getSourceElementType(),
                                    addressSpace)) {
        return false;
      }
    }
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
      if (!typeUsesOnlyAddressSpace(call->getFunctionType(), addressSpace)) {
        return false;
      }
      if (!attributeListUsesOnlyAddressSpace(call->getAttributes(),
                                             addressSpace)) {
        return false;
      }
    }
    for (const llvm::Use &operand : instruction.operands()) {
      const llvm::Value *operandValue = operand.get();
      if (operandValue == nullptr) {
        continue;
      }
      if (!typeUsesOnlyAddressSpace(operandValue->getType(), addressSpace)) {
        return false;
      }
      if (llvm::isa<llvm::AddrSpaceCastOperator>(operandValue)) {
        return false;
      }
      const auto *constant = llvm::dyn_cast<llvm::Constant>(operandValue);
      if (constant == nullptr) {
        continue;
      }
      if (auto *gv = llvm::dyn_cast<llvm::GlobalValue>(constant)) {
        if (!inspectGlobalValue(gv)) {
          return false;
        }
        continue;
      }
      if (!enqueueConstant(constant)) {
        return false;
      }
    }
  }
  while (!constWorklist.empty()) {
    const llvm::Constant *constant = constWorklist.pop_back_val();
    if (!typeUsesOnlyAddressSpace(constant->getType(), addressSpace)) {
      return false;
    }
    if (llvm::isa<llvm::AddrSpaceCastOperator>(constant)) {
      return false;
    }
    if (auto *constantExpr = llvm::dyn_cast<llvm::ConstantExpr>(constant);
        constantExpr != nullptr &&
        constantExpr->getOpcode() == llvm::Instruction::AddrSpaceCast) {
      return false;
    }
    if (auto *gv = llvm::dyn_cast<llvm::GlobalValue>(constant)) {
      if (!inspectGlobalValue(gv)) {
        return false;
      }
      continue;
    }
    if (auto *gep = llvm::dyn_cast<llvm::GEPOperator>(constant)) {
      if (!typeUsesOnlyAddressSpace(gep->getSourceElementType(),
                                    addressSpace)) {
        return false;
      }
    }
    if (isLeafConstantWithoutAddrSpaceCast(constant)) {
      continue;
    }
    const auto *user = llvm::dyn_cast<llvm::User>(constant);
    if (user == nullptr) {
      continue;
    }
    for (const llvm::Use &operand : user->operands()) {
      const llvm::Value *operandValue = operand.get();
      if (operandValue == nullptr) {
        continue;
      }
      if (!typeUsesOnlyAddressSpace(operandValue->getType(), addressSpace)) {
        return false;
      }
      if (llvm::isa<llvm::AddrSpaceCastOperator>(operandValue)) {
        return false;
      }
      if (auto *operandGV = llvm::dyn_cast<llvm::GlobalValue>(operandValue)) {
        if (!inspectGlobalValue(operandGV)) {
          return false;
        }
        continue;
      }
      const auto *operandConstant =
          llvm::dyn_cast<llvm::Constant>(operandValue);
      if (operandConstant == nullptr) {
        continue;
      }
      if (!enqueueConstant(operandConstant)) {
        return false;
      }
    }
  }
  return true;
}

bool valueExpressionStaysInAddressSpace(const llvm::Value *value,
                                        unsigned addressSpace) {
  if (value == nullptr) {
    return false;
  }
  llvm::SmallVector<const llvm::Value *, 64> worklist;
  llvm::SmallPtrSet<const llvm::Value *, 32> visited;
  auto enqueue = [&](const llvm::Value *operand) -> bool {
    if (operand == nullptr) {
      return false;
    }
    if (!visited.insert(operand).second) {
      return true;
    }
    if (visited.size() > kAddressSpaceValueExpressionNodeBudget) {
      return false;
    }
    worklist.push_back(operand);
    return true;
  };
  if (!enqueue(value)) {
    return false;
  }
  while (!worklist.empty()) {
    const llvm::Value *current = worklist.pop_back_val();
    if (current->getType()->isPointerTy() &&
        current->getType()->getPointerAddressSpace() != addressSpace) {
      return false;
    }
    if (llvm::isa<llvm::AddrSpaceCastOperator>(current) ||
        llvm::isa<llvm::AddrSpaceCastInst>(current)) {
      return false;
    }
    if (auto *ptrToInt = llvm::dyn_cast<llvm::PtrToIntOperator>(current)) {
      if (ptrToInt->getPointerAddressSpace() != addressSpace) {
        return false;
      }
      if (!enqueue(ptrToInt->getPointerOperand())) {
        return false;
      }
      continue;
    }
    if (auto *op = llvm::dyn_cast<llvm::Operator>(current);
        op != nullptr && op->getOpcode() == llvm::Instruction::IntToPtr) {
      auto *pointerType = llvm::dyn_cast<llvm::PointerType>(current->getType());
      if (pointerType == nullptr ||
          pointerType->getAddressSpace() != addressSpace) {
        return false;
      }
      if (!enqueue(op->getOperand(0))) {
        return false;
      }
      continue;
    }
    if (auto *bitcast = llvm::dyn_cast<llvm::BitCastOperator>(current)) {
      if (!enqueue(bitcast->getOperand(0))) {
        return false;
      }
      continue;
    }
    if (auto *gep = llvm::dyn_cast<llvm::GEPOperator>(current)) {
      if (gep->getPointerAddressSpace() != addressSpace) {
        return false;
      }
      if (!enqueue(gep->getPointerOperand())) {
        return false;
      }
      for (const llvm::Use &index : gep->indices()) {
        if (!enqueue(index.get())) {
          return false;
        }
      }
      continue;
    }
    if (auto *op = llvm::dyn_cast<llvm::Operator>(current)) {
      for (const llvm::Use &operand : op->operands()) {
        if (!enqueue(operand.get())) {
          return false;
        }
      }
    }
  }
  return true;
}

bool isNativeStackAllocaName(llvm::StringRef name, bool includeAligned,
                             bool includeShadow) {
  if (name.starts_with("notdec_stack.native")) {
    return true;
  }
  if (includeAligned && name.starts_with("notdec_stack.aligned")) {
    return true;
  }
  if (includeShadow && name.starts_with("notdec_stack.shadow")) {
    return true;
  }
  return false;
}

bool isNativeStackAlloca(const llvm::AllocaInst &alloca, bool includeAligned,
                         bool includeShadow) {
  return alloca.hasName() &&
         isNativeStackAllocaName(alloca.getName(), includeAligned,
                                 includeShadow);
}

bool nativeByteRangesOverlap(int64_t lhsOffset, uint64_t lhsSize,
                             int64_t rhsOffset, uint64_t rhsSize) {
  if (lhsSize == 0 || rhsSize == 0) {
    return false;
  }
  const __int128 lhsStart = lhsOffset;
  const __int128 lhsEnd = lhsStart + static_cast<__int128>(lhsSize);
  const __int128 rhsStart = rhsOffset;
  const __int128 rhsEnd = rhsStart + static_cast<__int128>(rhsSize);
  return lhsStart < rhsEnd && rhsStart < lhsEnd;
}

bool isNativeRegisterGlobal(const llvm::GlobalVariable &global) {
  return global.getMetadata("notdec.register") != nullptr;
}

const llvm::GlobalVariable *
nativeRegisterGlobalFromPointer(const llvm::Value *value) {
  if (value == nullptr || !value->getType()->isPointerTy()) {
    return nullptr;
  }
  const auto *global =
      llvm::dyn_cast<llvm::GlobalVariable>(value->stripPointerCasts());
  if (global == nullptr || !isNativeRegisterGlobal(*global)) {
    return nullptr;
  }
  return global;
}

llvm::GlobalVariable *nativeRegisterGlobalFromPointer(llvm::Value *value) {
  return const_cast<llvm::GlobalVariable *>(
      nativeRegisterGlobalFromPointer(static_cast<const llvm::Value *>(value)));
}

std::string nativeRegisterName(const llvm::GlobalVariable &global) {
  if (auto name = mdField(global.getMetadata("notdec.register"), "name")) {
    if (!name->empty()) {
      return *name;
    }
  }
  return global.getName().str();
}

bool nativeMetadataMatchesRegister(const llvm::MDNode *access,
                                   llvm::StringRef registerName) {
  if (access == nullptr) {
    return false;
  }
  if (auto name = mdField(access, "name")) {
    if (*name == registerName) {
      return true;
    }
  }
  if (auto base = mdField(access, "base")) {
    return *base == registerName;
  }
  return false;
}

std::pair<llvm::Value *, int64_t>
nativeDecomposeAffineInt(llvm::Value *value, unsigned maxDepth) {
  llvm::Value *root = value;
  int64_t offset = 0;
  for (unsigned depth = 0; depth < maxDepth; ++depth) {
    auto *binary = llvm::dyn_cast_or_null<llvm::BinaryOperator>(root);
    if (binary == nullptr) {
      break;
    }
    auto signedConstant = [](llvm::Value *operand,
                             int64_t &result) -> bool {
      auto *constant = llvm::dyn_cast<llvm::ConstantInt>(operand);
      if (constant == nullptr || constant->getBitWidth() > 64) {
        return false;
      }
      result = constant->getSExtValue();
      return true;
    };
    int64_t constant = 0;
    if (binary->getOpcode() == llvm::Instruction::Add) {
      if (signedConstant(binary->getOperand(1), constant)) {
        int64_t next = 0;
        if (__builtin_add_overflow(offset, constant, &next)) {
          break;
        }
        offset = next;
        root = binary->getOperand(0);
        continue;
      }
      if (signedConstant(binary->getOperand(0), constant)) {
        int64_t next = 0;
        if (__builtin_add_overflow(offset, constant, &next)) {
          break;
        }
        offset = next;
        root = binary->getOperand(1);
        continue;
      }
      break;
    }
    if (binary->getOpcode() == llvm::Instruction::Sub &&
        signedConstant(binary->getOperand(1), constant)) {
      int64_t next = 0;
      if (__builtin_sub_overflow(offset, constant, &next)) {
        break;
      }
      offset = next;
      root = binary->getOperand(0);
      continue;
    }
    break;
  }
  return {root, offset};
}

std::optional<NativeCallsiteSpInfo>
readNativeCallsiteSpInfo(const llvm::CallBase &call) {
  llvm::MDNode *node = call.getMetadata("notdec.callsite_sp_offset");
  if (node == nullptr ||
      (node->getNumOperands() != 1 && node->getNumOperands() != 2)) {
    return std::nullopt;
  }
  auto *constant = llvm::dyn_cast_or_null<llvm::ConstantAsMetadata>(
      node->getOperand(0).get());
  if (constant == nullptr) {
    return std::nullopt;
  }
  auto *integer = llvm::dyn_cast_or_null<llvm::ConstantInt>(
      constant->getValue());
  if (integer == nullptr || integer->getBitWidth() > 64) {
    return std::nullopt;
  }
  bool aligned = false;
  if (node->getNumOperands() == 2) {
    auto *tag = llvm::dyn_cast_or_null<llvm::MDString>(
        node->getOperand(1).get());
    if (tag == nullptr || tag->getString() != "aligned") {
      return std::nullopt;
    }
    aligned = true;
  }
  return NativeCallsiteSpInfo{integer->getSExtValue(), aligned};
}

std::optional<int64_t> readNativeCallsiteSpOffset(const llvm::CallBase &call) {
  std::optional<NativeCallsiteSpInfo> info = readNativeCallsiteSpInfo(call);
  if (!info || info->Aligned) {
    return std::nullopt;
  }
  return info->Offset;
}

std::optional<NativeCallsiteSpInfo> resolveNativeCallerFrameStackSlot(
    const llvm::CallBase &call, int64_t stackOffset, int64_t stackShift,
    bool hasDynamicCallsiteSp, const NativeStackAddressAnalysis *analysis) {
  if (call.getFunction() == nullptr) {
    return std::nullopt;
  }
  // 动态 SP 调用点没有可静态映射到 native frame 的偏移：绝不能回退到
  // `return delta`（那把调用点 SP 假定成 frame+0，会把无关局部变量的
  // store 误传成栈实参）。
  if (hasDynamicCallsiteSp) {
    return std::nullopt;
  }
  // Signature slot offsets are unsigned in the model.  Their signed parameter
  // form rejects the out-of-range values that the unsigned ABI helper would
  // have rejected as > INT64_MAX.
  if (stackOffset < 0) {
    return std::nullopt;
  }
  // 尾调用（jmp）不压返回地址，callee 的栈形参 [RSP_callee + StackOffset]
  // 对应 caller 调用点 SP + StackOffset，不能再减 ABI.StackShift。
  const auto *callInst = llvm::dyn_cast<llvm::CallInst>(&call);
  const bool isTailCall = callInst != nullptr && callInst->isTailCall();
  std::optional<NativeCallsiteSpInfo> spInfo =
      readNativeCallsiteSpInfo(call);
  // 对齐帧相对 EntrySP 存在运行期未知余数，尾调用没有 caller SP 偏移可
  // 对齐使用，保守拒绝而不是套用 EntryStackPointer 语义。
  if (spInfo && isTailCall && spInfo->Aligned) {
    return std::nullopt;
  }
  int64_t delta = 0;
  if (isTailCall) {
    delta = stackOffset;
  } else {
    if (stackShift < 0 ||
        __builtin_sub_overflow(stackOffset, stackShift, &delta)) {
      return std::nullopt;
    }
  }
  if (spInfo) {
    int64_t total = 0;
    if (__builtin_add_overflow(spInfo->Offset, delta, &total)) {
      return std::nullopt;
    }
    return NativeCallsiteSpInfo{total, spInfo->Aligned};
  }
  if (analysis != nullptr) {
    std::optional<NativeStackAddress> stack = analysis->stackPointerBefore(call);
    if (stack && stack->Kind == NativeStackAddressKind::NativeFrame) {
      int64_t total = 0;
      if (__builtin_add_overflow(stack->Offset, delta, &total)) {
        return std::nullopt;
      }
      return NativeCallsiteSpInfo{total, /*Aligned=*/false};
    }
  }
  // The rewritten frame alloca starts at the function's deepest localized
  // stack pointer; at a call point that base is the current SP.  Entry /
  // relative SP states therefore map the ABI slot directly onto the frame.
  return NativeCallsiteSpInfo{delta, /*Aligned=*/false};
}

std::optional<int64_t> resolveNativeCallerFrameStackOffset(
    const llvm::CallBase &call, int64_t stackOffset, int64_t stackShift,
    bool hasDynamicCallsiteSp, const NativeStackAddressAnalysis *analysis) {
  std::optional<NativeCallsiteSpInfo> slot = resolveNativeCallerFrameStackSlot(
      call, stackOffset, stackShift, hasDynamicCallsiteSp, analysis);
  if (!slot || slot->Aligned) {
    return std::nullopt;
  }
  return slot->Offset;
}

// Sound, read-only peel of the lossless bit-reassembly tree emitted by the
// pre-InstCombine local register SSA builder when a value is split into bit
// ranges and rebuilt before use:
//   `or (shl (zext (trunc (lshr x, k)) to iW) to iWidth, k),
//       (zext (trunc x to iW0) to iWidth)`
// including nested `or` trees and `and x, mask` leaf forms.  Every leaf must
// describe a disjoint contiguous bit segment of the same width-wide source and
// the union must cover all bits.  Any missing, overlapping, non-contiguous
// (`and` with holes), `ashr`, or mixed-source leaf returns nullptr.
const llvm::Value *peelLosslessBitReassembly(const llvm::Value *value) {
  if (value == nullptr) {
    return nullptr;
  }
  auto *integerType = llvm::dyn_cast<llvm::IntegerType>(value->getType());
  if (integerType == nullptr) {
    return nullptr;
  }
  const unsigned width = integerType->getBitWidth();
  // Cover every x86-64/AArch64 GPR and ZMM vector register while blocking
  // unbounded APInt allocation on absurd integer widths such as i1024 or
  // i1000000.
  constexpr unsigned MaxBitWidth = 512;
  if (width < 2 || width > MaxBitWidth) {
    return nullptr;
  }

  constexpr unsigned MaxTreeNodes = 16;
  llvm::SmallVector<const llvm::Value *, MaxTreeNodes> leaves;
  llvm::SmallVector<const llvm::Value *, MaxTreeNodes> worklist{value};
  llvm::SmallPtrSet<const llvm::Value *, MaxTreeNodes> seenOrs;
  unsigned visitedNodes = 0;
  while (!worklist.empty()) {
    const llvm::Value *node = worklist.pop_back_val();
    if (node == nullptr || ++visitedNodes > MaxTreeNodes ||
        node->getType() != value->getType()) {
      return nullptr;
    }
    const auto *op = llvm::dyn_cast<llvm::Operator>(node);
    if (op != nullptr && op->getOpcode() == llvm::Instruction::Or &&
        op->getNumOperands() == 2) {
      if (!seenOrs.insert(node).second) {
        return nullptr;
      }
      worklist.push_back(op->getOperand(0));
      worklist.push_back(op->getOperand(1));
      continue;
    }
    leaves.push_back(node);
  }
  if (leaves.size() < 2) {
    return nullptr;
  }

  auto readShiftAmount = [&](const llvm::Value *operand,
                             unsigned &out) -> bool {
    const auto *constant =
        llvm::dyn_cast_or_null<llvm::ConstantInt>(operand);
    if (constant == nullptr) {
      return false;
    }
    const llvm::APInt &amount = constant->getValue();
    if (amount.isNegative() || amount.getActiveBits() > 32) {
      return false;
    }
    const uint64_t raw = amount.getZExtValue();
    if (raw >= width) {
      return false;
    }
    out = static_cast<unsigned>(raw);
    return true;
  };

  const llvm::Value *source = nullptr;
  llvm::APInt covered(width, 0);
  for (const llvm::Value *leaf : leaves) {
    const auto *op = llvm::dyn_cast<llvm::Operator>(leaf);
    if (op == nullptr) {
      return nullptr;
    }
    const llvm::Value *leafSource = nullptr;
    unsigned segOffset = 0;
    unsigned segWidth = 0;

    switch (op->getOpcode()) {
    case llvm::Instruction::And: {
      if (op->getNumOperands() != 2) {
        return nullptr;
      }
      const llvm::Value *constantOperand =
          llvm::isa<llvm::ConstantInt>(op->getOperand(1))
              ? op->getOperand(1)
              : (llvm::isa<llvm::ConstantInt>(op->getOperand(0))
                     ? op->getOperand(0)
                     : nullptr);
      if (constantOperand == nullptr) {
        return nullptr;
      }
      const llvm::Value *dataOperand =
          op->getOperand(0) == constantOperand ? op->getOperand(1)
                                               : op->getOperand(0);
      if (dataOperand == nullptr ||
          dataOperand->getType() != value->getType()) {
        return nullptr;
      }
      const auto *mask = llvm::dyn_cast<llvm::ConstantInt>(constantOperand);
      if (mask == nullptr || mask->getBitWidth() != width) {
        return nullptr;
      }
      const llvm::APInt &maskBits = mask->getValue();
      if (maskBits.isZero()) {
        return nullptr;
      }
      const unsigned lo = maskBits.countTrailingZeros();
      const unsigned hi = width - maskBits.countLeadingZeros();
      if (lo >= hi || hi > width ||
          maskBits != llvm::APInt::getBitsSet(width, lo, hi)) {
        return nullptr;
      }
      leafSource = dataOperand;
      segOffset = lo;
      segWidth = hi - lo;
      break;
    }
    case llvm::Instruction::ZExt: {
      if (op->getNumOperands() != 1 ||
          op->getType() != value->getType()) {
        return nullptr;
      }
      const auto *trunc =
          llvm::dyn_cast_or_null<llvm::Operator>(op->getOperand(0));
      if (trunc == nullptr ||
          trunc->getOpcode() != llvm::Instruction::Trunc ||
          trunc->getNumOperands() != 1 ||
          !trunc->getType()->isIntegerTy() ||
          trunc->getOperand(0) == nullptr ||
          trunc->getOperand(0)->getType() != value->getType()) {
        return nullptr;
      }
      const unsigned lowWidth = trunc->getType()->getIntegerBitWidth();
      if (lowWidth == 0 || lowWidth >= width) {
        return nullptr;
      }
      leafSource = trunc->getOperand(0);
      segOffset = 0;
      segWidth = lowWidth;
      break;
    }
    case llvm::Instruction::Shl: {
      if (op->getNumOperands() != 2 ||
          op->getType() != value->getType()) {
        return nullptr;
      }
      unsigned shiftAmount = 0;
      if (!readShiftAmount(op->getOperand(1), shiftAmount) ||
          shiftAmount == 0) {
        return nullptr;
      }
      const llvm::Value *shifted = op->getOperand(0);
      if (shifted == nullptr ||
          shifted->getType() != value->getType()) {
        return nullptr;
      }
      const auto *shiftedOp = llvm::dyn_cast<llvm::Operator>(shifted);
      if (shiftedOp == nullptr) {
        return nullptr;
      }
      if (shiftedOp->getOpcode() == llvm::Instruction::LShr &&
          shiftedOp->getNumOperands() == 2) {
        // Top segment with both truncation and re-extension elided:
        // `shl (lshr src, k), k` gives bits [k, width) of `src`.
        unsigned innerShift = 0;
        if (!readShiftAmount(shiftedOp->getOperand(1), innerShift) ||
            innerShift != shiftAmount ||
            shiftedOp->getOperand(0) == nullptr ||
            shiftedOp->getOperand(0)->getType() != value->getType()) {
          return nullptr;
        }
        leafSource = shiftedOp->getOperand(0);
        segOffset = shiftAmount;
        segWidth = width - shiftAmount;
        break;
      }
      if (shiftedOp->getOpcode() != llvm::Instruction::ZExt ||
          shiftedOp->getNumOperands() != 1) {
        return nullptr;
      }
      const llvm::Value *inner = shiftedOp->getOperand(0);
      const auto *innerOp = llvm::dyn_cast_or_null<llvm::Operator>(inner);
      if (innerOp == nullptr ||
          innerOp->getOpcode() != llvm::Instruction::Trunc ||
          innerOp->getNumOperands() != 1 ||
          !innerOp->getType()->isIntegerTy()) {
        return nullptr;
      }
      const unsigned innerWidth = innerOp->getType()->getIntegerBitWidth();
      if (innerWidth == 0 || innerWidth >= width ||
          shiftAmount > width - innerWidth) {
        return nullptr;
      }
      const auto *lshr =
          llvm::dyn_cast_or_null<llvm::Operator>(innerOp->getOperand(0));
      if (lshr == nullptr ||
          lshr->getOpcode() != llvm::Instruction::LShr ||
          lshr->getNumOperands() != 2 ||
          lshr->getType() != value->getType() ||
          lshr->getOperand(0) == nullptr ||
          lshr->getOperand(0)->getType() != value->getType()) {
        return nullptr;
      }
      unsigned lshrAmount = 0;
      if (!readShiftAmount(lshr->getOperand(1), lshrAmount) ||
          lshrAmount != shiftAmount) {
        return nullptr;
      }
      leafSource = lshr->getOperand(0);
      segOffset = shiftAmount;
      segWidth = innerWidth;
      break;
    }
    default:
      return nullptr;
    }

    if (leafSource == nullptr ||
        leafSource->getType() != value->getType() ||
        segWidth == 0 || segOffset >= width ||
        segWidth > width - segOffset) {
      return nullptr;
    }
    if (source == nullptr) {
      source = leafSource;
    } else if (source != leafSource) {
      return nullptr;
    }
    const llvm::APInt segment =
        llvm::APInt::getBitsSet(width, segOffset, segOffset + segWidth);
    if (!(covered & segment).isZero()) {
      return nullptr;
    }
    covered |= segment;
  }
  if (source == nullptr || source == value || !covered.isAllOnes()) {
    return nullptr;
  }
  return source;
}

llvm::Value *peelLosslessBitReassembly(llvm::Value *value) {
  return const_cast<llvm::Value *>(
      peelLosslessBitReassembly(static_cast<const llvm::Value *>(value)));
}

namespace {

std::optional<int64_t> signedConstantValue(llvm::Value *value) {
  auto *constant = llvm::dyn_cast_or_null<llvm::ConstantInt>(value);
  if (constant == nullptr || constant->getBitWidth() > 64) {
    return std::nullopt;
  }
  return constant->getSExtValue();
}

std::optional<std::pair<llvm::AllocaInst *, int64_t>>
resolveNativeFrameConstantOffsetImpl(
    llvm::Value *value, const llvm::DataLayout &layout,
    llvm::SmallPtrSetImpl<llvm::Value *> &seen, unsigned depth,
    bool includeAligned, bool includeShadow);

std::optional<std::pair<llvm::AllocaInst *, int64_t>>
resolveNativeFrameIntegerConstantOffsetImpl(
    llvm::Value *value, const llvm::DataLayout &layout,
    llvm::SmallPtrSetImpl<llvm::Value *> &seen, unsigned depth,
    bool includeAligned, bool includeShadow) {
  if (value == nullptr || depth > NativeFrameOffsetMaxDepth) {
    return std::nullopt;
  }
  int64_t offset = 0;
  while (value != nullptr) {
    if (!seen.insert(value).second) {
      return std::nullopt;
    }
    if (auto *ptrToInt = llvm::dyn_cast<llvm::PtrToIntOperator>(value)) {
      auto *intType = llvm::dyn_cast<llvm::IntegerType>(ptrToInt->getType());
      if (intType == nullptr ||
          intType->getBitWidth() != layout.getPointerSizeInBits(
                                      ptrToInt->getPointerAddressSpace())) {
        return std::nullopt;
      }
      std::optional<std::pair<llvm::AllocaInst *, int64_t>> frame =
          resolveNativeFrameConstantOffsetImpl(
              ptrToInt->getPointerOperand(), layout, seen, depth + 1,
              includeAligned, includeShadow);
      if (!frame) {
        return std::nullopt;
      }
      int64_t totalOffset = 0;
      if (__builtin_add_overflow(frame->second, offset, &totalOffset)) {
        return std::nullopt;
      }
      return std::make_pair(frame->first, totalOffset);
    }
    if (auto *op = llvm::dyn_cast<llvm::Operator>(value)) {
      switch (op->getOpcode()) {
      case llvm::Instruction::ZExt: {
        auto *sourceType =
            llvm::dyn_cast<llvm::IntegerType>(op->getOperand(0)->getType());
        if (sourceType == nullptr ||
            sourceType->getBitWidth() < layout.getPointerSizeInBits(0)) {
          return std::nullopt;
        }
        value = op->getOperand(0);
        continue;
      }
      case llvm::Instruction::Add:
        if (auto rhs = signedConstantValue(op->getOperand(1))) {
          int64_t nextOffset = 0;
          if (__builtin_add_overflow(offset, *rhs, &nextOffset)) {
            return std::nullopt;
          }
          offset = nextOffset;
          value = op->getOperand(0);
          continue;
        }
        if (auto lhs = signedConstantValue(op->getOperand(0))) {
          int64_t nextOffset = 0;
          if (__builtin_add_overflow(offset, *lhs, &nextOffset)) {
            return std::nullopt;
          }
          offset = nextOffset;
          value = op->getOperand(1);
          continue;
        }
        return std::nullopt;
      case llvm::Instruction::Sub:
        if (auto rhs = signedConstantValue(op->getOperand(1))) {
          int64_t nextOffset = 0;
          if (__builtin_sub_overflow(offset, *rhs, &nextOffset)) {
            return std::nullopt;
          }
          offset = nextOffset;
          value = op->getOperand(0);
          continue;
        }
        return std::nullopt;
      case llvm::Instruction::Or:
        if (llvm::Value *reassembled = peelLosslessBitReassembly(value)) {
          value = reassembled;
          continue;
        }
        return std::nullopt;
      default:
        return std::nullopt;
      }
    }
    return std::nullopt;
  }
  return std::nullopt;
}

std::optional<std::pair<llvm::AllocaInst *, int64_t>>
resolveNativeFrameConstantOffsetImpl(
    llvm::Value *value, const llvm::DataLayout &layout,
    llvm::SmallPtrSetImpl<llvm::Value *> &seen, unsigned depth,
    bool includeAligned, bool includeShadow) {
  if (value == nullptr || depth > NativeFrameOffsetMaxDepth) {
    return std::nullopt;
  }
  value = value->stripPointerCasts();
  if (!seen.insert(value).second) {
    return std::nullopt;
  }
  int64_t offset = 0;
  while (auto *gep = llvm::dyn_cast<llvm::GEPOperator>(value)) {
    llvm::APInt accumulated(
        layout.getIndexSizeInBits(gep->getPointerAddressSpace()), 0);
    if (!gep->accumulateConstantOffset(layout, accumulated) ||
        accumulated.getBitWidth() > 64) {
      return std::nullopt;
    }
    int64_t nextOffset = 0;
    if (__builtin_add_overflow(offset, accumulated.getSExtValue(),
                               &nextOffset)) {
      return std::nullopt;
    }
    offset = nextOffset;
    value = gep->getPointerOperand()->stripPointerCasts();
    if (!seen.insert(value).second) {
      return std::nullopt;
    }
  }
  // Post-SSA addressing often reaches a constant frame slot through
  // `inttoptr(add(ptrtoint(gep %frame, inner), outer))`.
  if (auto *op = llvm::dyn_cast<llvm::Operator>(value)) {
    if (op->getOpcode() == llvm::Instruction::IntToPtr &&
        op->getNumOperands() == 1) {
      auto *ptrType = llvm::dyn_cast<llvm::PointerType>(op->getType());
      auto *intType =
          llvm::dyn_cast<llvm::IntegerType>(op->getOperand(0)->getType());
      if (ptrType == nullptr || intType == nullptr ||
          intType->getBitWidth() !=
              layout.getPointerSizeInBits(ptrType->getAddressSpace())) {
        return std::nullopt;
      }
      std::optional<std::pair<llvm::AllocaInst *, int64_t>> inner =
          resolveNativeFrameIntegerConstantOffsetImpl(
              op->getOperand(0), layout, seen, depth + 1, includeAligned,
              includeShadow);
      if (!inner) {
        return std::nullopt;
      }
      int64_t totalOffset = 0;
      if (__builtin_add_overflow(inner->second, offset, &totalOffset)) {
        return std::nullopt;
      }
      return std::make_pair(inner->first, totalOffset);
    }
  }
  auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(value);
  if (alloca == nullptr ||
      !isNativeStackAlloca(*alloca, includeAligned, includeShadow)) {
    return std::nullopt;
  }
  return std::make_pair(alloca, offset);
}

bool resolveConstantAllocaOffsetImpl(
    llvm::Value *pointer, const llvm::AllocaInst *alloca, int64_t &offset,
    llvm::SmallPtrSetImpl<llvm::Value *> &seen, unsigned depth,
    const llvm::DataLayout &layout);

bool resolveIntegerFrameOffsetImpl(
    llvm::Value *value, const llvm::AllocaInst *alloca, int64_t &offset,
    llvm::SmallPtrSetImpl<llvm::Value *> &seen, unsigned depth,
    const llvm::DataLayout &layout) {
  if (value == nullptr || depth > NativeFrameOffsetMaxDepth) {
    return false;
  }
  if (!seen.insert(value).second) {
    return false;
  }
  if (auto *toInt = llvm::dyn_cast<llvm::PtrToIntInst>(value)) {
    int64_t inner = 0;
    if (!resolveConstantAllocaOffsetImpl(toInt->getPointerOperand(), alloca,
                                         inner, seen, depth + 1, layout)) {
      return false;
    }
    offset = inner;
    return true;
  }
  if (auto *zext = llvm::dyn_cast<llvm::ZExtInst>(value)) {
    auto *sourceType =
        llvm::dyn_cast<llvm::IntegerType>(zext->getOperand(0)->getType());
    if (sourceType == nullptr) {
      return false;
    }
    int64_t base = 0;
    if (!resolveIntegerFrameOffsetImpl(zext->getOperand(0), alloca, base, seen,
                                       depth + 1, layout)) {
      return false;
    }
    const unsigned bits = sourceType->getBitWidth();
    if (bits < 64) {
      const uint64_t mask = bits == 0 ? 0 : ((1ULL << bits) - 1ULL);
      base = static_cast<int64_t>(static_cast<uint64_t>(base) & mask);
    }
    offset = base;
    return true;
  }
  if (auto *trunc = llvm::dyn_cast<llvm::TruncInst>(value)) {
    auto *destType = llvm::dyn_cast<llvm::IntegerType>(trunc->getType());
    if (destType == nullptr) {
      return false;
    }
    int64_t base = 0;
    if (!resolveIntegerFrameOffsetImpl(trunc->getOperand(0), alloca, base, seen,
                                       depth + 1, layout)) {
      return false;
    }
    const unsigned bits = destType->getBitWidth();
    if (bits < 64) {
      const uint64_t mask = bits == 0 ? 0 : ((1ULL << bits) - 1ULL);
      base = static_cast<int64_t>(static_cast<uint64_t>(base) & mask);
    }
    offset = base;
    return true;
  }
  if (auto *bin = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
    const unsigned opcode = bin->getOpcode();
    if (opcode == llvm::Instruction::Or) {
      if (llvm::Value *reassembled = peelLosslessBitReassembly(value)) {
        int64_t inner = 0;
        if (!resolveIntegerFrameOffsetImpl(reassembled, alloca, inner, seen,
                                           depth + 1, layout)) {
          return false;
        }
        offset = inner;
        return true;
      }
      if (auto delta = signedConstantValue(bin->getOperand(1))) {
        int64_t base = 0;
        if (!resolveIntegerFrameOffsetImpl(bin->getOperand(0), alloca, base,
                                           seen, depth + 1, layout)) {
          return false;
        }
        offset = base | *delta;
        return true;
      }
      if (auto delta = signedConstantValue(bin->getOperand(0))) {
        int64_t base = 0;
        if (!resolveIntegerFrameOffsetImpl(bin->getOperand(1), alloca, base,
                                           seen, depth + 1, layout)) {
          return false;
        }
        offset = base | *delta;
        return true;
      }
      return false;
    }
    if (opcode == llvm::Instruction::Add) {
      if (auto delta = signedConstantValue(bin->getOperand(1))) {
        int64_t base = 0;
        if (!resolveIntegerFrameOffsetImpl(bin->getOperand(0), alloca, base,
                                           seen, depth + 1, layout)) {
          return false;
        }
        int64_t total = 0;
        if (__builtin_add_overflow(base, *delta, &total)) {
          return false;
        }
        offset = total;
        return true;
      }
      if (auto delta = signedConstantValue(bin->getOperand(0))) {
        int64_t base = 0;
        if (!resolveIntegerFrameOffsetImpl(bin->getOperand(1), alloca, base,
                                           seen, depth + 1, layout)) {
          return false;
        }
        int64_t total = 0;
        if (__builtin_add_overflow(base, *delta, &total)) {
          return false;
        }
        offset = total;
        return true;
      }
      return false;
    }
    if (opcode == llvm::Instruction::Sub) {
      if (auto delta = signedConstantValue(bin->getOperand(1))) {
        int64_t base = 0;
        if (!resolveIntegerFrameOffsetImpl(bin->getOperand(0), alloca, base,
                                           seen, depth + 1, layout)) {
          return false;
        }
        int64_t total = 0;
        if (__builtin_sub_overflow(base, *delta, &total)) {
          return false;
        }
        offset = total;
        return true;
      }
      return false;
    }
    return false;
  }
  return false;
}

bool resolveConstantAllocaOffsetImpl(
    llvm::Value *pointer, const llvm::AllocaInst *alloca, int64_t &offset,
    llvm::SmallPtrSetImpl<llvm::Value *> &seen, unsigned depth,
    const llvm::DataLayout &layout) {
  if (pointer == nullptr || depth > NativeFrameOffsetMaxDepth) {
    return false;
  }
  if (pointer == alloca) {
    offset = 0;
    return true;
  }
  if (!seen.insert(pointer).second) {
    return false;
  }
  if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(pointer)) {
    if (gep->getPointerOperandType() !=
        llvm::PointerType::get(alloca->getContext(), 0)) {
      return false;
    }
    llvm::APInt accumulated(layout.getIndexTypeSizeInBits(gep->getType()), 0);
    if (!gep->accumulateConstantOffset(layout, accumulated) ||
        accumulated.getBitWidth() > 64) {
      return false;
    }
    int64_t inner = 0;
    if (!resolveConstantAllocaOffsetImpl(gep->getPointerOperand(), alloca,
                                         inner, seen, depth + 1, layout)) {
      return false;
    }
    int64_t total = 0;
    if (__builtin_add_overflow(inner, accumulated.getSExtValue(), &total)) {
      return false;
    }
    offset = total;
    return true;
  }
  if (auto *cast = llvm::dyn_cast<llvm::BitCastInst>(pointer)) {
    int64_t inner = 0;
    if (!resolveConstantAllocaOffsetImpl(cast->getOperand(0), alloca, inner,
                                         seen, depth + 1, layout)) {
      return false;
    }
    offset = inner;
    return true;
  }
  if (auto *cast = llvm::dyn_cast<llvm::AddrSpaceCastInst>(pointer)) {
    int64_t inner = 0;
    if (!resolveConstantAllocaOffsetImpl(cast->getOperand(0), alloca, inner,
                                         seen, depth + 1, layout)) {
      return false;
    }
    offset = inner;
    return true;
  }
  if (auto *toPtr = llvm::dyn_cast<llvm::IntToPtrInst>(pointer)) {
    int64_t inner = 0;
    if (!resolveIntegerFrameOffsetImpl(toPtr->getOperand(0), alloca, inner,
                                       seen, depth + 1, layout)) {
      return false;
    }
    offset = inner;
    return true;
  }
  return false;
}

} // namespace

std::optional<std::pair<llvm::AllocaInst *, int64_t>>
resolveNativeFrameConstantOffset(llvm::Value *value,
                                 const llvm::DataLayout &layout,
                                 bool includeAligned, bool includeShadow) {
  llvm::SmallPtrSet<llvm::Value *, 16> seen;
  return resolveNativeFrameConstantOffsetImpl(value, layout, seen, 0,
                                              includeAligned, includeShadow);
}

std::optional<std::pair<llvm::AllocaInst *, int64_t>>
resolveNativeFrameIntegerConstantOffset(llvm::Value *value,
                                        const llvm::DataLayout &layout,
                                        bool includeAligned,
                                        bool includeShadow) {
  llvm::SmallPtrSet<llvm::Value *, 8> seen;
  return resolveNativeFrameIntegerConstantOffsetImpl(
      value, layout, seen, 0, includeAligned, includeShadow);
}

bool resolveConstantAllocaOffset(llvm::Value *pointer,
                                 const llvm::AllocaInst *alloca,
                                 int64_t &offset) {
  offset = 0;
  if (alloca == nullptr || alloca->getModule() == nullptr) {
    return false;
  }
  const llvm::DataLayout &layout = alloca->getModule()->getDataLayout();
  llvm::SmallPtrSet<llvm::Value *, 16> seen;
  int64_t resolved = 0;
  if (!resolveConstantAllocaOffsetImpl(pointer, alloca, resolved, seen, 0,
                                       layout)) {
    return false;
  }
  offset = resolved;
  return true;
}

bool resolveIntegerFrameOffset(llvm::Value *value,
                               const llvm::AllocaInst *alloca,
                               int64_t &offset) {
  offset = 0;
  if (alloca == nullptr || alloca->getModule() == nullptr) {
    return false;
  }
  const llvm::DataLayout &layout = alloca->getModule()->getDataLayout();
  llvm::SmallPtrSet<llvm::Value *, 16> seen;
  int64_t resolved = 0;
  if (!resolveIntegerFrameOffsetImpl(value, alloca, resolved, seen, 0,
                                     layout)) {
    return false;
  }
  offset = resolved;
  return true;
}

// 未逃逸 native frame 的识别。Phase 2 的未逃逸帧槽 store 不是观察点，只有
// 同帧存在被观察的 load、或该槽是某个可分析调用点的传出栈实参时，store 的
// value 才进入使用闭包。所以逃逸判定必须沿整数派生的地址链完整走到叶子：
// 只要帧地址可能交给 callee、存进内存或返回，整个函数就不能按未逃逸帧处理。
// 允许穿透常量地址派生（cast/GEP/ptrtoint/inttoptr/zext/trunc/add/sub/or），
// 只接受 load/store 的指针操作数与 native_frame.keep 作为终端使用。
bool nativeFrameEscapes(llvm::AllocaInst &frame,
                        NativeFrameEscapeOptions options) {
  llvm::SmallVector<llvm::Value *, 16> worklist{&frame};
  llvm::SmallPtrSet<llvm::Value *, 16> seen;
  while (!worklist.empty()) {
    llvm::Value *value = worklist.pop_back_val();
    if (!seen.insert(value).second) {
      continue;
    }
    for (llvm::User *user : value->users()) {
      if (auto *cast = llvm::dyn_cast<llvm::BitCastInst>(user)) {
        if (cast->getOperand(0) != value) {
          return true;
        }
        worklist.push_back(cast);
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::AddrSpaceCastInst>(user)) {
        if (cast->getOperand(0) != value) {
          return true;
        }
        worklist.push_back(cast);
        continue;
      }
      if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(user)) {
        if (gep->getPointerOperand() != value) {
          return true;
        }
        worklist.push_back(gep);
        continue;
      }
      if (llvm::isa<llvm::ICmpInst>(user)) {
        // 比较只产生 i1，既不捕获指针，也不会经该指针写内存。
        if (options.AllowICmp) {
          continue;
        }
        return true;
      }
      if (auto *cast = llvm::dyn_cast<llvm::PtrToIntInst>(user)) {
        if (cast->getOperand(0) != value) {
          return true;
        }
        worklist.push_back(cast);
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::IntToPtrInst>(user)) {
        if (cast->getOperand(0) != value) {
          return true;
        }
        worklist.push_back(cast);
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::ZExtInst>(user)) {
        if (cast->getOperand(0) != value) {
          return true;
        }
        worklist.push_back(cast);
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::TruncInst>(user)) {
        if (cast->getOperand(0) != value) {
          return true;
        }
        worklist.push_back(cast);
        continue;
      }
      if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(user)) {
        // 只允许与常量做 add/sub/or：非常量二元运算可能把帧地址与任意值
        // 混合，无法再证明它仍是帧内偏移。
        bool constantDerived = false;
        if (binary->getOperand(0) == value) {
          constantDerived =
              llvm::isa<llvm::ConstantInt>(binary->getOperand(1));
        } else if (binary->getOperand(1) == value) {
          constantDerived =
              llvm::isa<llvm::ConstantInt>(binary->getOperand(0));
        }
        if (!constantDerived ||
            (binary->getOpcode() != llvm::Instruction::Add &&
             binary->getOpcode() != llvm::Instruction::Sub &&
             binary->getOpcode() != llvm::Instruction::Or)) {
          return true;
        }
        worklist.push_back(binary);
        continue;
      }
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(user)) {
        if (load->getPointerOperand() != value) {
          return true;
        }
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(user)) {
        // 作为 value 存进内存就是逃逸；只有 pointer 操作数是允许的终端使用。
        if (store->getPointerOperand() != value ||
            store->getValueOperand() == value) {
          return true;
        }
        continue;
      }
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(user)) {
        llvm::Function *callee = call->getCalledFunction();
        if ((llvm::is_contained(call->args(), value) &&
             isNativeFrameKeepCall(*call)) ||
            (callee != nullptr && options.AllowCallsiteSpHelper &&
             isNativeCallsiteSpName(callee->getName()))) {
          continue;
        }
        return true;
      }
      // ret / phi / select / call_in / 普通 call / 其他内建：一律逃逸。
      return true;
    }
  }
  return false;
}

NativeFrameEscapeInfo computeNativeFrameEscapeInfo(
    llvm::AllocaInst &frame, const llvm::DataLayout &DL) {
  NativeFrameEscapeInfo info;
  bool hasEscape = false;
  bool unboundedEscape = false;
  std::optional<int64_t> minEscapedOffset;

  auto recordEscape = [&](std::optional<int64_t> escapedOffset) {
    hasEscape = true;
    if (!escapedOffset) {
      unboundedEscape = true;
      return;
    }
    if (!minEscapedOffset || *escapedOffset < *minEscapedOffset) {
      minEscapedOffset = escapedOffset;
    }
  };

  // exact: 指针语义的精确偏移（GEP/Add/Sub/trunc 指针宽等保持）；
  // origin: 位操作派生值的来源帧偏移（trunc/lshr/ZExt/Or 等只降级
  // exact，来源不变）。逃逸点优先用 exact，无 exact 时用 origin；
  // 多路径冲突或非常量混合使两者分别降级，动态 GEP 使 origin 也未知。
  std::map<llvm::Value *, std::optional<int64_t>> offsetByValue;
  std::map<llvm::Value *, std::optional<int64_t>> originByValue;
  llvm::SmallVector<llvm::Value *, 16> worklist;
  offsetByValue[&frame] = 0;
  originByValue[&frame] = 0;
  worklist.push_back(&frame);

  auto enqueueDerived = [&](llvm::Value *derived,
                            std::optional<int64_t> newExact,
                            std::optional<int64_t> newOrigin) {
    auto exactIt = offsetByValue.find(derived);
    auto originIt = originByValue.find(derived);
    if (exactIt == offsetByValue.end()) {
      offsetByValue.emplace(derived, newExact);
      originByValue.emplace(derived, newOrigin);
      worklist.push_back(derived);
      return;
    }
    bool degraded = false;
    if (exactIt->second != newExact && exactIt->second.has_value()) {
      exactIt->second = std::nullopt;
      degraded = true;
    }
    if (originIt->second != newOrigin && originIt->second.has_value()) {
      originIt->second = std::nullopt;
      degraded = true;
    }
    if (degraded) {
      worklist.push_back(derived);
    }
  };

  auto addOffset = [](std::optional<int64_t> base,
                      int64_t delta) -> std::optional<int64_t> {
    if (!base) {
      return std::nullopt;
    }
    if ((delta > 0 &&
         *base > std::numeric_limits<int64_t>::max() - delta) ||
        (delta < 0 &&
         *base < std::numeric_limits<int64_t>::min() - delta)) {
      return std::nullopt;
    }
    return *base + delta;
  };

  auto constOffsetOf = [](llvm::Value *operand, int64_t &result) -> bool {
    auto *constant = llvm::dyn_cast_or_null<llvm::ConstantInt>(operand);
    if (constant == nullptr || constant->getBitWidth() > 64) {
      return false;
    }
    result = constant->getSExtValue();
    return true;
  };

  while (!worklist.empty()) {
    llvm::Value *value = worklist.pop_back_val();
    auto offsetIt = offsetByValue.find(value);
    std::optional<int64_t> exactOffset =
        offsetIt == offsetByValue.end() ? std::nullopt : offsetIt->second;
    auto originIt = originByValue.find(value);
    std::optional<int64_t> originOffset =
        originIt == originByValue.end() ? std::nullopt : originIt->second;
    std::optional<int64_t> escapeOffset =
        exactOffset ? exactOffset : originOffset;
    for (llvm::User *user : value->users()) {
      if (auto *cast = llvm::dyn_cast<llvm::BitCastInst>(user)) {
        if (cast->getOperand(0) != value) {
          recordEscape(std::nullopt);
        } else {
          enqueueDerived(cast, exactOffset, originOffset);
        }
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::AddrSpaceCastInst>(user)) {
        if (cast->getOperand(0) != value) {
          recordEscape(std::nullopt);
        } else {
          enqueueDerived(cast, exactOffset, originOffset);
        }
        continue;
      }
      if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(user)) {
        if (gep->getPointerOperand() != value) {
          recordEscape(std::nullopt);
          continue;
        }
        std::optional<int64_t> newOffset;
        if (exactOffset) {
          llvm::APInt apOff(DL.getIndexSizeInBits(
                                gep->getPointerAddressSpace()),
                            0);
          if (gep->accumulateConstantOffset(DL, apOff) &&
              apOff.getBitWidth() <= 64) {
            newOffset = addOffset(exactOffset, apOff.getSExtValue());
          }
        }
        enqueueDerived(gep, newOffset, newOffset);
        continue;
      }
      if (llvm::isa<llvm::ICmpInst>(user)) {
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::PtrToIntInst>(user)) {
        if (cast->getOperand(0) != value) {
          recordEscape(std::nullopt);
        } else {
          enqueueDerived(cast, exactOffset, originOffset);
        }
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::IntToPtrInst>(user)) {
        if (cast->getOperand(0) != value) {
          recordEscape(std::nullopt);
        } else {
          enqueueDerived(cast, exactOffset, originOffset);
        }
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::ZExtInst>(user)) {
        if (cast->getOperand(0) != value) {
          recordEscape(std::nullopt);
        } else {
          enqueueDerived(cast, exactOffset, originOffset);
        }
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::TruncInst>(user)) {
        if (cast->getOperand(0) != value) {
          recordEscape(std::nullopt);
          continue;
        }
        unsigned destBits = 0;
        if (auto *destInt =
                llvm::dyn_cast<llvm::IntegerType>(cast->getType())) {
          destBits = destInt->getBitWidth();
        }
        unsigned pointerBits = DL.getIndexSizeInBits(0);
        enqueueDerived(cast,
                       destBits == pointerBits ? exactOffset : std::nullopt,
                       originOffset);
        continue;
      }
      if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(user)) {
        bool valueIsOp0 = binary->getOperand(0) == value;
        bool valueIsOp1 = binary->getOperand(1) == value;
        llvm::Value *other = nullptr;
        if (valueIsOp0 && !valueIsOp1) {
          other = binary->getOperand(1);
        } else if (valueIsOp1 && !valueIsOp0) {
          other = binary->getOperand(0);
        }
        int64_t constVal = 0;
        if (!constOffsetOf(other, constVal)) {
          // 同源分段的 Or 重组只保留来源，不记未知逃逸；其余非常量
          // 混合视为未知偏移逃逸。
          auto otherOriginIt =
              other != nullptr ? originByValue.find(other)
                               : originByValue.end();
          if (binary->getOpcode() == llvm::Instruction::Or &&
               otherOriginIt != originByValue.end() &&
               otherOriginIt->second.has_value() &&
               originOffset.has_value() &&
               *otherOriginIt->second == *originOffset) {
            enqueueDerived(binary, std::nullopt, originOffset);
          } else {
            recordEscape(std::nullopt);
          }
          continue;
        }
        if (binary->getOpcode() == llvm::Instruction::Add) {
          std::optional<int64_t> newExact = addOffset(exactOffset, constVal);
          enqueueDerived(binary, newExact, newExact);
        } else if (binary->getOpcode() == llvm::Instruction::Sub) {
          if (valueIsOp0 &&
              constVal != std::numeric_limits<int64_t>::min()) {
            std::optional<int64_t> newExact =
                addOffset(exactOffset, -constVal);
            enqueueDerived(binary, newExact, newExact);
          } else {
            enqueueDerived(binary, std::nullopt, std::nullopt);
          }
        } else if (binary->getOpcode() == llvm::Instruction::Or) {
          enqueueDerived(binary, std::nullopt, originOffset);
        } else if (binary->getOpcode() == llvm::Instruction::LShr ||
                   binary->getOpcode() == llvm::Instruction::Shl ||
                   binary->getOpcode() == llvm::Instruction::And) {
          // 常量移位/掩码等位切片操作本身是逃逸点，按来源偏移记录，并把
          // 来源继续传给分段派生值。
          recordEscape(escapeOffset);
          enqueueDerived(binary, std::nullopt, originOffset);
        } else {
          // 其余算术/位运算（如 Mul/UDiv/SDiv/Xor）：结果与来源帧无
          // 可靠偏移关系，按未知偏移逃逸且不传播 originOffset。
          recordEscape(std::nullopt);
          enqueueDerived(binary, std::nullopt, std::nullopt);
        }
        continue;
      }
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(user)) {
        if (load->getPointerOperand() != value) {
          recordEscape(std::nullopt);
        } else if (!exactOffset) {
          unboundedEscape = true;
        }
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(user)) {
        if (store->getPointerOperand() == value &&
            store->getValueOperand() != value) {
          if (!exactOffset) {
            unboundedEscape = true;
          }
        } else {
          recordEscape(escapeOffset);
        }
        continue;
      }
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(user)) {
        llvm::Function *callee = call->getCalledFunction();
        if ((llvm::is_contained(call->args(), value) &&
             isNativeFrameKeepCall(*call)) ||
            (callee != nullptr &&
             isNativeCallsiteSpName(callee->getName()))) {
          continue;
        }
        if (call->getCalledOperand() == value) {
          recordEscape(std::nullopt);
        } else {
          recordEscape(escapeOffset);
        }
        continue;
      }
      if (llvm::isa<llvm::PHINode>(user) ||
          llvm::isa<llvm::SelectInst>(user) ||
          llvm::isa<llvm::FreezeInst>(user) ||
          llvm::isa<llvm::ReturnInst>(user)) {
        recordEscape(escapeOffset);
      } else {
        recordEscape(std::nullopt);
      }
    }
  }

  info.Escapes = hasEscape;
  if (hasEscape && !unboundedEscape && minEscapedOffset &&
      *minEscapedOffset > 0) {
    info.HasSafeLowBound = true;
    info.SafeLowBound = *minEscapedOffset;
  }
  return info;
}

bool collectDerivedNativeFrameAllocas(
    const llvm::Value *ptr, llvm::SmallVectorImpl<llvm::AllocaInst *> &out) {
  constexpr unsigned kMaxNodes = 64;
  if (ptr == nullptr) {
    return true;
  }
  llvm::SmallPtrSet<const llvm::Value *, 32> visited;
  llvm::SmallVector<const llvm::Value *, 16> worklist;
  worklist.push_back(ptr);
  auto enqueue = [&](const llvm::Value *operand) {
    if (operand != nullptr) {
      worklist.push_back(operand);
    }
  };
  while (!worklist.empty()) {
    const llvm::Value *value = worklist.pop_back_val();
    if (!visited.insert(value).second) {
      continue;
    }
    if (visited.size() > kMaxNodes) {
      return false;
    }
    if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(value)) {
      out.push_back(const_cast<llvm::AllocaInst *>(alloca));
      continue;
    }
    if (auto *gep = llvm::dyn_cast<llvm::GEPOperator>(value)) {
      enqueue(gep->getPointerOperand());
      continue;
    }
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
      for (const llvm::Use &use : phi->operands()) {
        enqueue(use.get());
      }
      continue;
    }
    if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
      enqueue(select->getCondition());
      enqueue(select->getTrueValue());
      enqueue(select->getFalseValue());
      continue;
    }
    if (auto *freeze = llvm::dyn_cast<llvm::FreezeInst>(value)) {
      enqueue(freeze->getOperand(0));
      continue;
    }
    if (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
      // 覆盖 BitCast/AddrSpaceCast/PtrToInt/IntToPtr/ZExt/SExt/Trunc 等。
      enqueue(cast->getOperand(0));
      continue;
    }
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
      // 整数地址算术（Add/Sub/And/Or/Shl/LShr 等）都按双向可达保守回溯。
      enqueue(binary->getOperand(0));
      enqueue(binary->getOperand(1));
      continue;
    }
    if (auto *constant = llvm::dyn_cast<llvm::ConstantExpr>(value)) {
      // 常量表达式同样可能承载 GEP/cast/地址算术派生的指针或整数。
      for (const llvm::Use &use : constant->operands()) {
        enqueue(use.get());
      }
      continue;
    }
  }
  return true;
}

} // namespace notdec::bin2llvm
