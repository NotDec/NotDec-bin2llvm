#include "notdec-bin2llvm/passes/register/NativeRegisterInterfaceRewrite.h"

#include "RegisterEliminationInternal.h"

#include "notdec-bin2llvm/intrinsics/NativeRegisterBoundary.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialRead.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialWrite.h"
#include "notdec-bin2llvm/passes/register/NativeRegisterDemandAnalysis.h"

#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/InstCombine/InstCombine.h"
#include "llvm/Transforms/Scalar/BDCE.h"
#include "llvm/Transforms/Scalar/SimplifyCFG.h"
#include "llvm/Transforms/IPO/StripDeadPrototypes.h"

#include <algorithm>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace notdec::bin2llvm {

namespace {

void runInterfaceSimplification(llvm::Module &module) {
  llvm::LoopAnalysisManager loopAnalysis;
  llvm::FunctionAnalysisManager functionAnalysis;
  llvm::CGSCCAnalysisManager cgsccAnalysis;
  llvm::ModuleAnalysisManager moduleAnalysis;
  llvm::PassBuilder builder;
  builder.registerModuleAnalyses(moduleAnalysis);
  builder.registerCGSCCAnalyses(cgsccAnalysis);
  builder.registerFunctionAnalyses(functionAnalysis);
  builder.registerLoopAnalyses(loopAnalysis);
  builder.registerLoopAnalyses(loopAnalysis);
  builder.crossRegisterProxies(loopAnalysis, functionAnalysis, cgsccAnalysis,
                               moduleAnalysis);
  llvm::FunctionPassManager passes;
  passes.addPass(llvm::InstCombinePass());
  passes.addPass(llvm::BDCEPass());
  passes.addPass(llvm::InstCombinePass());
  passes.addPass(llvm::SimplifyCFGPass());
  for (llvm::Function &function : module) {
    if (!function.isDeclaration()) {
      passes.run(function, functionAnalysis);
    }
  }
  // 不能跑 GlobalDCE：库（例如 hexx64）里的函数可能全是 internal linkage，
  // 只被 !notdec.relocation.function_pointer / 导出表元数据引用，IR 里没有
  // 根，GlobalDCE 会把整个模块删空。这里只做无副作用的声明清理。
  llvm::ModulePassManager modulePasses;
  modulePasses.addPass(llvm::StripDeadPrototypesPass());
  modulePasses.run(module, moduleAnalysis);
}

} // namespace

class InterfaceRewriter {
public:
  InterfaceRewriter(llvm::Module &module,
                    const NativeRegisterInterfaceRewriteOptions &options)
      : Module(module), Options(options), Units(collectRegisterUnits(module)),
        Abi(collectAbiFacts(module, Units)) {
    for (auto &[global, unit] : Units) {
      auto *type = llvm::dyn_cast<llvm::IntegerType>(global->getValueType());
      Widths.emplace(global, type == nullptr ? 0u : type->getBitWidth());
    }
  }

  NativeRegisterInterfaceRewriteSummary run() {
    Summary = {};
    gatherDemandAndShapes();
    if (Options.DryRun) {
      reportShapes();
      return Summary;
    }
    createReplacementFunctions();
    rewriteInternalCalls();
    rewriteBodies();
    finalize();
    return Summary;
  }

private:
  struct UnitLookup {
    llvm::GlobalVariable *Global = nullptr;
    const RegisterUnit *Unit = nullptr;
  };

  const RegisterUnit *unitForName(llvm::StringRef name) const {
    for (auto &[global, unit] : Units) {
      (void)global;
      if (unit.Name == name) {
        return &unit;
      }
    }
    return nullptr;
  }

  void loadPrototypes() {
    Prototypes = defaultNativeExternalPrototypes();
    if (!Options.ExternalPrototypesJsonPath.empty()) {
      std::string error;
      std::optional<NativeExternalPrototypeMap> loaded =
          loadNativeExternalPrototypesJson(Options.ExternalPrototypesJsonPath,
                                           error);
      if (!loaded) {
        llvm::errs() << "register-interface-rewrite: " << error << "\n";
        return;
      }
      for (auto &[name, prototype] : *loaded) {
        Prototypes[name] = prototype;
      }
    }
  }

  bool shapeHasStackSlot(const SignatureShape &shape) const {
    for (const NativeSignatureSlot &slot : shape.Params) {
      if (slot.Unit == nullptr) {
        return true;
      }
    }
    for (const NativeSignatureSlot &slot : shape.Returns) {
      if (slot.Unit == nullptr) {
        return true;
      }
    }
    return false;
  }

  void gatherExternalShapes() {
    for (llvm::Function &function : Module) {
      if (!function.isDeclaration() || function.isIntrinsic() ||
          function.getName().starts_with("notdec.")) {
        continue;
      }
      const NativeExternalPrototype *prototype =
          lookupNativeExternalPrototype(Prototypes, function.getName());
      if (prototype == nullptr || prototype->VarArg) {
        continue;
      }
      SignatureShape shape =
          shapeForKnownExternal(function, Units, Abi, Prototypes);
      if ((shape.Params.empty() && shape.Returns.empty()) ||
          shapeHasStackSlot(shape)) {
        continue;
      }
      ExternalShapes.emplace(&function, std::move(shape));
    }
  }

  void gatherDemandAndShapes() {
    NativeRegisterDemandOptions demandOptions;
    demandOptions.Sound = Options.Sound;
    demandOptions.IgnoredRegisters = Options.IgnoredRegisters;
    Demand = runNativeRegisterDemandAnalysis(Module, demandOptions);
    for (auto &[global, unit] : Units) {
      (void)global;
      (void)unit;
    }
    for (const auto &function : Demand.Functions) {
      llvm::Function *fn = Module.getFunction(function.FunctionName);
      if (fn == nullptr) {
        continue;
      }
      for (const auto &[name, reg] : function.Registers) {
        FactIndex[fn][name] = &reg;
      }
    }
    Shapes = buildDemandSignatureShapes(Module, Demand, Units, Abi,
                                        /*abiForAllFunctions=*/false);
    loadPrototypes();
    gatherExternalShapes();
  }

  void reportShapes() {
    for (auto &[function, shape] : Shapes) {
      llvm::errs() << "interface " << function->getName() << " params=";
      for (const NativeSignatureSlot &slot : shape.Params) {
        llvm::errs() << (slot.Unit != nullptr ? slot.Unit->Name : "?") << ":"
                     << slot.SizeBits << "@" << slot.OffsetBits << " ";
      }
      llvm::errs() << "returns=";
      for (const NativeSignatureSlot &slot : shape.Returns) {
        llvm::errs() << (slot.Unit != nullptr ? slot.Unit->Name : "?") << ":"
                     << slot.SizeBits << "@" << slot.OffsetBits << " ";
      }
      llvm::errs() << "\n";
    }
  }

  bool isSkipped(llvm::Function &function) const {
    if (function.isDeclaration() || function.isIntrinsic() ||
        function.getName().starts_with("notdec.")) {
      return true;
    }
    // 变参函数的固定参数/变参尾的处理还没接进来，先保持原寄存器接口。
    // 地址被取走的函数仍然可以改类型：LLVM 是不透明指针，函数地址的
    // ptrtoint/store 不受签名影响；间接调用点本来就按寄存器接口原样保留
    // （见 rewriteBodies 的 call_in/call_out 物化）。
    if (isNativeVarArgFunction(function)) {
      return true;
    }
    return false;
  }

  void buildRegisterThunk(llvm::Function &oldFunction,
                          llvm::Function &newFunction,
                          const SignatureShape &shape) {
    llvm::BasicBlock *entry =
        llvm::BasicBlock::Create(Module.getContext(), "entry", &oldFunction);
    llvm::IRBuilder<> builder(entry);
    std::vector<llvm::Value *> args;
    args.reserve(shape.Params.size());
    for (const NativeSignatureSlot &slot : shape.Params) {
      if (slot.Unit == nullptr) {
        args.push_back(llvm::Constant::getNullValue(slotType(slot)));
        continue;
      }
      llvm::Value *bits =
          registerRead(builder, slot.Unit->Global, slot.OffsetBits,
                       slot.SizeBits, slot.Unit->Name + ".thunk_in");
      args.push_back(bitsToSlot(builder, bits, slot));
    }
    llvm::CallInst *call = builder.CreateCall(&newFunction, args);
    for (unsigned index = 0; index < shape.Returns.size(); ++index) {
      const NativeSignatureSlot &slot = shape.Returns[index];
      if (slot.Unit == nullptr) {
        continue;
      }
      llvm::Value *value = extractSlotResult(builder, shape, call, index);
      if (value == nullptr) {
        continue;
      }
      llvm::Value *bits = bitsOf(builder, value, slot.SizeBits);
      if (bits == nullptr) {
        continue;
      }
      registerWrite(builder, slot.Unit->Global, slot.OffsetBits,
                    slot.SizeBits, bits, slot.Unit->Name + ".thunk_out");
    }
    if (oldFunction.getReturnType()->isVoidTy()) {
      builder.CreateRetVoid();
    } else {
      builder.CreateRet(
          llvm::Constant::getNullValue(oldFunction.getReturnType()));
    }
  }

  void createReplacementFunctions() {
    for (auto &[function, shape] : Shapes) {
      ++Summary.FunctionsSeen;
      if (isSkipped(*function)) {
        if (isNativeVarArgFunction(*function)) {
          ++Summary.SkippedVarArgFunctions;
        }
        continue;
      }
      llvm::FunctionType *newType =
          functionTypeForShape(Module.getContext(), shape);
      if (newType == function->getFunctionType()) {
        ActiveShapes[function] = &shape;
        continue;
      }
      llvm::Function *newFunction =
          createReplacementFunction(*function, *newType);
      newFunction->splice(newFunction->end(), function);
      unsigned index = 0;
      for (llvm::Argument &arg : newFunction->args()) {
        if (index < shape.Params.size() && shape.Params[index].Unit != nullptr) {
          arg.setName(shape.Params[index].Unit->Name + ".arg");
        } else {
          arg.setName("arg" + llvm::Twine(index).str());
        }
        ++index;
      }
      attachRegisterInterfaceMetadata(*newFunction, shape);
      NewFunctions[function] = newFunction;
      ActiveShapes[newFunction] = &shape;
      ++Summary.FunctionsRewritten;
      // 地址被取走的函数：旧对象仍是函数指针的目标。给它留一个寄存器接口
      // 的 thunk（读入口寄存器 -> 调新函数 -> 写返回寄存器），指针调用点
      // 的语义就还在。
      if (!function->use_empty()) {
        buildRegisterThunk(*function, *newFunction, shape);
      }
    }
    // 已知原型的外部函数：换一个带类型的声明，调用点按原型传参/取返回值。
    for (auto &[declaration, shape] : ExternalShapes) {
      llvm::FunctionType *newType =
          functionTypeForShape(Module.getContext(), shape);
      if (newType == declaration->getFunctionType()) {
        continue;
      }
      llvm::Function *newDeclaration =
          createReplacementFunction(*declaration, *newType);
      attachRegisterInterfaceMetadata(*newDeclaration, shape);
      NewFunctions[declaration] = newDeclaration;
      ActiveShapes[newDeclaration] = &shape;
      ++Summary.ExternalCallsMaterialized;
    }
  }

  llvm::Value *bitsOf(llvm::IRBuilder<> &builder, llvm::Value *value,
                      unsigned width) {
    if (value == nullptr) {
      return nullptr;
    }
    llvm::Type *bitsType = llvm::IntegerType::get(Module.getContext(), width);
    if (value->getType() == bitsType) {
      return value;
    }
    if (value->getType()->isFloatingPointTy()) {
      return builder.CreateBitCast(value, bitsType);
    }
    if (value->getType()->isIntegerTy()) {
      return builder.CreateZExtOrTrunc(value, bitsType);
    }
    return nullptr;
  }

  llvm::Value *bitsToSlot(llvm::IRBuilder<> &builder, llvm::Value *bits,
                          const NativeSignatureSlot &slot) {
    if (bits == nullptr) {
      return nullptr;
    }
    llvm::Type *target = slotType(slot);
    if (bits->getType() == target) {
      return bits;
    }
    if (target->isFloatingPointTy()) {
      return builder.CreateBitCast(bits, target);
    }
    if (target->isIntegerTy()) {
      return builder.CreateZExtOrTrunc(bits, target);
    }
    return nullptr;
  }

  llvm::Value *extractBits(llvm::IRBuilder<> &builder, llvm::Value *value,
                           uint64_t bitOffset, unsigned width,
                           llvm::Twine name) {
    if (value == nullptr) {
      return nullptr;
    }
    unsigned valueWidth = value->getType()->isIntegerTy()
                              ? value->getType()->getIntegerBitWidth()
                              : 0;
    if (valueWidth == 0 || bitOffset + width > valueWidth) {
      return nullptr;
    }
    llvm::Value *shifted = value;
    if (bitOffset != 0) {
      shifted = builder.CreateLShr(
          value, llvm::ConstantInt::get(value->getType(), bitOffset),
          name + ".shr");
    }
    if (width == valueWidth) {
      return shifted;
    }
    return builder.CreateTrunc(shifted,
                               llvm::IntegerType::get(Module.getContext(), width),
                               name);
  }

  llvm::Value *assembleBits(llvm::IRBuilder<> &builder,
                            llvm::ArrayRef<std::tuple<llvm::Value *, unsigned, unsigned>> parts,
                            unsigned width, llvm::Value *fallback,
                            llvm::Twine name, std::set<unsigned> *coveredOut) {
    llvm::Type *bitsType = llvm::IntegerType::get(Module.getContext(), width);
    llvm::Value *result = llvm::ConstantInt::get(bitsType, 0);
    std::set<unsigned> covered;
    for (const auto &[value, offset, partWidth] : parts) {
      llvm::Value *bits = bitsOf(builder, value, partWidth);
      if (bits == nullptr) {
        continue;
      }
      llvm::APInt mask =
          llvm::APInt::getLowBitsSet(width, partWidth).shl(offset);
      llvm::Value *wide = builder.CreateZExt(bits, bitsType, name + ".wide");
      llvm::Value *shifted = builder.CreateShl(
          wide, llvm::ConstantInt::get(bitsType, offset), name + ".shl");
      llvm::Value *masked = builder.CreateAnd(
          shifted, llvm::ConstantInt::get(bitsType, mask), name + ".mask");
      result = builder.CreateOr(result, masked, name + ".or");
      for (unsigned bit = offset; bit < offset + partWidth; ++bit) {
        covered.insert(bit);
      }
    }
    if (fallback != nullptr && covered.size() < width) {
      llvm::Value *bits = bitsOf(builder, fallback, width);
      if (bits != nullptr) {
        llvm::APInt gapMask(width, 0);
        for (unsigned bit = 0; bit < width; ++bit) {
          if (covered.count(bit) == 0) {
            gapMask.setBit(bit);
          }
        }
        if (!gapMask.isZero()) {
          llvm::Value *masked = builder.CreateAnd(
              bits, llvm::ConstantInt::get(bitsType, gapMask),
              name + ".fallback");
          result = builder.CreateOr(result, masked, name + ".or_fallback");
        }
      }
    }
    if (coveredOut != nullptr) {
      *coveredOut = covered;
    }
    return result;
  }

  llvm::Value *registerRead(llvm::IRBuilder<> &builder,
                            llvm::GlobalVariable *global, uint64_t bitOffset,
                            unsigned width, llvm::StringRef name) {
    unsigned fullWidth = Widths[global];
    llvm::Type *rangeType =
        llvm::IntegerType::get(Module.getContext(), width);
    llvm::Value *read = nullptr;
    if (bitOffset == 0 && width == fullWidth) {
      read = builder.CreateLoad(global->getValueType(), global, name);
    } else {
      auto *type = llvm::dyn_cast<llvm::IntegerType>(global->getValueType());
      if (type == nullptr) {
        return nullptr;
      }
      llvm::Function *callee = getOrInsertNativeRegisterPartialRead(
          *global->getParent(), global->getType(), rangeType,
          type->getBitWidth(), width);
      read = builder.CreateCall(
          callee, {global, builder.getInt64(bitOffset)}, name);
    }
    if (auto *inst = llvm::dyn_cast<llvm::Instruction>(read)) {
      for (auto &[candidate, unit] : Units) {
        if (candidate == global) {
          inst->setMetadata("notdec.register.access",
                            registerAccessNode(Module.getContext(), unit));
          break;
        }
      }
    }
    ++Summary.FallbackRegisterReads;
    return read;
  }

  void registerWrite(llvm::IRBuilder<> &builder, llvm::GlobalVariable *global,
                     uint64_t bitOffset, unsigned width, llvm::Value *value,
                     llvm::StringRef name) {
    unsigned fullWidth = Widths[global];
    llvm::Type *rangeType =
        llvm::IntegerType::get(Module.getContext(), width);
    llvm::Instruction *write = nullptr;
    if (bitOffset == 0 && width == fullWidth &&
        value->getType() == global->getValueType()) {
      write = builder.CreateStore(value, global);
    } else {
      auto *type = llvm::dyn_cast<llvm::IntegerType>(global->getValueType());
      if (type == nullptr) {
        return;
      }
      llvm::Value *bits = bitsOf(builder, value, width);
      if (bits == nullptr) {
        return;
      }
      llvm::Function *callee = getOrInsertNativeRegisterPartialWrite(
          *global->getParent(), global->getType(), rangeType,
          type->getBitWidth(), width);
      // partial_write 返回 void，不能带名字。
      (void)name;
      write = builder.CreateCall(
          callee, {global, bits, builder.getInt64(bitOffset)});
    }
    for (auto &[candidate, unit] : Units) {
      if (candidate == global) {
        write->setMetadata("notdec.register.access",
                           registerAccessNode(Module.getContext(), unit));
        break;
      }
    }
  }

  // 调用点之前连续的一批 call_in（同一调用按 range 生成多条）。
  std::vector<llvm::CallInst *> callInsBefore(llvm::Instruction *call) {
    std::vector<llvm::CallInst *> result;
    llvm::Instruction *cursor = call != nullptr ? call->getPrevNode() : nullptr;
    unsigned budget = 256;
    while (cursor != nullptr && budget-- != 0) {
      auto *inst = llvm::dyn_cast<llvm::CallInst>(cursor);
      if (inst == nullptr) {
        break;
      }
      std::optional<NativeRegisterBoundaryInfo> info =
          parseNativeRegisterBoundary(*inst);
      if (!info || info->Kind != NativeRegisterBoundaryKind::CallIn) {
        break;
      }
      result.push_back(inst);
      cursor = cursor->getPrevNode();
    }
    std::reverse(result.begin(), result.end());
    return result;
  }

  std::vector<llvm::CallInst *> callOutsAfter(llvm::Instruction *call) {
    std::vector<llvm::CallInst *> result;
    llvm::Instruction *cursor = call != nullptr ? call->getNextNode() : nullptr;
    unsigned budget = 256;
    while (cursor != nullptr && budget-- != 0) {
      auto *inst = llvm::dyn_cast<llvm::CallInst>(cursor);
      if (inst == nullptr) {
        break;
      }
      std::optional<NativeRegisterBoundaryInfo> info =
          parseNativeRegisterBoundary(*inst);
      if (!info || info->Kind != NativeRegisterBoundaryKind::CallOut) {
        break;
      }
      result.push_back(inst);
      cursor = cursor->getNextNode();
    }
    return result;
  }

  // 从一批 call_in 里拼出某个槽的调用前值。
  llvm::Value *buildArgForSlot(llvm::IRBuilder<> &builder,
                               llvm::ArrayRef<llvm::CallInst *> callIns,
                               const NativeSignatureSlot &slot) {
    if (slot.Unit == nullptr) {
      return nullptr;
    }
    unsigned fullWidth = Widths[slot.Unit->Global];
    std::vector<std::tuple<llvm::Value *, unsigned, unsigned>> parts;
    for (llvm::CallInst *node : callIns) {
      std::optional<NativeRegisterBoundaryInfo> info =
          parseNativeRegisterBoundary(*node);
      if (!info || info->Global != slot.Unit->Global) {
        continue;
      }
      uint64_t nodeEnd = info->BitOffset + info->BitWidth;
      uint64_t slotEnd = slot.OffsetBits + slot.SizeBits;
      if (info->BitOffset < slot.OffsetBits || nodeEnd > slotEnd) {
        continue;
      }
      llvm::Value *bitsValue = bitsOf(builder, info->Value, info->BitWidth);
      llvm::Value *extracted = extractBits(
          builder, bitsValue, info->BitOffset - slot.OffsetBits,
          info->BitWidth, slot.Unit->Name + ".arg_part");
      if (extracted != nullptr) {
        parts.emplace_back(extracted, info->BitOffset - slot.OffsetBits,
                           info->BitWidth);
      }
    }
    if (parts.empty()) {
      llvm::Value *read = registerRead(builder, slot.Unit->Global,
                                       slot.OffsetBits, slot.SizeBits,
                                       slot.Unit->Name + ".arg_read");
      ++Summary.MissingArgs;
      return bitsToSlot(builder, read, slot);
    }
    llvm::Value *assembled =
        assembleBits(builder, parts, slot.SizeBits, nullptr,
                     slot.Unit->Name + ".arg_bits", nullptr);
    (void)fullWidth;
    return bitsToSlot(builder, assembled, slot);
  }

  void rewriteInternalCalls() {
    std::vector<llvm::CallBase *> calls;
    for (llvm::Function &function : Module) {
      if (function.isDeclaration()) {
        continue;
      }
      for (llvm::Instruction &inst : llvm::instructions(function)) {
        auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
        if (call == nullptr) {
          continue;
        }
        llvm::Function *callee = call->getCalledFunction();
        if (callee == nullptr || NewFunctions.count(callee) == 0) {
          continue;
        }
        calls.push_back(call);
      }
    }
    for (llvm::CallBase *call : calls) {
      rewriteInternalCall(*call);
    }
  }

  void rewriteInternalCall(llvm::CallBase &call) {
    llvm::Function *callee = call.getCalledFunction();
    auto newIt = NewFunctions.find(callee);
    if (newIt == NewFunctions.end()) {
      return;
    }
    llvm::Function *newCallee = newIt->second;
    auto shapeIt = Shapes.find(callee);
    bool externalCallee = false;
    if (shapeIt == Shapes.end()) {
      shapeIt = ExternalShapes.find(callee);
      externalCallee = true;
    }
    if (shapeIt == Shapes.end()) {
      return;
    }
    const SignatureShape &shape = shapeIt->second;
    std::vector<llvm::CallInst *> callIns = callInsBefore(&call);
    llvm::IRBuilder<> builder(&call);
    std::vector<llvm::Value *> args;
    args.reserve(shape.Params.size());
    for (const NativeSignatureSlot &slot : shape.Params) {
      llvm::Value *arg = buildArgForSlot(builder, callIns, slot);
      if (arg == nullptr) {
        arg = llvm::Constant::getNullValue(slotType(slot));
        ++Summary.MissingArgs;
      }
      args.push_back(arg);
    }
    llvm::CallInst *newCall = builder.CreateCall(newCallee, args);
    newCall->setCallingConv(call.getCallingConv());
    if (!call.getType()->isVoidTy()) {
      if (newCall->getType()->isVoidTy()) {
        // 旧调用有返回值、新调用没有：无法替换使用，保留旧调用。
        newCall->eraseFromParent();
        return;
      }
      call.replaceAllUsesWith(newCall);
    }
    llvm::Instruction *callPointer = newCall;
    for (llvm::CallInst *node : callIns) {
      node->eraseFromParent();
    }
    call.eraseFromParent();
    ++Summary.CallsRewritten;
    rewriteCallOuts(*callee, shape, callPointer, externalCallee);
  }

  void rewriteCallOuts(llvm::Function &callee, const SignatureShape &shape,
                       llvm::Instruction *newCall, bool externalCallee) {
    std::vector<llvm::CallInst *> outs = callOutsAfter(newCall);
    if (outs.empty()) {
      return;
    }
    auto factsIt = FactIndex.find(&callee);
    for (llvm::CallInst *node : outs) {
      std::optional<NativeRegisterBoundaryInfo> info =
          parseNativeRegisterBoundary(*node);
      if (!info) {
        continue;
      }
      llvm::IRBuilder<> builder(node);
      unsigned regWidth = Widths[info->Global];
      uint64_t offset = info->BitOffset;
      unsigned width = info->BitWidth;
      llvm::APInt defined(regWidth, 0);
      if (externalCallee) {
        // 外部 callee 的寄存器状态不可知：保守认为全部被改写。
        defined = llvm::APInt::getAllOnes(regWidth);
      } else if (factsIt != FactIndex.end()) {
        auto regIt = factsIt->second.find(unitName(info->Global));
        if (regIt != factsIt->second.end()) {
          defined = regIt->second->MayBeDefined.zextOrTrunc(regWidth);
        }
      }
      std::vector<std::tuple<llvm::Value *, unsigned, unsigned>> parts;
      std::set<unsigned> coveredBits;
      // 返回槽覆盖的位：从调用返回值里取。
      if (newCall != nullptr && !newCall->getType()->isVoidTy()) {
        for (unsigned index = 0; index < shape.Returns.size(); ++index) {
          const NativeSignatureSlot &slot = shape.Returns[index];
          if (slot.Unit == nullptr || slot.Unit->Global != info->Global) {
            continue;
          }
          uint64_t slotBegin = slot.OffsetBits;
          uint64_t slotEnd = slot.OffsetBits + slot.SizeBits;
          uint64_t wantBegin = std::max<uint64_t>(offset, slotBegin);
          uint64_t wantEnd = std::min<uint64_t>(offset + width, slotEnd);
          if (wantBegin >= wantEnd) {
            continue;
          }
          llvm::Value *slotValue = extractSlotResult(builder, shape, newCall,
                                                     index);
          if (slotValue == nullptr) {
            continue;
          }
          llvm::Value *slotBits = bitsOf(builder, slotValue, slot.SizeBits);
          llvm::Value *piece = extractBits(
              builder, slotBits, wantBegin - slotBegin,
              static_cast<unsigned>(wantEnd - wantBegin),
              unitName(info->Global) + ".ret_part");
          if (piece == nullptr) {
            continue;
          }
          parts.emplace_back(piece, static_cast<unsigned>(wantBegin - offset),
                             static_cast<unsigned>(wantEnd - wantBegin));
          for (uint64_t bit = wantBegin; bit < wantEnd; ++bit) {
            coveredBits.insert(static_cast<unsigned>(bit - offset));
          }
        }
      }
      // 被调函数没写过的位：沿用 pre。
      llvm::APInt throughMask =
          llvm::APInt::getLowBitsSet(regWidth, width).shl(offset) &
          ~defined;
      llvm::Value *throughValue = nullptr;
      unsigned throughLocalOffset = 0;
      unsigned throughWidth = 0;
      if (!throughMask.isZero()) {
        llvm::APInt localThrough =
            throughMask.lshr(offset).zextOrTrunc(width);
        llvm::APInt contiguous = localThrough;
        // 只有连续前缀能直接当 pre 的子段用；其余位走寄存器读保底。
        unsigned throughBits = 0;
        while (throughBits < width && contiguous[throughBits]) {
          ++throughBits;
        }
        if (throughBits != 0) {
          throughLocalOffset = 0;
          throughWidth = throughBits;
          throughValue = extractBits(builder, info->Value, throughLocalOffset,
                                     throughWidth,
                                     unitName(info->Global) + ".through");
        }
      }
      if (throughValue != nullptr) {
        parts.emplace_back(throughValue, throughLocalOffset, throughWidth);
        for (unsigned bit = throughLocalOffset;
             bit < throughLocalOffset + throughWidth; ++bit) {
          coveredBits.insert(bit);
        }
      }
      // 保底：无法承载的位（clobber 但没有返回槽）落寄存器读。
      llvm::Value *fallback = nullptr;
      if (coveredBits.size() < width) {
        fallback = registerRead(builder, info->Global, offset, width,
                                unitName(info->Global) + ".clobber_read");
      }
      llvm::Value *assembled =
          assembleBits(builder, parts, width, fallback,
                       unitName(info->Global) + ".out", nullptr);
      if (assembled == nullptr) {
        continue;
      }
      node->replaceAllUsesWith(assembled);
      node->eraseFromParent();
      ++Summary.CallOutNodes;
    }
  }

  llvm::Value *extractSlotResult(llvm::IRBuilder<> &builder,
                                 const SignatureShape &shape,
                                 llvm::Instruction *call, unsigned index) {
    if (index >= shape.Returns.size()) {
      return nullptr;
    }
    if (shape.Returns.size() == 1) {
      return call;
    }
    if (!call->getType()->isStructTy()) {
      return nullptr;
    }
    return builder.CreateExtractValue(call, index,
                                      "ret." + shape.Returns[index].Unit->Name);
  }

  std::string unitName(llvm::GlobalVariable *global) const {
    for (auto &[candidate, unit] : Units) {
      if (candidate == global) {
        return unit.Name;
      }
    }
    return {};
  }

  const NativeSignatureSlot *paramCovering(llvm::Function &function,
                                           const SignatureShape &shape,
                                           llvm::GlobalVariable *global,
                                           uint64_t bitOffset,
                                           unsigned width) const {
    for (const NativeSignatureSlot &slot : shape.Params) {
      if (slot.Unit == nullptr || slot.Unit->Global != global) {
        continue;
      }
      if (slot.OffsetBits <= bitOffset &&
          bitOffset + width <= slot.OffsetBits + slot.SizeBits) {
        return &slot;
      }
    }
    return nullptr;
  }

  llvm::Value *paramValue(llvm::Function &function, const SignatureShape &shape,
                          const NativeSignatureSlot &slot,
                          llvm::IRBuilder<> &builder, uint64_t bitOffset,
                          unsigned width) {
    unsigned index = 0;
    for (; index < shape.Params.size(); ++index) {
      if (&shape.Params[index] == &slot) {
        break;
      }
    }
    if (index >= function.arg_size()) {
      return nullptr;
    }
    auto argIt = function.arg_begin();
    std::advance(argIt, index);
    llvm::Value *bits = bitsOf(builder, &*argIt, slot.SizeBits);
    return extractBits(builder, bits, bitOffset - slot.OffsetBits, width,
                       slot.Unit->Name + ".param_part");
  }

  void rewriteBodies() {
    for (llvm::Function &function : Module) {
      if (function.isDeclaration()) {
        continue;
      }
      rewriteBody(function);
    }
  }

  void rewriteBody(llvm::Function &function) {
    auto shapeIt = ActiveShapes.find(&function);
    const SignatureShape *shape =
        shapeIt != ActiveShapes.end() ? shapeIt->second : nullptr;

    std::vector<llvm::CallInst *> entries;
    std::vector<llvm::CallInst *> callIns;
    std::vector<llvm::CallInst *> callOuts;
    std::vector<llvm::CallInst *> exits;
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (call == nullptr) {
        continue;
      }
      std::optional<NativeRegisterBoundaryInfo> info =
          parseNativeRegisterBoundary(*call);
      if (!info) {
        continue;
      }
      switch (info->Kind) {
      case NativeRegisterBoundaryKind::Entry:
        entries.push_back(call);
        break;
      case NativeRegisterBoundaryKind::CallIn:
        callIns.push_back(call);
        break;
      case NativeRegisterBoundaryKind::CallOut:
        callOuts.push_back(call);
        break;
      case NativeRegisterBoundaryKind::Exit:
        exits.push_back(call);
        break;
      }
    }

    for (llvm::CallInst *node : entries) {
      std::optional<NativeRegisterBoundaryInfo> info =
          parseNativeRegisterBoundary(*node);
      if (!info) {
        continue;
      }
      llvm::IRBuilder<> builder(node);
      llvm::Value *value = nullptr;
      if (shape != nullptr) {
        const NativeSignatureSlot *slot = paramCovering(
            function, *shape, info->Global, info->BitOffset, info->BitWidth);
        if (slot != nullptr) {
          value = paramValue(function, *shape, *slot, builder, info->BitOffset,
                             info->BitWidth);
        }
      }
      if (value == nullptr) {
        value = registerRead(builder, info->Global, info->BitOffset,
                             info->BitWidth, unitName(info->Global) + ".entry_read");
      }
      if (value == nullptr) {
        continue;
      }
      node->replaceAllUsesWith(value);
      node->eraseFromParent();
      ++Summary.EntryNodes;
    }

    // 没有被内部调用重写消费的 call_in：调用前落寄存器写（外部/间接调用）。
    for (llvm::CallInst *node : callIns) {
      std::optional<NativeRegisterBoundaryInfo> info =
          parseNativeRegisterBoundary(*node);
      if (!info) {
        continue;
      }
      llvm::IRBuilder<> builder(node);
      registerWrite(builder, info->Global, info->BitOffset, info->BitWidth,
                    info->Value, unitName(info->Global) + ".arg_store");
      node->eraseFromParent();
      ++Summary.CallInNodes;
      ++Summary.ExternalCallsMaterialized;
    }

    // 同上：没被重写的 call_out 落调用后寄存器读。
    for (llvm::CallInst *node : callOuts) {
      std::optional<NativeRegisterBoundaryInfo> info =
          parseNativeRegisterBoundary(*node);
      if (!info) {
        continue;
      }
      llvm::IRBuilder<> builder(node);
      llvm::Value *value =
          registerRead(builder, info->Global, info->BitOffset, info->BitWidth,
                       unitName(info->Global) + ".clobber_read");
      if (value == nullptr) {
        continue;
      }
      node->replaceAllUsesWith(value);
      node->eraseFromParent();
      ++Summary.CallOutNodes;
    }

    rewriteReturns(function, shape, exits);
    for (llvm::CallInst *node : exits) {
      if (node->getParent() != nullptr) {
        node->eraseFromParent();
      }
      ++Summary.ExitNodes;
    }
  }

  void rewriteReturns(llvm::Function &function, const SignatureShape *shape,
                      llvm::ArrayRef<llvm::CallInst *> exits) {
    for (llvm::BasicBlock &block : function) {
      auto *ret = llvm::dyn_cast<llvm::ReturnInst>(block.getTerminator());
      if (ret == nullptr) {
        continue;
      }
      if (shape == nullptr || shape->Returns.empty()) {
        if (ret->getReturnValue() != nullptr) {
          llvm::IRBuilder<> builder(ret);
          builder.CreateRetVoid();
          ret->eraseFromParent();
        }
        continue;
      }
      llvm::IRBuilder<> builder(ret);
      std::vector<llvm::Value *> values;
      for (const NativeSignatureSlot &slot : shape->Returns) {
        std::vector<std::tuple<llvm::Value *, unsigned, unsigned>> parts;
        std::set<unsigned> covered;
        if (slot.Unit != nullptr) {
          for (llvm::CallInst *node : exits) {
            if (node->getParent() != &block) {
              continue;
            }
            std::optional<NativeRegisterBoundaryInfo> info =
                parseNativeRegisterBoundary(*node);
            if (!info || info->Global != slot.Unit->Global) {
              continue;
            }
            if (info->BitOffset < slot.OffsetBits ||
                info->BitOffset + info->BitWidth >
                    slot.OffsetBits + slot.SizeBits) {
              continue;
            }
            llvm::Value *bitsValue =
                bitsOf(builder, info->Value, info->BitWidth);
            llvm::Value *extracted = extractBits(
                builder, bitsValue, info->BitOffset - slot.OffsetBits,
                info->BitWidth, slot.Unit->Name + ".ret_part");
            if (extracted == nullptr) {
              continue;
            }
            parts.emplace_back(extracted,
                               static_cast<unsigned>(info->BitOffset -
                                                     slot.OffsetBits),
                               info->BitWidth);
            for (unsigned bit = 0; bit < info->BitWidth; ++bit) {
              covered.insert(static_cast<unsigned>(info->BitOffset -
                                                   slot.OffsetBits) + bit);
            }
          }
        }
        llvm::Value *fallback = nullptr;
        if (slot.Unit != nullptr && covered.size() < slot.SizeBits) {
          // 没写过的位：优先用覆盖它的形参（ReturnEntry 双向位），否则寄存器读。
          const NativeSignatureSlot *param = nullptr;
          for (const NativeSignatureSlot &candidate : shape->Params) {
            if (candidate.Unit != nullptr &&
                candidate.Unit->Global == slot.Unit->Global &&
                candidate.OffsetBits <= slot.OffsetBits &&
                slot.OffsetBits + slot.SizeBits <=
                    candidate.OffsetBits + candidate.SizeBits) {
              param = &candidate;
              break;
            }
          }
          if (param != nullptr) {
            fallback = paramValue(function, *shape, *param, builder,
                                  slot.OffsetBits, slot.SizeBits);
            ++Summary.FallbackRegisterReads;
          } else {
            fallback = registerRead(builder, slot.Unit->Global, slot.OffsetBits,
                                    slot.SizeBits,
                                    slot.Unit->Name + ".ret_read");
          }
        }
        llvm::Value *bits =
            assembleBits(builder, parts, slot.SizeBits, fallback,
                         slot.Unit->Name + ".ret_bits", nullptr);
        llvm::Value *value = bitsToSlot(builder, bits, slot);
        if (value == nullptr) {
          value = llvm::Constant::getNullValue(slotType(slot));
        }
        values.push_back(value);
      }
      llvm::Value *returnValue = nullptr;
      if (values.size() == 1) {
        returnValue = values.front();
      } else {
        llvm::Type *structType = returnTypeForShape(Module.getContext(), *shape);
        returnValue = llvm::UndefValue::get(structType);
        for (unsigned index = 0; index < values.size(); ++index) {
          returnValue = builder.CreateInsertValue(returnValue, values[index],
                                                  index);
        }
      }
      builder.CreateRet(returnValue);
      ret->eraseFromParent();
    }
  }

  void finalize() {
    // 删除空的旧函数（已经 splice 掉函数体、且不再被调用）。
    for (auto &[oldFunction, newFunction] : NewFunctions) {
      (void)newFunction;
      if (oldFunction->use_empty() && oldFunction->empty() &&
          oldFunction->getParent() != nullptr) {
        oldFunction->eraseFromParent();
      }
    }
    // 删除残留的边界节点（理论上已被全部替换；保底再扫一遍）。
    for (llvm::Function &function : Module) {
      if (function.isDeclaration()) {
        continue;
      }
      for (llvm::Instruction &inst : llvm::instructions(function)) {
        auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
        if (call != nullptr && parseNativeRegisterBoundary(*call).has_value()) {
          ++Summary.RemainingBoundaryNodes;
        }
      }
    }
    // 无用的边界声明。
    std::vector<llvm::Function *> dead;
    for (llvm::Function &function : Module) {
      if (function.isDeclaration() && function.use_empty() &&
          isNativeRegisterBoundaryName(function.getName())) {
        dead.push_back(&function);
      }
    }
    for (llvm::Function *function : dead) {
      function->eraseFromParent();
    }
    runInterfaceSimplification(Module);
  }

  llvm::Module &Module;
  NativeRegisterInterfaceRewriteOptions Options;
  std::map<llvm::GlobalVariable *, RegisterUnit> Units;
  AbiFacts Abi;
  std::map<llvm::GlobalVariable *, unsigned> Widths;
  NativeRegisterDemandSummary Demand;
  std::map<llvm::Function *,
           std::map<std::string, const NativeRegisterDemandRegisterFacts *>>
      FactIndex;
  std::map<llvm::Function *, SignatureShape> Shapes;
  NativeExternalPrototypeMap Prototypes;
  std::map<llvm::Function *, SignatureShape> ExternalShapes;
  // 重建后的 Function 对象 → shape（旧对象在 Shapes 里；类型没变的函数直接复用）。
  std::map<llvm::Function *, const SignatureShape *> ActiveShapes;
  std::map<llvm::Function *, llvm::Function *> NewFunctions;
  NativeRegisterInterfaceRewriteSummary Summary;
};

NativeRegisterInterfaceRewriteSummary runNativeRegisterInterfaceRewrite(
    llvm::Module &module,
    const NativeRegisterInterfaceRewriteOptions &options) {
  InterfaceRewriter rewriter(module, options);
  NativeRegisterInterfaceRewriteSummary summary = rewriter.run();
  if (options.PrintSummary) {
    printNativeRegisterInterfaceRewriteSummary(summary, llvm::errs());
  }
  return summary;
}

void printNativeRegisterInterfaceRewriteSummary(
    const NativeRegisterInterfaceRewriteSummary &summary,
    llvm::raw_ostream &os) {
  os << "Native register interface rewrite: functions_seen="
     << summary.FunctionsSeen
     << " rewritten=" << summary.FunctionsRewritten
     << " calls_rewritten=" << summary.CallsRewritten
     << " external_calls_materialized="
     << summary.ExternalCallsMaterialized
     << " entries=" << summary.EntryNodes
     << " call_ins=" << summary.CallInNodes
     << " call_outs=" << summary.CallOutNodes
     << " exits=" << summary.ExitNodes
     << " fallback_reads=" << summary.FallbackRegisterReads
     << " missing_args=" << summary.MissingArgs
     << " skipped_vararg=" << summary.SkippedVarArgFunctions
     << " remaining_boundary_nodes=" << summary.RemainingBoundaryNodes
     << "\n";
}

} // namespace notdec::bin2llvm
