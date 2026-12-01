#include "notdec-bin2llvm/passes/register/NativeLocalRegisterSSA.h"

#include "RegisterEliminationInternal.h"

#include "notdec-bin2llvm/passes/register/NativeRegisterSummary.h"
#include "notdec-bin2llvm/passes/stack/NativeSpillReloadForward.h"

#include "llvm/Analysis/CGSCCPassManager.h"
#include "llvm/Analysis/LoopAnalysisManager.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/PassManager.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/InstCombine/InstCombine.h"
#include "llvm/Transforms/Scalar/BDCE.h"
#include "llvm/Transforms/Scalar/SimplifyCFG.h"

#include <map>
#include <string>

namespace notdec::bin2llvm {

namespace {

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
  // 已知 noreturn 调用的后继截断：结构规范化，且必须在局部 SSA 之前完成，
  // 否则边界值会建立在不可达代码上。
  truncateKnownNoReturnCalls(module, externalPrototypes);

  NativeRegisterEliminationOptions eliminationOptions;
  eliminationOptions.IgnoredRegisters = options.IgnoredRegisters;
  eliminationOptions.AttachMetadata = options.AttachMetadata;
  eliminationOptions.ExitAnchorsUseLiveOut = options.UseLiveOutFacts;
  if (std::optional<NativeAbiSpec> abiSpec = readNativeAbiMetadata(module);
      abiSpec && !abiSpec->StackPointerRegister.empty()) {
    eliminationOptions.IgnoredRegisters.insert(abiSpec->StackPointerRegister);
  }

  std::map<llvm::GlobalVariable *, RegisterUnit> units =
      collectRegisterUnits(module);
  if (units.empty()) {
    return summary;
  }
  AbiFacts abi = collectAbiFacts(module, units);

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
        forwardNativeSpillReloads(module, abi.StackPointer, registerGlobals);
    if (options.PrintSummary) {
      printNativeSpillReloadForwardSummary(spillForward, llvm::errs());
    }
  }

  NativeExternalCallShapeMap externalShapes =
      buildExternalCallShapes(module, units, abi, externalPrototypes);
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
  summaryOptions.NarrowPartialAccesses = false;
  summaryOptions.NarrowPartialWriteValues = false;
  summaryOptions.NarrowDeclaredWriteWidth = false;
  summaryOptions.CollectExternalCallsiteEvidence = false;
  NativeRegisterSummary preSummary =
      runNativeRegisterSummary(module, summaryOptions);
  std::map<llvm::Function *, FunctionSummaryFacts> facts =
      summaryFactsByFunction(preSummary, module);

  SignatureRewriteState signatureState;
  signatureState.LocalEvidenceSlots = evidenceSlots;
  signatureState.LocalExternalShapes = &externalShapes;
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

  if (options.RunStandardSimplification) {
    runLocalSimplification(module);
  }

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
