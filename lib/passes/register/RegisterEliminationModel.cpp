#include "RegisterEliminationInternal.h"

#include "notdec-bin2llvm/intrinsics/NativeRegisterBoundary.h"
#include "notdec-bin2llvm/intrinsics/NativeSysRegIntrinsic.h"

#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/CFG.h"

namespace notdec::bin2llvm {

const CallArgStoreBinding *
bindingForIndex(const std::vector<CallArgStoreBinding> &bindings,
                unsigned index) {
  auto it = std::find_if(bindings.begin(), bindings.end(),
                         [&](const CallArgStoreBinding &binding) {
                           return binding.Index == index;
                         });
  return it == bindings.end() ? nullptr : &*it;
}

bool sameStackSignatureSlot(const NativeSignatureSlot &lhs,
                            const NativeSignatureSlot &rhs);

const NativeExternalPrototypeMap &
externalPrototypesForState(const SignatureRewriteState &state) {
  if (state.ExternalPrototypes != nullptr) {
    return *state.ExternalPrototypes;
  }
  return defaultNativeExternalPrototypes();
}

const NativeExternalCallShape *
externalCallsiteShapeForCall(const SignatureRewriteState &state,
                             const llvm::CallBase &call) {
  if (state.ExternalCallsiteShapes == nullptr) {
    return nullptr;
  }
  auto it = state.ExternalCallsiteShapes->find(&call);
  return it == state.ExternalCallsiteShapes->end() ? nullptr : &it->second;
}

void attachUnknownValueMetadata(llvm::Value *value, llvm::StringRef reason,
                                llvm::StringRef functionName ,
                                llvm::StringRef calleeName ,
                                llvm::StringRef registerName ,
                                llvm::StringRef kind ,
                                llvm::StringRef detail ) {
  auto *inst = llvm::dyn_cast_or_null<llvm::Instruction>(value);
  if (inst == nullptr) {
    return;
  }
  llvm::LLVMContext &context = inst->getContext();
  std::vector<llvm::Metadata *> fields;
  fields.push_back(llvm::MDString::get(context, "reason=" + reason.str()));
  if (!functionName.empty()) {
    fields.push_back(
        llvm::MDString::get(context, "function=" + functionName.str()));
  }
  if (!calleeName.empty()) {
    fields.push_back(
        llvm::MDString::get(context, "callee=" + calleeName.str()));
  }
  if (!registerName.empty()) {
    fields.push_back(
        llvm::MDString::get(context, "register=" + registerName.str()));
  }
  if (!kind.empty()) {
    fields.push_back(llvm::MDString::get(context, "kind=" + kind.str()));
  }
  if (!detail.empty()) {
    fields.push_back(llvm::MDString::get(context, "detail=" + detail.str()));
  }
  inst->setMetadata("notdec.unknown.source",
                    llvm::MDNode::get(context, fields));
}

llvm::Value *unknownValueBefore(llvm::Instruction &insertBefore,
                                llvm::Type *type, llvm::Twine name) {
  llvm::IRBuilder<> builder(&insertBefore);
  return unknownValueAt(builder, type, name);
}

void attachAbiUndefinedValueMetadata(llvm::Value *value,
                                     llvm::StringRef functionName,
                                     llvm::StringRef calleeName,
                                     llvm::StringRef registerName,
                                     unsigned slotBits, unsigned unitBits,
                                     llvm::StringRef abiKind) {
  auto *inst = llvm::dyn_cast_or_null<llvm::Instruction>(value);
  if (inst == nullptr) {
    return;
  }
  llvm::LLVMContext &context = inst->getContext();
  std::string detail = "slot_bits=" + std::to_string(slotBits) +
                       ",unit_bits=" + std::to_string(unitBits) +
                       ",abi=" + abiKind.str();
  std::vector<llvm::Metadata *> source{
      llvm::MDString::get(context, "reason=abi_undefined_bits"),
      llvm::MDString::get(context, "function=" + functionName.str()),
      llvm::MDString::get(context, "callee=" + calleeName.str()),
      llvm::MDString::get(context, "register=" + registerName.str()),
      llvm::MDString::get(context, "kind=abi_undefined"),
      llvm::MDString::get(context, "detail=" + detail),
  };
  inst->setMetadata("notdec.unknown.source",
                    llvm::MDNode::get(context, source));
  // 单独的标记元数据：指标和审计先用它分流（不看 reason 字符串），也方便在
  // 产物里 grep "!notdec.abi_undefined" 直接盘点这批值。
  std::vector<llvm::Metadata *> marker{
      llvm::MDString::get(context, "register=" + registerName.str()),
      llvm::MDString::get(context, "callee=" + calleeName.str()),
      llvm::MDString::get(context, detail),
  };
  inst->setMetadata("notdec.abi_undefined", llvm::MDNode::get(context, marker));
}

bool isAbiUndefinedValue(const llvm::Instruction &inst) {
  return inst.getMetadata("notdec.abi_undefined") != nullptr;
}

llvm::Function *getOrInsertVarArgUnknownHelper(llvm::Module &module,
                                               llvm::Type *type) {
  std::string name = "notdec.register.vararg_unknown." + llvmTypeName(type);
  llvm::FunctionType *functionType = llvm::FunctionType::get(type, {}, false);
  return llvm::cast<llvm::Function>(
      module.getOrInsertFunction(name, functionType).getCallee());
}

void attachZeroDemandedBitsMetadata(llvm::Instruction &instruction,
                                     unsigned operandIndex,
                                     llvm::Value &original) {
  llvm::LLVMContext &context = instruction.getContext();
  std::vector<llvm::Metadata *> entries;
  if (llvm::MDNode *existing = instruction.getMetadata(
          "notdec.register.summary_ssa.zero_demanded_bits")) {
    for (const llvm::MDOperand &operand : existing->operands()) {
      if (llvm::Metadata *metadata = operand.get()) {
        entries.push_back(metadata);
      }
    }
  }

  // Poison cannot carry metadata.  Mark the user instruction instead so a
  // zero-demanded operand can be traced without changing the operand type.
  std::vector<llvm::Metadata *> fields = {
      llvm::MDString::get(context, "operand=" + std::to_string(operandIndex)),
      llvm::MDString::get(context,
                          "original_type=" + llvmTypeName(original.getType())),
      llvm::MDString::get(context, "replacement=poison"),
  };
  if (original.hasName()) {
    fields.push_back(llvm::MDString::get(
        context, "original_name=" + original.getName().str()));
  }
  if (auto *originalInst = llvm::dyn_cast<llvm::Instruction>(&original)) {
    fields.push_back(
        llvm::MDString::get(context, std::string("original_opcode=") +
                                         originalInst->getOpcodeName()));
  }

  entries.push_back(llvm::MDNode::get(context, fields));
  instruction.setMetadata("notdec.register.summary_ssa.zero_demanded_bits",
                          llvm::MDNode::get(context, entries));
}

const KnownExternalPrototype *
knownExternalPrototype(const NativeExternalPrototypeMap &prototypes,
                       llvm::StringRef name) {
  return lookupNativeExternalPrototype(prototypes, name);
}

bool isNotDecOpaqueUnknownName(llvm::StringRef name) {
  return name.starts_with("notdec.unknown.");
}

bool isKnownNoReturnExternal(const llvm::Function &function,
                             const NativeExternalPrototypeMap &prototypes) {
  if (!function.isDeclaration()) {
    return false;
  }
  if (function.hasFnAttribute(llvm::Attribute::NoReturn)) {
    return true;
  }
  const KnownExternalPrototype *known =
      knownExternalPrototype(prototypes, function.getName());
  return known != nullptr && known->NoReturn;
}

bool isKnownExternalFunction(const llvm::Function &function,
                             const NativeExternalPrototypeMap &prototypes) {
  return knownExternalPrototype(prototypes, function.getName()) != nullptr;
}

bool isUnknownExternalFunction(const llvm::Function &function,
                               const NativeExternalPrototypeMap &prototypes) {
  // notdec.register.* 是内置 intrinsic 命名空间（外加历史前缀），不是"未知外部
  // 函数"：寄存器影响由各自的语义表达，不能按未知外部调用来处理。
  return function.isDeclaration() && !function.isIntrinsic() &&
         !function.getName().starts_with("notdec.register.") &&
         !isNativeRegisterBoundaryName(function.getName()) &&
         !isNotDecOpaqueUnknownName(function.getName()) &&
         !isNativeRegisterValueRangeName(function.getName()) &&
         !isNativeRegisterPartialReadName(function.getName()) &&
         !isNativeRegisterPartialWriteName(function.getName()) &&
         !isNativeX87IntrinsicName(function.getName()) &&
         !isNativeSysRegIntrinsicName(function.getName()) &&
         !isKnownExternalFunction(function, prototypes);
}

bool isKnownNoReturnCall(
    const llvm::Function &callee, const NativeExternalPrototypeMap &prototypes,
    const std::map<llvm::Function *, FunctionSummaryFacts> *facts,
    const std::set<llvm::Function *> *extraNoReturn) {
  if (isKnownNoReturnExternal(callee, prototypes)) {
    return true;
  }
  if (extraNoReturn != nullptr &&
      extraNoReturn->count(const_cast<llvm::Function *>(&callee)) != 0) {
    return true;
  }
  if (facts == nullptr || callee.isDeclaration()) {
    return false;
  }
  auto factIt = facts->find(const_cast<llvm::Function *>(&callee));
  return factIt != facts->end() && factIt->second.NoReturn;
}

namespace {

llvm::StringRef conditionalNoReturnSymbolName(llvm::StringRef name) {
  // LLVM 的 \01 前缀表示符号必须原样使用；ELF 的 @plt / @GLIBC_2.2.5 后缀和
  // Darwin 的前导下划线都不属于函数名本身。
  name.consume_front("\01");
  if (size_t at = name.find('@'); at != llvm::StringRef::npos) {
    name = name.take_front(at);
  }
  name.consume_front("_");
  return name;
}

std::string abiFirstIntegerInputRegister(const llvm::Module &module) {
  std::optional<NativeAbiSpec> abi = readNativeAbiMetadata(module);
  if (!abi) {
    return "";
  }
  for (const NativeAbiParamEntry &entry : abi->Inputs) {
    if (entry.Storage.Kind != NativeAbiStorageKind::Register ||
        entry.Storage.Name.empty() || entry.MetaType == "float") {
      continue;
    }
    if (entry.Storage.Name == "RDI" || entry.Storage.Name == "x0") {
      return entry.Storage.Name;
    }
    return "";
  }
  return "";
}

// glibc/gnulib 的 error(int status, ...) / error_at_line(int status, ...)：
// status 非零时必然 exit，status 为零才返回。只在外部声明且符号名精确匹配
// 时成立，避免把程序自己的同名内部函数当作条件 noreturn。
bool isConditionalNonZeroStatusNoReturnCallee(const llvm::Function &callee) {
  if (!callee.isDeclaration()) {
    return false;
  }
  llvm::StringRef name = conditionalNoReturnSymbolName(callee.getName());
  return name == "error" || name == "error_at_line";
}

bool constantLow32IsNonZero(const llvm::ConstantInt &constant) {
  // status 是 C int（低 32 位）；低 32 位含非零位时，未定义的高位无论取什么
  // 值都不影响"非零"结论。
  return constant.getValue().zextOrTrunc(32).getZExtValue() != 0;
}

// 在基本块内反向找 status 写入。只看能证明"低 32 位一定非零"的常量写；任何
// 普通调用（clobber 参数寄存器）、动态值、部分重叠写返回 NotProven，扫到块首
// 仍未见到写入返回 Transparent，由调用方继续检查前驱块。
enum class FirstIntArgNonZeroState {
  ProvenNonZero,
  NotProven,
  Transparent,
};

FirstIntArgNonZeroState
scanBlockForNonZeroFirstIntArg(const llvm::Instruction *startInst,
                               llvm::StringRef registerName) {
  for (const llvm::Instruction *cursor = startInst; cursor != nullptr;
       cursor = cursor->getPrevNode()) {
    if (const auto *other = llvm::dyn_cast<llvm::CallBase>(cursor)) {
      if (isAnalyzableCall(*other)) {
        return FirstIntArgNonZeroState::NotProven;
      }
      std::optional<NativeRegisterPartialWriteInfo> partial =
          parseNativeRegisterPartialWrite(*other);
      if (!partial || partial->Global == nullptr ||
          llvm::StringRef(partial->Global->getName()) != registerName) {
        continue;
      }
      if (partial->BitOffset >= 32) {
        // 只写高 32 位，不影响作为 int status 的低 32 位。
        continue;
      }
      if (partial->BitOffset != 0 || partial->WriteWidth != 32) {
        // 与 [0, 32) 重叠但不是完整写 EDI：低 32 位仍有未知部分。
        return FirstIntArgNonZeroState::NotProven;
      }
      const auto *constant = llvm::dyn_cast<llvm::ConstantInt>(partial->Value);
      if (constant == nullptr) {
        return FirstIntArgNonZeroState::NotProven;
      }
      return constantLow32IsNonZero(*constant)
                 ? FirstIntArgNonZeroState::ProvenNonZero
                 : FirstIntArgNonZeroState::NotProven;
    }
    const auto *store = llvm::dyn_cast<llvm::StoreInst>(cursor);
    if (store == nullptr) {
      continue;
    }
    const auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
        store->getPointerOperand()->stripPointerCasts());
    if (global == nullptr ||
        llvm::StringRef(global->getName()) != registerName) {
      continue;
    }
    const auto *constant =
        llvm::dyn_cast<llvm::ConstantInt>(store->getValueOperand());
    if (constant == nullptr) {
      return FirstIntArgNonZeroState::NotProven;
    }
    return constantLow32IsNonZero(*constant)
               ? FirstIntArgNonZeroState::ProvenNonZero
               : FirstIntArgNonZeroState::NotProven;
  }
  return FirstIntArgNonZeroState::Transparent;
}

// 条件 noreturn 的 status 可能由前驱块写入（cmov 被拆成小菱形）：
// 单块扫描是 Transparent 时沿 CFG 反向做"所有路径都能证明非零"的检查。
// - 任一前驱块内 NotProven => 整条调用点不可证明；
// - 任一前驱块 ProvenNonZero => 该路径安全，但仍需所有可达前驱都安全；
// - 前驱块 Transparent 且没有前驱（函数入口）=> 无法证明。
// 未预先标记 callBlock：若前驱绕回 callBlock，会从 terminator 扫到 call
// 自身并判为 NotProven，避免把循环回边误当成安全路径。
bool hasProvablyNonZeroFirstIntArg(const llvm::CallInst &call) {
  const llvm::Module *module = call.getModule();
  if (module == nullptr) {
    return false;
  }
  std::string firstRegister = abiFirstIntegerInputRegister(*module);
  if (firstRegister.empty()) {
    return false;
  }
  FirstIntArgNonZeroState local =
      scanBlockForNonZeroFirstIntArg(call.getPrevNode(), firstRegister);
  if (local == FirstIntArgNonZeroState::ProvenNonZero) {
    return true;
  }
  if (local == FirstIntArgNonZeroState::NotProven) {
    return false;
  }
  const llvm::BasicBlock *callBlock = call.getParent();
  if (callBlock == nullptr || llvm::pred_empty(callBlock)) {
    return false;
  }

  constexpr unsigned MaxVisitedBlocks = 32;
  llvm::SmallVector<const llvm::BasicBlock *, 16> worklist;
  llvm::SmallPtrSet<const llvm::BasicBlock *, 32> visitedFullBlocks;
  bool sawProven = false;
  for (const llvm::BasicBlock *pred : llvm::predecessors(callBlock)) {
    worklist.push_back(pred);
  }
  while (!worklist.empty()) {
    const llvm::BasicBlock *block = worklist.pop_back_val();
    if (!visitedFullBlocks.insert(block).second) {
      continue;
    }
    if (visitedFullBlocks.size() > MaxVisitedBlocks) {
      return false;
    }
    switch (scanBlockForNonZeroFirstIntArg(block->getTerminator(),
                                           firstRegister)) {
    case FirstIntArgNonZeroState::ProvenNonZero:
      sawProven = true;
      continue;
    case FirstIntArgNonZeroState::NotProven:
      return false;
    case FirstIntArgNonZeroState::Transparent:
      if (llvm::pred_empty(block)) {
        return false;
      }
      for (const llvm::BasicBlock *pred : llvm::predecessors(block)) {
        if (visitedFullBlocks.count(pred) == 0) {
          worklist.push_back(pred);
        }
      }
      continue;
    }
  }
  return sawProven;
}

} // namespace

bool truncateKnownNoReturnCalls(
    llvm::Module &module, const NativeExternalPrototypeMap &prototypes,
    const std::map<llvm::Function *, FunctionSummaryFacts> *facts,
    const std::set<llvm::Function *> *extraNoReturn) {
  std::vector<std::pair<llvm::Instruction *, llvm::Function *>> work;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::BasicBlock &block : function) {
      for (llvm::Instruction &inst : block) {
        auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
        if (call == nullptr || call->getNextNode() == nullptr) {
          continue;
        }
        llvm::Function *callee = call->getCalledFunction();
        if (callee == nullptr) {
          continue;
        }
        const bool knownNoReturn =
            isKnownNoReturnCall(*callee, prototypes, facts, extraNoReturn);
        const bool conditionalNoReturn =
            !knownNoReturn &&
            isConditionalNonZeroStatusNoReturnCallee(*callee) &&
            hasProvablyNonZeroFirstIntArg(*call);
        if (!knownNoReturn && !conditionalNoReturn) {
          continue;
        }
        work.push_back({call->getNextNode(), &function});
        break;
      }
    }
  }

  std::set<llvm::Function *> changedFunctions;
  for (auto [truncatePoint, function] : work) {
    llvm::changeToUnreachable(truncatePoint);
    changedFunctions.insert(function);
  }
  for (llvm::Function *function : changedFunctions) {
    llvm::removeUnreachableBlocks(*function);
  }
  return !work.empty();
}

void eraseUnusedSummaryHelperDeclarations(llvm::Module &module) {
  std::vector<llvm::Function *> deadHelpers;
  for (llvm::Function &function : module) {
    if (function.isDeclaration() && function.use_empty() &&
        function.getName().starts_with("notdec.register.summary_")) {
      deadHelpers.push_back(&function);
    }
  }
  for (llvm::Function *function : deadHelpers) {
    function->eraseFromParent();
  }
}

uint64_t eraseDeadSummarySSAEntryReads(llvm::Module &module) {
  std::vector<llvm::Instruction *> deadReads;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      if (!inst.use_empty()) {
        continue;
      }
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        if (load->getMetadata("notdec.register.summary_ssa.entry") != nullptr) {
          deadReads.push_back(load);
        }
        continue;
      }
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr ||
          call->getMetadata("notdec.register.summary_ssa.range_entry") ==
              nullptr ||
          !parseNativeRegisterPartialRead(*call)) {
        continue;
      }
      deadReads.push_back(call);
    }
  }

  for (llvm::Instruction *inst : deadReads) {
    if (inst->getParent() == nullptr || !inst->use_empty()) {
      continue;
    }
    inst->eraseFromParent();
  }
  return deadReads.size();
}

uint64_t eraseDeadSummaryCallValueHelpers(llvm::Module &module) {
  std::vector<llvm::CallBase *> deadHelpers;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr || !call->use_empty()) {
        continue;
      }
      llvm::Function *callee = call->getCalledFunction();
      if (callee == nullptr ||
          !callee->getName().starts_with("notdec.register.summary_")) {
        continue;
      }
      if (call->getMetadata("notdec.register.summary_ssa.call_value") ==
          nullptr) {
        continue;
      }
      deadHelpers.push_back(call);
    }
  }
  for (llvm::CallBase *call : deadHelpers) {
    call->eraseFromParent();
  }
  return deadHelpers.size();
}

bool registerValueSourceIsControlled(const llvm::Function &function) {
  return function.hasLocalLinkage() && !function.hasAddressTaken();
}

AbiConvention abiConventionFor(const llvm::Function &function,
                               bool abiForAllFunctions,
                               const std::set<std::string> *forcedExternal,
                               const std::set<std::string> *forcedInternal) {
  if (function.isDeclaration()) {
    return AbiConvention::External;
  }
  if (forcedExternal != nullptr &&
      forcedExternal->count(function.getName().str()) != 0) {
    return AbiConvention::External;
  }
  if (forcedInternal != nullptr &&
      forcedInternal->count(function.getName().str()) != 0) {
    return AbiConvention::Internal;
  }
  if (abiForAllFunctions) {
    return AbiConvention::External;
  }
  return registerValueSourceIsControlled(function) ? AbiConvention::Internal
                                                   : AbiConvention::External;
}

bool pointerIsRegisterGlobal(const llvm::Value *value) {
  const llvm::Value *stripped = value->stripPointerCasts();
  const auto *global = llvm::dyn_cast<llvm::GlobalVariable>(stripped);
  return global != nullptr && global->getMetadata("notdec.register") != nullptr;
}

NativeRegisterValueSourceAudit
auditRegisterValueSourcesImpl(llvm::Module &module, bool abiForAllFunctions,
                              const std::set<std::string> *forcedExternal,
                              const std::set<std::string> *forcedInternal) {
  NativeRegisterValueSourceAudit audit;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    // 和签名构建用同一个判定：只有“接口可改”的函数的残留寄存器读才算 local，
    // 遵守 ABI 的函数（导出/地址被取，或开关强制）算边界读。
    const bool controlled =
        abiConventionFor(function, abiForAllFunctions, forcedExternal,
                         forcedInternal) == AbiConvention::Internal;
    for (llvm::BasicBlock &block : function) {
      for (llvm::Instruction &instruction : block) {
        if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
          if (pointerIsRegisterGlobal(load->getPointerOperand())) {
            if (controlled) {
              ++audit.LocalRegisterReads;
            } else {
              ++audit.BoundaryRegisterReads;
            }
          }
          continue;
        }
        auto *call = llvm::dyn_cast<llvm::CallInst>(&instruction);
        if (call == nullptr) {
          continue;
        }
        llvm::Function *callee = call->getCalledFunction();
        if (callee == nullptr) {
          continue;
        }
        llvm::StringRef name = callee->getName();
        if (isNativeRegisterPartialReadName(name) && call->arg_size() >= 1 &&
            pointerIsRegisterGlobal(call->getArgOperand(0))) {
          if (controlled) {
            ++audit.LocalRegisterReads;
          } else {
            ++audit.BoundaryRegisterReads;
          }
        } else if (isNativeRegisterPartialWriteName(name)) {
          ++audit.PartialWriteHelpers;
        } else if (name.starts_with("notdec.register.summary_clobber.")) {
          ++audit.ClobberPlaceholders;
        } else if (isNotDecOpaqueUnknownName(name)) {
          if (isAbiUndefinedValue(*call)) {
            ++audit.AbiUndefinedValues;
            ++audit.AbiUndefinedByCallee[mdField(
                                              call->getMetadata(
                                                  "notdec.unknown.source"),
                                              "callee")
                                              .value_or("")];
            continue;
          }
          std::string reason =
              mdField(call->getMetadata("notdec.unknown.source"), "reason")
                  .value_or("no_reason");
          ++audit.UnknownValuesByReason[reason];
        }
      }
    }
  }
  return audit;
}

llvm::MDNode *registerAccessNode(llvm::LLVMContext &context,
                                 const RegisterUnit &unit) {
  llvm::Metadata *fields[] = {
      llvm::MDString::get(context, "base=" + unit.Name),
      llvm::MDString::get(context, "space=" + unit.Space),
      llvm::MDString::get(context, "offset=" + std::to_string(unit.Offset)),
      llvm::MDString::get(context, "size=" + std::to_string(unit.Size)),
      llvm::MDString::get(context, "name=" + unit.Name),
  };
  return llvm::MDNode::get(context, fields);
}

llvm::GlobalVariable *registerGlobalFromValue(
    llvm::Value *value,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units) {
  auto *global =
      llvm::dyn_cast<llvm::GlobalVariable>(value->stripPointerCasts());
  if (global == nullptr || units.find(global) == units.end()) {
    return nullptr;
  }
  return global;
}

bool valueTypeMatchesRegisterStorage(llvm::Type *valueType,
                                     const llvm::GlobalVariable &global) {
  return valueType == global.getValueType();
}

uint64_t canonicalizeRegisterPointerPhiLoads(
    llvm::Module &module,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units) {
  // InstCombine may turn a value PHI over register loads into
  // load(phi ptr @REG...).  SummarySSA only understands direct register global
  // accesses, so expose those loads again before building the register summary.
  std::vector<llvm::LoadInst *> loads;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
      if (load == nullptr || load->isVolatile() || load->isAtomic()) {
        continue;
      }
      if (llvm::isa<llvm::PHINode>(load->getPointerOperand()) ||
          llvm::isa<llvm::SelectInst>(load->getPointerOperand())) {
        loads.push_back(load);
      }
    }
  }

  uint64_t rewritten = 0;
  for (llvm::LoadInst *load : loads) {
    // InstCombine also folds a select of register pointers into
    // `load(select i1 %cond, ptr @R1, ptr @R2)`.  Expose both sides as direct
    // register loads so local range SSA sees the reads instead of leaving a
    // raw load that bypasses the SSA value graph.
    if (auto *pointerSelect =
            llvm::dyn_cast<llvm::SelectInst>(load->getPointerOperand())) {
      if (pointerSelect->getParent() != load->getParent()) {
        continue;
      }
      llvm::GlobalVariable *trueGlobal = registerGlobalFromValue(
          pointerSelect->getTrueValue(), units);
      llvm::GlobalVariable *falseGlobal = registerGlobalFromValue(
          pointerSelect->getFalseValue(), units);
      if (trueGlobal == nullptr || falseGlobal == nullptr ||
          !valueTypeMatchesRegisterStorage(load->getType(), *trueGlobal) ||
          !valueTypeMatchesRegisterStorage(load->getType(), *falseGlobal)) {
        continue;
      }

      llvm::IRBuilder<> builder(load);
      const RegisterUnit &trueUnit = units.find(trueGlobal)->second;
      const RegisterUnit &falseUnit = units.find(falseGlobal)->second;
      std::string baseName = load->getName().str();
      auto *trueLoad = builder.CreateLoad(
          load->getType(), trueGlobal,
          baseName.empty() ? "" : baseName + ".regload.true");
      trueLoad->setAlignment(load->getAlign());
      trueLoad->copyMetadata(*load);
      trueLoad->setMetadata("notdec.register.access",
                            registerAccessNode(module.getContext(), trueUnit));
      auto *falseLoad = builder.CreateLoad(
          load->getType(), falseGlobal,
          baseName.empty() ? "" : baseName + ".regload.false");
      falseLoad->setAlignment(load->getAlign());
      falseLoad->copyMetadata(*load);
      falseLoad->setMetadata("notdec.register.access",
                             registerAccessNode(module.getContext(), falseUnit));
      auto *valueSelect = builder.CreateSelect(
          pointerSelect->getCondition(), trueLoad, falseLoad,
          baseName.empty() ? "" : baseName + ".regsel");
      load->replaceAllUsesWith(valueSelect);
      load->eraseFromParent();
      if (pointerSelect->use_empty()) {
        pointerSelect->eraseFromParent();
      }
      ++rewritten;
      continue;
    }

    auto *pointerPhi = llvm::dyn_cast<llvm::PHINode>(load->getPointerOperand());
    if (pointerPhi == nullptr || pointerPhi->getParent() != load->getParent()) {
      continue;
    }

    std::vector<llvm::GlobalVariable *> incomingGlobals;
    incomingGlobals.reserve(pointerPhi->getNumIncomingValues());
    bool allRegisterGlobals = true;
    for (llvm::Value *incoming : pointerPhi->incoming_values()) {
      llvm::GlobalVariable *global = registerGlobalFromValue(incoming, units);
      if (global == nullptr ||
          !valueTypeMatchesRegisterStorage(load->getType(), *global)) {
        allRegisterGlobals = false;
        break;
      }
      incomingGlobals.push_back(global);
    }
    if (!allRegisterGlobals || incomingGlobals.empty()) {
      continue;
    }

    auto *valuePhi = llvm::PHINode::Create(
        load->getType(), pointerPhi->getNumIncomingValues(),
        load->getName().empty() ? "" : (load->getName() + ".regphi"),
        pointerPhi->getParent()->getFirstNonPHIIt());
    for (unsigned index = 0; index < pointerPhi->getNumIncomingValues();
         ++index) {
      llvm::BasicBlock *pred = pointerPhi->getIncomingBlock(index);
      llvm::IRBuilder<> builder(pred->getTerminator());
      const RegisterUnit &unit = units.find(incomingGlobals[index])->second;
      auto *incomingLoad = builder.CreateLoad(
          load->getType(), incomingGlobals[index],
          load->getName().empty() ? "" : (load->getName() + ".regload"));
      incomingLoad->setAlignment(load->getAlign());
      incomingLoad->copyMetadata(*load);
      incomingLoad->setMetadata("notdec.register.access",
                                registerAccessNode(module.getContext(), unit));
      valuePhi->addIncoming(incomingLoad, pred);
    }

    load->replaceAllUsesWith(valuePhi);
    load->eraseFromParent();
    if (pointerPhi->use_empty()) {
      pointerPhi->eraseFromParent();
    }
    ++rewritten;
  }
  return rewritten;
}

uint64_t canonicalizeX87WindowAccesses(
    llvm::Module &module,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units) {
  std::vector<llvm::Instruction *> accesses;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
      auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
      if (load == nullptr && store == nullptr) {
        continue;
      }
      llvm::Value *pointer = load != nullptr ? load->getPointerOperand()
                                             : store->getPointerOperand();
      llvm::GlobalVariable *global = registerGlobalFromValue(pointer, units);
      if (global == nullptr) {
        continue;
      }
      const RegisterUnit &unit = units.find(global)->second;
      if (unit.Name != "ST0" && unit.Name != "ST1") {
        continue;
      }
      llvm::Type *accessType = load != nullptr ? load->getType()
                                               : store->getValueOperand()
                                                     ->getType();
      if (accessType->isX86_FP80Ty()) {
        accesses.push_back(&inst);
      }
    }
  }

  uint64_t rewritten = 0;
  for (llvm::Instruction *inst : accesses) {
    if (inst->getParent() == nullptr) {
      continue;
    }
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(inst)) {
      llvm::IRBuilder<> builder(load);
      auto *bits = builder.CreateLoad(
          llvm::IntegerType::get(module.getContext(), 80),
          load->getPointerOperand(), "x87.fp80.bits");
      bits->setAlignment(load->getAlign());
      bits->copyMetadata(*load);
      llvm::Value *value =
          builder.CreateBitCast(bits, load->getType(), "x87.fp80.value");
      load->replaceAllUsesWith(value);
      load->eraseFromParent();
      ++rewritten;
      continue;
    }
    auto *store = llvm::cast<llvm::StoreInst>(inst);
    llvm::IRBuilder<> builder(store);
    llvm::Value *bits = builder.CreateBitCast(
        store->getValueOperand(),
        llvm::IntegerType::get(module.getContext(), 80), "x87.fp80.bits");
    auto *newStore = builder.CreateStore(bits, store->getPointerOperand());
    newStore->setAlignment(store->getAlign());
    newStore->copyMetadata(*store);
    store->eraseFromParent();
    ++rewritten;
  }
  return rewritten;
}

bool isAbiBoundaryZeroRegister(llvm::StringRef name) {
  return name == "DF";
}

bool isX87StackRegisterName(llvm::StringRef name) {
  return name.size() == 3 && name.starts_with("ST") && name[2] >= '0' &&
         name[2] <= '7';
}

bool isValueCarryingRegisterName(llvm::StringRef name) {
  if (name == "RAX" || name == "RBX" || name == "RCX" || name == "RDX" ||
      name == "RSI" || name == "RDI" || name == "RBP" || name == "RSP" ||
      name == "R8" || name == "R9" || name == "R10" || name == "R11" ||
      name == "R12" || name == "R13" || name == "R14" || name == "R15" ||
      name == "sp") {
    return true;
  }
  if (name.size() >= 2 && name[0] == 'x') {
    llvm::StringRef digits = name.drop_front(1);
    if (digits.size() > 2 || (digits.size() > 1 && digits[0] == '0')) {
      return false;
    }
    unsigned index = 0;
    for (char ch : digits) {
      if (ch < '0' || ch > '9') {
        return false;
      }
      index = index * 10 + static_cast<unsigned>(ch - '0');
    }
    return index <= 30;
  }
  return false;
}

void pushUnique(std::vector<std::string> &items, const std::string &item) {
  if (std::find(items.begin(), items.end(), item) == items.end()) {
    items.push_back(item);
  }
}

const RegisterUnit *
unitByName(const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
           llvm::StringRef name);

AbiFacts::RegisterSlot
abiRegisterSlot(const NativeAbiParamEntry &entry, const std::string &unitName,
                const std::map<llvm::GlobalVariable *, RegisterUnit> &units) {
  AbiFacts::RegisterSlot slot;
  slot.UnitName = unitName;
  slot.AbiName = entry.Storage.Name;
  slot.MetaType = entry.MetaType;
  slot.SizeBits = entry.MaxSize * 8;
  const RegisterUnit *unit = unitByName(units, unitName);
  if (unit != nullptr && entry.Storage.Space == unit->Space &&
      entry.Storage.Offset >= unit->Offset &&
      entry.Storage.Offset < unit->Offset + unit->Size) {
    slot.OffsetBits = (entry.Storage.Offset - unit->Offset) * 8;
  }
  return slot;
}

AbiFacts::StackSlot abiStackSlot(const NativeAbiParamEntry &entry,
                                 size_t abiIndex) {
  AbiFacts::StackSlot slot;
  slot.Space = entry.Storage.Space;
  slot.MetaType = entry.MetaType;
  slot.Offset = entry.Storage.Offset;
  slot.MinSize = entry.MinSize;
  slot.MaxSize = entry.MaxSize;
  slot.Align = entry.Align;
  slot.AbiIndex = abiIndex;
  return slot;
}

static unsigned abiStorageViewWidth(const NativeAbiStorage &storage,
                                    const RegisterUnit &unit) {
  llvm::StringRef name(storage.Name);
  if (name.starts_with("XMM")) {
    return 128;
  }
  if (name.starts_with("YMM")) {
    return 256;
  }
  if (name.starts_with("ZMM")) {
    return 512;
  }
  if (name.size() >= 2 && name.size() <= 3) {
    char prefix = name[0];
    llvm::StringRef digits = name.drop_front(1);
    bool valid = !digits.empty() && digits.size() <= 2 &&
                 !(digits.size() > 1 && digits[0] == '0');
    unsigned index = 0;
    if (valid) {
      for (char ch : digits) {
        if (ch < '0' || ch > '9') {
          valid = false;
          break;
        }
        index = index * 10 + static_cast<unsigned>(ch - '0');
      }
      if (index > 31) {
        valid = false;
      }
    }
    if (valid) {
      switch (prefix) {
      case 'q':
      case 'v':
        return 128;
      case 'd':
        return 64;
      case 's':
        return 32;
      case 'h':
        return 16;
      case 'b':
        return 8;
      case 'z':
        return 256;
      default:
        break;
      }
    }
  }
  llvm::Type *type = unit.Global != nullptr ? unit.Global->getValueType()
                                            : nullptr;
  if (auto *integer = llvm::dyn_cast_or_null<llvm::IntegerType>(type)) {
    return integer->getBitWidth();
  }
  if (type != nullptr && type->isSized()) {
    return type->getScalarSizeInBits();
  }
  return static_cast<unsigned>(unit.Size * 8);
}

AbiFacts
collectAbiFacts(const llvm::Module &module,
                const std::map<llvm::GlobalVariable *, RegisterUnit> &units) {
  AbiFacts facts;
  std::optional<NativeAbiSpec> abi = readNativeAbiMetadata(module);
  if (!abi) {
    return facts;
  }
  for (auto [abiIndex, entry] : llvm::enumerate(abi->Inputs)) {
    if (entry.Storage.Kind == NativeAbiStorageKind::Register &&
        !entry.Storage.Name.empty()) {
      std::string name = storageUnitName(entry.Storage, units);
      facts.Inputs.insert(name);
      if (entry.MetaType == "float") {
        facts.FloatInputsInOrder.push_back(abiRegisterSlot(entry, name, units));
        facts.InternalParamRegisters.insert(name);
        continue;
      }
      facts.InternalParamRegisters.insert(name);
      pushUnique(facts.InputsInOrder, name);
      facts.IntegerInputsInOrder.push_back(abiRegisterSlot(entry, name, units));
    } else if (entry.Storage.Kind == NativeAbiStorageKind::Stack &&
               !entry.Storage.Space.empty()) {
      facts.StackInputsInOrder.push_back(abiStackSlot(entry, abiIndex));
    }
  }
  for (const NativeAbiParamEntry &entry : abi->Outputs) {
    if (entry.Storage.Kind == NativeAbiStorageKind::Register &&
        !entry.Storage.Name.empty()) {
      std::string name = storageUnitName(entry.Storage, units);
      facts.Outputs.insert(name);
      if (entry.MetaType == "float") {
        facts.FloatOutputsInOrder.push_back(
            abiRegisterSlot(entry, name, units));
        facts.InternalReturnRegisters.insert(name);
        continue;
      }
      facts.InternalReturnRegisters.insert(name);
      pushUnique(facts.OutputsInOrder, name);
      facts.IntegerOutputsInOrder.push_back(
          abiRegisterSlot(entry, name, units));
    }
  }
  for (const NativeAbiEffect &effect : abi->Effects) {
    if (effect.Storage.Kind != NativeAbiStorageKind::Register ||
        effect.Storage.Name.empty()) {
      continue;
    }
    if (effect.Kind == NativeAbiEffectKind::Unaffected) {
      std::string name = storageUnitName(effect.Storage, units);
      facts.Unaffected.insert(name);
      facts.InternalParamRegisters.insert(name);
      facts.InternalReturnRegisters.insert(name);
      if (const RegisterUnit *unit = unitByName(units, name)) {
        llvm::Type *type =
            unit->Global != nullptr ? unit->Global->getValueType() : nullptr;
        unsigned fullWidth = 0;
        if (auto *integer = llvm::dyn_cast_or_null<llvm::IntegerType>(type)) {
          fullWidth = integer->getBitWidth();
        } else if (type != nullptr && type->isSized()) {
          fullWidth = type->getScalarSizeInBits();
        } else {
          fullWidth = static_cast<unsigned>(unit->Size * 8);
        }
        if (fullWidth != 0) {
          unsigned viewBits = abiStorageViewWidth(effect.Storage, *unit);
          if (viewBits == 0 || viewBits > fullWidth) {
            viewBits = fullWidth;
          }
          llvm::APInt mask = llvm::APInt::getLowBitsSet(fullWidth, viewBits);
          auto storedIt = facts.UnaffectedMasks.find(name);
          if (storedIt == facts.UnaffectedMasks.end()) {
            facts.UnaffectedMasks.emplace(name, mask);
          } else {
            storedIt->second |= mask.zextOrTrunc(storedIt->second.getBitWidth());
          }
        }
      }
    } else if (effect.Kind == NativeAbiEffectKind::KilledByCall) {
      facts.KilledByCall.insert(storageUnitName(effect.Storage, units));
    }
  }
  // SysV 的 cspec 不写 x87 寄存器，但 long double 返回约定把结果留在 ST0
  // （80 位）。手工把 ST0 补成浮点输出槽：根函数初始化 LiveOut、内部函数
  // 从调用方返回Demand 传播，最后经 floatSlotForLiveMask 变成 x86_fp80 返回槽。
  // ST1 只是窗口内部状态（pop 的中间值），不参与 ABI。
  for (const auto &[global, unit] : units) {
    (void)global;
    if (unit.Name != "ST0") {
      continue;
    }
    facts.Outputs.insert("ST0");
    pushUnique(facts.OutputsInOrder, "ST0");
    AbiFacts::RegisterSlot slot;
    slot.UnitName = "ST0";
    slot.AbiName = "ST0";
    slot.MetaType = "float";
    slot.OffsetBits = 0;
    slot.SizeBits = static_cast<unsigned>(unit.Size * 8);
    facts.FloatOutputsInOrder.push_back(slot);
    facts.InternalReturnRegisters.insert("ST0");
    break;
  }
  facts.StackPointer = abi->StackPointerRegister;
  facts.StackShift = abi->StackShift;
  return facts;
}

std::map<llvm::Function *, FunctionSummaryFacts>
summaryFactsByFunction(const NativeRegisterSummary &summary,
                       llvm::Module &module) {
  std::map<llvm::Function *, FunctionSummaryFacts> result;
  for (const NativeRegisterSummaryFunction &functionSummary :
       summary.Functions) {
    llvm::Function *function = module.getFunction(functionSummary.FunctionName);
    if (function == nullptr) {
      continue;
    }
    FunctionSummaryFacts facts;
    facts.NoReturn = functionSummary.NoReturn;
    for (const NativeRegisterSummaryRegister &reg : functionSummary.Registers) {
      auto parseMask = [](llvm::StringRef text) -> llvm::APInt {
        if (text.empty()) {
          return llvm::APInt();
        }
        if (text.consume_front("0x") || text.consume_front("0X")) {
          return llvm::APInt(std::max<unsigned>(1, text.size() * 4), text, 16);
        }
        return llvm::APInt(std::max<unsigned>(1, text.size() * 4), text, 16);
      };
      SummaryRegisterFact fact;
      fact.MayUseEntry = reg.MayUseEntry;
      fact.MayBeEntry = reg.MayBeEntry;
      fact.MayBeDefined = reg.MayBeDefined;
      fact.LiveOut = reg.LiveOut;
      fact.MayUseEntryMask = parseMask(reg.MayUseEntryMaskHex);
      fact.MayBeEntryMask = parseMask(reg.MayBeEntryMaskHex);
      fact.MayBeDefinedMask = parseMask(reg.MayBeDefinedMaskHex);
      fact.LiveInMask = parseMask(reg.LiveInMaskHex);
      fact.LiveOutMask = parseMask(reg.LiveOutMaskHex);
      fact.ReturnEntryMask = parseMask(reg.ReturnEntryMaskHex);
      if (fact.ReturnEntryMask.getBitWidth() == 0) {
        // 旧 summary 没有这个字段：按定义补算一次（Arch2.md 第 13 节）。
        fact.ReturnEntryMask = intersectBitMasks(
            {fact.LiveOutMask, fact.MayBeEntryMask, fact.MayBeDefinedMask});
      }
      facts.Registers.emplace(reg.Name, std::move(fact));
    }
    result.emplace(function, std::move(facts));
  }
  return result;
}

} // namespace notdec::bin2llvm
