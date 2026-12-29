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

// A musttail call requires the caller and callee signatures (return type and
// parameter types/count) to match, so a function containing one must not have
// its signature rewritten. Changing its return type would emit invalid IR
// such as `musttail call i64 ...; ret void`.
bool functionContainsMustTailCall(const llvm::Function &function) {
  for (const llvm::Instruction &inst : llvm::instructions(function)) {
    const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call != nullptr && call->isMustTailCall()) {
      return true;
    }
  }
  return false;
}

llvm::ConstantInt *metadataConstantInt(llvm::Metadata *operand) {
  auto *constant =
      llvm::dyn_cast_or_null<llvm::ConstantAsMetadata>(operand);
  if (constant == nullptr) {
    return nullptr;
  }
  return llvm::dyn_cast_or_null<llvm::ConstantInt>(constant->getValue());
}

bool moduleHasValueCarryingRegisterUnit(const llvm::Module &module,
                                        llvm::StringRef name) {
  for (const llvm::GlobalVariable &global : module.globals()) {
    if (global.getMetadata("notdec.register") == nullptr) {
      continue;
    }
    if (unitName(global) != name) {
      continue;
    }
    return isValueCarryingRegisterName(name);
  }
  return false;
}

// A single-scalar-return internal function is safe to trim to void only when
// its return slot is a non-ABI register unit (e.g. Tier-2 R9/R10). Any missing
// ABI output set, malformed metadata, non-integer return type, unknown unit,
// or an ABI output register (compared case-insensitively) stays conservative
// and returns false.
bool isNonAbiSingleScalarReturn(
    const llvm::Function &function,
    const DeadInterfaceEliminationOptions &options) {
  if (options.Sound || options.AbiOutputRegisters == nullptr ||
      options.AbiOutputRegisters->empty()) {
    return false;
  }
  llvm::Type *retTy = function.getReturnType();
  if (!retTy->isIntegerTy()) {
    return false;
  }
  llvm::MDNode *returnsMd = function.getMetadata("notdec.register.returns");
  if (returnsMd == nullptr || returnsMd->getNumOperands() != 1) {
    return false;
  }
  auto *entry =
      llvm::dyn_cast_or_null<llvm::MDNode>(returnsMd->getOperand(0));
  if (entry == nullptr || entry->getNumOperands() != 5) {
    return false;
  }
  llvm::ConstantInt *fieldIndex =
      metadataConstantInt(entry->getOperand(0));
  if (fieldIndex == nullptr || fieldIndex->getBitWidth() != 32 ||
      fieldIndex->getZExtValue() != 0) {
    return false;
  }
  // RegisterSignatureRewrite writes static_cast<unsigned>(slot.Kind) as the
  // second field; NativeSignatureSlotKind::IntegerRegister is 0.
  llvm::ConstantInt *slotKind = metadataConstantInt(entry->getOperand(1));
  if (slotKind == nullptr || slotKind->getBitWidth() != 32 ||
      slotKind->getZExtValue() !=
          static_cast<uint64_t>(
              NativeSignatureSlotKind::IntegerRegister)) {
    return false;
  }
  auto *unitName =
      llvm::dyn_cast_or_null<llvm::MDString>(entry->getOperand(2));
  if (unitName == nullptr || unitName->getString().empty()) {
    return false;
  }
  llvm::ConstantInt *offsetBits =
      metadataConstantInt(entry->getOperand(3));
  if (offsetBits == nullptr || offsetBits->getBitWidth() != 32 ||
      offsetBits->getSExtValue() < 0) {
    return false;
  }
  llvm::ConstantInt *sizeBits =
      metadataConstantInt(entry->getOperand(4));
  if (sizeBits == nullptr || sizeBits->getBitWidth() != 32 ||
      sizeBits->getSExtValue() <= 0 ||
      static_cast<uint64_t>(sizeBits->getZExtValue()) >
          retTy->getIntegerBitWidth()) {
    return false;
  }
  const llvm::StringRef unitNameStr = unitName->getString();
  const std::string canonicalUnitName = unitNameStr.upper();
  for (const std::string &abiOutput : *options.AbiOutputRegisters) {
    if (llvm::StringRef(abiOutput).upper() == canonicalUnitName) {
      return false;
    }
  }
  const llvm::Module *module = function.getParent();
  if (module == nullptr ||
      !moduleHasValueCarryingRegisterUnit(*module, unitNameStr)) {
    return false;
  }
  return true;
}

llvm::MDNode *
remapRegisterInterfaceMetadata(llvm::LLVMContext &context,
                               llvm::MDNode *oldMd,
                               llvm::ArrayRef<unsigned> keptOldIndices) {
  if (oldMd == nullptr) {
    return nullptr;
  }
  llvm::DenseMap<unsigned, unsigned> newIndexByOldIndex;
  for (unsigned newIndex = 0; newIndex < keptOldIndices.size(); ++newIndex) {
    newIndexByOldIndex.try_emplace(keptOldIndices[newIndex], newIndex);
  }
  llvm::SmallVector<llvm::Metadata *, 8> newEntries;
  for (llvm::Metadata *operand : oldMd->operands()) {
    auto *entry = llvm::dyn_cast_or_null<llvm::MDNode>(operand);
    if (entry == nullptr || entry->getNumOperands() == 0) {
      continue;
    }
    auto *indexConstant =
        llvm::dyn_cast_or_null<llvm::ConstantAsMetadata>(entry->getOperand(0));
    auto *indexInteger =
        indexConstant == nullptr
            ? nullptr
            : llvm::dyn_cast_or_null<llvm::ConstantInt>(
                  indexConstant->getValue());
    if (indexInteger == nullptr) {
      continue;
    }
    unsigned oldIndex =
        static_cast<unsigned>(indexInteger->getZExtValue());
    auto position = newIndexByOldIndex.find(oldIndex);
    if (position == newIndexByOldIndex.end()) {
      continue;
    }
    llvm::SmallVector<llvm::Metadata *, 8> fields;
    fields.push_back(llvm::ConstantAsMetadata::get(
        llvm::ConstantInt::get(llvm::Type::getInt32Ty(context),
                               position->second)));
    for (unsigned index = 1; index < entry->getNumOperands(); ++index) {
      fields.push_back(entry->getOperand(index).get());
    }
    newEntries.push_back(llvm::MDNode::get(context, fields));
  }
  if (newEntries.empty()) {
    return nullptr;
  }
  return llvm::MDNode::get(context, newEntries);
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

constexpr unsigned kExtractUseTraceBudget = 512;

// Trace the transitive uses of an ExtractValueInst inside the caller function
// to determine whether the extracted field is observed or only forwarded back
// into the caller's own struct return (possibly through PHI/Select/InsertValue
// forwarding chains and mutual recursion).
void analyzeExtractUses(
    const llvm::Function *sourceFunction, unsigned sourceField,
    llvm::ExtractValueInst *rootExtract,
    const llvm::Function *callerFunction,
    const llvm::DenseSet<const llvm::Function *> &eligibleStructFunctions,
    const std::function<void(const llvm::Function *, unsigned)> &markLive,
    const std::function<void(const llvm::Function *, unsigned,
                             const llvm::Function *, unsigned)> &addDependency) {
  struct TraceState {
    const llvm::Value *Value;
    std::optional<unsigned> StructField;
  };
  const llvm::Type *callerReturnType = callerFunction->getReturnType();
  const bool callerIsEligibleStruct =
      eligibleStructFunctions.contains(callerFunction);
  std::set<std::pair<const llvm::Value *, int>> visited;
  std::vector<TraceState> worklist;
  worklist.push_back({rootExtract, std::nullopt});
  bool conservativeLive = false;
  while (!worklist.empty() && !conservativeLive) {
    TraceState state = worklist.back();
    worklist.pop_back();
    const int fieldKey = state.StructField.has_value()
                             ? static_cast<int>(*state.StructField)
                             : -1;
    if (!visited.insert({state.Value, fieldKey}).second) {
      continue;
    }
    if (visited.size() > kExtractUseTraceBudget) {
      conservativeLive = true;
      break;
    }
    if (!state.StructField.has_value()) {
      // Scalar tracking: the value originally extracted from (source, field).
      for (const llvm::Use &use : state.Value->uses()) {
        const llvm::User *user = use.getUser();
        if (llvm::isa<llvm::PHINode>(user)) {
          worklist.push_back({user, std::nullopt});
          continue;
        }
        if (llvm::isa<llvm::SelectInst>(user)) {
          if (use.getOperandNo() == 1 || use.getOperandNo() == 2) {
            worklist.push_back({user, std::nullopt});
          } else {
            conservativeLive = true;
            break;
          }
          continue;
        }
        if (const auto *insert = llvm::dyn_cast<llvm::InsertValueInst>(user)) {
          if (callerIsEligibleStruct && insert->getType() == callerReturnType &&
              insert->getNumIndices() == 1 && use.getOperandNo() == 1) {
            worklist.push_back({insert, insert->getIndices()[0]});
          } else {
            conservativeLive = true;
            break;
          }
          continue;
        }
        conservativeLive = true;
        break;
      }
      continue;
    }
    // Struct-field tracking: the value is a struct of callerReturnType carrying
    // (sourceFunction, sourceField) in one of its fields.
    const unsigned carriedField = *state.StructField;
    for (const llvm::Use &use : state.Value->uses()) {
      const llvm::User *user = use.getUser();
      if (llvm::isa<llvm::ReturnInst>(user)) {
        addDependency(callerFunction, carriedField, sourceFunction,
                      sourceField);
        continue;
      }
      if (const auto *insert = llvm::dyn_cast<llvm::InsertValueInst>(user)) {
        if (insert->getType() == callerReturnType &&
            insert->getNumIndices() == 1 && use.getOperandNo() == 0) {
          if (insert->getIndices()[0] != carriedField) {
            worklist.push_back({insert, carriedField});
          }
          // Same index overwrites (kills) the carried field.
        } else {
          conservativeLive = true;
          break;
        }
        continue;
      }
      if (const auto *extract = llvm::dyn_cast<llvm::ExtractValueInst>(user)) {
        if (extract->getNumIndices() != 1) {
          conservativeLive = true;
          break;
        }
        if (extract->getIndices()[0] == carriedField) {
          worklist.push_back({extract, std::nullopt});
        }
        // Extracting a different field does not observe carriedField.
        continue;
      }
      if (const auto *phi = llvm::dyn_cast<llvm::PHINode>(user)) {
        if (phi->getType() == callerReturnType) {
          worklist.push_back({phi, carriedField});
        } else {
          conservativeLive = true;
          break;
        }
        continue;
      }
      if (const auto *select = llvm::dyn_cast<llvm::SelectInst>(user)) {
        if (select->getType() == callerReturnType &&
            (use.getOperandNo() == 1 || use.getOperandNo() == 2)) {
          worklist.push_back({select, carriedField});
        } else {
          conservativeLive = true;
          break;
        }
        continue;
      }
      conservativeLive = true;
      break;
    }
  }
  if (conservativeLive) {
    markLive(sourceFunction, sourceField);
  }
}

bool isDeadValueInstruction(const llvm::Instruction &inst) {
  return llvm::isa<llvm::PHINode>(inst) ||
         llvm::isa<llvm::InsertValueInst>(inst) ||
         llvm::isa<llvm::ExtractValueInst>(inst) ||
         llvm::isa<llvm::SelectInst>(inst);
}

// Remove pure value-carrying instructions that became dead after interface
// pruning, including closed dead cycles (e.g. a PHI self-cycle) that
// RecursivelyDeleteTriviallyDeadInstructions cannot erase. This keeps the
// rewritten IR free of leftover poison even without a simplify callback.
void eraseDeadValueRegions(llvm::Function &function) {
  llvm::SmallVector<llvm::Instruction *, 32> liveWorklist;
  while (true) {
    llvm::SmallPtrSet<llvm::Instruction *, 32> live;
    liveWorklist.clear();
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      if (!isDeadValueInstruction(inst)) {
        if (live.insert(&inst).second) {
          liveWorklist.push_back(&inst);
        }
      }
    }
    while (!liveWorklist.empty()) {
      llvm::Instruction *inst = liveWorklist.pop_back_val();
      for (llvm::Value *operand : inst->operands()) {
        auto *operandInst = llvm::dyn_cast<llvm::Instruction>(operand);
        if (operandInst == nullptr || !isDeadValueInstruction(*operandInst)) {
          continue;
        }
        if (live.insert(operandInst).second) {
          liveWorklist.push_back(operandInst);
        }
      }
    }
    llvm::SmallVector<llvm::Instruction *, 16> dead;
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      if (isDeadValueInstruction(inst) && !live.contains(&inst)) {
        dead.push_back(&inst);
      }
    }
    if (dead.empty()) {
      break;
    }
    bool erasedAny = true;
    while (erasedAny) {
      erasedAny = false;
      for (size_t index = 0; index < dead.size();) {
        llvm::Instruction *inst = dead[index];
        if (inst->use_empty()) {
          inst->eraseFromParent();
          dead[index] = dead.back();
          dead.pop_back();
          erasedAny = true;
        } else {
          ++index;
        }
      }
    }
    if (!dead.empty()) {
      for (llvm::Instruction *inst : dead) {
        if (!inst->use_empty()) {
          inst->replaceAllUsesWith(llvm::PoisonValue::get(inst->getType()));
        }
      }
      for (llvm::Instruction *inst : dead) {
        inst->eraseFromParent();
      }
    }
  }
}

llvm::Value *extractReturnFieldValue(llvm::IRBuilder<> &builder,
                                     llvm::Value *aggregate,
                                     unsigned field) {
  llvm::Value *current = aggregate;
  llvm::SmallPtrSet<llvm::Value *, 8> visited;
  while (llvm::InsertValueInst *insert =
             llvm::dyn_cast<llvm::InsertValueInst>(current)) {
    if (!visited.insert(insert).second || insert->getNumIndices() != 1) {
      break;
    }
    if (insert->getIndices()[0] == field) {
      return insert->getInsertedValueOperand();
    }
    current = insert->getAggregateOperand();
  }
  return builder.CreateExtractValue(current, {field});
}

bool rewriteCandidateFunction(
    llvm::Module &module, llvm::Function &function,
    const std::vector<llvm::CallInst *> &callSites,
    const std::vector<bool> &liveReturnFields,
    llvm::DenseMap<const llvm::CallInst *, uint64_t> &callOrder,
    const DeadInterfaceEliminationOptions &options,
    DeadInterfaceEliminationSummary &summary) {
  if (functionContainsMustTailCall(function)) {
    return false;
  }
  llvm::Type *oldReturn = function.getReturnType();
  auto *oldStruct = llvm::dyn_cast<llvm::StructType>(oldReturn);

  bool allCallSitesUnused = true;
  for (const llvm::CallInst *call : callSites) {
    if (!call->use_empty()) {
      allCallSitesUnused = false;
      break;
    }
  }
  const bool pruneNonAbiScalarReturn =
      !callSites.empty() && allCallSitesUnused &&
      isNonAbiSingleScalarReturn(function, options);

  std::vector<unsigned> keptReturnFields;
  bool pruneStructFields = false;
  llvm::Type *newReturn = oldReturn;
  if (oldStruct != nullptr && oldStruct->getNumElements() >= 1) {
    const unsigned fieldCount = oldStruct->getNumElements();
    std::vector<bool> liveField(fieldCount, true);
    if (liveReturnFields.size() == fieldCount) {
      liveField = liveReturnFields;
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
  } else if (pruneNonAbiScalarReturn) {
    newReturn = llvm::Type::getVoidTy(module.getContext());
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
  if (!pruneStructFields && !pruneNonAbiScalarReturn &&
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
  if (returnTypeChanged) {
    newFunction->setMetadata(
        "notdec.register.returns",
        remapRegisterInterfaceMetadata(
            context, function.getMetadata("notdec.register.returns"),
            keptReturnFields));
  }
  if (keptParams.size() != oldArgCount) {
    newFunction->setMetadata(
        "notdec.register.params",
        remapRegisterInterfaceMetadata(
            context, function.getMetadata("notdec.register.params"),
            keptParams));
  }
  newFunction->splice(newFunction->end(), &function);

  for (unsigned newIndex = 0; newIndex < keptParams.size(); ++newIndex) {
    llvm::Argument *oldArg = function.getArg(keptParams[newIndex]);
    llvm::Argument *newArg = newFunction->getArg(newIndex);
    if (oldArg->hasName()) {
      newArg->setName(oldArg->getName());
    }
    oldArg->replaceAllUsesWith(newArg);
  }

  llvm::SmallPtrSet<llvm::Function *, 8> functionsNeedingDeadCleanup;
  if (returnTypeChanged) {
    functionsNeedingDeadCleanup.insert(newFunction);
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
        newReturnValue = extractReturnFieldValue(
            builder, oldReturnValue, keptReturnFields.front());
      } else if (oldStruct != nullptr &&
                 llvm::isa<llvm::StructType>(newReturn)) {
        newReturnValue = llvm::PoisonValue::get(newReturn);
        for (unsigned newIndex = 0; newIndex < keptReturnFields.size();
             ++newIndex) {
          llvm::Value *fieldValue = extractReturnFieldValue(
              builder, oldReturnValue, keptReturnFields[newIndex]);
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
      if (oldReturnValue != nullptr) {
        llvm::RecursivelyDeleteTriviallyDeadInstructions(oldReturnValue);
      }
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
      llvm::Value *oldReturnValue = ret->getReturnValue();
      llvm::IRBuilder<> builder(ret);
      llvm::ReturnInst *newRet = builder.CreateRetVoid();
      newRet->copyMetadata(*ret);
      ret->eraseFromParent();
      if (oldReturnValue != nullptr) {
        llvm::RecursivelyDeleteTriviallyDeadInstructions(oldReturnValue);
      }
    }
  }

  for (llvm::CallInst *call : callSites) {
    llvm::Function *callerFunction = call->getFunction();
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
    llvm::SmallVector<llvm::ExtractValueInst *, 8> extracts;
    for (llvm::User *user : call->users()) {
      if (auto *extract = llvm::dyn_cast<llvm::ExtractValueInst>(user)) {
        extracts.push_back(extract);
      }
    }
    for (llvm::ExtractValueInst *extract : extracts) {
      assert(extract->getNumIndices() == 1 &&
             "multi-index extract must force conservative liveness");
      unsigned oldIndex = extract->getIndices().front();
      auto position =
          std::find(keptReturnFields.begin(), keptReturnFields.end(), oldIndex);
      if (position == keptReturnFields.end()) {
        if (!extract->use_empty()) {
          extract->replaceAllUsesWith(
              llvm::PoisonValue::get(extract->getType()));
          if (callerFunction != nullptr) {
            functionsNeedingDeadCleanup.insert(callerFunction);
          }
        }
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
    assert(call->use_empty() &&
           "rewritten call must have no remaining users");
    call->eraseFromParent();
  }

  for (llvm::Function *touched : functionsNeedingDeadCleanup) {
    if (touched != nullptr && touched != &function &&
        touched->getParent() != nullptr) {
      eraseDeadValueRegions(*touched);
    }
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
  } else if (pruneNonAbiScalarReturn) {
    summary.DeadScalarReturnsRemoved += 1;
  }
  summary.DeadParamsRemoved += oldArgCount - keptParams.size();
  return true;
}

struct DeadInterfaceCandidate {
  llvm::Function *Function = nullptr;
  std::vector<llvm::CallInst *> CallSites;
};

// Least-fixed-point global liveness for struct return fields. A field is live
// only if some call site eventually observes it outside the closed forwarding
// graph of eligible struct-returning functions; self/mutual recursive feedback
// loops do not seed liveness on their own.
std::vector<std::vector<bool>> computeReturnFieldLiveness(
    const std::vector<DeadInterfaceCandidate> &candidates) {
  std::vector<std::vector<bool>> liveFields(candidates.size());
  llvm::DenseMap<const llvm::Function *, unsigned> candidateIndex;
  llvm::DenseSet<const llvm::Function *> eligibleStructFunctions;
  for (unsigned index = 0; index < candidates.size(); ++index) {
    const llvm::Function *function = candidates[index].Function;
    candidateIndex[function] = index;
    auto *structType =
        llvm::dyn_cast<llvm::StructType>(function->getReturnType());
    if (structType != nullptr && structType->getNumElements() >= 1) {
      liveFields[index].assign(structType->getNumElements(), false);
      eligibleStructFunctions.insert(function);
    }
  }
  llvm::DenseMap<
      const llvm::Function *,
      std::vector<std::vector<std::pair<const llvm::Function *, unsigned>>>>
      dependents;
  for (unsigned index = 0; index < candidates.size(); ++index) {
    const llvm::Function *function = candidates[index].Function;
    if (eligibleStructFunctions.contains(function)) {
      dependents[function].resize(liveFields[index].size());
    }
  }
  std::vector<std::pair<const llvm::Function *, unsigned>> liveWorklist;
  auto markLive = [&](const llvm::Function *function, unsigned field) {
    auto indexIt = candidateIndex.find(function);
    if (indexIt == candidateIndex.end()) {
      return;
    }
    std::vector<bool> &fields = liveFields[indexIt->second];
    if (field >= fields.size() || fields[field]) {
      return;
    }
    fields[field] = true;
    liveWorklist.push_back({function, field});
  };
  auto addDependency = [&](const llvm::Function *dependentFunction,
                           unsigned dependentField,
                           const llvm::Function *sourceFunction,
                           unsigned sourceField) {
    auto dependentIt = dependents.find(dependentFunction);
    if (dependentIt == dependents.end() ||
        dependentField >= dependentIt->second.size()) {
      markLive(sourceFunction, sourceField);
      return;
    }
    dependentIt->second[dependentField].push_back(
        {sourceFunction, sourceField});
  };
  for (unsigned index = 0; index < candidates.size(); ++index) {
    const llvm::Function *sourceFunction = candidates[index].Function;
    if (!eligibleStructFunctions.contains(sourceFunction)) {
      continue;
    }
    const unsigned fieldCount = liveFields[index].size();
    for (llvm::CallInst *call : candidates[index].CallSites) {
      const llvm::Function *callerFunction = call->getFunction();
      if (callerFunction == nullptr) {
        for (unsigned field = 0; field < fieldCount; ++field) {
          markLive(sourceFunction, field);
        }
        continue;
      }
      for (llvm::User *user : call->users()) {
        auto *extract = llvm::dyn_cast<llvm::ExtractValueInst>(user);
        if (extract == nullptr || extract->getNumIndices() != 1) {
          // Any non-single-index-ExtractValueInst user (including a direct
          // `ret %call`) keeps every return field conservatively live:
          // rewriteCandidateFunction only handles single-index extract users,
          // so pruning such a field would otherwise crash
          // call->eraseFromParent() or leave poison in an unrewritten caller
          // regardless of module function order.
          for (unsigned field = 0; field < fieldCount; ++field) {
            markLive(sourceFunction, field);
          }
          continue;
        }
        const unsigned extractedField = extract->getIndices()[0];
        if (extractedField >= fieldCount) {
          for (unsigned field = 0; field < fieldCount; ++field) {
            markLive(sourceFunction, field);
          }
          continue;
        }
        if (extract->use_empty()) {
          continue;
        }
        analyzeExtractUses(sourceFunction, extractedField, extract,
                           callerFunction, eligibleStructFunctions, markLive,
                           addDependency);
      }
    }
  }
  while (!liveWorklist.empty()) {
    auto entry = liveWorklist.back();
    liveWorklist.pop_back();
    auto dependentIt = dependents.find(entry.first);
    if (dependentIt == dependents.end() ||
        entry.second >= dependentIt->second.size()) {
      continue;
    }
    for (const auto &dependency : dependentIt->second[entry.second]) {
      markLive(dependency.first, dependency.second);
    }
  }
  return liveFields;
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
    std::vector<DeadInterfaceCandidate> candidates;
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
      DeadInterfaceCandidate candidate;
      candidate.Function = function;
      candidate.CallSites = std::move(callSites);
      candidates.push_back(std::move(candidate));
    }
    std::vector<std::vector<bool>> liveFields =
        computeReturnFieldLiveness(candidates);
    for (unsigned index = 0; index < candidates.size(); ++index) {
      llvm::Function *function = candidates[index].Function;
      if (function->getParent() == nullptr) {
        continue;
      }
      if (!isEligibleCallee(*function, options)) {
        continue;
      }
      // Re-collect call sites right before rewriting: an earlier candidate in
      // this round may have rewritten or erased some of the pre-round call
      // sites, so candidates[index].CallSites can be stale.
      std::vector<llvm::CallInst *> callSites =
          collectCallSitesStable(*function, callOrder);
      if (callSites.empty()) {
        continue;
      }
      changed |= rewriteCandidateFunction(module, *function, callSites,
                                          liveFields[index], callOrder, options,
                                          summary);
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
