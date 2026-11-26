#include "notdec-bin2llvm/core/NativePipeline.h"

#include <cstdlib>

#include "notdec-bin2llvm/core/NativeIROverride.h"
#include "notdec-bin2llvm/passes/function-pointer/NativeFunctionPointerPromotion.h"
#include "notdec-bin2llvm/passes/register/NativeRegisterFinalCleanup.h"
#include "notdec-bin2llvm/passes/register/RegisterReadProvenance.h"
#include "notdec-bin2llvm/passes/register/NativeInterfacePruning.h"
#include "notdec-bin2llvm/passes/register/NativeRegisterPostRewritePeephole.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/Bitcode/BitcodeWriter.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Analysis/CGSCCPassManager.h"
#include "llvm/Analysis/LoopAnalysisManager.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalValue.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PassManager.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/FormatVariadic.h"
#include "llvm/Support/ModRef.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/InstCombine/InstCombine.h"
#include "llvm/Transforms/Scalar/EarlyCSE.h"
#include "llvm/Transforms/Scalar/SimplifyCFG.h"

#include <filesystem>
#include <system_error>
#include <utility>

namespace notdec::bin2llvm {
namespace {

namespace fs = std::filesystem;
using llvm::StringRef;

// --- 函数级属性 -------------------------------------------------------------

void applyBoolAttribute(llvm::Function &Function, llvm::Attribute::AttrKind Kind,
                        bool Value) {
  if (Value) {
    Function.addFnAttr(Kind);
  } else {
    Function.removeFnAttr(Kind);
  }
}

void applyFunctionAttributes(llvm::Function &Function,
                             const NativeFunctionAttributes &Attributes) {
  if (Attributes.NoReturn) {
    applyBoolAttribute(Function, llvm::Attribute::NoReturn,
                       *Attributes.NoReturn);
  }
  if (Attributes.NoUnwind) {
    applyBoolAttribute(Function, llvm::Attribute::NoUnwind,
                       *Attributes.NoUnwind);
  }
  if (Attributes.WillReturn) {
    applyBoolAttribute(Function, llvm::Attribute::WillReturn,
                       *Attributes.WillReturn);
  }
  if (Attributes.NoInline) {
    applyBoolAttribute(Function, llvm::Attribute::NoInline,
                       *Attributes.NoInline);
  }
  if (Attributes.AlwaysInline) {
    applyBoolAttribute(Function, llvm::Attribute::AlwaysInline,
                       *Attributes.AlwaysInline);
  }
  if (Attributes.Cold) {
    applyBoolAttribute(Function, llvm::Attribute::Cold, *Attributes.Cold);
  }
  if (Attributes.Memory) {
    const std::string &Memory = *Attributes.Memory;
    if (Memory == "none") {
      Function.setMemoryEffects(llvm::MemoryEffects::none());
    } else if (Memory == "read") {
      Function.setMemoryEffects(llvm::MemoryEffects::readOnly());
    } else if (Memory == "write") {
      Function.setMemoryEffects(llvm::MemoryEffects::writeOnly());
    } else if (Memory == "readwrite") {
      Function.setMemoryEffects(llvm::MemoryEffects::unknown());
    } else if (Memory == "argmem") {
      Function.setMemoryEffects(llvm::MemoryEffects::argMemOnly());
    } else if (Memory == "inaccessiblemem") {
      Function.setMemoryEffects(llvm::MemoryEffects::inaccessibleMemOnly());
    }
  }
}

bool moduleHasRegister(const llvm::Module &Module, llvm::StringRef Name) {
  if (Module.getNamedGlobal(Name) != nullptr) {
    return true;
  }
  // lifting 只保留最宽的寄存器 global（XMM0 -> ZMM0）。
  for (llvm::StringRef Prefix : {llvm::StringRef("XMM"),
                                 llvm::StringRef("YMM")}) {
    if (!Name.starts_with(Prefix)) {
      continue;
    }
    llvm::StringRef Rest = Name.drop_front(Prefix.size());
    size_t Digits = 0;
    while (Digits < Rest.size() && Rest[Digits] >= '0' &&
           Rest[Digits] <= '9') {
      ++Digits;
    }
    if (Digits == 0) {
      continue;
    }
    std::string Candidate = ("ZMM" + Rest.take_front(Digits)).str();
    if (Module.getNamedGlobal(Candidate) != nullptr) {
      return true;
    }
  }
  return false;
}

bool validateSignaturePin(const llvm::Module &Module,
                          const NativeSignaturePin &Pin,
                          llvm::StringRef Path, std::string &Error) {
  for (llvm::StringRef Key : {"params", "returns"}) {
    const std::vector<NativeRegisterSlotSpec> &Specs =
        Key == "params" ? Pin.Params : Pin.Returns;
    for (const NativeRegisterSlotSpec &Spec : Specs) {
      if (!moduleHasRegister(Module, Spec.Register)) {
        Error = (Path + ": register '" + Spec.Register +
                 "' is not a lifted register global").str();
        return false;
      }
      if (Spec.Width != 0 && Spec.Width % 8 != 0) {
        Error = (Path + ": register '" + Spec.Register +
                 "' width must be a multiple of 8 bits").str();
        return false;
      }
    }
  }
  return true;
}

bool applyFunctionClaims(NativePipelineContext &Context, std::string &Error) {
  for (size_t I = 0; I < Context.Config.Functions.size(); ++I) {
    const NativeFunctionConfig &Claim = Context.Config.Functions[I];
    std::string Path =
        "functions[" + std::to_string(I) + "].select";
    std::set<std::string> Matched;
    if (!resolveNativeFunctionSelectors(
            Context.Module, Context.FunctionIdentities,
            llvm::ArrayRef<NativeFunctionSelector>(Claim.Select), Path,
            /*IncludeDeclarations=*/true, Matched, Error)) {
      return false;
    }
    for (const std::string &Name : Matched) {
      llvm::Function *Function = Context.Module.getFunction(Name);
      if (Function == nullptr) {
        continue;
      }
      applyFunctionAttributes(*Function, Claim.Attributes);
      if (Claim.Pin) {
        Context.PinnedFunctions.insert(Name);
        Context.PreservedFunctions.insert(Name);
      }
      if (Claim.Signature.has_value()) {
        if (!validateSignaturePin(
                Context.Module, *Claim.Signature,
                "functions[" + std::to_string(I) + "].signature", Error)) {
          return false;
        }
        Context.PinnedSignatures[Name] = *Claim.Signature;
      }
      if (Claim.AbiConvention == NativeFunctionConfig::Abi::External) {
        Context.ForcedExternalAbiFunctions.insert(Name);
        Context.ForcedInternalAbiFunctions.erase(Name);
      } else if (Claim.AbiConvention == NativeFunctionConfig::Abi::Internal) {
        Context.ForcedInternalAbiFunctions.insert(Name);
        Context.ForcedExternalAbiFunctions.erase(Name);
      }
    }
  }
  return true;
}

// --- 输出与校验 -------------------------------------------------------------

std::string stageDumpPath(StringRef Directory, size_t Index, StringRef Name,
                          StringRef Suffix, bool Bitcode) {
  std::string FileName =
      llvm::formatv("{0:D3}-{1}-{2}.{3}", Index, Name, Suffix,
                    Bitcode ? "bc" : "ll")
          .str();
  return (fs::path(Directory.str()) / FileName).string();
}

bool writeModuleToPath(llvm::Module &Module, const std::string &Path,
                       bool Bitcode = false) {
  std::error_code EC;
  llvm::raw_fd_ostream Output(Path, EC);
  if (EC) {
    llvm::errs() << "failed to write " << Path << ": " << EC.message() << '\n';
    return false;
  }
  if (Bitcode) {
    llvm::WriteBitcodeToFile(Module, Output);
    return true;
  }
  Module.print(Output, nullptr);
  return true;
}

bool verifyStageOutput(NativePipelineContext &Context, size_t Index,
                       StringRef StageName, std::string &Error) {
  std::string Message;
  llvm::raw_string_ostream Stream(Message);
  if (!llvm::verifyModule(Context.Module, &Stream)) {
    return true;
  }
  Stream.flush();
  if (!Context.OutputPath.empty()) {
    std::string BadPath = Context.OutputPath + "." +
                          llvm::formatv("{0:D3}", Index).str() + "-" +
                          StageName.str() + ".bad.ll";
    writeModuleToPath(Context.Module, BadPath);
  }
  Error = "module verification failed: " + Message;
  return false;
}

// --- 各 stage 的执行 --------------------------------------------------------

bool runInstCombineStage(const NativeStageConfig &Stage,
                         NativePipelineContext &Context, StringRef Path,
                         std::string &Error) {
  std::set<std::string> Excluded;
  std::string OptionsPath = (Path + ".options").str();
  if (!resolveNativeFunctionSelectors(Context.Module,
                                      Context.FunctionIdentities,
                                      Stage.InstCombine.Exclude,
                                      OptionsPath + ".exclude",
                                      /*IncludeDeclarations=*/false, Excluded,
                                      Error)) {
    return false;
  }
  llvm::LoopAnalysisManager LoopAnalysis;
  llvm::FunctionAnalysisManager FunctionAnalysis;
  llvm::CGSCCAnalysisManager CGSCCAnalysis;
  llvm::ModuleAnalysisManager ModuleAnalysis;
  llvm::PassBuilder Builder;
  Builder.registerModuleAnalyses(ModuleAnalysis);
  Builder.registerCGSCCAnalyses(CGSCCAnalysis);
  Builder.registerFunctionAnalyses(FunctionAnalysis);
  Builder.registerLoopAnalyses(LoopAnalysis);
  Builder.crossRegisterProxies(LoopAnalysis, FunctionAnalysis, CGSCCAnalysis,
                               ModuleAnalysis);

  llvm::FunctionPassManager FunctionPasses;
  if (Stage.InstCombine.EarlyCSE) {
    FunctionPasses.addPass(llvm::EarlyCSEPass());
  }
  FunctionPasses.addPass(llvm::InstCombinePass());
  FunctionPasses.addPass(llvm::SimplifyCFGPass());
  for (llvm::Function &Function : Context.Module) {
    if (Function.isDeclaration()) {
      continue;
    }
    std::string Name = Function.getName().str();
    if (Context.PinnedFunctions.count(Name) != 0 ||
        Excluded.count(Name) != 0) {
      continue;
    }
    FunctionPasses.run(Function, FunctionAnalysis);
  }
  return true;
}

bool runRegisterEliminationStage(const NativeStageConfig &Stage,
                                 NativePipelineContext &Context, StringRef Path,
                                 std::string &Error) {
  (void)Path;
  (void)Error;
  NativeRegisterEliminationOptions Options;
  const NativeRegisterEliminationConfig &Config = Stage.RegisterElimination;
  Options.EnableRewrite = Config.Rewrite;
  Options.EnableResidueRemoval = Config.ResidueRemoval;
  Options.EnablePostRewriteInstCombine = Config.PostRewriteInstCombine;
  Options.EnableVarArgRecovery = Config.VarArgRecovery;
  Options.NarrowPartialAccesses = Config.NarrowPartialAccesses;
  Options.NarrowPartialWriteValues = Config.NarrowPartialWriteValues;
  Options.NarrowDeclaredWriteWidth = Config.NarrowDeclaredWriteWidth;
  Options.CollapseZeroExtension = Config.CollapseZeroExtension;
  Options.UnprovenVarArgBareRead = Config.UnprovenVarArgBareRead;
  Options.ReturnBindingBareRead = Config.ReturnBindingBareRead;
  Options.UncarriedClobberBareRead = Config.UncarriedClobberBareRead;
  Options.AbiForAllFunctions = Config.AbiForAllFunctions;
  Options.ForcedExternalAbiFunctions = Context.ForcedExternalAbiFunctions;
  Options.ForcedInternalAbiFunctions = Context.ForcedInternalAbiFunctions;
  Options.PinnedSignatures = Context.PinnedSignatures;
  Options.AttachMetadata = Config.AttachMetadata;
  Options.PrintSummary = Context.PrintSummary;
  Options.ExternalPrototypeJsonPath = Config.ResolvedExternalPrototypes;
  Options.IgnoredRegisters.insert(Config.IgnoredRegisters.begin(),
                                  Config.IgnoredRegisters.end());
  Context.EliminationSummary =
      runNativeRegisterElimination(Context.Module, Options);
  if (const char *dumpPath = std::getenv("NOTDEC_DUMP_AFTER_REG")) {
    std::error_code EC;
    llvm::raw_fd_ostream Out(dumpPath, EC);
    if (!EC) {
      Context.Module.print(Out, nullptr);
    }
  }
  Context.AbiForAllFunctions = Options.AbiForAllFunctions;
  return true;
}

bool runFunctionPointerPromotionStage(const NativeStageConfig &Stage,
                                      NativePipelineContext &Context,
                                      StringRef Path, std::string &Error) {
  (void)Stage;
  (void)Path;
  (void)Error;
  NativeFunctionPointerPromotionSummary Summary =
      runNativeFunctionPointerPromotion(Context.Module);
  if (Context.PrintSummary) {
    llvm::errs() << "Native function pointer promotion: seen="
                 << Summary.IndirectCallsSeen
                 << " promoted=" << Summary.IndirectCallsPromoted
                 << " slots=" << Summary.SlotsWithKnownSingleTarget
                 << " unknown_writes=" << Summary.SlotsWithUnknownWrites
                 << " escaped=" << Summary.SlotsWithEscapedAddress
                 << " multiple_targets=" << Summary.SlotsWithMultipleTargets
                 << '\n';
  }
  return true;
}

bool runPostRewritePeepholeStage(const NativeStageConfig &Stage,
                                 NativePipelineContext &Context, StringRef Path,
                                 std::string &Error) {
  (void)Stage;
  (void)Path;
  (void)Error;
  NativeRegisterPostRewritePeepholeSummary Summary =
      runNativeRegisterPostRewritePeephole(Context.Module);
  if (Context.PrintSummary) {
    printNativeRegisterPostRewritePeepholeSummary(Summary, llvm::errs());
  }
  return true;
}

bool runIROverrideStage(const NativeStageConfig &Stage,
                        NativePipelineContext &Context, StringRef Path,
                        std::string &Error) {
  return applyNativeIROverride(Context.Module, Stage.IROverride,
                               Context.FunctionIdentities, Error);
}

bool hasExternallyVisibleFunctionDefinition(const llvm::Module &Module) {
  for (const llvm::Function &Function : Module) {
    if (!Function.isDeclaration() && !Function.hasLocalLinkage()) {
      return true;
    }
  }
  return false;
}

void preserveAddressTakenFunctions(llvm::Module &Module,
                                   const std::set<std::string> &FunctionNames) {
  if (FunctionNames.empty()) {
    return;
  }
  llvm::LLVMContext &Context = Module.getContext();
  llvm::Type *PointerType = llvm::PointerType::get(Context, 0);
  std::vector<llvm::Constant *> Functions;
  for (const std::string &Name : FunctionNames) {
    llvm::Function *Function = Module.getFunction(Name);
    if (Function == nullptr || Function->isDeclaration()) {
      continue;
    }
    Functions.push_back(Function);
  }
  if (Functions.empty()) {
    return;
  }
  auto *ArrayType = llvm::ArrayType::get(PointerType, Functions.size());
  auto *Initializer = llvm::ConstantArray::get(ArrayType, Functions);
  auto *Used = new llvm::GlobalVariable(
      Module, ArrayType, /*isConstant=*/false,
      llvm::GlobalValue::AppendingLinkage, Initializer, "llvm.used");
  Used->setSection("llvm.metadata");
}

namespace {

// 只对“IR 里 va_start 完全没人用、且没有间接调用”的内部变参 callee 裁掉调用点
// 尾参。其他 callee（含 unused-but-indirect）都保守跳过：IR 可能丢了间接调用的
// va_list 实参，裁了会改二进制语义。见 plan S4。
uint64_t trimUnusedVarArgTails(llvm::Module &module) {
  std::vector<llvm::Function *> candidates;
  for (llvm::Function &function : module) {
    if (function.isDeclaration() || !function.isVarArg()) {
      continue;
    }
    if (classifyVarArgFunction(function).Kind !=
        VarArgConsumptionKind::Unused) {
      continue;
    }
    candidates.push_back(&function);
  }
  uint64_t removed = 0;
  for (llvm::Function *callee : candidates) {
    std::vector<llvm::CallBase *> calls;
    for (llvm::User *user : callee->users()) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(user);
      if (call == nullptr || call->getCalledFunction() != callee ||
          call->arg_size() <= callee->arg_size()) {
        continue;
      }
      if (auto *callInst = llvm::dyn_cast<llvm::CallInst>(call);
          callInst != nullptr && callInst->isMustTailCall()) {
        continue;
      }
      calls.push_back(call);
    }
    for (llvm::CallBase *call : calls) {
      llvm::SmallVector<llvm::Value *, 8> arguments;
      for (unsigned index = 0; index < callee->arg_size(); ++index) {
        arguments.push_back(call->getArgOperand(index));
      }
      llvm::IRBuilder<> builder(call);
      llvm::CallBase *newCall = nullptr;
      if (auto *invoke = llvm::dyn_cast<llvm::InvokeInst>(call)) {
        newCall = builder.CreateInvoke(callee, invoke->getNormalDest(),
                                       invoke->getUnwindDest(), arguments, "");
      } else if (auto *callInst = llvm::dyn_cast<llvm::CallInst>(call)) {
        newCall = builder.CreateCall(callee, arguments, "");
        llvm::cast<llvm::CallInst>(newCall)
            ->setTailCallKind(callInst->getTailCallKind());
      } else {
        continue;
      }
      newCall->setCallingConv(call->getCallingConv());
      llvm::AttributeList attributes = call->getAttributes();
      llvm::SmallVector<llvm::AttributeSet, 8> paramAttrs;
      for (unsigned index = 0; index < callee->arg_size(); ++index) {
        paramAttrs.push_back(attributes.getParamAttrs(index));
      }
      newCall->setAttributes(llvm::AttributeList::get(
          module.getContext(), attributes.getFnAttrs(),
          attributes.getRetAttrs(), paramAttrs));
      newCall->copyMetadata(*call);
      newCall->setDebugLoc(call->getDebugLoc());
      removed += call->arg_size() - callee->arg_size();
      if (!call->getType()->isVoidTy()) {
        call->replaceAllUsesWith(newCall);
      }
      call->eraseFromParent();
    }
  }
  return removed;
}

} // namespace

bool runInterfacePruningStage(const NativeStageConfig &Stage,
                             NativePipelineContext &Context, StringRef Path,
                             std::string &Error) {
  (void)Path;
  (void)Error;
  const NativeInterfacePruningConfig &Config = Stage.InterfacePruning;
  if (!Config.Enable) {
    return true;
  }
  NativeInterfacePruningOptions Options;
  Options.Report = Config.Report;
  Options.PinnedFunctions = &Context.PinnedFunctions;
  // 裁剪 + InstCombine 不是一次就能到定点：删掉一个返回字段/形参后，新的
  // extract/phi/store 才变死，下一轮才能继续删。这里在 stage 内部迭代到
  // 不再有类型级变化，而不是在 pipeline 里硬编码两次。
  constexpr unsigned maxRounds = 8;
  NativeInterfacePruningApplySummary totalApplied;
  uint64_t totalDeadValues = 0;
  uint64_t totalScalarized = 0;
  uint64_t totalVarArgTails = 0;
  bool anyChange = false;
  for (unsigned round = 0; round < maxRounds; ++round) {
    // 先把整块 aggregate 的 extract 折成逐字段形式，让 call 返回 struct 的
    // 用户只剩 extractvalue；否则 apply 会因为 phi/store 整块用户跳过函数。
    uint64_t scalarized = scalarizeAggregateExtracts(Context.Module);
    totalScalarized += scalarized;
    NativeInterfacePruningResult Result =
        analyzeNativeInterface(Context.Module, Options);
    if (Config.Report) {
      if (round == 0) {
        printNativeInterfacePruning(Result, llvm::errs());
      } else {
        llvm::errs() << "Native interface pruning round " << round << ":"
                     << " functions=" << Result.Summary.Functions
                     << " params=" << Result.Summary.Params
                     << " useful_params=" << Result.Summary.UsefulParams
                     << " unused_params=" << Result.Summary.UnusedParams
                     << " return_fields=" << Result.Summary.ReturnFields
                     << " useful_returns="
                     << Result.Summary.UsefulReturnFields
                     << " dropped_returns="
                     << Result.Summary.DroppedReturnFields
                     << " register_reads=" << Result.Summary.RegisterReads
                     << " useful_register_reads="
                     << Result.Summary.UsefulRegisterReads
                     << " dead_register_reads="
                     << Result.Summary.DeadRegisterReads << "\n";
      }
    }
    // 先把分析已判定为 dead、且没有用户的纯值链删掉；这样 keep 之外的
    // extract/占位不再挡着类型级删除。
    totalDeadValues +=
        eraseDeadInterfaceValueChains(Context.Module, Result);
    if (!Config.RemoveReturns && !Config.RemoveParams) {
      break;
    }
    NativeInterfacePruningApplySummary Applied = applyNativeInterfacePruning(
        Context.Module, Result, Config.RemoveReturns, Config.RemoveParams);
    totalVarArgTails += trimUnusedVarArgTails(Context.Module);
    totalDeadValues +=
        eraseDeadInterfaceValueChains(Context.Module, Result);
    totalApplied.FunctionsRebuilt += Applied.FunctionsRebuilt;
    totalApplied.ReturnFieldsRemoved += Applied.ReturnFieldsRemoved;
    totalApplied.ParamsRemoved += Applied.ParamsRemoved;
    totalApplied.SkippedFunctions += Applied.SkippedFunctions;
    for (const auto &[reason, count] : Applied.SkipReasons) {
      totalApplied.SkipReasons[reason] += count;
    }
    const bool typeChanged =
        Applied.ReturnFieldsRemoved != 0 || Applied.ParamsRemoved != 0;
    anyChange = anyChange || typeChanged || scalarized != 0;
    if (!typeChanged && scalarized == 0) {
      break;
    }
  }
  if (Config.Report) {
    llvm::errs() << "Native interface pruning apply: rebuilt="
                 << totalApplied.FunctionsRebuilt
                 << " return_fields_removed="
                 << totalApplied.ReturnFieldsRemoved
                 << " params_removed=" << totalApplied.ParamsRemoved
                 << " skipped=" << totalApplied.SkippedFunctions
                 << " dead_values_removed=" << totalDeadValues
                 << " scalarized=" << totalScalarized
                 << " vararg_tails_removed=" << totalVarArgTails
                 << " changed=" << (anyChange ? "true" : "false")
                 << " skip_reasons:";
    for (const auto &[reason, count] : totalApplied.SkipReasons) {
      llvm::errs() << " " << reason << "=" << count;
    }
    llvm::errs() << "\n";
  }
  return true;
}

bool runFinalCleanupStage(const NativeStageConfig &Stage,
                          NativePipelineContext &Context, StringRef Path,
                          std::string &Error) {
  (void)Path;
  (void)Error;
  const NativeFinalCleanupOptions &Config = Stage.FinalCleanup;
  if (Config.PreserveAddressTaken) {
    preserveAddressTakenFunctions(Context.Module,
                                  Context.PreservedFunctions);
  }
  NativeRegisterFinalCleanupOptions Options;
  switch (Config.GlobalDce) {
  case NativeFinalCleanupOptions::GlobalDceMode::Auto:
    Options.RunGlobalDCE =
        hasExternallyVisibleFunctionDefinition(Context.Module);
    break;
  case NativeFinalCleanupOptions::GlobalDceMode::Enabled:
    Options.RunGlobalDCE = true;
    break;
  case NativeFinalCleanupOptions::GlobalDceMode::Disabled:
    Options.RunGlobalDCE = false;
    break;
  }
  NativeRegisterFinalCleanupSummary CleanupSummary =
      runNativeRegisterFinalCleanup(Context.Module, Options);
  if (CleanupSummary.PoisonControlFlowConditionsReplaced != 0 ||
      CleanupSummary.PoisonReturnValuesReplaced != 0) {
    llvm::errs() << "Native final cleanup: poison terminators replaced="
                 << CleanupSummary.PoisonControlFlowConditionsReplaced +
                        CleanupSummary.PoisonReturnValuesReplaced
                 << " (conditions="
                 << CleanupSummary.PoisonControlFlowConditionsReplaced
                 << ", returns=" << CleanupSummary.PoisonReturnValuesReplaced
                 << ")\n";
  }
  return true;
}

bool runEraseDeadHelpersStage(const NativeStageConfig &Stage,
                              NativePipelineContext &Context, StringRef Path,
                              std::string &Error) {
  (void)Stage;
  (void)Path;
  (void)Error;
  eraseDeadNotDecValueHelperCalls(Context.Module);
  eraseUnusedRegisterHelperDeclarations(Context.Module);
  // 最后一次 InstCombine 可能才把某个 phi/select 折成 poison；这里补做一次
  // 终结指令的兜底，保证产物里没有 poison 条件/返回值。
  replacePoisonCallArguments(Context.Module);
  replacePoisonPhiIncomings(Context.Module);
  replacePoisonAggregateBases(Context.Module);
  NativePoisonTerminatorSummary poisonTerminators =
      replacePoisonTerminatorValues(Context.Module);
  if (poisonTerminators.ConditionsReplaced != 0 ||
      poisonTerminators.ReturnsReplaced != 0) {
    llvm::errs() << "Native erase dead helpers: poison terminators replaced="
                 << poisonTerminators.ConditionsReplaced +
                        poisonTerminators.ReturnsReplaced
                 << " (conditions=" << poisonTerminators.ConditionsReplaced
                 << ", returns=" << poisonTerminators.ReturnsReplaced << ")\n";
  }
  return true;
}

bool runNativeStage(const NativeStageConfig &Stage,
                    NativePipelineContext &Context, StringRef Path,
                    std::string &Error) {
  switch (Stage.Kind) {
  case NativeStageKind::InstCombine:
    return runInstCombineStage(Stage, Context, Path, Error);
  case NativeStageKind::RegisterElimination:
    return runRegisterEliminationStage(Stage, Context, Path, Error);
  case NativeStageKind::InterfacePruning:
    return runInterfacePruningStage(Stage, Context, Path, Error);
  case NativeStageKind::FunctionPointerPromotion:
    return runFunctionPointerPromotionStage(Stage, Context, Path, Error);
  case NativeStageKind::PostRewritePeephole:
    return runPostRewritePeepholeStage(Stage, Context, Path, Error);
  case NativeStageKind::IROverride:
    return runIROverrideStage(Stage, Context, Path, Error);
  case NativeStageKind::FinalCleanup:
    return runFinalCleanupStage(Stage, Context, Path, Error);
  case NativeStageKind::EraseDeadHelpers:
    return runEraseDeadHelpersStage(Stage, Context, Path, Error);
  }
  Error = "unhandled stage kind";
  return false;
}

} // namespace

bool runNativePipeline(NativePipelineContext &Context, std::string &Error) {
  if (!applyFunctionClaims(Context, Error)) {
    return false;
  }
  if (!Context.DumpStagesDir.empty()) {
    std::error_code EC;
    fs::create_directories(Context.DumpStagesDir, EC);
    if (EC) {
      Error = "failed to create dump directory " + Context.DumpStagesDir +
              ": " + EC.message();
      return false;
    }
  }
  for (size_t I = 0; I < Context.Config.Pipeline.size(); ++I) {
    const NativeStageConfig &Stage = Context.Config.Pipeline[I];
    std::string Path = "pipeline[" + std::to_string(I) + "]";
    bool Dump = !Context.DumpStagesDir.empty();
    if (Dump) {
      writeModuleToPath(Context.Module,
                        stageDumpPath(Context.DumpStagesDir, I, Stage.Name,
                                      "before", Context.DumpStagesBitcode),
                        Context.DumpStagesBitcode);
    }
    if (!runNativeStage(Stage, Context, Path, Error)) {
      Error = Path + " (" + Stage.Name + "): " + Error;
      return false;
    }
    if (Dump) {
      writeModuleToPath(Context.Module,
                        stageDumpPath(Context.DumpStagesDir, I, Stage.Name,
                                      "after", Context.DumpStagesBitcode),
                        Context.DumpStagesBitcode);
    }
    if (!verifyStageOutput(Context, I, Stage.Name, Error)) {
      Error = Path + " (" + Stage.Name + "): " + Error;
      return false;
    }
  }
  attachNativeConfigMetadata(Context.Module, Context.Config);
  return true;
}

} // namespace notdec::bin2llvm
