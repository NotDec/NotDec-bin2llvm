#include "RegisterEliminationInternal.h"

namespace notdec::bin2llvm {
namespace {

bool isEligibleCallee(const llvm::Function &function,
                      const DeadInterfaceEliminationOptions &options) {
  if (function.isDeclaration() || function.isIntrinsic() ||
      function.isVarArg() ||
      function.hasFnAttribute(llvm::Attribute::Naked)) {
    return false;
  }
  if (abiConventionFor(function, /*abiForAllFunctions=*/false,
                       options.ForcedExternalAbiFunctions,
                       options.ForcedInternalAbiFunctions) !=
      AbiConvention::Internal) {
    return false;
  }
  if (options.PinnedFunctionNames != nullptr &&
      options.PinnedFunctionNames->count(function.getName().str()) != 0) {
    return false;
  }
  if (function.use_empty()) {
    return false;
  }
  for (const llvm::Use &use : function.uses()) {
    const auto *call = llvm::dyn_cast<llvm::CallInst>(use.getUser());
    if (call == nullptr || !call->isCallee(&use)) {
      return false;
    }
    if (call->getFunctionType() != function.getFunctionType() ||
        call->arg_size() != function.arg_size()) {
      return false;
    }
    if (call->isMustTailCall() || call->hasOperandBundles()) {
      return false;
    }
    const llvm::Function *caller = call->getFunction();
    if (caller == nullptr || caller->isDeclaration()) {
      return false;
    }
  }
  return true;
}

std::vector<llvm::CallInst *>
collectCallSitesStable(
    const llvm::Function &callee,
    const llvm::DenseMap<const llvm::CallInst *, uint64_t> &callOrder) {
  std::vector<llvm::CallInst *> callSites;
  for (const llvm::Use &use : callee.uses()) {
    auto *call = llvm::dyn_cast<llvm::CallInst>(use.getUser());
    if (call != nullptr && call->isCallee(&use)) {
      callSites.push_back(call);
    }
  }
  std::stable_sort(
      callSites.begin(), callSites.end(),
      [&](const llvm::CallInst *lhs, const llvm::CallInst *rhs) {
        return callOrder.lookup(lhs) < callOrder.lookup(rhs);
      });
  return callSites;
}

llvm::AttributeList
filteredAttributeList(llvm::LLVMContext &context,
                      const llvm::AttributeList &oldAttrs,
                      bool stripReturnAttrs,
                      llvm::ArrayRef<unsigned> keptParams) {
  llvm::SmallVector<llvm::AttributeSet, 8> paramAttrs;
  for (unsigned index : keptParams) {
    llvm::AttributeSet attrs = oldAttrs.getParamAttrs(index);
    if (stripReturnAttrs) {
      attrs = attrs.removeAttribute(context, llvm::Attribute::Returned);
    }
    paramAttrs.push_back(attrs);
  }
  return llvm::AttributeList::get(
      context, oldAttrs.getFnAttrs(),
      stripReturnAttrs ? llvm::AttributeSet() : oldAttrs.getRetAttrs(),
      paramAttrs);
}

bool rewriteCandidateFunction(
    llvm::Module &module, llvm::Function &function,
    const std::vector<llvm::CallInst *> &callSites,
    llvm::DenseMap<const llvm::CallInst *, uint64_t> &callOrder,
    DeadInterfaceEliminationSummary &summary) {
  llvm::Type *oldReturn = function.getReturnType();
  auto *oldStruct = llvm::dyn_cast<llvm::StructType>(oldReturn);

  std::vector<unsigned> keptReturnFields;
  bool pruneStructFields = false;
  bool pruneScalarReturn = false;
  llvm::Type *newReturn = oldReturn;
  if (oldStruct != nullptr && oldStruct->getNumElements() >= 1) {
    const unsigned fieldCount = oldStruct->getNumElements();
    std::vector<bool> liveField(fieldCount, false);
    bool conservativeAllLive = false;
    for (llvm::CallInst *call : callSites) {
      for (llvm::User *user : call->users()) {
        auto *extract = llvm::dyn_cast<llvm::ExtractValueInst>(user);
        if (extract == nullptr || extract->getNumIndices() != 1) {
          conservativeAllLive = true;
          break;
        }
        if (!extract->use_empty()) {
          unsigned field = extract->getIndices()[0];
          if (field < fieldCount) {
            liveField[field] = true;
          } else {
            conservativeAllLive = true;
            break;
          }
        }
      }
      if (conservativeAllLive) {
        break;
      }
    }
    if (conservativeAllLive) {
      std::fill(liveField.begin(), liveField.end(), true);
    }
    for (unsigned field = 0; field < fieldCount; ++field) {
      if (liveField[field]) {
        keptReturnFields.push_back(field);
      }
    }
    if (keptReturnFields.size() != fieldCount) {
      pruneStructFields = true;
      if (keptReturnFields.empty()) {
        newReturn = llvm::Type::getVoidTy(module.getContext());
      } else if (keptReturnFields.size() == 1) {
        newReturn = oldStruct->getElementType(keptReturnFields.front());
      } else {
        llvm::SmallVector<llvm::Type *, 8> fieldTypes;
        for (unsigned field : keptReturnFields) {
          fieldTypes.push_back(oldStruct->getElementType(field));
        }
        newReturn = llvm::StructType::get(module.getContext(), fieldTypes);
      }
    }
  } else if (!oldReturn->isVoidTy() && oldStruct == nullptr) {
    bool allUnused = true;
    for (llvm::CallInst *call : callSites) {
      if (!call->use_empty()) {
        allUnused = false;
        break;
      }
    }
    if (allUnused) {
      pruneScalarReturn = true;
      newReturn = llvm::Type::getVoidTy(module.getContext());
    }
  }

  const unsigned oldArgCount = function.arg_size();
  std::vector<bool> liveParam(oldArgCount, false);
  std::vector<unsigned> keptParams;
  for (unsigned index = 0; index < oldArgCount; ++index) {
    liveParam[index] = !function.getArg(index)->use_empty();
    if (liveParam[index]) {
      keptParams.push_back(index);
    }
  }
  if (!pruneStructFields && !pruneScalarReturn &&
      keptParams.size() == oldArgCount) {
    return false;
  }
  if (callSites.size() != function.getNumUses()) {
    return false;
  }

  std::vector<llvm::Type *> newParamTypes;
  newParamTypes.reserve(keptParams.size());
  for (unsigned index : keptParams) {
    newParamTypes.push_back(function.getArg(index)->getType());
  }
  llvm::FunctionType *newType =
      llvm::FunctionType::get(newReturn, newParamTypes, false);

  const bool returnTypeChanged = newReturn != oldReturn;
  llvm::LLVMContext &context = module.getContext();
  llvm::Function *newFunction =
      llvm::Function::Create(newType, function.getLinkage(),
                             function.getAddressSpace());
  newFunction->copyAttributesFrom(&function);
  newFunction->setAttributes(filteredAttributeList(
      context, function.getAttributes(), returnTypeChanged, keptParams));
  newFunction->setCallingConv(function.getCallingConv());
  newFunction->setComdat(function.getComdat());
  function.getParent()->getFunctionList().insert(function.getIterator(),
                                                 newFunction);
  newFunction->takeName(&function);
  newFunction->copyMetadata(&function, 0);
  newFunction->splice(newFunction->end(), &function);

  for (unsigned newIndex = 0; newIndex < keptParams.size(); ++newIndex) {
    llvm::Argument *oldArg = function.getArg(keptParams[newIndex]);
    llvm::Argument *newArg = newFunction->getArg(newIndex);
    if (oldArg->hasName()) {
      newArg->setName(oldArg->getName());
    }
    oldArg->replaceAllUsesWith(newArg);
  }

  if (returnTypeChanged && !newReturn->isVoidTy()) {
    std::vector<llvm::ReturnInst *> returns;
    for (llvm::BasicBlock &block : *newFunction) {
      if (auto *ret = llvm::dyn_cast<llvm::ReturnInst>(block.getTerminator())) {
        returns.push_back(ret);
      }
    }
    for (llvm::ReturnInst *ret : returns) {
      llvm::Value *oldReturnValue = ret->getReturnValue();
      llvm::IRBuilder<> builder(ret);
      llvm::Value *newReturnValue = nullptr;
      if (oldStruct != nullptr && keptReturnFields.size() == 1) {
        newReturnValue = builder.CreateExtractValue(
            oldReturnValue, {keptReturnFields.front()});
      } else if (oldStruct != nullptr &&
                 llvm::isa<llvm::StructType>(newReturn)) {
        newReturnValue = llvm::PoisonValue::get(newReturn);
        for (unsigned newIndex = 0; newIndex < keptReturnFields.size();
             ++newIndex) {
          llvm::Value *fieldValue = builder.CreateExtractValue(
              oldReturnValue, {keptReturnFields[newIndex]});
          newReturnValue =
              builder.CreateInsertValue(newReturnValue, fieldValue, {newIndex});
        }
      }
      if (newReturnValue == nullptr) {
        continue;
      }
      llvm::ReturnInst *newRet = builder.CreateRet(newReturnValue);
      newRet->copyMetadata(*ret);
      ret->eraseFromParent();
    }
  }
  if (returnTypeChanged && newReturn->isVoidTy()) {
    std::vector<llvm::ReturnInst *> returns;
    for (llvm::BasicBlock &block : *newFunction) {
      if (auto *ret = llvm::dyn_cast<llvm::ReturnInst>(block.getTerminator())) {
        returns.push_back(ret);
      }
    }
    for (llvm::ReturnInst *ret : returns) {
      llvm::IRBuilder<> builder(ret);
      llvm::ReturnInst *newRet = builder.CreateRetVoid();
      newRet->copyMetadata(*ret);
      ret->eraseFromParent();
    }
  }

  for (llvm::CallInst *call : callSites) {
    std::vector<llvm::Value *> newArgs;
    newArgs.reserve(keptParams.size());
    for (unsigned index : keptParams) {
      newArgs.push_back(call->getArgOperand(index));
    }
    llvm::AttributeList newCallAttrs = filteredAttributeList(
        context, call->getAttributes(), returnTypeChanged, keptParams);
    llvm::CallInst *newCall =
        llvm::CallInst::Create(newFunction, newArgs, "", call);
    callOrder[newCall] = callOrder.lookup(call);
    newCall->setAttributes(newCallAttrs);
    newCall->setCallingConv(call->getCallingConv());
    newCall->setTailCallKind(call->getTailCallKind());
    newCall->setDebugLoc(call->getDebugLoc());
    newCall->copyMetadata(*call);

    if (!returnTypeChanged) {
      call->replaceAllUsesWith(newCall);
      call->eraseFromParent();
      continue;
    }
    if (oldStruct == nullptr) {
      // Scalar/vector return became void: analysis guarantees no users.
      call->eraseFromParent();
      continue;
    }
    llvm::SmallVector<llvm::ExtractValueInst *, 8> extracts;
    for (llvm::User *user : call->users()) {
      if (auto *extract = llvm::dyn_cast<llvm::ExtractValueInst>(user)) {
        extracts.push_back(extract);
      }
    }
    for (llvm::ExtractValueInst *extract : extracts) {
      assert(extract->getNumIndices() == 1 &&
             "multi-index extract must force conservativeAllLive");
      unsigned oldIndex = extract->getIndices().front();
      auto position =
          std::find(keptReturnFields.begin(), keptReturnFields.end(), oldIndex);
      if (position == keptReturnFields.end()) {
        extract->eraseFromParent();
        continue;
      }
      if (keptReturnFields.size() == 1) {
        extract->replaceAllUsesWith(newCall);
        extract->eraseFromParent();
        continue;
      }
      if (!newReturn->isStructTy()) {
        extract->replaceAllUsesWith(newCall);
        extract->eraseFromParent();
        continue;
      }
      unsigned newIndex =
          static_cast<unsigned>(position - keptReturnFields.begin());
      llvm::IRBuilder<> builder(extract);
      llvm::Value *newExtract =
          builder.CreateExtractValue(newCall, {newIndex}, extract->getName());
      if (auto *newExtractInst =
              llvm::dyn_cast<llvm::ExtractValueInst>(newExtract)) {
        newExtractInst->copyMetadata(*extract);
      }
      extract->replaceAllUsesWith(newExtract);
      extract->eraseFromParent();
    }
    call->eraseFromParent();
  }

  if (!function.use_empty()) {
    return false;
  }
  assert(function.use_empty());
  function.eraseFromParent();

  summary.FunctionsRewritten += 1;
  if (pruneStructFields) {
    summary.DeadReturnFieldsRemoved +=
        oldStruct->getNumElements() - keptReturnFields.size();
  }
  if (pruneScalarReturn) {
    summary.DeadScalarReturnsRemoved += 1;
  }
  summary.DeadParamsRemoved += oldArgCount - keptParams.size();
  return true;
}

} // namespace

DeadInterfaceEliminationSummary runDeadInterfaceElimination(
    llvm::Module &module, const DeadInterfaceEliminationOptions &options,
    const std::function<void(llvm::Module &)> &simplifyCallback) {
  DeadInterfaceEliminationSummary summary;
  if (options.Sound) {
    return summary;
  }
  for (unsigned round = 0; round < options.MaxRounds; ++round) {
    ++summary.Rounds;
    bool changed = false;
    llvm::DenseMap<const llvm::CallInst *, uint64_t> callOrder;
    uint64_t nextCallOrder = 0;
    for (llvm::Function &function : module) {
      for (llvm::Instruction &inst : llvm::instructions(function)) {
        if (auto *call = llvm::dyn_cast<llvm::CallInst>(&inst)) {
          callOrder[call] = nextCallOrder++;
        }
      }
    }
    std::vector<llvm::Function *> orderedFunctions;
    orderedFunctions.reserve(module.size());
    for (llvm::Function &function : module) {
      orderedFunctions.push_back(&function);
    }
    for (llvm::Function *function : orderedFunctions) {
      if (function->getParent() == nullptr ||
          !isEligibleCallee(*function, options)) {
        continue;
      }
      std::vector<llvm::CallInst *> callSites =
          collectCallSitesStable(*function, callOrder);
      if (callSites.empty()) {
        continue;
      }
      changed |= rewriteCandidateFunction(module, *function, callSites,
                                          callOrder, summary);
    }
    if (!changed) {
      break;
    }
    if (simplifyCallback) {
      simplifyCallback(module);
    }
  }
  return summary;
}

} // namespace notdec::bin2llvm
