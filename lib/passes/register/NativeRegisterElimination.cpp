#include "notdec-bin2llvm/passes/register/NativeRegisterElimination.h"
#include "notdec-bin2llvm/passes/stack/NativeSpillReloadForward.h"

#include "core/NotDecIntrinsics.h"
#include "core/NotDecMetadata.h"
#include "passes/register/RegisterModel.h"

#include "notdec-bin2llvm/abi/NativeAbi.h"
#include "notdec-bin2llvm/abi/NativeExternalPrototype.h"
#include "notdec-bin2llvm/intrinsics/NativeX87Intrinsic.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialRead.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialWrite.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterValueRange.h"
#include "notdec-bin2llvm/passes/register/NativeRegisterPreSummaryPeephole.h"
#include "notdec-bin2llvm/passes/register/NativeRegisterSummary.h"
#include "notdec-bin2llvm/passes/stack/NativeStackAddress.h"
#include "notdec-bin2llvm/passes/stack/NativeStackCanaryCleanup.h"
#include "notdec-bin2llvm/passes/stack/NativeStackFrame.h"
#include "notdec-bin2llvm/passes/vararg/NativeVarArgRewrite.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/IR/ValueHandle.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/InstCombine/InstCombine.h"
#include "llvm/Transforms/Scalar/SimplifyCFG.h"
#include "llvm/Transforms/Utils/Local.h"

#include <algorithm>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>


#include "RegisterEliminationInternal.h"

namespace notdec::bin2llvm {

NativeRegisterValueSourceAudit
auditNativeRegisterValueSources(llvm::Module &module,
                                bool abiForAllFunctions) {
  return auditRegisterValueSourcesImpl(module, abiForAllFunctions);
}

namespace {
// 把源是 literal poison 的 notdec.reg.extract.* 调用换成带归因的
// notdec.unknown（reason=poison_range_extract_source），避免 poison 顺着位段
// 链流进 select/phi/ret。
uint64_t replacePoisonRangeExtracts(llvm::Module &module) {
  uint64_t replaced = 0;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    std::vector<llvm::CallInst *> poisonExtracts;
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (call == nullptr) {
        continue;
      }
      std::optional<NativeRegisterValueExtractInfo> extract =
          parseNativeRegisterValueExtract(*call);
      if (!extract || !llvm::isa<llvm::PoisonValue>(extract->FullValue)) {
        continue;
      }
      poisonExtracts.push_back(call);
    }
    for (llvm::CallInst *call : poisonExtracts) {
      if (call->getParent() == nullptr) {
        continue;
      }
      llvm::IRBuilder<> builder(call);
      llvm::Value *unknown = unknownValueAt(builder, call->getType(),
                                            "range_extract_unknown");
      attachUnknownValueMetadata(unknown, "poison_range_extract_source",
                                 function.getName(), "", "", "range_extract");
      call->replaceAllUsesWith(unknown);
      call->eraseFromParent();
      ++replaced;
    }
  }
  return replaced;
}
} // namespace

namespace {
// ABI 未定义位是在"签名重写之后的清理遍"里补出来的，而 summary.Functions 里
// 的按函数副本在重写前就固定了，清理遍用的又是一个临时 summary。这里按最终
// IR 重新数一遍，避免 abi_undefined_returns 永远显示 0。
void refreshAbiUndefinedReturnCounters(
    llvm::Module &module, NativeRegisterEliminationSummary &summary) {
  std::map<std::string, uint64_t> byName;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    uint64_t count = 0;
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      if (inst.getMetadata("notdec.abi_undefined") != nullptr) {
        ++count;
      }
    }
    if (count != 0) {
      byName[function.getName().str()] = count;
    }
  }
  uint64_t total = 0;
  for (NativeRegisterEliminationFunctionSummary &fn : summary.Functions) {
    auto it = byName.find(fn.FunctionName);
    fn.AbiUndefinedReturnValues = it == byName.end() ? 0 : it->second;
    if (it != byName.end()) {
      byName.erase(it);
    }
    total += fn.AbiUndefinedReturnValues;
  }
  summary.AbiUndefinedReturnValues = total;
}
} // namespace

NativeRegisterEliminationSummary
runNativeRegisterElimination(llvm::Module &module,
                            const NativeRegisterEliminationOptions &options) {
  NativeExternalPrototypeMap externalPrototypes =
      defaultNativeExternalPrototypes();
  if (!options.ExternalPrototypeJsonPath.empty()) {
    std::string errorMessage;
    std::optional<NativeExternalPrototypeMap> loadedPrototypes =
        loadNativeExternalPrototypesJson(options.ExternalPrototypeJsonPath,
                                         errorMessage);
    if (loadedPrototypes) {
      for (auto &[name, prototype] : *loadedPrototypes) {
        externalPrototypes[name] = std::move(prototype);
      }
    } else {
      llvm::errs() << "warning: failed to load external prototypes: "
                   << errorMessage << '\n';
    }
  }

  truncateKnownNoReturnCalls(module, externalPrototypes);

  // stack-frame-rewrite 现在是默认 pipeline 里的一等 stage，RE 不再无条件
  // 调用它。自定义 pipeline 缺这个 stage 时跑 fallback，避免静默产出错误 IR。
  if (module.getNamedMetadata("notdec.stack_frame.rewritten") == nullptr) {
    // 自定义 pipeline 可能没把 stack-frame-rewrite 作为 stage；这里静默补跑，
    // 保持旧行为。默认 pipeline 里 stage 已经设过标记，不会走到这里。
    (void)runNativeStackFrameRewrite(module);
  }
  std::string stackPointerRegister;
  if (std::optional<NativeAbiSpec> abi = readNativeAbiMetadata(module)) {
    stackPointerRegister = abi->StackPointerRegister;
  }
  NativeStackCanaryCleanupSummary canarySummary =
      runNativeStackCanaryCleanup(module);
  NativeRegisterEliminationOptions effectiveOptions = options;
  if (!stackPointerRegister.empty()) {
    effectiveOptions.IgnoredRegisters.insert(stackPointerRegister);
  }
  std::map<llvm::GlobalVariable *, RegisterUnit> units =
      collectRegisterUnits(module);
  (void)canonicalizeRegisterPointerPhiLoads(module, units);
  NativeRegisterPreSummaryPeepholeSummary peepholeSummary =
      runNativeRegisterPreSummaryPeephole(module,
                                          options.CollapseZeroExtension);
  if (options.PrintSummary) {
    printNativeRegisterPreSummaryPeepholeSummary(peepholeSummary, llvm::errs());
  }
  AbiFacts abi = collectAbiFacts(module, units);
  (void)canonicalizeX87WindowAccesses(module, units);

  // 变参恢复：识别编译器生成的寄存器保存区 + 手写 va_list 初始化，换成
  // llvm.va_start，并挂 !notdec.vararg 让签名推断带 ...（这样调用点只传固定
  // 参数 + 真正的变参，不再为 R8/R9 凑垃圾值）。语义与依据见
  // logs/20260919-01-native-vararg-recovery-plan.md。
  // sound 模式：给 interface-pruning 留一个模块级标记（见 runInterfacePruningStage）。
  if (options.Sound) {
    module.getOrInsertNamedMetadata("notdec.sound");
  }

  NativeVarArgRewriteOptions varArgOptions;
  varArgOptions.RewriteVarArgs = options.EnableVarArgRecovery;
  varArgOptions.AttachMetadata = options.EnableVarArgRecovery;
  NativeVarArgRewriteSummary varArgSummary =
      runNativeVarArgRewrite(module, varArgOptions);
  if (options.PrintSummary) {
    printNativeVarArgRewriteSummary(varArgSummary, llvm::errs());
  }

  // caller-saved 值的 spill/reload：store V,[slot] ... call ... load [slot]
  // 前向替换成 V。放在 summary 之前，让后续分析看到普通 SSA 值，而不是
  // 调用后的寄存器读。
  std::vector<llvm::GlobalVariable *> registerGlobals;
  registerGlobals.reserve(units.size());
  for (auto &[global, unit] : units) {
    (void)unit;
    registerGlobals.push_back(global);
  }
  NativeSpillReloadForwardSummary spillForward =
      forwardNativeSpillReloads(module, abi.StackPointer, registerGlobals);
  if (options.PrintSummary) {
    printNativeSpillReloadForwardSummary(spillForward, llvm::errs());
  }

  NativeRegisterSummaryOptions baseSummaryOptions;
  baseSummaryOptions.AttachMetadata = false;
  baseSummaryOptions.PrintSummary = options.PrintSummary;
  baseSummaryOptions.IgnoredRegisters = effectiveOptions.IgnoredRegisters;
  baseSummaryOptions.ExternalCallShapes =
      buildExternalCallShapes(module, units, abi, externalPrototypes);
  // 未知外部函数仍按调用点证据推断（NoInputs + inferExternalCallShapes）。
  // sound 模式不用 AbiInputs：那会把每个未知外部调用都当成“读全部 ABI 输入”
  // （含 8 个向量参数寄存器），hexx64 实测 ZMM 的 call_effect_mixed unknown
  // 86,254 条、IR 228 MB，不是“载体不丢”而是换了另一种爆法。
  baseSummaryOptions.UnknownExternalInputPolicy =
      NativeRegisterUnknownExternalInputPolicy::NoInputs;
  baseSummaryOptions.RunTopDownLiveness = false;
  baseSummaryOptions.CollectExternalCallsiteEvidence = true;
  baseSummaryOptions.ExternalEvidenceSlots =
      unknownExternalEvidenceSlots(abi, module);
  NativeRegisterSummary baseRegisterSummary =
      runNativeRegisterSummary(module, baseSummaryOptions);
  std::map<llvm::Function *, FunctionSummaryFacts> baseFacts =
      summaryFactsByFunction(baseRegisterSummary, module);
  // noreturn 闭包：先把已知 noreturn 调用的后继截断，再按"函数体里还有没有
  // 可达的 ret"结构判定新 noreturn，反复到不动点。必须在 final summary 之前
  // 完成——否则活跃性会为"永远不会到达"的代码要求返回值，随后代码被截断，
  // 那些返回槽就只剩 unknown（例如 __cxa_throw 包装函数的调用者）。
  std::set<llvm::Function *> structNoReturnFunctions;
  for (int round = 0; round < 8; ++round) {
    bool changed = truncateKnownNoReturnCalls(
        module, externalPrototypes, &baseFacts, &structNoReturnFunctions);
    for (llvm::Function &function : module) {
      if (function.isDeclaration() ||
          structNoReturnFunctions.count(&function) != 0) {
        continue;
      }
      bool hasReturn = false;
      for (llvm::BasicBlock &block : function) {
        if (llvm::isa<llvm::ReturnInst>(block.getTerminator())) {
          hasReturn = true;
          break;
        }
      }
      if (!hasReturn) {
        structNoReturnFunctions.insert(&function);
        changed = true;
      }
    }
    if (!changed) {
      break;
    }
  }

  std::vector<NativeRegisterEliminationWarning> inferenceWarnings;
  NativeExternalCallsiteShapeMap externalCallsiteShapes =
      inferExternalCallShapes(externalPrototypes, baseRegisterSummary, units,
                              inferenceWarnings);

  NativeRegisterSummaryOptions finalSummaryOptions = baseSummaryOptions;
  finalSummaryOptions.AttachMetadata = options.AttachMetadata;
  finalSummaryOptions.RunTopDownLiveness = true;
  finalSummaryOptions.NarrowPartialAccesses = options.NarrowPartialAccesses;
  finalSummaryOptions.NarrowPartialWriteValues = options.NarrowPartialWriteValues;
  finalSummaryOptions.NarrowDeclaredWriteWidth = options.NarrowDeclaredWriteWidth;
  finalSummaryOptions.ExternalCallShapes =
      buildExternalCallShapes(module, units, abi, externalPrototypes);
  finalSummaryOptions.ExternalCallsiteShapes = externalCallsiteShapes;
  finalSummaryOptions.CollectExternalCallsiteEvidence = false;
  finalSummaryOptions.ExternalEvidenceSlots.clear();
  // carrier-first（sound）：所有 MayBeDefined 位先当 LiveOut，接口只多不少。
  finalSummaryOptions.InitializeAllWrittenLive = options.Sound;
  NativeRegisterSummary registerSummary =
      runNativeRegisterSummary(module, finalSummaryOptions);
  std::map<llvm::Function *, FunctionSummaryFacts> facts =
      summaryFactsByFunction(registerSummary, module);
  truncateKnownNoReturnCalls(module, externalPrototypes, &facts,
                             &structNoReturnFunctions);
  SignatureRewriteState signatureState;
  signatureState.ExternalPrototypes = &externalPrototypes;
  signatureState.ExternalCallsiteShapes = &externalCallsiteShapes;
  for (const NativeRegisterExternalCallsite &callsite :
       baseRegisterSummary.ExternalCallsites) {
    if (callsite.Kind == NativeRegisterExternalCallsiteKind::InternalVarArg &&
        callsite.Call != nullptr) {
      SignatureRewriteState::InternalVarArgCallsiteInfo info;
      info.SseVarArgCount = constantLowByteBeforeCall(callsite, units, "RAX");
      info.Evidence = callsite;
      signatureState.InternalVarArgCallsites.emplace(callsite.Call,
                                                     std::move(info));
    }
  }
  inferIndirectCallInputs(baseRegisterSummary, signatureState.IndirectCallInputs);
  signatureState.Warnings = std::move(inferenceWarnings);
  signatureState.Shapes = buildInitialSignatureShapes(
      module, units, facts, abi, externalPrototypes,
      options.AbiForAllFunctions, &options.ForcedExternalAbiFunctions,
      &options.ForcedInternalAbiFunctions, &options.PinnedSignatures,
      options.Sound);
  propagateTailCallStackParams(module, signatureState);
  // 跳板识别要在 builder 之前做（builder 之后函数体已经不是 call+ret 形态）。
  collectForwarderTargets(module, signatureState);
  // 每个函数的调用约定标记（Arch2.md 第 13 节）：external = 参数/返回都按外部 ABI；
  // internal = 接口可改，可以用自定义约定。审计和后续 pass 只读这个标记，不再重算。
  if (options.AttachMetadata) {
    for (llvm::Function &function : module) {
      if (function.isIntrinsic()) {
        continue;
      }
      AbiConvention convention =
          abiConventionFor(function, options.AbiForAllFunctions,
                           &options.ForcedExternalAbiFunctions,
                           &options.ForcedInternalAbiFunctions);
      llvm::Metadata *fields[] = {llvm::MDString::get(
          module.getContext(),
          convention == AbiConvention::External ? "conventions=external"
                                                : "conventions=internal")};
      function.setMetadata("notdec.abi",
                           llvm::MDNode::get(module.getContext(), fields));
    }
  }

  NativeRegisterEliminationSummary summary;
  summary.VarArgFunctionsDetected = varArgSummary.FunctionsDetected;
  summary.VarArgFunctionsRewritten = varArgSummary.FunctionsRewritten;
  summary.VarArgFunctions = varArgSummary.RewrittenFunctions;
  summary.StackCanaryChecksRemoved = canarySummary.CanaryChecksRemoved;
  summary.StackCanaryFailBlocksRemoved = canarySummary.FailBlocksRemoved;
  summary.StackCanaryFailFunctionsRemoved = canarySummary.FailFunctionsRemoved;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    NativeRegisterEliminationFunctionSummary fn;
    FunctionBuilder builder(function, units, facts, abi, options, fn,
                            signatureState);
    builder.run();
    addFunctionSummary(summary, fn);
    summary.Functions.push_back(std::move(fn));
  }
  refineIndirectCallsiteParamShapes(signatureState);
  refineInternalStackParamShapes(signatureState);
  addLiveExternalReturns(module, signatureState, units, abi,
                             externalPrototypes);
  // 间接尾调用的返回通道：尾调用的返回值就是本函数的返回值。间接调用没有
  // callee Function 对象，addLiveExternalReturns 不覆盖它们；这里把 caller
  // 的 ABI 输出返回槽补到调用点的 shape 上，重写后才能接出 callee 的返回值。
  propagateIndirectTailCallReturns(module, signatureState, units, abi, summary);
  // 跳板（单 tail call + ret）的返回槽要落到目标声明上，否则跳板的 ret
  // 只能拿到目标的调用后占位 → unknown。
  propagateForwarderReturns(module, signatureState, units, summary);
  markSignatureCallArgStores(signatureState, summary);
  rewriteSignatureShapes(module, signatureState, units, abi, summary,
                         options.UnprovenVarArgBareRead);
  // 第一遍 builder 的 clobber 占位是在 shape 定稿前生成的；重写完成后
  // 按最终 shape 统一解析一次，能解析的直接换成调用结果，不留给最终
  // cleanup 落寄存器读。
  {
    uint64_t resolved = 0;
    for (const ClobberPlaceholder &record :
         signatureState.ClobberPlaceholders) {
      auto *placeholder =
          llvm::dyn_cast_or_null<llvm::CallInst>(record.Placeholder);
      if (placeholder == nullptr || placeholder->getParent() == nullptr ||
          placeholder->use_empty()) {
        continue;
      }
      llvm::CallBase *producer = nullptr;
      for (auto it = placeholder->getIterator();
           it != placeholder->getParent()->begin();) {
        --it;
        auto *candidate = llvm::dyn_cast<llvm::CallBase>(&*it);
        if (candidate == nullptr) {
          continue;
        }
        llvm::Function *callee = candidate->getCalledFunction();
        if (callee != nullptr &&
            callee->getName().starts_with("notdec.")) {
          continue;
        }
        producer = candidate;
        break;
      }
      if (producer == nullptr || producer->getType()->isVoidTy()) {
        continue;
      }
      const SignatureShape *shape = shapeForCall(signatureState, *producer);
      if (shape == nullptr) {
        continue;
      }
      RegisterRangeKey key{record.Global, record.BitOffset,
                           record.BitWidth};
      llvm::IRBuilder<> builder(placeholder);
      llvm::Value *value =
          extractReturnRange(builder, *shape, *producer, key);
      if (value == nullptr || value->getType() != placeholder->getType()) {
        continue;
      }
      placeholder->replaceAllUsesWith(value);
      placeholder->eraseFromParent();
      ++resolved;
    }
    summary.ClobberPlaceholdersResolved = resolved;
  }
  // Stage 2：签名/SSA 都稳定之后，把"自己取变参"的手写菱形折成 va_arg。
  (void)foldManualVaArgSequences(module);
  eraseUnusedSummaryHelperDeclarations(module);
  // 重写会用 takeName 替换函数对象（createReplacementFunction），按旧函数
  // 指针组织的 facts 在清理遍查不到（rangeMayComeFromEntry 等走缺省回退）。
  // summary 内部按函数名记录，重写后按名字重新解析一次，清理遍才能用上
  // 分析结果（比如 MayBeEntry=false 的寄存器不允许入口读）。
  std::map<llvm::Function *, FunctionSummaryFacts> cleanupFacts =
      summaryFactsByFunction(registerSummary, module);
  if (options.EnableResidueRemoval) {
    constexpr unsigned maxPostRewriteCleanupIterations = 10;
    for (unsigned iteration = 0; iteration < maxPostRewriteCleanupIterations;
         ++iteration) {
      bool instCombineChanged = false;
      if (effectiveOptions.EnablePostRewriteInstCombine) {
        instCombineChanged = runPostRewriteInstCombine(module);
        // 第一轮之后 InstCombine/SimplifyCFG 一点没改 IR：这一轮清理面对的 IR 和
        // 上一轮结束时完全相同，上一轮的"改写完再删死值"已经是同一个 IR 上的定点，
        // 再跑一轮只是重复劳动。剩在 IR 里的死 store 不影响语义。
        if (iteration > 0 && !instCombineChanged) {
          break;
        }
      }

      uint64_t deadStoresRemovedThisIteration = 0;
      for (llvm::Function &function : module) {
        if (function.isDeclaration()) {
          continue;
        }
        NativeRegisterEliminationFunctionSummary cleanupFn;
        FunctionBuilder cleanup(function, units, cleanupFacts, abi, options,
                                cleanupFn, signatureState);
        cleanup.removeDeadStoresAfterSignatureRewrite(
            /*collectReturns=*/iteration == 0);
        deadStoresRemovedThisIteration += cleanupFn.DeadStoresRemoved;
      }
      summary.DeadStoresRemoved += deadStoresRemovedThisIteration;

      if (!effectiveOptions.EnablePostRewriteInstCombine ||
          deadStoresRemovedThisIteration == 0) {
        break;
      }
    }
    NativeStackFrameCleanupOptions cleanupOptions;
    cleanupOptions.StackPointerRegister = stackPointerRegister;
    cleanupOptions.Registers = effectiveOptions.IgnoredRegisters;
    NativeStackFrameCleanupSummary cleanupSummary =
        runNativeStackFrameCleanup(module, cleanupOptions);
    summary.StackFrameAccessesRewritten += cleanupSummary.AccessesRewritten;
    summary.StackFramePointerLoadsReplaced +=
        cleanupSummary.FramePointerLoadsReplaced;
    summary.StackFrameRegisterLoadsRemoved +=
        cleanupSummary.RegisterLoadsRemoved;
    summary.StackFrameRegisterStoresRemoved +=
        cleanupSummary.RegisterStoresRemoved;
    summary.StackFrameAllocaLoadsRemoved +=
        cleanupSummary.StackAllocaLoadsRemoved;
    summary.StackFrameAllocaStoresRemoved +=
        cleanupSummary.StackAllocaStoresRemoved;
    summary.StackFrameAllocasRemoved += cleanupSummary.StackAllocasRemoved;
    NativeStackCanaryCleanupSummary lateCanarySummary =
        runNativeStackCanaryCleanup(module);
    summary.StackCanaryChecksRemoved += lateCanarySummary.CanaryChecksRemoved;
    summary.StackCanaryFailBlocksRemoved +=
        lateCanarySummary.FailBlocksRemoved;
    summary.StackCanaryFailFunctionsRemoved +=
        lateCanarySummary.FailFunctionsRemoved;
    eraseDeadSummaryCallValueHelpers(module);
    summary.DeadLoadsRemoved += eraseDeadSummarySSAEntryReads(module);
    eraseUnusedSummaryHelperDeclarations(module);
  }
  // Signature rewrite and late stack cleanup can remove the final real use of
  // a summary call-value helper.  Do one unconditional sweep before emitting
  // warnings/output so dead clobber helpers do not leak into final IR when no
  // residue cleanup iteration was needed for them.
  eraseDeadSummaryCallValueHelpers(module);
  eraseUnusedSummaryHelperDeclarations(module);
  // 位段读取的源如果被下毒，`notdec.reg.extract.iFULL.iW(poison, off)` 会在
  // post-rewrite peephole 里被折成 poison，再顺着 select/phi 流到 ret/br/store。
  // 这里统一换成带归因的 unknown：表示层兜底，代价是这些位段变成未知值。
  replacePoisonRangeExtracts(module);
  refreshAbiUndefinedReturnCounters(module, summary);
  summary.FunctionsSeen = summary.Functions.size();
  summary.Warnings = collectRemainingCallValueWarnings(module);
  summary.Warnings.insert(summary.Warnings.end(),
                          signatureState.Warnings.begin(),
                          signatureState.Warnings.end());
  if (options.PrintSummary) {
    printNativeRegisterEliminationSummary(summary, llvm::errs());
  }
  return summary;
}

void printNativeRegisterEliminationSummary(
    const NativeRegisterEliminationSummary &summary, llvm::raw_ostream &os) {
  os << "Native register summary SSA: functions=" << summary.FunctionsSeen
     << " loads=" << summary.LoadsSeen << " stores=" << summary.StoresSeen
     << " loads_replaced=" << summary.LoadsReplaced
     << " dead_loads_removed=" << summary.DeadLoadsRemoved
     << " dead_stores_removed=" << summary.DeadStoresRemoved
     << " phis_created=" << summary.PhisCreated
     << " phis_simplified=" << summary.PhisSimplified
     << " range_entry_inputs=" << summary.RangeEntryInputs
     << " entry_range_rejected_reads=" << summary.EntryRangeRejectedReads
     << " call_returns=" << summary.CallReturnValues
     << " call_clobbers=" << summary.CallClobberValues
     << " clobber_placeholders_resolved="
     << summary.ClobberPlaceholdersResolved
     << " abi_undefined_returns=" << summary.AbiUndefinedReturnValues
     << " range_return_register_read_fallbacks="
     << summary.RangeReturnRegisterReadFallbacks
     << " call_arg_stores_marked=" << summary.CallArgStoresMarked
     << " calls_rewritten=" << summary.CallsRewritten
     << " functions_rewritten=" << summary.FunctionsRewritten
     << " preserved_calls=" << summary.PreservedCalls
     << " unknown_call_effects=" << summary.UnknownCallEffects
     << " vararg_unproven_bare_reads=" << summary.VarArgBareReads
     << " uncarried_bare_reads=" << summary.UncarriedBareReads
     << " forwarders=" << summary.ForwardersDetected
     << " forwarder_return_slots=" << summary.ForwarderReturnSlots
     << " forwarder_return_copies=" << summary.ForwarderReturnCopies
     << " indirect_tail_call_return_slots="
     << summary.IndirectTailCallReturnSlots
     << " indirect_tail_call_no_shape=" << summary.IndirectTailCallNoShape
     << " stack_frame_accesses_rewritten="
     << summary.StackFrameAccessesRewritten
     << " stack_frame_pointer_loads_replaced="
     << summary.StackFramePointerLoadsReplaced
     << " stack_frame_register_loads_removed="
     << summary.StackFrameRegisterLoadsRemoved
     << " stack_frame_register_stores_removed="
     << summary.StackFrameRegisterStoresRemoved
     << " stack_frame_alloca_loads_removed="
     << summary.StackFrameAllocaLoadsRemoved
     << " stack_frame_alloca_stores_removed="
     << summary.StackFrameAllocaStoresRemoved
     << " stack_frame_allocas_removed=" << summary.StackFrameAllocasRemoved
     << " vararg_functions_detected=" << summary.VarArgFunctionsDetected
     << " vararg_functions_rewritten=" << summary.VarArgFunctionsRewritten
     << " stack_canary_checks_removed=" << summary.StackCanaryChecksRemoved
     << " stack_canary_fail_blocks_removed="
     << summary.StackCanaryFailBlocksRemoved
     << " stack_canary_fail_functions_removed="
     << summary.StackCanaryFailFunctionsRemoved
     << " zero_demanded_candidates=" << summary.ZeroDemandedCandidates
     << " zero_demanded_matched=" << summary.ZeroDemandedMatched
     << " zero_demanded_rejected=" << summary.ZeroDemandedRejected
     << " range_registers_planned=" << summary.RangeRegistersPlanned
     << " range_segments_planned=" << summary.RangeSegmentsPlanned
     << " range_read_events=" << summary.RangeReadEvents
     << " range_write_events=" << summary.RangeWriteEvents
     << " range_clobber_events=" << summary.RangeClobberEvents
     << " warnings=" << summary.Warnings.size() << "\n";
  for (const NativeRegisterEliminationWarning &warning : summary.Warnings) {
    os << "  warning"
       << " function=" << warning.FunctionName
       << " callee=" << warning.CalleeName
       << " register=" << warning.RegisterName << " kind=" << warning.Kind
       << " reason=" << warning.Reason << " uses=" << warning.Uses;
    if (warning.RangeBitWidth != 0) {
      os << " range_offset=" << warning.RangeBitOffset
         << " range_width=" << warning.RangeBitWidth;
    }
    os << "\n";
  }
  for (const NativeRegisterEliminationFunctionSummary &function :
       summary.Functions) {
    os << "  " << function.FunctionName << ": loads=" << function.LoadsSeen
       << " stores=" << function.StoresSeen
       << " loads_replaced=" << function.LoadsReplaced
       << " dead_loads_removed=" << function.DeadLoadsRemoved
       << " dead_stores_removed=" << function.DeadStoresRemoved
       << " phis_created=" << function.PhisCreated
       << " phis_simplified=" << function.PhisSimplified
       << " range_entry_inputs=" << function.RangeEntryInputs
       << " entry_range_rejected_reads=" << function.EntryRangeRejectedReads
       << " call_returns=" << function.CallReturnValues
       << " call_clobbers=" << function.CallClobberValues
       << " abi_undefined_returns=" << function.AbiUndefinedReturnValues
       << " call_arg_stores_marked=" << function.CallArgStoresMarked
       << " calls_rewritten=" << function.CallsRewritten
       << " functions_rewritten=" << function.FunctionsRewritten
       << " preserved_calls=" << function.PreservedCalls
       << " unknown_call_effects=" << function.UnknownCallEffects
       << " zero_demanded_candidates=" << function.ZeroDemandedCandidates
       << " zero_demanded_matched=" << function.ZeroDemandedMatched
       << " zero_demanded_rejected=" << function.ZeroDemandedRejected
       << " range_registers_planned=" << function.RangeRegistersPlanned
       << " range_segments_planned=" << function.RangeSegmentsPlanned
       << " range_read_events=" << function.RangeReadEvents
       << " range_write_events=" << function.RangeWriteEvents
       << " range_clobber_events=" << function.RangeClobberEvents << "\n";
  }
}

} // namespace notdec::bin2llvm
