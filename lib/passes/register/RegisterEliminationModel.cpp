#include "RegisterEliminationInternal.h"

#include "notdec-bin2llvm/intrinsics/NativeRegisterBoundary.h"
#include "notdec-bin2llvm/intrinsics/NativeSysRegIntrinsic.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/Loads.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Dominators.h"

#include <memory>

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
        if (call == nullptr || call->getNextNode() == nullptr ||
            llvm::isa<llvm::UnreachableInst>(call->getNextNode())) {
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

namespace {

bool isDerivedNoReturnCandidate(const llvm::Function &function) {
  if (function.isDeclaration() || function.isIntrinsic() ||
      function.getName().starts_with("notdec.") || function.empty() ||
      function.hasFnAttribute(llvm::Attribute::Naked) ||
      function.isVarArg()) {
    return false;
  }
  return true;
}

// 只统计从入口可达的块：前面已对截断过的函数做过 removeUnreachableBlocks，
// 这里再显式只看可达块，避免不可达块里的 ret 把真正不返回的函数漏掉。
bool functionHasNoReachableReturn(const llvm::Function &function) {
  llvm::SmallVector<const llvm::BasicBlock *, 16> worklist;
  llvm::SmallPtrSet<const llvm::BasicBlock *, 16> visited;
  worklist.push_back(&function.getEntryBlock());
  bool hasInstruction = false;
  while (!worklist.empty()) {
    const llvm::BasicBlock *block = worklist.pop_back_val();
    if (!visited.insert(block).second) {
      continue;
    }
    for (const llvm::Instruction &inst : *block) {
      hasInstruction = true;
      if (llvm::isa<llvm::ReturnInst>(inst)) {
        return false;
      }
    }
    for (const llvm::BasicBlock *successor : llvm::successors(block)) {
      if (visited.count(successor) == 0) {
        worklist.push_back(successor);
      }
    }
  }
  // 空函数/没有任何指令的函数不能仅凭"没有 ret"就推成 noreturn。
  return hasInstruction;
}

} // namespace

bool truncateKnownAndDerivedNoReturnCalls(
    llvm::Module &module, const NativeExternalPrototypeMap &prototypes,
    const std::map<llvm::Function *, FunctionSummaryFacts> *facts,
    const std::set<llvm::Function *> *extraNoReturn) {
  std::set<llvm::Function *> derivedNoReturn;
  bool changedAnyRound = false;
  // 每轮要么新增至少一个 derivedNoReturn 函数、要么截断至少一个调用点，
  // 模块内函数数量有限，module.size() + 1 是确定性安全上限。
  const size_t maxRounds = module.size() + 1;
  for (size_t round = 0; round < maxRounds; ++round) {
    std::set<llvm::Function *> effectiveNoReturn;
    if (extraNoReturn != nullptr) {
      effectiveNoReturn.insert(extraNoReturn->begin(), extraNoReturn->end());
    }
    effectiveNoReturn.insert(derivedNoReturn.begin(), derivedNoReturn.end());
    for (llvm::Function &function : module) {
      if (function.hasFnAttribute(llvm::Attribute::NoReturn)) {
        effectiveNoReturn.insert(&function);
      }
    }
    const bool truncated = truncateKnownNoReturnCalls(
        module, prototypes, facts, &effectiveNoReturn);

    bool derivedNew = false;
    for (llvm::Function &function : module) {
      if (!isDerivedNoReturnCandidate(function)) {
        continue;
      }
      if (function.hasFnAttribute(llvm::Attribute::NoReturn)) {
        continue;
      }
      if (!functionHasNoReachableReturn(function)) {
        continue;
      }
      derivedNoReturn.insert(&function);
      function.addFnAttr(llvm::Attribute::NoReturn);
      derivedNew = true;
    }
    if (!truncated && !derivedNew) {
      break;
    }
    changedAnyRound = true;
  }
  return changedAnyRound;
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

// 把 load 从所在块中的位置前移到块入口（等价于在每条前驱边末执行）时，
// load 与原位置之间的指令不能改变内存、抛异常、调用或阻塞。否则前驱块末
// 读取到的是旧内存状态（或引入原路径上不会发生的副作用/异常）。
static bool loadIsHoistableWithinBlock(const llvm::LoadInst &load) {
  if (load.isVolatile() || load.isAtomic()) {
    return false;
  }
  for (const llvm::Instruction &inst : *load.getParent()) {
    if (&inst == &load) {
      return true;
    }
    if (inst.isTerminator() || inst.isEHPad()) {
      return false;
    }
    // 包括任意 load/store/atomic/fence/call/可能抛出的指令；保守拒绝所有
    // 内存访问，避免与原 load 之间的别名写或潜在 trap 重排。
    if (inst.mayReadOrWriteMemory() || inst.mayThrow() ||
        llvm::isa<llvm::CallBase>(&inst) ||
        llvm::isa<llvm::FenceInst>(&inst)) {
      return false;
    }
    // 除零/除余在硬件上可能 trap，不能被提前的普通内存 load 越过。
    switch (inst.getOpcode()) {
    case llvm::Instruction::SDiv:
    case llvm::Instruction::UDiv:
    case llvm::Instruction::SRem:
    case llvm::Instruction::URem:
      return false;
    default:
      break;
    }
    // 可能不返回（如无限循环调用等）的指令同样不能被 load 越过。
    if (!llvm::isGuaranteedToTransferExecutionToSuccessor(&inst)) {
      return false;
    }
  }
  return false;
}

// 纯直接寄存器全局 PHI 的正例护栏：merge 块里该 load 只读取
// incomingGlobals 中的寄存器全局。若 load 前的同块指令不写这些全局（也
// 不通过调用/trap/fence/atomic/volatile/未知指针内存访问改变状态），把
// 每个入边的寄存器 load 提前到前驱块末是等价的：
//   * 非 atomic/非 volatile 的 load 不修改任何寄存器全局；
//   * 目标是另一个直接寄存器全局的普通 store 与 incomingGlobals 是不同
//     的 LLVM 全局对象，绝不别名；
//   * 其余内存访问（未知指针 store、notdec.partial_write、普通 call 等）
//     以及 trap/除零/不返回/fence/atomic/volatile 一律保守拒绝。
static bool loadIsHoistableWithinBlockForRegisterPhi(
    const llvm::LoadInst &load,
    const llvm::SmallPtrSetImpl<llvm::GlobalVariable *> &incomingGlobals,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units) {
  if (load.isVolatile() || load.isAtomic()) {
    return false;
  }
  for (const llvm::Instruction &inst : *load.getParent()) {
    if (&inst == &load) {
      return true;
    }
    if (inst.isTerminator() || inst.isEHPad()) {
      return false;
    }
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      if (store->isVolatile() || store->isAtomic()) {
        return false;
      }
      llvm::GlobalVariable *global =
          registerGlobalFromValue(
              const_cast<llvm::Value *>(store->getPointerOperand()), units);
      if (global == nullptr || incomingGlobals.contains(global)) {
        return false;
      }
      continue;
    }
    if (auto *otherLoad = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
      if (otherLoad->isVolatile() || otherLoad->isAtomic()) {
        return false;
      }
      continue;
    }
    if (inst.mayReadOrWriteMemory() || inst.mayThrow() ||
        llvm::isa<llvm::CallBase>(&inst) ||
        llvm::isa<llvm::FenceInst>(&inst)) {
      return false;
    }
    switch (inst.getOpcode()) {
    case llvm::Instruction::SDiv:
    case llvm::Instruction::UDiv:
    case llvm::Instruction::SRem:
    case llvm::Instruction::URem:
      return false;
    default:
      break;
    }
    if (!llvm::isGuaranteedToTransferExecutionToSuccessor(&inst)) {
      return false;
    }
  }
  return false;
}

// 终结指令必须无副作用、无内存读写、不抛异常，也不是 call/invoke/callbr；
// 否则把 load 插到它前面会读到调用前旧值或引入 use-before-def。
static bool terminatorIsPureForHoist(const llvm::Instruction *terminator) {
  if (terminator == nullptr) {
    return false;
  }
  if (llvm::isa<llvm::CallBase>(terminator) ||
      llvm::isa<llvm::InvokeInst>(terminator) ||
      llvm::isa<llvm::CallBrInst>(terminator)) {
    return false;
  }
  return !terminator->mayHaveSideEffects() &&
         !terminator->mayReadOrWriteMemory() && !terminator->mayThrow();
}

// 混合 PHI 把普通内存 load 下沉到前驱块末时，前驱不能有指向其他块的
// critical edge，否则会在其他后继路径上产生 speculative load。标准情形是
// 单后继无条件 BranchInst；退化 switch（所有 case/default 都指向同一 merge
// 块）没有其他后继路径，也允许复用其同一前驱块的多条 incoming 项。
static bool terminatorOnlyTargets(llvm::Instruction *terminator,
                                  const llvm::BasicBlock *target) {
  if (target == nullptr || !terminatorIsPureForHoist(terminator)) {
    return false;
  }
  if (auto *branch = llvm::dyn_cast<llvm::BranchInst>(terminator)) {
    return branch->isUnconditional() && branch->getNumSuccessors() == 1 &&
           branch->getSuccessor(0) == target;
  }
  if (auto *switchInst = llvm::dyn_cast<llvm::SwitchInst>(terminator)) {
    if (switchInst->getNumSuccessors() == 0) {
      return false;
    }
    for (const llvm::BasicBlock *successor : llvm::successors(switchInst)) {
      if (successor != target) {
        return false;
      }
    }
    return true;
  }
  return false;
}

// 指针值本身或其 select 操作数树中是否含寄存器全局；用于识别需要规整的
// 混合 PHI（例如入边是 select ptr @RAX, @RBX）。
static bool pointerValueReferencesRegisterGlobal(
    llvm::Value *value,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units) {
  if (value == nullptr) {
    return false;
  }
  if (registerGlobalFromValue(value, units) != nullptr) {
    return true;
  }
  if (auto *select = llvm::dyn_cast<llvm::SelectInst>(
          value->stripPointerCasts())) {
    return pointerValueReferencesRegisterGlobal(select->getTrueValue(),
                                                units) ||
           pointerValueReferencesRegisterGlobal(select->getFalseValue(), units);
  }
  return false;
}

// 新生成的 load 的指针表达式树是否传递依赖旧指针；用于阻断 pointer
// PHI 自环/互环经 worklist 无限递归。
static bool pointerExpressionDependsOn(llvm::Value *value,
                                       const llvm::Value *target) {
  llvm::SmallVector<llvm::Value *, 8> stack;
  llvm::SmallPtrSet<llvm::Value *, 16> visited;
  if (value != nullptr) {
    stack.push_back(value);
  }
  while (!stack.empty()) {
    llvm::Value *current = stack.pop_back_val();
    if (current == target) {
      return true;
    }
    if (!visited.insert(current).second) {
      continue;
    }
    auto *inst = llvm::dyn_cast<llvm::Instruction>(current);
    if (inst == nullptr) {
      continue;
    }
    if (auto *select = llvm::dyn_cast<llvm::SelectInst>(inst)) {
      stack.push_back(select->getTrueValue());
      stack.push_back(select->getFalseValue());
    } else if (auto *phi = llvm::dyn_cast<llvm::PHINode>(inst)) {
      for (llvm::Value *incoming : phi->incoming_values()) {
        stack.push_back(incoming);
      }
    }
  }
  return false;
}

uint64_t canonicalizeRegisterPointerPhiLoads(
    llvm::Module &module,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units) {
  // InstCombine may turn a value PHI over register loads into
  // load(phi ptr @REG...).  SummarySSA only understands direct register global
  // accesses, so expose those loads again before building the register summary.
  auto isCandidate = [](llvm::LoadInst *load) {
    if (load == nullptr || load->isVolatile() || load->isAtomic()) {
      return false;
    }
    return llvm::isa<llvm::PHINode>(load->getPointerOperand()) ||
           llvm::isa<llvm::SelectInst>(load->getPointerOperand());
  };
  std::vector<llvm::LoadInst *> worklist;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
      if (isCandidate(load)) {
        worklist.push_back(load);
      }
    }
  }

  llvm::DenseMap<llvm::Function *, std::unique_ptr<llvm::DominatorTree>>
      dominatorTrees;
  auto dominates = [&](llvm::Instruction &definition,
                       llvm::Instruction &use) {
    if (definition.getParent() == use.getParent()) {
      return definition.comesBefore(&use);
    }
    llvm::Function *function = use.getFunction();
    auto &tree = dominatorTrees[function];
    if (!tree) {
      tree = std::make_unique<llvm::DominatorTree>(*function);
    }
    return tree->dominates(&definition, &use);
  };
  auto pushNewLoad = [&](llvm::LoadInst *newLoad,
                         const llvm::Value *oldPointer) {
    if (!isCandidate(newLoad)) {
      return;
    }
    if (pointerExpressionDependsOn(newLoad->getPointerOperand(), oldPointer)) {
      return;
    }
    worklist.push_back(newLoad);
  };

  uint64_t rewritten = 0;
  while (!worklist.empty()) {
    llvm::LoadInst *load = worklist.back();
    worklist.pop_back();
    if (load == nullptr || load->getParent() == nullptr ||
        load->isVolatile() || load->isAtomic()) {
      continue;
    }
    // InstCombine also folds a select of register pointers into
    // `load(select i1 %cond, ptr @R1, ptr @R2)`.  Expose both sides as direct
    // register loads so local range SSA sees the reads instead of leaving a
    // raw load that bypasses the SSA value graph.
    if (auto *pointerSelect =
            llvm::dyn_cast<llvm::SelectInst>(load->getPointerOperand())) {
      if (!dominates(*pointerSelect, *load)) {
        continue;
      }
      llvm::GlobalVariable *trueGlobal =
          registerGlobalFromValue(pointerSelect->getTrueValue(), units);
      llvm::GlobalVariable *falseGlobal =
          registerGlobalFromValue(pointerSelect->getFalseValue(), units);
      const bool trueIsRegister = trueGlobal != nullptr;
      const bool falseIsRegister = falseGlobal != nullptr;
      if (!trueIsRegister && !falseIsRegister) {
        continue;
      }
      if ((trueIsRegister &&
           !valueTypeMatchesRegisterStorage(load->getType(), *trueGlobal)) ||
          (falseIsRegister &&
           !valueTypeMatchesRegisterStorage(load->getType(), *falseGlobal))) {
        continue;
      }
      const llvm::DataLayout &dataLayout = module.getDataLayout();
      // select 两侧（无论普通内存侧还是寄存器全局侧）都必须按原访问宽度/
      // 对齐可解引用：寄存器全局也可能对齐不足或是 extern_weak；否则拆分
      // 会在条件选择另一侧时产生 speculative load。
      if (
          !llvm::isDereferenceableAndAlignedPointer(
              pointerSelect->getTrueValue(), load->getType(), load->getAlign(),
              dataLayout, load)) {
        continue;
      }
      if (
          !llvm::isDereferenceableAndAlignedPointer(
              pointerSelect->getFalseValue(), load->getType(),
              load->getAlign(), dataLayout, load)) {
        continue;
      }

      llvm::IRBuilder<> builder(load);
      std::string baseName = load->getName().str();
      llvm::Value *truePointer =
          trueIsRegister ? static_cast<llvm::Value *>(trueGlobal)
                         : pointerSelect->getTrueValue();
      auto *trueLoad = builder.CreateLoad(
          load->getType(), truePointer,
          baseName.empty()
              ? ""
              : baseName + (trueIsRegister ? ".regload.true"
                                           : ".memload.true"));
      trueLoad->setAlignment(load->getAlign());
      trueLoad->copyMetadata(*load);
      if (trueIsRegister) {
        const RegisterUnit &trueUnit = units.find(trueGlobal)->second;
        trueLoad->setMetadata("notdec.register.access",
                              registerAccessNode(module.getContext(), trueUnit));
      } else {
        trueLoad->setMetadata("notdec.register.access", nullptr);
      }
      llvm::Value *falsePointer =
          falseIsRegister ? static_cast<llvm::Value *>(falseGlobal)
                          : pointerSelect->getFalseValue();
      auto *falseLoad = builder.CreateLoad(
          load->getType(), falsePointer,
          baseName.empty()
              ? ""
              : baseName + (falseIsRegister ? ".regload.false"
                                            : ".memload.false"));
      falseLoad->setAlignment(load->getAlign());
      falseLoad->copyMetadata(*load);
      if (falseIsRegister) {
        const RegisterUnit &falseUnit = units.find(falseGlobal)->second;
        falseLoad->setMetadata(
            "notdec.register.access",
            registerAccessNode(module.getContext(), falseUnit));
      } else {
        falseLoad->setMetadata("notdec.register.access", nullptr);
      }
      auto *valueSelect = builder.CreateSelect(
          pointerSelect->getCondition(), trueLoad, falseLoad,
          baseName.empty() ? "" : baseName + ".regsel");
      load->replaceAllUsesWith(valueSelect);
      pushNewLoad(trueLoad, pointerSelect);
      pushNewLoad(falseLoad, pointerSelect);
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

    const unsigned incomingCount = pointerPhi->getNumIncomingValues();
    if (incomingCount == 0) {
      continue;
    }
    std::vector<llvm::GlobalVariable *> incomingGlobals(incomingCount, nullptr);
    bool anyRegisterPointer = false;
    bool allDirectRegisterGlobals = true;
    bool canRewrite = true;
    for (unsigned index = 0; index < incomingCount; ++index) {
      llvm::Value *incoming = pointerPhi->getIncomingValue(index);
      llvm::GlobalVariable *global = registerGlobalFromValue(incoming, units);
      if (global != nullptr) {
        if (!valueTypeMatchesRegisterStorage(load->getType(), *global)) {
          canRewrite = false;
          break;
        }
        incomingGlobals[index] = global;
        anyRegisterPointer = true;
      } else {
        allDirectRegisterGlobals = false;
        if (pointerValueReferencesRegisterGlobal(incoming, units)) {
          anyRegisterPointer = true;
        }
      }
    }
    // 至少要暴露一条寄存器读才有规整价值；无寄存器入边的普通指针 PHI 保持
    // 原样，避免无意义改写内存访问形态。
    if (!canRewrite || !anyRegisterPointer) {
      continue;
    }
    if (allDirectRegisterGlobals) {
      llvm::SmallPtrSet<llvm::GlobalVariable *, 8> incomingGlobalSet;
      for (llvm::GlobalVariable *global : incomingGlobals) {
        if (global != nullptr) {
          incomingGlobalSet.insert(global);
        }
      }
      if (!loadIsHoistableWithinBlockForRegisterPhi(*load, incomingGlobalSet,
                                                    units)) {
        continue;
      }
    } else if (!loadIsHoistableWithinBlock(*load)) {
      continue;
    }
    for (unsigned index = 0; index < incomingCount && canRewrite; ++index) {
      llvm::BasicBlock *pred = pointerPhi->getIncomingBlock(index);
      llvm::Instruction *terminator =
          pred != nullptr ? pred->getTerminator() : nullptr;
      if (allDirectRegisterGlobals) {
        // 纯寄存器旧路径也拒绝 call/invoke/callbr/有副作用终结指令，避免把
        // 寄存器 load 插到写寄存器调用之前读到旧值。
        if (!terminatorIsPureForHoist(terminator)) {
          canRewrite = false;
        }
      } else if (!terminatorOnlyTargets(terminator,
                                        pointerPhi->getParent())) {
        // 混合 PHI 的全部入边（含寄存器侧）都必须安全且无其他后继路径。
        canRewrite = false;
      }
    }
    if (!canRewrite) {
      continue;
    }

    auto *valuePhi = llvm::PHINode::Create(
        load->getType(), incomingCount,
        load->getName().empty()
            ? ""
            : (load->getName() +
               (allDirectRegisterGlobals ? ".regphi" : ".mixedphi")),
        pointerPhi->getParent()->getFirstNonPHIIt());
    // 同一前驱块可能通过 switch 的多个 case 指向 merge 而贡献多条 incoming
    // 项；按 pred 复用同一条 LoadInst，避免同块重复 load 或非法 PHI。
    llvm::DenseMap<llvm::BasicBlock *, llvm::LoadInst *> loadsByPred;
    for (unsigned index = 0; index < incomingCount; ++index) {
      llvm::BasicBlock *pred = pointerPhi->getIncomingBlock(index);
      llvm::GlobalVariable *registerGlobal = incomingGlobals[index];
      llvm::LoadInst *incomingLoad = nullptr;
      auto existing = loadsByPred.find(pred);
      if (existing != loadsByPred.end()) {
        incomingLoad = existing->second;
      } else {
        llvm::IRBuilder<> builder(pred->getTerminator());
        llvm::Value *pointer =
            registerGlobal != nullptr
                ? static_cast<llvm::Value *>(registerGlobal)
                : pointerPhi->getIncomingValue(index);
        incomingLoad = builder.CreateLoad(
            load->getType(), pointer,
            load->getName().empty()
                ? ""
                : (load->getName() +
                   (registerGlobal != nullptr ? ".regload" : ".memload")));
        incomingLoad->setAlignment(load->getAlign());
        incomingLoad->copyMetadata(*load);
        if (registerGlobal != nullptr) {
          const RegisterUnit &unit = units.find(registerGlobal)->second;
          incomingLoad->setMetadata(
              "notdec.register.access",
              registerAccessNode(module.getContext(), unit));
        } else {
          incomingLoad->setMetadata("notdec.register.access", nullptr);
        }
        loadsByPred[pred] = incomingLoad;
        pushNewLoad(incomingLoad, pointerPhi);
      }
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
