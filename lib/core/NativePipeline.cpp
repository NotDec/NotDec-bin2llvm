#include "notdec-bin2llvm/core/NativePipeline.h"

#include <cstdlib>

#include "notdec-bin2llvm/core/NativeIROverride.h"
#include "notdec-bin2llvm/passes/function-pointer/NativeFunctionPointerPromotion.h"
#include "notdec-bin2llvm/passes/register/NativeLocalRegisterSSA.h"
#include "notdec-bin2llvm/passes/register/NativeRegisterBoundaryMaterialize.h"
#include "notdec-bin2llvm/passes/register/NativeRegisterDemandAnalysis.h"
#include "notdec-bin2llvm/passes/register/NativeRegisterInterfaceRewrite.h"
#include "notdec-bin2llvm/passes/register/NativeRegisterFinalCleanup.h"
#include "notdec-bin2llvm/passes/register/NativeInterfacePruning.h"
#include "notdec-bin2llvm/passes/register/NativeRegisterPostRewritePeephole.h"
#include "notdec-bin2llvm/passes/rodata/NativeRodataMaterialize.h"
#include "notdec-bin2llvm/passes/rodata/NativeJumpTableSwitchIndex.h"
#include "notdec-bin2llvm/passes/stack/NativeStackFrame.h"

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
#include "llvm/Transforms/Scalar/BDCE.h"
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

// 跑"函数级化简"（InstCombine [+BDCE] [+EarlyCSE]）。除了 instcombine stage，
// interface-pruning 的收敛轮次也复用它：重建函数体之后必须先把新露出的
// zext/shl/and/or 死位切掉，再裁一次才有收益。
bool runFunctionSimplification(llvm::Module &Module,
                               const std::set<std::string> &Pinned,
                               bool EarlyCSE, bool Bdce,
                               const std::set<std::string> &Excluded) {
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
  if (EarlyCSE) {
    FunctionPasses.addPass(llvm::EarlyCSEPass());
  }
  FunctionPasses.addPass(llvm::InstCombinePass());
  if (Bdce) {
    FunctionPasses.addPass(llvm::BDCEPass());
    // BDCE 删掉死位生产者后常留下可折叠的残余（zext/trunc/or 链），再折一次。
    FunctionPasses.addPass(llvm::InstCombinePass());
  }
  FunctionPasses.addPass(llvm::SimplifyCFGPass());
  for (llvm::Function &Function : Module) {
    if (Function.isDeclaration()) {
      continue;
    }
    std::string Name = Function.getName().str();
    if (Pinned.count(Name) != 0 || Excluded.count(Name) != 0) {
      continue;
    }
    FunctionPasses.run(Function, FunctionAnalysis);
  }
  return true;
}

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
  runFunctionSimplification(Context.Module, Context.PinnedFunctions,
                            Stage.InstCombine.EarlyCSE,
                            Stage.InstCombine.Bdce, Excluded);
  return true;
}

bool runStackFrameRewriteStage(const NativeStageConfig &Stage,
                               NativePipelineContext &Context, StringRef Path,
                               std::string &Error) {
  (void)Path;
  (void)Error;
  const NativeStackFrameRewriteConfig &Config = Stage.StackFrameRewrite;
  NativeStackFrameRewriteOptions Options;
  // stage 自己打印 frame + pad 两份 summary，避免 pass 内部再打印一次。
  Options.PrintSummary = false;
  Options.RewritePadSlots = Config.RewritePads;
  Options.UnknownExternalCallee = Config.UnknownExternalCallee;
  Options.PrintPadExamples = Context.PrintSummary;
  Options.CallsiteHints = Context.CallsiteHints;
  Options.ExternalPrototypes = Context.ExternalPrototypes;
  NativeStackFrameRewriteSummary Summary =
      runNativeStackFrameRewrite(Context.Module, Options);
  if (Context.PrintSummary) {
    printNativeStackFrameRewriteSummary(Summary, llvm::errs());
    printNativeStackPadSlotSummary(Summary.PadSlots, llvm::errs());
  }
  return true;
}

bool runLocalRegisterSSAStage(const NativeStageConfig &Stage,
                              NativePipelineContext &Context, StringRef Path,
                              std::string &Error) {
  (void)Path;
  (void)Error;
  const NativeLocalRegisterSSAConfig &Config = Stage.LocalRegisterSSA;
  NativeLocalRegisterSSAOptions Options;
  Options.AttachMetadata = false;
  Options.PrintSummary = Config.PrintSummary;
  Options.RunStandardSimplification = Config.StandardSimplification;
  Options.UseLiveOutFacts = Config.UseLiveOutFacts;
  Options.EnableVarArgRecovery = Config.EnableVarArgRecovery;
  Options.ExternalPrototypesJsonPath =
      Config.ResolvedExternalPrototypes.empty()
          ? Config.ExternalPrototypes
          : Config.ResolvedExternalPrototypes;
  Options.ExternalPrototypes = Context.ExternalPrototypes;
  Options.CallsiteHints = Context.CallsiteHints;
  for (const std::string &Register : Config.IgnoredRegisters) {
    Options.IgnoredRegisters.insert(Register);
  }
  NativeLocalRegisterSSASummary Summary =
      runNativeLocalRegisterSSA(Context.Module, Options);
  if (Config.PrintSummary) {
    printNativeLocalRegisterSSASummary(Summary, llvm::errs());
  }
  return true;
}

bool runBoundaryMaterializeStage(const NativeStageConfig &Stage,
                                 NativePipelineContext &Context, StringRef Path,
                                 std::string &Error) {
  (void)Stage;
  (void)Path;
  (void)Error;
  NativeRegisterBoundaryMaterializeSummary Summary =
      runNativeRegisterBoundaryMaterialize(Context.Module);
  printNativeRegisterBoundaryMaterializeSummary(Summary, llvm::errs());
  return true;
}

bool runRegisterDemandAnalysisStage(const NativeStageConfig &Stage,
                                     NativePipelineContext &Context,
                                     StringRef Path, std::string &Error) {
  (void)Path;
  (void)Error;
  const NativeRegisterDemandConfig &Config = Stage.RegisterDemand;
  NativeRegisterDemandOptions Options;
  Options.PrintSummary = Config.PrintSummary;
  Options.Sound = Config.Sound;
  Options.ExternalPrototypesJsonPath =
      Config.ResolvedExternalPrototypes.empty()
          ? Config.ExternalPrototypes
          : Config.ResolvedExternalPrototypes;
  Options.ExternalPrototypes = Context.ExternalPrototypes;
  Options.PinnedSignatures = Context.PinnedSignatures;
  Options.CallsiteHints = Context.CallsiteHints;
  Options.ForcedExternalAbiFunctions = Context.ForcedExternalAbiFunctions;
  Options.ForcedInternalAbiFunctions = Context.ForcedInternalAbiFunctions;
  for (const std::string &Register : Config.IgnoredRegisters) {
    Options.IgnoredRegisters.insert(Register);
  }
  NativeRegisterDemandSummary Summary =
      runNativeRegisterDemandAnalysis(Context.Module, Options);
  if (!Summary.IrUnchanged) {
    Error = "register-demand-analysis modified the module";
    return false;
  }
  return true;
}

bool runRegisterInterfaceRewriteStage(const NativeStageConfig &Stage,
                                       NativePipelineContext &Context,
                                       StringRef Path, std::string &Error) {
  (void)Path;
  (void)Error;
  const NativeRegisterInterfaceRewriteConfig &Config =
      Stage.RegisterInterfaceRewrite;
  NativeRegisterInterfaceRewriteOptions Options;
  Options.PrintSummary = Config.PrintSummary;
  Options.Sound = Config.Sound;
  Options.DryRun = Config.DryRun;
  Options.ExternalPrototypesJsonPath =
      Config.ResolvedExternalPrototypes.empty()
          ? Config.ExternalPrototypesJsonPath
          : Config.ResolvedExternalPrototypes;
  Options.ExternalPrototypes = Context.ExternalPrototypes;
  Options.PinnedSignatures = Context.PinnedSignatures;
  Options.ForcedExternalAbiFunctions = Context.ForcedExternalAbiFunctions;
  Options.ForcedInternalAbiFunctions = Context.ForcedInternalAbiFunctions;
  Options.CallsiteHints = Context.CallsiteHints;
  for (const std::string &Register : Config.IgnoredRegisters) {
    Options.IgnoredRegisters.insert(Register);
  }
  runNativeRegisterInterfaceRewrite(Context.Module, Options);
  return true;
}

bool runRegisterEliminationStage(const NativeStageConfig &Stage,
                                 NativePipelineContext &Context, StringRef Path,
                                 std::string &Error) {
  (void)Path;
  (void)Error;
  NativeRegisterEliminationOptions Options;
  const NativeRegisterEliminationConfig &Config = Stage.RegisterElimination;
  Options.Sound = Config.Sound;
  Options.EnableResidueRemoval = Config.ResidueRemoval;
  Options.EnablePostRewriteInstCombine = Config.PostRewriteInstCombine;
  Options.EnableVarArgRecovery = Config.VarArgRecovery;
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

bool runRodataMaterializeStage(const NativeStageConfig &Stage,
                               NativePipelineContext &Context, StringRef Path,
                               std::string &Error) {
  (void)Path;
  (void)Error;
  const NativeRodataMaterializeConfig &Config = Stage.RodataMaterialize;
  if (!Config.Enable || Context.AddressResolver == nullptr) {
    return true;
  }
  NativeRodataMaterializeOptions Options;
  Options.Resolver = Context.AddressResolver;
  Options.SkipFunctions = &Context.PinnedFunctions;
  Options.MaterializeStrings = Config.MaterializeStrings;
  Options.MaterializeDirectData = Config.MaterializeDirectData;
  NativeRodataMaterializeSummary Summary =
      runNativeRodataMaterialize(Context.Module, Options);
  if (Context.PrintSummary) {
    printNativeRodataMaterializeSummary(Summary, llvm::errs());
  }
  return true;
}

bool runJumpTableSwitchIndexStage(const NativeStageConfig &Stage,
                                  NativePipelineContext &Context,
                                  StringRef Path, std::string &Error) {
  (void)Path;
  (void)Error;
  const NativeJumpTableSwitchIndexConfig &Config =
      Stage.JumpTableSwitchIndex;
  if (!Config.Enable || Context.AddressResolver == nullptr) {
    return true;
  }
  NativeJumpTableSwitchIndexOptions Options;
  Options.Resolver = Context.AddressResolver;
  Options.SkipFunctions = &Context.PinnedFunctions;
  NativeJumpTableSwitchIndexSummary Summary =
      runNativeJumpTableSwitchIndex(Context.Module, Options);
  if (Context.PrintSummary) {
    printNativeJumpTableSwitchIndexSummary(Summary, llvm::errs());
  }
  return true;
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
  // sound 模式（register-elimination 写的模块标记）：保留全部通道，不裁剪。
  if (Context.Module.getNamedMetadata("notdec.sound") != nullptr) {
    if (Config.Report) {
      llvm::errs() << "interface pruning: skipped (sound mode)\n";
    }
    return true;
  }
  NativeInterfacePruningOptions Options;
  Options.Report = Config.Report;
  Options.PinnedFunctions = &Context.PinnedFunctions;
  const unsigned Rounds = std::max(1u, Config.Rounds);
  NativeInterfacePruningResult Result;
  NativeInterfaceMaterializeSummary Applied;
  for (unsigned Round = 0; Round < Rounds; ++Round) {
    // 第 2 轮起：先把上一轮重建函数体后露出来的死值切掉，再重新分析。
    if (Round != 0) {
      runFunctionSimplification(Context.Module, Context.PinnedFunctions,
                                /*EarlyCSE=*/true, /*Bdce=*/true, {});
    }
    Result = analyzeNativeInterface(Context.Module, Options);
    if (Round != 0) {
      // 分析已经说明没有可裁的了：不必再重建一次整个模块。
      size_t Removable = 0;
      if (Config.RemoveParams) {
        for (const auto &Entry : Result.UnusedParams) {
          Removable += Entry.second.size();
        }
      }
      if (Config.RemoveReturns) {
        for (const auto &Entry : Result.DroppedReturns) {
          Removable += Entry.second.size();
        }
      }
      if (Removable == 0) {
        break;
      }
    }
    // 配置开关：不裁返回/形参时，把 kept 集合补全（闭包本身不变）。
    if (!Config.RemoveReturns) {
      for (auto &[name, kept] : Result.KeptReturns) {
        kept.clear();
        llvm::Function *function = Context.Module.getFunction(name);
        if (function == nullptr) {
          continue;
        }
        llvm::Type *returnType = function->getReturnType();
        unsigned fields = 0;
        if (auto *structType = llvm::dyn_cast<llvm::StructType>(returnType)) {
          fields = structType->getNumElements();
        } else if (!returnType->isVoidTy()) {
          fields = 1;
        }
        for (unsigned index = 0; index < fields; ++index) {
          kept.push_back(index);
        }
      }
    }
    if (!Config.RemoveParams) {
      for (auto &[name, kept] : Result.KeptParams) {
        kept.clear();
        llvm::Function *function = Context.Module.getFunction(name);
        if (function == nullptr) {
          continue;
        }
        for (unsigned index = 0; index < function->arg_size(); ++index) {
          kept.push_back(index);
        }
      }
    }
    NativeInterfaceMaterializeSummary RoundApplied =
        materializeNativeInterfaces(Context.Module, Result);
    Applied.Functions = RoundApplied.Functions;
    Applied.ParamsRemoved += RoundApplied.ParamsRemoved;
    Applied.ReturnFieldsRemoved += RoundApplied.ReturnFieldsRemoved;
    if (Config.Report) {
      llvm::errs() << "Native interface pruning round " << Round + 1 << ": ";
      printNativeInterfacePruning(Result, llvm::errs());
    }
    // 本轮没有裁掉任何东西：已经收敛，没必要再化简 + 重分析。
    if (RoundApplied.ParamsRemoved == 0 &&
        RoundApplied.ReturnFieldsRemoved == 0) {
      break;
    }
  }
  if (Config.Report) {
    llvm::errs() << "Native interface materialization: functions="
                 << Applied.Functions
                 << " params_removed=" << Applied.ParamsRemoved
                 << " return_fields_removed=" << Applied.ReturnFieldsRemoved
                 << "\n";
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
  case NativeStageKind::StackFrameRewrite:
    return runStackFrameRewriteStage(Stage, Context, Path, Error);
  case NativeStageKind::LocalRegisterSSA:
    return runLocalRegisterSSAStage(Stage, Context, Path, Error);
  case NativeStageKind::BoundaryMaterialize:
    return runBoundaryMaterializeStage(Stage, Context, Path, Error);
  case NativeStageKind::RegisterDemandAnalysis:
    return runRegisterDemandAnalysisStage(Stage, Context, Path, Error);
  case NativeStageKind::RegisterInterfaceRewrite:
    return runRegisterInterfaceRewriteStage(Stage, Context, Path, Error);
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
  case NativeStageKind::JumpTableSwitchIndex:
    return runJumpTableSwitchIndexStage(Stage, Context, Path, Error);
  case NativeStageKind::RodataMaterialize:
    return runRodataMaterializeStage(Stage, Context, Path, Error);
  case NativeStageKind::FinalCleanup:
    return runFinalCleanupStage(Stage, Context, Path, Error);
  case NativeStageKind::EraseDeadHelpers:
    return runEraseDeadHelpersStage(Stage, Context, Path, Error);
  }
  Error = "unhandled stage kind";
  return false;
}

bool runNativePipeline(NativePipelineContext &Context, std::string &Error) {
  if (Context.Config.InlineExternalPrototypes) {
    Context.ExternalPrototypes = *Context.Config.InlineExternalPrototypes;
  }
  Context.CallsiteHints = Context.Config.Callsites;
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
