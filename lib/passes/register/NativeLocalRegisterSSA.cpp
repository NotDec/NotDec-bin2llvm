#include "notdec-bin2llvm/passes/register/NativeLocalRegisterSSA.h"

#include "RegisterEliminationInternal.h"
#include "RegisterSummaryInternal.h"

#include "notdec-bin2llvm/passes/register/NativeRegisterSummary.h"
#include "notdec-bin2llvm/passes/stack/NativeSpillReloadForward.h"
#include "notdec-bin2llvm/passes/stack/NativeStackCanaryCleanup.h"
#include "notdec-bin2llvm/passes/vararg/NativeVarArgRewrite.h"

#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/Analysis/CGSCCPassManager.h"
#include "llvm/Analysis/LoopAnalysisManager.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PassManager.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/raw_ostream.h"

#include <chrono>
#include <cstdlib>
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/InstCombine/InstCombine.h"
#include "llvm/Transforms/Scalar/BDCE.h"
#include "llvm/Transforms/Scalar/SimplifyCFG.h"
#include "llvm/Transforms/Utils/Local.h"

#include <map>
#include <set>
#include <string>

namespace notdec::bin2llvm {

namespace {

bool localTimingEnabled() { return std::getenv("NOTDEC_TIMING") != nullptr; }

double localSecondsSince(std::chrono::steady_clock::time_point start) {
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
      .count();
}

void printLocalTiming(llvm::StringRef what, double seconds) {
  if (localTimingEnabled()) {
    llvm::errs() << "[timing] local-register-ssa " << what << ": "
                 << llvm::format("%.2f", seconds) << " s\n";
  }
}

// 调用点提示的身份匹配：caller 必须相同；block 非空时还要匹配基本块；
// indirect=true 只匹配没有直接 callee 的调用，否则 callee 名必须相同。
bool callsiteHintIdentityMatches(const NativeCallsiteHint &hint,
                                 const llvm::CallBase &call) {
  const llvm::Function *function = call.getFunction();
  if (function == nullptr || hint.Caller != function->getName()) {
    return false;
  }
  if (!hint.Block.empty() &&
      (call.getParent() == nullptr ||
       hint.Block != call.getParent()->getName())) {
    return false;
  }
  llvm::Function *callee = call.getCalledFunction();
  if (hint.Indirect) {
    return callee == nullptr;
  }
  return callee != nullptr && !hint.Callee.empty() &&
         hint.Callee == callee->getName();
}

// occurrence 是同一身份（caller/block/indirect 或 callee）下的 0 基序号。
unsigned callsiteHintOccurrence(const NativeCallsiteHint &hint,
                                const llvm::CallBase &call) {
  unsigned occurrence = 0;
  if (call.getFunction() == nullptr) {
    return occurrence;
  }
  auto matchesBefore = [&](const llvm::Instruction &inst) {
    if (&inst == &call) {
      return false;
    }
    const auto *candidate = llvm::dyn_cast<llvm::CallBase>(&inst);
    return candidate != nullptr &&
           callsiteHintIdentityMatches(hint, *candidate);
  };
  if (!hint.Block.empty()) {
    if (call.getParent() == nullptr) {
      return occurrence;
    }
    for (const llvm::Instruction &inst : *call.getParent()) {
      if (&inst == &call) {
        break;
      }
      if (matchesBefore(inst)) {
        ++occurrence;
      }
    }
    return occurrence;
  }
  for (const llvm::BasicBlock &block : *call.getFunction()) {
    for (const llvm::Instruction &inst : block) {
      if (&inst == &call) {
        return occurrence;
      }
      if (matchesBefore(inst)) {
        ++occurrence;
      }
    }
  }
  return occurrence;
}

const NativeCallsiteHint *findCallsiteHint(
    const llvm::CallBase &call,
    llvm::ArrayRef<NativeCallsiteHint> hints) {
  for (const NativeCallsiteHint &hint : hints) {
    if (!callsiteHintIdentityMatches(hint, call)) {
      continue;
    }
    if (callsiteHintOccurrence(hint, call) == hint.Occurrence) {
      return &hint;
    }
  }
  // Stage 稳定回退：hint.Block 非空但 caller 中不存在该名基本块（例如
  // 块在早期 stage 已合并/重命名）、hint.Occurrence==0、且 caller 内同
  // (callee/indirect) 身份调用点恰好只有一个时，安全匹配该唯一调用点。
  // 同 callee 有 >=2 个调用点时绝不回退。
  const llvm::Function *callerFunction = call.getFunction();
  if (callerFunction != nullptr) {
    auto identityIgnoringBlock = [](const NativeCallsiteHint &hint,
                                    const llvm::CallBase &candidate) {
      const llvm::Function *function = candidate.getFunction();
      if (function == nullptr || hint.Caller != function->getName()) {
        return false;
      }
      llvm::Function *callee = candidate.getCalledFunction();
      if (hint.Indirect) {
        return callee == nullptr;
      }
      return callee != nullptr && !hint.Callee.empty() &&
             hint.Callee == callee->getName();
    };
    for (const NativeCallsiteHint &hint : hints) {
      if (hint.Block.empty() || hint.Occurrence != 0 ||
          !identityIgnoringBlock(hint, call)) {
        continue;
      }
      bool blockExists = false;
      for (const llvm::BasicBlock &block : *callerFunction) {
        if (block.getName() == hint.Block) {
          blockExists = true;
          break;
        }
      }
      if (blockExists) {
        continue;
      }
      unsigned matchingCalls = 0;
      for (const llvm::Instruction &inst : llvm::instructions(*callerFunction)) {
        const auto *candidate = llvm::dyn_cast<llvm::CallBase>(&inst);
        if (candidate != nullptr && identityIgnoringBlock(hint, *candidate)) {
          ++matchingCalls;
        }
      }
      if (matchingCalls == 1) {
        return &hint;
      }
    }
  }
  return nullptr;
}

// 对关心（Params/Returns/NoReturn）的 hint 在扫描完成后显式告警未匹配者，
// 避免 stage 间块名失配静默 no-op。
void warnUnmatchedCallsiteHints(llvm::Module &module,
                                llvm::ArrayRef<NativeCallsiteHint> hints) {
  if (hints.empty()) {
    return;
  }
  std::vector<unsigned> matched(hints.size(), 0);
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr) {
        continue;
      }
      if (const NativeCallsiteHint *hint = findCallsiteHint(*call, hints)) {
        ++matched[static_cast<size_t>(hint - hints.data())];
      }
    }
  }
  for (size_t i = 0; i < hints.size(); ++i) {
    const NativeCallsiteHint &hint = hints[i];
    if (matched[i] == 0 &&
        (hint.Params.has_value() || hint.Returns.has_value() ||
         hint.NoReturn.has_value())) {
      llvm::errs() << "warning: unmatched callsite semantic hint: caller="
                   << hint.Caller << " callee=" << hint.Callee
                   << " block=" << hint.Block
                   << " occurrence=" << hint.Occurrence << "\n";
    }
  }
}

std::optional<NativeRegisterCallInputSlot>
callInputSlotForHintParam(const NativeRegisterSlotSpec &spec,
                          const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
                          llvm::Module &module) {
  std::optional<NativeSignatureSlot> slot =
      explicitRegisterSlot(spec, units, module);
  if (!slot) {
    return std::nullopt;
  }
  return callInputSlot(*slot);
}

// 用户标注的 noreturn 调用点：和已知外部原型一样截断其后继。
bool truncateCallsiteHintNoReturnCalls(
    llvm::Module &module, llvm::ArrayRef<NativeCallsiteHint> hints) {
  std::vector<std::pair<llvm::Instruction *, llvm::Function *>> work;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::BasicBlock &block : function) {
      for (llvm::Instruction &inst : block) {
        auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
        if (call == nullptr || call->getNextNode() == nullptr) {
          continue;
        }
        const NativeCallsiteHint *hint = findCallsiteHint(*call, hints);
        if (hint == nullptr || !hint->NoReturn.has_value() ||
            !*hint->NoReturn) {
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

// 把逐调用点的变参个数固化成临时 metadata，供只读 Phase 2 与 Phase 3 消费。
// 缺省的一侧用 -1 表示不限制。
void attachCallsiteVarArgHintMetadata(
    llvm::Module &module, llvm::ArrayRef<NativeCallsiteHint> hints) {
  llvm::LLVMContext &context = module.getContext();
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr) {
        continue;
      }
      const NativeCallsiteHint *hint = findCallsiteHint(*call, hints);
      if (hint == nullptr ||
          (!hint->VarArgIntArgs.has_value() &&
           !hint->VarArgFloatArgs.has_value())) {
        continue;
      }
      int64_t intCount =
          hint->VarArgIntArgs ? static_cast<int64_t>(*hint->VarArgIntArgs) : -1;
      int64_t floatCount = hint->VarArgFloatArgs
                               ? static_cast<int64_t>(*hint->VarArgFloatArgs)
                               : -1;
      llvm::Type *i64 = llvm::Type::getInt64Ty(context);
      llvm::Metadata *fields[] = {
          llvm::ConstantAsMetadata::get(
              llvm::ConstantInt::get(i64, intCount, /*isSigned=*/true)),
          llvm::ConstantAsMetadata::get(
              llvm::ConstantInt::get(i64, floatCount, /*isSigned=*/true)),
      };
      call->setMetadata("notdec.callsite_vararg_hint",
                        llvm::MDNode::get(context, fields));
    }
  }
}

// 在局部 range SSA 清理 @RSP 读写之前，把每个可分析调用点的当前 SP
// 相对 notdec_stack.native 的字节偏移固化成临时 metadata。Phase 2/3 只
// 看到清理后的 IR，无法再重建该偏移；没有它时 ABI 栈实参槽会被错误地
// 映射到 native frame+0。
void captureCallsiteStackPointerOffsets(llvm::Module &module,
                                        llvm::StringRef stackPointerName,
                                        llvm::DenseSet<llvm::CallBase *>
                                            &dynamicSpCallsites) {
  if (stackPointerName.empty()) {
    return;
  }
  llvm::GlobalVariable *stackPointer =
      findNativeStackPointerGlobal(module, stackPointerName);
  if (stackPointer == nullptr) {
    return;
  }
  llvm::Type *i64 = llvm::Type::getInt64Ty(module.getContext());
  for (llvm::Function &function : module) {
    if (function.isDeclaration() || function.empty()) {
      continue;
    }
    // 叶函数没有可分析的调用点，没必要为它建整函数的栈地址定点；函数内
    // 没有写过 SP（直接 store 或 partial_write）时动态 SP 不存在，也不登记。
    bool hasCall = false;
    bool hasStackPointerStore = false;
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
        if (isAnalyzableCall(*call)) {
          hasCall = true;
        }
        if (std::optional<NativeRegisterPartialWriteInfo> partial =
                parseNativeRegisterPartialWrite(*call);
            partial && partial->Global == stackPointer) {
          hasStackPointerStore = true;
        }
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        if (store->getPointerOperand()->stripPointerCasts() ==
            stackPointer) {
          hasStackPointerStore = true;
        }
      }
    }
    if (!hasCall) {
      continue;
    }
    std::optional<std::pair<llvm::AllocaInst *, int64_t>> frame =
        nativeFrameOrigin(function);
    // nativeFrameOrigin 把 alloca 起点定位在 EntrySP - frameSize。
    int64_t frameSize = frame ? -frame->second : 0;
    if (!frame || frameSize <= 0) {
      // 没有静态栈帧时，SP 被写过即意味着当前 SP 是动态值：所有可分析
      // 调用点都登记为动态，由 builder 发 callsite_sp 锚点固化 SP SSA 值。
      if (hasStackPointerStore) {
        for (llvm::Instruction &inst : llvm::instructions(function)) {
          auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
          if (call != nullptr && isAnalyzableCall(*call)) {
            dynamicSpCallsites.insert(call);
          }
        }
      }
      continue;
    }
    NativeStackAddressAnalysis analysis(function, stackPointer,
                                        stackPointerName);
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr || !isAnalyzableCall(*call)) {
        continue;
      }
      std::optional<NativeStackAddress> address =
          analysis.stackPointerBefore(*call);
      bool resolved = false;
      int64_t frameOffset = 0;
      if (address) {
        if (address->Kind == NativeStackAddressKind::NativeFrame) {
          // 其它 alloca 的偏移不能套到本函数的 notdec_stack.native 上。
          if (address->Base == frame->first) {
            frameOffset = address->Offset;
            resolved = true;
          }
        } else if (address->Kind ==
                   NativeStackAddressKind::EntryStackPointer) {
          // frame 覆盖 [EntrySP - frameSize, EntrySP)，入口偏移 entryOff
          // 对应的帧内偏移是 entryOff + frameSize。
          frameOffset = address->Offset - frame->second;
          resolved = true;
        }
      }
      if (resolved && frameOffset >= 0 && frameOffset < frameSize) {
        llvm::Metadata *fields[] = {llvm::ConstantAsMetadata::get(
            llvm::ConstantInt::get(i64, frameOffset))};
        call->setMetadata("notdec.callsite_sp_offset",
                          llvm::MDNode::get(module.getContext(), fields));
        continue;
      }
      // 解析不到合法静态帧偏移（动态 SP / 越界）且 SP 被写过：登记为动态
      // 调用点，后续由 builder 固化调用瞬间的 SP SSA 值。
      if (hasStackPointerStore) {
        dynamicSpCallsites.insert(call);
      }
    }
  }
}

void runLocalSimplification(llvm::Module &module) {
  llvm::LoopAnalysisManager loopAnalysis;
  llvm::FunctionAnalysisManager functionAnalysis;
  llvm::CGSCCAnalysisManager cgsccAnalysis;
  llvm::ModuleAnalysisManager moduleAnalysis;
  llvm::PassBuilder builder;
  builder.registerModuleAnalyses(moduleAnalysis);
  builder.registerCGSCCAnalyses(cgsccAnalysis);
  builder.registerFunctionAnalyses(functionAnalysis);
  builder.registerLoopAnalyses(loopAnalysis);
  builder.crossRegisterProxies(loopAnalysis, functionAnalysis, cgsccAnalysis,
                               moduleAnalysis);

  llvm::FunctionPassManager functionPasses;
  functionPasses.addPass(llvm::InstCombinePass());
  functionPasses.addPass(llvm::BDCEPass());
  // BDCE 切掉死位生产者后会留下可折叠的 zext/trunc/and/or 残余，再折一次。
  functionPasses.addPass(llvm::InstCombinePass());
  functionPasses.addPass(llvm::SimplifyCFGPass());
  for (llvm::Function &function : module) {
    if (!function.isDeclaration()) {
      functionPasses.run(function, functionAnalysis);
    }
  }
}

} // namespace


namespace {

std::set<std::string> readPreservedFunctionNames(const llvm::Module &module) {
  std::set<std::string> names;
  const llvm::NamedMDNode *named =
      module.getNamedMetadata("notdec.preserved.functions");
  if (named == nullptr) {
    return names;
  }
  for (const llvm::MDNode *node : named->operands()) {
    if (node == nullptr || node->getNumOperands() != 1) {
      continue;
    }
    if (auto *text =
            llvm::dyn_cast<llvm::MDString>(node->getOperand(0).get())) {
      names.insert(text->getString().str());
    }
  }
  return names;
}

// 纯外部转发 thunk：无参数、void 返回、单基本块、块内只有一条无参 void
// 直接调用和一条无返回值终止指令。目标可以是外部声明，也可以沿有限深度的
// 纯 thunk 链最终落到外部声明；visited 防止环。
llvm::Function *pureExternalThunkTarget(llvm::Function &function) {
  llvm::SmallPtrSet<llvm::Function *, 8> visited;
  llvm::Function *current = &function;
  while (true) {
    if (!visited.insert(current).second) {
      return nullptr;
    }
    if (current->isDeclaration() || current->isIntrinsic() ||
        current->getName().starts_with("notdec.") || !current->arg_empty() ||
        !current->getReturnType()->isVoidTy() || current->size() != 1) {
      return nullptr;
    }
    llvm::CallInst *forwardCall = nullptr;
    bool sawTerminator = false;
    for (llvm::Instruction &inst : current->getEntryBlock()) {
      if (inst.isDebugOrPseudoInst()) {
        continue;
      }
      if (auto *call = llvm::dyn_cast<llvm::CallInst>(&inst)) {
        if (forwardCall != nullptr) {
          return nullptr;
        }
        forwardCall = call;
        continue;
      }
      if (inst.isTerminator()) {
        if (sawTerminator) {
          return nullptr;
        }
        sawTerminator = true;
        if (auto *ret = llvm::dyn_cast<llvm::ReturnInst>(&inst)) {
          if (ret->getReturnValue() != nullptr) {
            return nullptr;
          }
        } else if (!llvm::isa<llvm::UnreachableInst>(&inst)) {
          return nullptr;
        }
        continue;
      }
      return nullptr;
    }
    if (forwardCall == nullptr || !sawTerminator) {
      return nullptr;
    }
    llvm::Function *target = forwardCall->getCalledFunction();
    if (target == nullptr || target == current || target->isIntrinsic() ||
        target->getName().starts_with("notdec.") || !forwardCall->arg_empty() ||
        !target->arg_empty() || !target->getReturnType()->isVoidTy() ||
        forwardCall->getFunctionType() != target->getFunctionType()) {
      return nullptr;
    }
    if (target->isDeclaration()) {
      return target;
    }
    current = target;
  }
}

// 把所有纯外部 thunk 的直接调用点改写成对最终外部声明的调用。死 thunk
// 只有在内部链接、无剩余使用、未被 preserved、未被 pin 时才删除；被取地址
// 或被显式保留的定义必须留下。
unsigned forwardPureExternalThunks(llvm::Module &module) {
  std::vector<std::pair<llvm::Function *, llvm::Function *>> thunks;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    if (llvm::Function *target = pureExternalThunkTarget(function)) {
      thunks.emplace_back(&function, target);
    }
  }

  unsigned forwardedCalls = 0;
  std::set<llvm::Function *> forwardedThunks;
  for (const auto &[thunk, target] : thunks) {
    std::vector<llvm::CallBase *> calls;
    for (llvm::Use &use : thunk->uses()) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(use.getUser());
      if (call == nullptr || !call->isCallee(&use) || !call->arg_empty() ||
          call->getFunctionType() != target->getFunctionType()) {
        continue;
      }
      calls.push_back(call);
    }
    if (calls.empty()) {
      continue;
    }
    forwardedThunks.insert(thunk);
    for (llvm::CallBase *call : calls) {
      call->setCalledFunction(target);
      ++forwardedCalls;
    }
  }

  std::set<std::string> preserved = readPreservedFunctionNames(module);
  for (const auto &[thunk, target] : thunks) {
    (void)target;
    // 只删除因本次转发而变死的 thunk。转发前就没有任何调用点的函数即使形状
    // 相同也不动：它可能是用户显式构造、仍在后续阶段/工具中使用的定义。
    if (forwardedThunks.count(thunk) == 0) {
      continue;
    }
    if (thunk->hasLocalLinkage() && thunk->use_empty() &&
        preserved.count(thunk->getName().str()) == 0 &&
        !thunk->hasMetadata("notdec.register.pinned")) {
      thunk->eraseFromParent();
    }
  }
  return forwardedCalls;
}

// NativeVarArgRewrite 只挂 !notdec.vararg / 插 va_start，改签名留给接口重建。
// 但 va_start 要求所在函数本身是变参的：在局部阶段先把带 metadata 的函数
// 换成"同样的参数 + ..."的新函数对象，调用点同步改，模块才能过 verify。
void retypeVarArgFunctions(llvm::Module &module) {
  std::vector<llvm::Function *> varargFunctions;
  for (llvm::Function &function : module) {
    if (!function.isDeclaration() && isNativeVarArgFunction(function) &&
        !function.isVarArg()) {
      varargFunctions.push_back(&function);
    }
  }
  for (llvm::Function *old : varargFunctions) {
    std::vector<llvm::Type *> params;
    for (llvm::Argument &arg : old->args()) {
      params.push_back(arg.getType());
    }
    llvm::FunctionType *newType = llvm::FunctionType::get(
        old->getReturnType(), params, /*isVarArg=*/true);
    llvm::Function *newFunction = createReplacementFunction(*old, *newType);
    newFunction->splice(newFunction->end(), old);
    // 直接调用点：换 callee 并同步 call 的 FunctionType。
    std::vector<llvm::CallBase *> calleeCalls;
    for (llvm::User *user : old->users()) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(user);
      if (call != nullptr && call->getCalledOperand() == old) {
        calleeCalls.push_back(call);
      }
    }
    for (llvm::CallBase *call : calleeCalls) {
      call->setCalledFunction(newFunction);
    }
    // 其余使用点（函数指针全局初始化器、ConstantExpr、llvm.used 等）必须走
    // Value::replaceAllUsesWith：它会分派到 Constant::handleOperandChange，
    // 重新构建 uniqued 常量。手写 User::replaceUsesOfWith 会直接改常量操作数、
    // 破坏常量的 uniquing map（在超大模块上表现为退出阶段堆损坏）。
    old->replaceAllUsesWith(newFunction);
    if (old->use_empty()) {
      old->eraseFromParent();
    }
  }
}

} // namespace

NativeLocalRegisterSSASummary
runNativeLocalRegisterSSA(llvm::Module &module,
                          const NativeLocalRegisterSSAOptions &options) {
  NativeLocalRegisterSSASummary summary;
  NativeExternalPrototypeMap externalPrototypes =
      defaultNativeExternalPrototypes();
  if (!options.ExternalPrototypesJsonPath.empty()) {
    std::string errorMessage;
    std::optional<NativeExternalPrototypeMap> loaded =
        loadNativeExternalPrototypesJson(options.ExternalPrototypesJsonPath,
                                         errorMessage);
    if (loaded) {
      for (auto &[name, prototype] : *loaded) {
        externalPrototypes[name] = std::move(prototype);
      }
    } else {
      llvm::errs() << "warning: failed to load external prototypes: "
                   << errorMessage << '\n';
    }
  }
  // 内联原型优先级最高，覆盖 JSON 与内置表。
  for (const auto &[name, prototype] : options.ExternalPrototypes) {
    externalPrototypes[name] = prototype;
  }
  auto tStart = std::chrono::steady_clock::now();
  auto tPhase = tStart;
  // 已知 noreturn 调用的后继截断：结构规范化，且必须在局部 SSA 之前完成，
  // 否则边界值会建立在不可达代码上。用户通过 functions[].attributes 声明的
  // doesNotReturn 与外部原型同等对待。
  std::set<llvm::Function *> declaredNoReturnFunctions;
  for (llvm::Function &function : module) {
    if (function.doesNotReturn()) {
      declaredNoReturnFunctions.insert(&function);
    }
  }
  truncateKnownNoReturnCalls(module, externalPrototypes, nullptr,
                             &declaredNoReturnFunctions);
  truncateCallsiteHintNoReturnCalls(module, options.CallsiteHints);
  // 变参提示在结构规整之前挂到真实调用指令上：此时还没有 call_in/call_out
  // 边界 helper 干扰 occurrence，block 名也还是用户配置里看到的名字。
  attachCallsiteVarArgHintMetadata(module, options.CallsiteHints);
  // 纯外部转发 thunk 必须在外部调用形状推断之前消掉：否则 thunk 的 0 参调用
  // 会把外部 callee 的元数拖成 0，调用者写入的寄存器证据也传不进真实调用点。
  // 转发后若目标已知 noreturn，调用者自身也要按同样的规则截断。
  if (options.RunPreNormalization && forwardPureExternalThunks(module) > 0) {
    truncateKnownNoReturnCalls(module, externalPrototypes, nullptr,
                               &declaredNoReturnFunctions);
  }
  printLocalTiming("noreturn-truncation", localSecondsSince(tPhase));
  tPhase = std::chrono::steady_clock::now();

  NativeRegisterEliminationOptions eliminationOptions;
  eliminationOptions.IgnoredRegisters = options.IgnoredRegisters;
  eliminationOptions.AttachMetadata = options.AttachMetadata;
  eliminationOptions.ExitAnchorsUseLiveOut = options.UseLiveOutFacts;
  if (std::optional<NativeAbiSpec> abiSpec = readNativeAbiMetadata(module);
      abiSpec && !abiSpec->StackPointerRegister.empty()) {
    eliminationOptions.IgnoredRegisters.insert(abiSpec->StackPointerRegister);
  }

  if (options.RunPreNormalization) {
    // 栈 canary 检查会制造"读 canary -> 比较 -> 分支"的死依赖，先把整段
    // 识别掉；否则局部 SSA 会给 canary 寄存器造入口读。
    NativeStackCanaryCleanupSummary canary =
        runNativeStackCanaryCleanup(module);
    if (options.PrintSummary) {
      printNativeStackCanaryCleanupSummary(canary, llvm::errs());
    }
  }

  printLocalTiming("canary-cleanup", localSecondsSince(tPhase));
  tPhase = std::chrono::steady_clock::now();
  std::map<llvm::GlobalVariable *, RegisterUnit> units =
      collectRegisterUnits(module);
  if (units.empty()) {
    return summary;
  }
  if (options.RunPreNormalization) {
    // 寄存器指针 PHI load（InstCombine 折叠出来的 `%p = phi ptr [...]` 形式）
    // 和 x87 窗口访问必须先规整成局部 SSA 认得的形态。
    (void)canonicalizeRegisterPointerPhiLoads(module, units);
    (void)canonicalizeX87WindowAccesses(module, units);
  }
  printLocalTiming("canonicalize", localSecondsSince(tPhase));
  tPhase = std::chrono::steady_clock::now();
  AbiFacts abi = collectAbiFacts(module, units);
  // 必须在 vararg 改写 / spill-reload 前向等前置规整之前采集：这些步骤可能
  // 删除或改写 @RSP 的 store。也必须在 builder 删除 @RSP 读写之前。
  llvm::DenseSet<llvm::CallBase *> dynamicSpCallsites;
  captureCallsiteStackPointerOffsets(module, abi.StackPointer,
                                     dynamicSpCallsites);

  if (options.RunPreNormalization && options.EnableVarArgRecovery) {
    // 变参序言恢复：否则保存区会把 6 个 GPR + 8 个 XMM 全变成假形参。
    NativeVarArgRewriteOptions varArgOptions;
    varArgOptions.RewriteVarArgs = true;
    varArgOptions.AttachMetadata = true;
    NativeVarArgRewriteSummary varArgSummary =
        runNativeVarArgRewrite(module, varArgOptions);
    if (options.PrintSummary) {
      printNativeVarArgRewriteSummary(varArgSummary, llvm::errs());
    }
    retypeVarArgFunctions(module);
    printLocalTiming("vararg-rewrite", localSecondsSince(tPhase));
    tPhase = std::chrono::steady_clock::now();
  }

  // 前置规整：把"寄存器 spill 到固定栈槽、调用后 reload 回来再写回寄存器"的
  // 模式前向成普通 SSA 值。否则局部 SSA 会把 callee-saved 的保存/恢复当成
  // 真正的入口读，接口里凭空多出 RBX/RBP/R12-R15 形参。
  {
    std::vector<llvm::GlobalVariable *> registerGlobals;
    registerGlobals.reserve(units.size());
    for (auto &[global, unit] : units) {
      (void)unit;
      registerGlobals.push_back(global);
    }
    NativeSpillReloadForwardSummary spillForward =
        forwardNativeSpillReloads(module, abi.StackPointer, registerGlobals,
                                  /*forwardCrossBlockSaves=*/true);
    if (options.PrintSummary) {
      printNativeSpillReloadForwardSummary(spillForward, llvm::errs());
    }
  }

  printLocalTiming("spill-forward", localSecondsSince(tPhase));
  tPhase = std::chrono::steady_clock::now();
  NativeExternalCallShapeMap externalShapes =
      buildExternalCallShapes(module, units, abi, externalPrototypes);
  // 记录推断前没有内置/JSON 原型的外部声明。inferExternalCallShapes 会把
  // 推断出的未知外部原型写回 externalPrototypes；接口重建阶段拿不到这份
  // 可变 map，所以只对这些声明落一份临时 metadata 交接固定前缀。
  std::set<std::string> inferredExternalCallees;
  for (llvm::Function &function : module) {
    if (!function.isDeclaration() || function.isIntrinsic() ||
        function.getName().starts_with("notdec.")) {
      continue;
    }
    if (lookupNativeExternalPrototype(externalPrototypes,
                                      function.getName()) == nullptr) {
      inferredExternalCallees.insert(function.getName().str());
    }
  }
  std::vector<NativeRegisterCallInputSlot> evidenceSlots =
      unknownExternalEvidenceSlots(abi, module);

  NativeRegisterSummaryOptions summaryOptions;
  // Phase 2 从 !notdec.register.summary 读结构效应事实（边界 IR 里已经没有
  // 寄存器读写可以扫描了），所以这里必须把事实落到 metadata 上。
  summaryOptions.AttachMetadata = options.AttachFactsMetadata;
  summaryOptions.PrintSummary = false;
  summaryOptions.IgnoredRegisters = eliminationOptions.IgnoredRegisters;
  summaryOptions.ExternalCallShapes = externalShapes;
  summaryOptions.UnknownExternalInputPolicy =
      NativeRegisterUnknownExternalInputPolicy::NoInputs;
  summaryOptions.RunTopDownLiveness = options.UseLiveOutFacts;
  // 未知外部/已知 vararg 的调用点证据只在底部向上状态稳定时采集。这里仍然
  // 是只读 pre-pass，不能用 top-down 活跃性改写证据语义。
  summaryOptions.CollectExternalCallsiteEvidence = true;
  summaryOptions.ExternalEvidenceSlots = evidenceSlots;
  NativeRegisterSummary preSummary =
      runNativeRegisterSummary(module, summaryOptions);
  std::map<llvm::Function *, FunctionSummaryFacts> facts =
      summaryFactsByFunction(preSummary, module);

  // 复用旧路径已经验证过的逐调用点形状推断：FloatLocal / ConsumedLocal /
  // CallerInput / ExplicitCopy / 栈槽边界 / 已知 vararg 尾参都在这里处理。
  // 推断会为未知外部 callee 生成统一原型（固定 min + 逐点尾巴），并把已知
  // vararg 的精确尾参写进对应调用点 shape。
  std::vector<NativeRegisterEliminationWarning> externalInferenceWarnings;
  NativeExternalCallsiteShapeMap externalCallsiteShapes =
      inferExternalCallShapes(externalPrototypes, preSummary, units,
                              externalInferenceWarnings);
  // 推断写回了未知外部原型：重新构建声明形状，未命中逐点 shape 的调用点
  // （例如各点元数一致的未知外部）才能拿到固定参数而不是所有证据槽。
  externalShapes =
      buildExternalCallShapes(module, units, abi, externalPrototypes);
  // 元数为 0 的未知外部调用点不会被 inferExternalCallShapes 写进 map。
  // 给它一个空 shape，builder 就不会退回“所有 ABI 证据槽”的盲采集。
  for (const NativeRegisterExternalCallsite &callsite :
       preSummary.ExternalCallsites) {
    if (callsite.Call == nullptr ||
        callsite.Kind != NativeRegisterExternalCallsiteKind::UnknownExternal ||
        callsite.Indirect ||
        externalCallsiteShapes.count(callsite.Call) != 0) {
      continue;
    }
    if (lookupNativeExternalPrototype(externalPrototypes,
                                      callsite.CalleeName) == nullptr) {
      externalCallsiteShapes.emplace(callsite.Call, NativeExternalCallShape{});
    }
  }

  // 未命中逐点 shape 的未知外部 callee 用声明的统一固定前缀；变参声明
  // 的固定前缀取“元数恰好等于 FixedArgs”的调用点证据，保留整数/浮点槽的
  // 真实寄存器顺序（不能只按 untyped integer 槽猜）。
  std::map<std::string, NativeExternalCallShape, std::less<>>
      inferredDeclarationShapes;
  for (const std::string &callee : inferredExternalCallees) {
    NativeExternalCallShape shape;
    auto declarationIt = externalShapes.find(callee);
    if (declarationIt != externalShapes.end()) {
      shape = declarationIt->second;
    }
    if (shape.VarArg) {
      for (const auto &[call, callsiteShape] : externalCallsiteShapes) {
        llvm::Function *called = call->getCalledFunction();
        if (called == nullptr || called->getName() != callee ||
            callsiteShape.Inputs.size() != shape.FixedArgs) {
          continue;
        }
        shape.Inputs = callsiteShape.Inputs;
        break;
      }
    }
    inferredDeclarationShapes.emplace(callee, std::move(shape));
  }
  if (!inferredDeclarationShapes.empty()) {
    attachNativeExternalInputMetadata(module, inferredDeclarationShapes);
  }

  // 间接调用没有 callee Function 对象。复用旧路径已经验证过的逐调用点证据
  // 推断（LocalDefinition / ForwardedEntry / CallClobber 分类），把结果同时交给
  // builder（只对本调用点推断出的槽生成 call_in）和接口重建（按同一份槽列表
  // 构造类型化函数指针调用）。空列表也要记录：它表示这个调用点推断为 0 参，
  // 不能退回“所有 ABI 证据槽”的盲采集。
  std::map<const llvm::CallBase *,
           std::vector<NativeRegisterCallInputSlot>>
      indirectInputs;
  inferIndirectCallInputs(preSummary, indirectInputs);
  for (const NativeRegisterExternalCallsite &callsite :
       preSummary.ExternalCallsites) {
    if (callsite.Call == nullptr || !callsite.Indirect ||
        callsite.Kind != NativeRegisterExternalCallsiteKind::UnknownExternal) {
      continue;
    }
    indirectInputs.emplace(callsite.Call,
                           std::vector<NativeRegisterCallInputSlot>{});
  }
  // 用户显式给出的间接调用输入槽覆盖静态推断：空列表同样合法（0 参）。
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr) {
        continue;
      }
      const NativeCallsiteHint *hint =
          findCallsiteHint(*call, options.CallsiteHints);
      if (hint == nullptr || !hint->Indirect || !hint->Params.has_value()) {
        continue;
      }
      std::vector<NativeRegisterCallInputSlot> slots;
      for (const NativeRegisterSlotSpec &spec : *hint->Params) {
        std::optional<NativeRegisterCallInputSlot> slot =
            callInputSlotForHintParam(spec, units, module);
        if (slot) {
          slots.push_back(std::move(*slot));
        }
      }
      indirectInputs[call] = std::move(slots);
    }
  }
  warnUnmatchedCallsiteHints(module, options.CallsiteHints);
  attachNativeIndirectInputMetadata(module, indirectInputs);

  // preSummary 是在形状推断之前算的：那时未知外部/间接调用还没有 Inputs，
  // 只穿过寄存器把入口参数透传给它们的内部包装函数（hexx64 的
  // FUN_4acf0 -> @qvfprintf、FUN_798c0 -> @_ZdlPvm）不会留下 MayUseEntry，
  // 调用点也不会生成 call_in。形状和间接输入现在都定了，按同一份调用点
  // 形状纯只读地重跑一次自底向上 summary，刷新 facts 和 Phase 2 读取的
  // !notdec.register.summary。preSummary 仍保留：刷新时
  // CollectExternalCallsiteEvidence=false，InternalVarArg 的调用点证据只能
  // 从 preSummary.ExternalCallsites 取。
  if (!inferredDeclarationShapes.empty() || !externalCallsiteShapes.empty() ||
      !indirectInputs.empty()) {
    NativeExternalCallsiteShapeMap refreshCallsiteShapes =
        externalCallsiteShapes;
    for (const auto &[call, inputs] : indirectInputs) {
      if (call == nullptr || refreshCallsiteShapes.count(call) != 0) {
        continue;
      }
      NativeExternalCallShape shape;
      shape.Inputs = inputs;
      refreshCallsiteShapes.emplace(call, std::move(shape));
    }
    NativeRegisterSummaryOptions refreshOptions;
    // attachMetadata 对五个 summary 键都是 setMetadata 覆写；这里再跑一次
    // AttachMetadata=true 只是替换旧节点，不会留下重复条目。
    refreshOptions.AttachMetadata = options.AttachFactsMetadata;
    refreshOptions.PrintSummary = false;
    refreshOptions.IgnoredRegisters = eliminationOptions.IgnoredRegisters;
    refreshOptions.ExternalCallShapes = externalShapes;
    refreshOptions.ExternalCallsiteShapes = std::move(refreshCallsiteShapes);
    // NoInputs 只作用于仍未推断出形状的调用；刷新时那些调用的 Inputs 已经
    // 由上面的 map 表达，不能再退回“所有 ABI 证据槽”的盲采集。
    refreshOptions.UnknownExternalInputPolicy =
        NativeRegisterUnknownExternalInputPolicy::NoInputs;
    refreshOptions.RunTopDownLiveness = options.UseLiveOutFacts;
    refreshOptions.CollectExternalCallsiteEvidence = false;
    NativeRegisterSummary refreshedSummary =
        runNativeRegisterSummary(module, refreshOptions);
    facts = summaryFactsByFunction(refreshedSummary, module);
  }

  printLocalTiming("summary", localSecondsSince(tPhase));
  tPhase = std::chrono::steady_clock::now();
  SignatureRewriteState signatureState;
  signatureState.DynamicSpCallsites = dynamicSpCallsites;
  signatureState.LocalEvidenceSlots = evidenceSlots;
  signatureState.LocalExternalShapes = &externalShapes;
  signatureState.LocalExternalCallsiteShapes = &externalCallsiteShapes;
  signatureState.IndirectCallInputs = std::move(indirectInputs);
  // 复用旧路径已经验证过的内部 vararg 逐调用点证据：preSummary 在
  // CollectExternalCallsiteEvidence=true 下采集了全部 InternalVarArg 调用点，
  // 这里必须在 builder 改任何 IR 之前把 AL（SseVarArgCount）算出来——builder
  // 后续会删除/改写 @RAX 的 store，之后就算不出来了。
  for (const NativeRegisterExternalCallsite &callsite :
       preSummary.ExternalCallsites) {
    if (callsite.Kind != NativeRegisterExternalCallsiteKind::InternalVarArg ||
        callsite.Call == nullptr) {
      continue;
    }
    SignatureRewriteState::InternalVarArgCallsiteInfo info;
    info.SseVarArgCount = constantLowByteBeforeCall(callsite, units, "RAX");
    info.Evidence = callsite;
    signatureState.InternalVarArgCallsites.emplace(callsite.Call,
                                                   std::move(info));
  }
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    ++summary.FunctionsSeen;
    NativeRegisterEliminationFunctionSummary functionSummary;
    FunctionBuilder builder(function, units, facts, abi, eliminationOptions,
                            functionSummary, signatureState,
                            /*localBoundary=*/true);
    builder.run();
    summary.LoadsSeen += functionSummary.LoadsSeen;
    summary.LoadsReplaced += functionSummary.LoadsReplaced;
    summary.PhisCreated += functionSummary.PhisCreated;
    summary.DeadStoresRemoved += functionSummary.DeadStoresRemoved;
  }

  printLocalTiming("builder", localSecondsSince(tPhase));
  tPhase = std::chrono::steady_clock::now();
  if (options.RunStandardSimplification) {
    runLocalSimplification(module);
    printLocalTiming("simplification", localSecondsSince(tPhase));
    tPhase = std::chrono::steady_clock::now();
  }
  if (options.RunPreNormalization && options.EnableVarArgRecovery) {
    if (foldManualVaArgSequences(module) > 0 &&
        options.RunStandardSimplification) {
      runLocalSimplification(module);
    }
  }

  printLocalTiming("residual-stats", localSecondsSince(tPhase));
  tPhase = std::chrono::steady_clock::now();
  // 统计残余：入口锚点（entry/live-in 寄存器读）、未解析读、被忽略寄存器。
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
            load->getPointerOperand()->stripPointerCasts());
        if (global == nullptr || units.count(global) == 0) {
          continue;
        }
        ++summary.RemainingRegisterLoads;
        if (load->getMetadata("notdec.register.summary_ssa.entry") != nullptr) {
          ++summary.EntryReads;
        }
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
            store->getPointerOperand()->stripPointerCasts());
        if (global != nullptr && units.count(global) != 0) {
          ++summary.RemainingRegisterStores;
        }
        continue;
      }
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr) {
        continue;
      }
      if (std::optional<NativeRegisterPartialReadInfo> partial =
              parseNativeRegisterPartialRead(*call)) {
        if (units.count(partial->Global) != 0) {
          ++summary.RemainingPartialReads;
          if (call->getMetadata("notdec.register.summary_ssa.range_entry") !=
              nullptr) {
            ++summary.EntryReads;
          }
        }
        continue;
      }
      if (std::optional<NativeRegisterPartialWriteInfo> partial =
              parseNativeRegisterPartialWrite(*call)) {
        if (units.count(partial->Global) != 0) {
          ++summary.RemainingPartialWrites;
        }
        continue;
      }
      if (std::optional<NativeRegisterBoundaryInfo> boundary =
              parseNativeRegisterBoundary(*call)) {
        switch (boundary->Kind) {
        case NativeRegisterBoundaryKind::CallOut:
          ++summary.CallOutNodes;
          break;
        case NativeRegisterBoundaryKind::CallIn:
          ++summary.CallInNodes;
          break;
        case NativeRegisterBoundaryKind::Exit:
          ++summary.ExitAnchors;
          break;
        case NativeRegisterBoundaryKind::Entry:
          ++summary.EntryReads;
          break;
        }
      }
    }
  }

  if (options.PrintSummary) {
    printNativeLocalRegisterSSASummary(summary, llvm::errs());
  }
  printLocalTiming("total", localSecondsSince(tStart));
  return summary;
}

void printNativeLocalRegisterSSASummary(
    const NativeLocalRegisterSSASummary &summary, llvm::raw_ostream &os) {
  os << "Native local register SSA: functions=" << summary.FunctionsSeen
     << " loads_seen=" << summary.LoadsSeen
     << " loads_replaced=" << summary.LoadsReplaced
     << " phis_created=" << summary.PhisCreated
     << " dead_stores_removed=" << summary.DeadStoresRemoved
     << " call_out_nodes=" << summary.CallOutNodes
     << " call_in_nodes=" << summary.CallInNodes
     << " exit_anchors=" << summary.ExitAnchors
     << " entry_reads=" << summary.EntryReads
     << " remaining_loads=" << summary.RemainingRegisterLoads
     << " remaining_stores=" << summary.RemainingRegisterStores
     << " remaining_partial_reads=" << summary.RemainingPartialReads
     << " remaining_partial_writes=" << summary.RemainingPartialWrites
     << "\n";
}

} // namespace notdec::bin2llvm
