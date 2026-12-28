#include "RegisterEliminationInternal.h"

namespace notdec::bin2llvm {

llvm::AttributeList attributesForNewFunction(llvm::Function &oldFunction,
                                             llvm::FunctionType &newType) {
  std::vector<llvm::AttributeSet> argAttrs(newType.getNumParams());
  return llvm::AttributeList::get(
      oldFunction.getContext(), oldFunction.getAttributes().getFnAttrs(),
      oldFunction.getAttributes().getRetAttrs(), argAttrs);
}

void copyFunctionMetadata(llvm::Function &from, llvm::Function &to) {
  llvm::SmallVector<std::pair<unsigned, llvm::MDNode *>, 4> metadata;
  from.getAllMetadata(metadata);
  for (const auto &[kind, node] : metadata) {
    to.addMetadata(kind, *node);
  }
}

namespace {

llvm::MDNode *registerInterfaceEntryNode(llvm::LLVMContext &context,
                                         unsigned index,
                                         const NativeSignatureSlot &slot) {
  if (slot.Unit == nullptr || slot.Unit->Name.empty()) {
    return nullptr;
  }
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  llvm::Metadata *fields[] = {
      llvm::ConstantAsMetadata::get(
          llvm::ConstantInt::get(i32, index)),
      llvm::ConstantAsMetadata::get(llvm::ConstantInt::get(
          i32, static_cast<unsigned>(slot.Kind))),
      llvm::MDString::get(context, slot.Unit->Name),
      llvm::ConstantAsMetadata::get(
          llvm::ConstantInt::get(i32, slot.OffsetBits)),
      llvm::ConstantAsMetadata::get(
          llvm::ConstantInt::get(i32, slot.SizeBits)),
  };
  return llvm::MDNode::get(context, fields);
}

void attachRegisterInterfaceMetadataImpl(
    llvm::Function &function, llvm::ArrayRef<NativeSignatureSlot> params,
    llvm::ArrayRef<NativeSignatureSlot> returns) {
  llvm::LLVMContext &context = function.getContext();
  llvm::SmallVector<llvm::Metadata *, 8> paramEntries;
  for (unsigned index = 0; index < params.size(); ++index) {
    if (llvm::MDNode *entry =
            registerInterfaceEntryNode(context, index, params[index])) {
      paramEntries.push_back(entry);
    }
  }
  llvm::SmallVector<llvm::Metadata *, 8> returnEntries;
  for (unsigned index = 0; index < returns.size(); ++index) {
    if (llvm::MDNode *entry =
            registerInterfaceEntryNode(context, index, returns[index])) {
      returnEntries.push_back(entry);
    }
  }
  function.setMetadata(
      "notdec.register.params",
      paramEntries.empty() ? nullptr : llvm::MDNode::get(context, paramEntries));
  function.setMetadata("notdec.register.returns",
                       returnEntries.empty()
                           ? nullptr
                           : llvm::MDNode::get(context, returnEntries));
}

unsigned metadataIndex(llvm::MDNode *entry) {
  if (entry == nullptr || entry->getNumOperands() == 0) {
    return ~0u;
  }
  if (auto *constant = llvm::dyn_cast<llvm::ConstantAsMetadata>(
          entry->getOperand(0))) {
    if (auto *integer =
            llvm::dyn_cast<llvm::ConstantInt>(constant->getValue())) {
      return static_cast<unsigned>(integer->getZExtValue());
    }
  }
  return ~0u;
}

} // namespace

void attachRegisterInterfaceMetadata(llvm::Function &function,
                                     const SignatureShape &shape) {
  attachRegisterInterfaceMetadataImpl(function, shape.Params, shape.Returns);
}

void remapRegisterInterfaceMetadata(
    llvm::Function &oldFunction, llvm::Function &newFunction,
    llvm::ArrayRef<unsigned> keptParams,
    llvm::ArrayRef<unsigned> keptReturns) {
  llvm::LLVMContext &context = newFunction.getContext();
  llvm::Type *i32 = llvm::Type::getInt32Ty(context);
  auto remap = [&](llvm::StringRef name,
                   llvm::ArrayRef<unsigned> kept) {
    llvm::SmallVector<llvm::Metadata *, 8> entries;
    llvm::MDNode *old = oldFunction.getMetadata(name);
    if (old != nullptr) {
      for (llvm::Metadata *operand : old->operands()) {
        auto *entry = llvm::dyn_cast<llvm::MDNode>(operand);
        if (entry == nullptr || entry->getNumOperands() < 5) {
          continue;
        }
        unsigned oldIndex = metadataIndex(entry);
        auto position = std::find(kept.begin(), kept.end(), oldIndex);
        if (position == kept.end()) {
          continue;
        }
        unsigned newIndex =
            static_cast<unsigned>(std::distance(kept.begin(), position));
        llvm::Metadata *fields[] = {
            llvm::ConstantAsMetadata::get(
                llvm::ConstantInt::get(i32, newIndex)),
            entry->getOperand(1), entry->getOperand(2),
            entry->getOperand(3), entry->getOperand(4),
        };
        entries.push_back(llvm::MDNode::get(context, fields));
      }
    }
    newFunction.setMetadata(
        name, entries.empty() ? nullptr : llvm::MDNode::get(context, entries));
  };
  remap("notdec.register.params", keptParams);
  remap("notdec.register.returns", keptReturns);
}

llvm::Function *createReplacementFunction(llvm::Function &oldFunction,
                                          llvm::FunctionType &newType) {
  llvm::Function *newFunction = llvm::Function::Create(
      &newType, oldFunction.getLinkage(), oldFunction.getAddressSpace());
  newFunction->copyAttributesFrom(&oldFunction);
  newFunction->setAttributes(attributesForNewFunction(oldFunction, newType));
  copyFunctionMetadata(oldFunction, *newFunction);
  newFunction->setComdat(oldFunction.getComdat());
  newFunction->setCallingConv(oldFunction.getCallingConv());
  oldFunction.getParent()->getFunctionList().insert(oldFunction.getIterator(),
                                                    newFunction);
  newFunction->takeName(&oldFunction);
  return newFunction;
}

} // namespace notdec::bin2llvm
