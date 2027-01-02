#include "RegisterInterfaceRewriteInternal.h"
#include "notdec-bin2llvm/core/NativePipelineSpec.h"

namespace notdec::bin2llvm {

using namespace interface_rewrite_detail;

InterfaceRewriter::InterfaceRewriter(llvm::Module &module,
                  const NativeRegisterInterfaceRewriteOptions &options)
    : Module(module), Options(options), Units(collectRegisterUnits(module)),
      Abi(collectAbiFacts(module, Units)) {
  if (std::optional<NativeAbiSpec> abi = readNativeAbiMetadata(Module)) {
    Win64Abi = isX86_64Win64Abi(*abi);
  }
  for (auto &[global, unit] : Units) {
    auto *type = llvm::dyn_cast<llvm::IntegerType>(global->getValueType());
    Widths.emplace(global, type == nullptr ? 0u : type->getBitWidth());
  }
  // 栈指针不是函数接口值：接口重建、被观察位分析和后置栈帧清理都必须把它
  // 当作 ignored register，否则会为 ESP/RSP 生成入口形参/边界读。
  if (!Abi.StackPointer.empty()) {
    Options.IgnoredRegisters.insert(Abi.StackPointer);
  }
}

NativeRegisterInterfaceRewriteSummary InterfaceRewriter::run() {
  Summary = {};
  if (Units.empty()) {
    return Summary;
  }
  // 不能在 rewriteInternalCalls() 读取传出栈实参之前删除未读帧槽 store：
  // fwrite/exit 的栈实参槽在函数内没有 load，唯一的读者在 callee 里。
  // 未逃逸帧槽的使用闭包由 NativeRegisterDemandAnalysis 负责；真正死掉的
  // 保存只允许在 finalize 的调用点重写完成之后清理。
  indexCallsiteBindings();
  gatherDemandAndShapes();
  gatherIndirectCallsiteShapes();
  warnUnmatchedCallsiteHints(Module, Options.CallsiteHints);
  cacheCallsiteHints();
  cacheCallsitePreservedMasks();
  refineInternalStackParams();
  if (Options.DryRun) {
    reportShapes();
    return Summary;
  }
  createReplacementFunctions();
  collectInternalActiveCalleeGlobalReads();
  rewriteInternalCalls();
  rewriteIndirectCalls();
  rewriteBodies();
  finalize();
  return Summary;
}

void InterfaceRewriter::cacheCallsiteHints() {
  CallsiteHintsByCall.clear();
  if (Options.CallsiteHints.empty()) {
    return;
  }
  for (llvm::Function &function : Module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr) {
        continue;
      }
      if (const NativeCallsiteHint *hint =
              findCallsiteHint(*call, Options.CallsiteHints)) {
        CallsiteHintsByCall[call] = hint;
      }
    }
  }
}

void InterfaceRewriter::cacheCallsitePreservedMasks() {
  CallsitePreservedMasks.clear();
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
      const bool opaque =
          callee != nullptr ? callee->isDeclaration() : !call->isInlineAsm();
      if (!opaque) {
        continue;
      }
      for (const auto &[global, unit] : Units) {
        (void)unit;
        auto widthIt = Widths.find(global);
        if (widthIt == Widths.end() || widthIt->second == 0) {
          continue;
        }
        llvm::APInt mask = resolveCallsitePreservedMask(
            call, global, widthIt->second, Units, Abi,
            Options.CallsiteHints, Options.FunctionPreserves, Module,
            &Prototypes, &Options.PinnedSignatures);
        if (!mask.isZero()) {
          CallsitePreservedMasks[call][global] = std::move(mask);
        }
      }
    }
  }
}

const RegisterUnit *InterfaceRewriter::unitForName(llvm::StringRef name) const {
  for (auto &[global, unit] : Units) {
    (void)global;
    if (unit.Name == name) {
      return &unit;
    }
  }
  return nullptr;
}

void InterfaceRewriter::loadPrototypes() {
  Prototypes = defaultNativeExternalPrototypes();
  if (!Options.ExternalPrototypesJsonPath.empty()) {
    std::string error;
    std::optional<NativeExternalPrototypeMap> loaded =
        loadNativeExternalPrototypesJson(Options.ExternalPrototypesJsonPath,
                                         error);
    if (!loaded) {
      llvm::errs() << "register-interface-rewrite: " << error << "\n";
    } else {
      for (auto &[name, prototype] : *loaded) {
        Prototypes[name] = prototype;
      }
    }
  }
  // 内联原型优先级最高：覆盖 JSON 与内置表。
  for (const auto &[name, prototype] : Options.ExternalPrototypes) {
    Prototypes[name] = prototype;
  }
}

bool InterfaceRewriter::buildSlotsFromSpecs(llvm::ArrayRef<NativeRegisterSlotSpec> specs,
                         std::vector<NativeSignatureSlot> &slots) {
  slots.clear();
  for (const NativeRegisterSlotSpec &spec : specs) {
    std::optional<NativeSignatureSlot> slot =
        explicitRegisterSlot(spec, Units, Module);
    if (!slot) {
      slots.clear();
      return false;
    }
    slots.push_back(std::move(*slot));
  }
  return true;
}

// 强制 ABI 约定与用户钉死签名在 Demand shape 之后应用：前者重跑相应
// convention 的 shape 规则，后者精确覆写参数/返回槽（空列表 = void）。
void InterfaceRewriter::applyForcedAbiAndPinnedShapes() {
  if (Options.ForcedExternalAbiFunctions.empty() &&
      Options.ForcedInternalAbiFunctions.empty() &&
      Options.PinnedSignatures.empty()) {
    return;
  }
  const std::map<llvm::Function *, FunctionSummaryFacts> facts =
      synthesizeDemandFacts(Module, Demand, Units, Abi);
  for (auto &[function, shape] : Shapes) {
    const std::string name = function->getName().str();
    if (Options.ForcedExternalAbiFunctions.count(name) != 0) {
      shape = shapeForInternalFunction(*function, Units, facts, Abi,
                                       AbiConvention::External,
                                       /*allowMidRegisterParams=*/false);
    } else if (Options.ForcedInternalAbiFunctions.count(name) != 0) {
      shape = shapeForInternalFunction(*function, Units, facts, Abi,
                                       AbiConvention::Internal,
                                       /*allowMidRegisterParams=*/false);
    }
    auto pinIt = Options.PinnedSignatures.find(name);
    if (pinIt == Options.PinnedSignatures.end()) {
      continue;
    }
    SignatureShape pinned = shape;
    if (pinIt->second.Params.has_value()) {
      if (!buildSlotsFromSpecs(*pinIt->second.Params, pinned.Params)) {
        llvm::errs() << "register-interface-rewrite: cannot resolve pinned "
                        "params for "
                     << name << "\n";
        continue;
      }
    }
    if (pinIt->second.Returns.has_value()) {
      if (!buildSlotsFromSpecs(*pinIt->second.Returns, pinned.Returns)) {
        llvm::errs() << "register-interface-rewrite: cannot resolve pinned "
                        "returns for "
                     << name << "\n";
        continue;
      }
    }
    shape = std::move(pinned);
  }
}

void InterfaceRewriter::gatherExternalShapes() {
  for (llvm::Function &function : Module) {
    if (!function.isDeclaration() || function.isIntrinsic() ||
        function.getName().starts_with("notdec.")) {
      continue;
    }
    const NativeExternalPrototype *prototype =
        lookupNativeExternalPrototype(Prototypes, function.getName());
    if (prototype == nullptr) {
      continue;
    }
    SignatureShape shape =
        shapeForKnownExternal(function, Units, Abi, Prototypes);
    // 接口重建按 llvmType 精确收窄整数输入槽的观察位宽（例如 I8 只观察
    // 低 8 位），局部 SSA/原型推断阶段仍需保留字宽 ABI 槽给 planned ranges
    // 和 vararg 去重使用。
    for (NativeSignatureSlot &slot : shape.Params) {
      if (slot.Kind == NativeSignatureSlotKind::IntegerRegister &&
          slot.Unit != nullptr && slot.LlvmType != nullptr &&
          slot.LlvmType->isIntegerTy()) {
        slot.SizeBits = std::min<uint64_t>(
            slot.SizeBits, slot.LlvmType->getIntegerBitWidth());
      }
    }
    if (shape.Params.empty() && shape.Returns.empty()) {
      continue;
    }
    // 外部声明的栈参也必须进入 ExternalShapes：i386 cdecl 的 malloc/
    // fwrite/exit 等全部实参都在栈上，跳过栈槽会把声明退化成 void()。
    ExternalShapes.emplace(&function, std::move(shape));
  }
  inferUnknownExternalShapes();
}

unsigned InterfaceRewriter::abiInputIndex(llvm::GlobalVariable *global, bool &isFloat) const {
  isFloat = false;
  auto *type = llvm::dyn_cast<llvm::IntegerType>(global->getValueType());
  if (type == nullptr) {
    return ~0u;
  }
  for (unsigned index = 0; index < Abi.IntegerInputsInOrder.size(); ++index) {
    const AbiFacts::RegisterSlot &slot = Abi.IntegerInputsInOrder[index];
    if (unitForGlobalName(slot.UnitName) == global) {
      return index;
    }
  }
  for (unsigned index = 0; index < Abi.FloatInputsInOrder.size(); ++index) {
    const AbiFacts::RegisterSlot &slot = Abi.FloatInputsInOrder[index];
    if (unitForGlobalName(slot.UnitName) == global) {
      isFloat = true;
      return index;
    }
  }
  return ~0u;
}

llvm::GlobalVariable *InterfaceRewriter::unitForGlobalName(llvm::StringRef name) const {
  for (auto &[global, unit] : Units) {
    if (unit.Name == name) {
      return global;
    }
  }
  return nullptr;
}

// 调用点证据分类：值是不是"本函数内定义"的（见
// isNativeLocalDefinitionValue，Phase 2/3 共用同一判据）。
const NativeRegisterDemandCallsiteFacts *
InterfaceRewriter::demandFactsForCall(const llvm::CallBase *call) const {
  if (call == nullptr) {
    return nullptr;
  }
  auto it = CallsiteDemand.find(call);
  return it == CallsiteDemand.end() ? nullptr : it->second;
}

// call_out 节点在节点坐标上被 Phase 2 实际观察到的位；缺失或位宽为 0
// 时返回全 0。Phase 3 只对这些位落 clobber_read，未观察位填 0。
llvm::APInt InterfaceRewriter::callOutObservedMask(const llvm::CallInst *node,
                                unsigned width) const {
  if (node != nullptr) {
    auto it = Demand.CallOutObserved.find(node);
    if (it != Demand.CallOutObserved.end() &&
        it->second.getBitWidth() != 0) {
      return it->second.zextOrTrunc(width);
    }
  }
  return llvm::APInt(width, 0);
}

std::set<std::string>
InterfaceRewriter::observedExternalReturns(llvm::ArrayRef<const llvm::CallBase *> calls) const {
  std::set<std::string> observed;
  for (const llvm::CallBase *call : calls) {
    const NativeRegisterDemandCallsiteFacts *facts = demandFactsForCall(call);
    if (facts == nullptr) {
      continue;
    }
    for (const auto &[name, bits] : facts->ExternalReturn) {
      if (!bits.isZero()) {
        observed.insert(name);
      }
    }
  }
  return observed;
}

std::map<std::string, llvm::APInt>
InterfaceRewriter::observedExternalReturnMasks(
    llvm::ArrayRef<const llvm::CallBase *> calls) const {
  std::map<std::string, llvm::APInt> masks;
  for (const llvm::CallBase *call : calls) {
    const NativeRegisterDemandCallsiteFacts *facts = demandFactsForCall(call);
    if (facts == nullptr) {
      continue;
    }
    for (const auto &[name, bits] : facts->ExternalReturn) {
      if (bits.isZero()) {
        continue;
      }
      auto it = masks.find(name);
      if (it == masks.end()) {
        masks.emplace(name, bits);
        continue;
      }
      unsigned width =
          std::max(it->second.getBitWidth(), bits.getBitWidth());
      it->second =
          it->second.zextOrTrunc(width) | bits.zextOrTrunc(width);
    }
  }
  return masks;
}

bool InterfaceRewriter::buildShapeFromMetadata(const NativeExternalCallShape &meta,
                            SignatureShape &shape) const {
  shape.VarArg = meta.VarArg;
  shape.MaxArgs = meta.MaxArgs;
  for (const NativeRegisterCallInputSlot &input : meta.Inputs) {
    std::optional<NativeSignatureSlot> slot = makeSignatureSlotForCallInput(
        input, Units, Module.getContext());
    if (!slot) {
      return false;
    }
    shape.Params.push_back(*slot);
  }
  return true;
}

// 没有 metadata 的兼容路径（例如只跑 interface-rewrite 的调试配置）。
// 只取所有调用点共同拥有的连续前缀，不把某个调用点的最大参数个数强加给
// 其它调用点；超出的部分按 vararg 尾巴处理。
SignatureShape InterfaceRewriter::inferShapeFromCallEvidence(
    llvm::ArrayRef<const llvm::CallBase *> calls) {
  unsigned minInteger = std::numeric_limits<unsigned>::max();
  unsigned minFloat = std::numeric_limits<unsigned>::max();
  unsigned maxTotal = 0;
  for (const llvm::CallBase *call : calls) {
    std::set<llvm::GlobalVariable *> seen;
    for (llvm::CallInst *node :
         callInsBefore(const_cast<llvm::CallBase *>(call))) {
      std::optional<NativeRegisterBoundaryInfo> info =
          parseNativeRegisterBoundary(*node);
      if (!info || !isNativeLocalDefinitionValue(info->Value,
                                                info->Global)) {
        continue;
      }
      seen.insert(info->Global);
    }
    unsigned integerPrefix = 0;
    for (const AbiFacts::RegisterSlot &abiSlot : Abi.IntegerInputsInOrder) {
      llvm::GlobalVariable *global = unitForGlobalName(abiSlot.UnitName);
      if (global == nullptr || seen.count(global) == 0) {
        break;
      }
      ++integerPrefix;
    }
    unsigned floatPrefix = 0;
    for (const AbiFacts::RegisterSlot &abiSlot : Abi.FloatInputsInOrder) {
      llvm::GlobalVariable *global = unitForGlobalName(abiSlot.UnitName);
      if (global == nullptr || seen.count(global) == 0) {
        break;
      }
      ++floatPrefix;
    }
    minInteger = std::min(minInteger, integerPrefix);
    minFloat = std::min(minFloat, floatPrefix);
    maxTotal = std::max(maxTotal, integerPrefix + floatPrefix);
  }
  if (minInteger == std::numeric_limits<unsigned>::max()) {
    minInteger = 0;
  }
  if (minFloat == std::numeric_limits<unsigned>::max()) {
    minFloat = 0;
  }
  SignatureShape shape;
  unsigned fixed = minInteger + minFloat;
  shape.VarArg = maxTotal > fixed;
  shape.MaxArgs = shape.VarArg ? maxTotal : 0;
  for (unsigned index = 0; index < minInteger; ++index) {
    std::optional<NativeSignatureSlot> slot = makeSignatureSlotForCallInput(
        callInputSlot(Abi.IntegerInputsInOrder[index]), Units,
        Module.getContext());
    if (!slot) {
      return SignatureShape{};
    }
    shape.Params.push_back(*slot);
  }
  for (unsigned index = 0; index < minFloat; ++index) {
    std::optional<NativeSignatureSlot> slot = makeSignatureSlotForCallInput(
        callInputSlot(Abi.FloatInputsInOrder[index]), Units,
        Module.getContext());
    if (!slot) {
      return SignatureShape{};
    }
    shape.Params.push_back(*slot);
  }
  return shape;
}

void InterfaceRewriter::appendObservedExternalReturns(
    llvm::Function &callee, llvm::ArrayRef<const llvm::CallBase *> calls,
    SignatureShape &shape) {
  // 显式原型（TypedReturn / ReturnSlots）已经是完整返回类型，不得追加；
  // MaxReturnRegisters == 0 / NoReturn 的 void 原型同样是完整声明，不能
  // 因为调用点观察了 RAX 就补出 i64 返回槽。
  if (!shape.Returns.empty()) {
    return;
  }
  const NativeExternalPrototype *prototype =
      lookupNativeExternalPrototype(Prototypes, callee.getName());
  if (prototype != nullptr &&
      (prototype->TypedReturn || !prototype->ReturnSlots.empty() ||
       prototype->MaxReturnRegisters == 0 || prototype->NoReturn)) {
    return;
  }
  std::set<std::string> observed = observedExternalReturns(calls);
  if (observed.empty()) {
    return;
  }
  // 多调用点外部声明：整型首返回槽与浮点首返回槽同时被观察时按
  // callsite 计数多数胜出。否则个别偶发/伪浮点观察（如某个调用点的
  // ZMM0）会把整个外部声明推成 double，其余调用点的 RAX 返回值全部
  // 退化成寄存器读。
  if (calls.size() > 1 && !Abi.IntegerOutputsInOrder.empty() &&
      !Abi.FloatOutputsInOrder.empty()) {
    const std::string &firstIntName =
        Abi.IntegerOutputsInOrder.front().UnitName;
    const std::string &firstFloatName =
        Abi.FloatOutputsInOrder.front().UnitName;
    unsigned intCallCount = 0;
    unsigned floatCallCount = 0;
    for (const llvm::CallBase *call : calls) {
      const NativeRegisterDemandCallsiteFacts *facts =
          demandFactsForCall(call);
      if (facts == nullptr) {
        continue;
      }
      auto observes = [&](const std::string &name) {
        auto it = facts->ExternalReturn.find(name);
        return it != facts->ExternalReturn.end() && !it->second.isZero();
      };
      if (observes(firstIntName)) {
        ++intCallCount;
      }
      if (observes(firstFloatName)) {
        ++floatCallCount;
      }
    }
    if (intCallCount > 0 && floatCallCount > 0 &&
        intCallCount > floatCallCount) {
      observed.erase(firstFloatName);
    }
  }
  std::map<std::string, llvm::APInt> observedMasks =
      observedExternalReturnMasks(calls);
  // 只看 Demand 真正观察到的 call_out；整型主输出与浮点输出互斥，绝不
  // 生成 { i64, double }。未观察的 XMM0/RAX 不会进入这里。
  addConservativeUnknownReturnSlots(
      shape, /*oldReturnType=*/nullptr, Units, Abi,
      [&](llvm::StringRef name) { return observed.count(name.str()) != 0; },
      [&](llvm::StringRef name) -> llvm::APInt {
        auto it = observedMasks.find(name.str());
        return it == observedMasks.end() ? llvm::APInt() : it->second;
      });
}

void InterfaceRewriter::inferUnknownExternalShapes() {
  std::map<llvm::Function *, std::vector<const llvm::CallBase *>>
      callsByCallee;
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
      if (callee == nullptr || !callee->isDeclaration() ||
          callee->getName().starts_with("notdec.") || callee->isIntrinsic()) {
        continue;
      }
      callsByCallee[callee].push_back(call);
    }
  }
  for (auto &[callee, calls] : callsByCallee) {
    const bool hasKnownPrototype =
        lookupNativeExternalPrototype(Prototypes, callee->getName()) != nullptr;
    auto existing = ExternalShapes.find(callee);
    if (existing == ExternalShapes.end() && !hasKnownPrototype) {
      SignatureShape shape;
      auto metadataIt =
          InferredExternalDeclShapes.find(callee->getName().str());
      bool built = false;
      if (metadataIt != InferredExternalDeclShapes.end()) {
        built = buildShapeFromMetadata(metadataIt->second, shape);
      } else {
        shape = inferShapeFromCallEvidence(calls);
        built = true;
      }
      if (built && (!shape.Params.empty() || shape.VarArg)) {
        existing = ExternalShapes.emplace(callee, std::move(shape)).first;
        ++Summary.ExternalCallsMaterialized;
      }
    }
    // 已知原型无返回类型（getopt/perror）或未知外部：按 Demand 观察到的
    // call_out 补单个互斥返回槽。已有返回槽的 shape 不改。
    if (!observedExternalReturns(calls).empty()) {
      if (existing == ExternalShapes.end() && hasKnownPrototype) {
        // 0 参且无显式返回类型的已知原型（getpagesize/getuid/rand/...）在
        // gatherExternalShapes 里因 shape 全空被跳过；调用点观察到的
        // call_out 仍必须补成返回槽，否则返回值会被静默丢弃成 void。
        const NativeExternalPrototype *prototype =
            lookupNativeExternalPrototype(Prototypes, callee->getName());
        if (prototype != nullptr && !prototype->NoReturn &&
            prototype->MaxReturnRegisters > 0 && !prototype->TypedReturn &&
            prototype->ReturnSlots.empty()) {
          SignatureShape shape;
          appendObservedExternalReturns(*callee, calls, shape);
          if (!shape.Returns.empty()) {
            existing = ExternalShapes.emplace(callee, std::move(shape)).first;
          }
        }
      } else if (existing == ExternalShapes.end() && !hasKnownPrototype &&
                 InferredExternalDeclShapes.count(callee->getName().str()) !=
                     0) {
        existing =
            ExternalShapes.emplace(callee, SignatureShape{}).first;
      }
      if (existing != ExternalShapes.end()) {
        appendObservedExternalReturns(*callee, calls, existing->second);
      }
    }
  }
}

// 间接调用没有 Function 对象承载类型：在调用指令上重建 SignatureShape。
// 输入只来自局部 SSA 交接的 !notdec.indirect_inputs（空列表 = 0 参）；返回
// 来自 Demand 在该调用点观察到的 ABI 输出。尾调用还要继承 caller 的 ABI
// 返回槽：尾调用返回后直接回到 caller 的调用者，寄存器状态就是 callee 的。
void InterfaceRewriter::gatherIndirectCallsiteShapes() {
  IndirectCallShapes.clear();
  for (const auto &[call, inputs] : IndirectCallInputs) {
    if (call == nullptr || call->getParent() == nullptr ||
        call->getCalledFunction() != nullptr) {
      continue;
    }
    std::vector<NativeRegisterCallInputSlot> filteredInputs = inputs;
    if (const NativeCallsiteHint *hint =
            findNativeCallsiteHint(*call, Options.CallsiteHints)) {
      if (hint->Indirect && !hint->Params.has_value() &&
          hint->StackArgBytes.has_value()) {
        filterIndirectStackSlotsByStackArgBytes(
            filteredInputs, *hint->StackArgBytes, Abi);
      }
    }
    SignatureShape shape;
    for (const NativeRegisterCallInputSlot &input : filteredInputs) {
      std::optional<NativeSignatureSlot> slot =
          makeSignatureSlotForCallInput(input, Units, Module.getContext());
      if (slot) {
        shape.Params.push_back(*slot);
      }
    }
    IndirectCallShapes[const_cast<llvm::CallBase *>(call)] = std::move(shape);
  }

  for (auto &[call, shape] : IndirectCallShapes) {
    const NativeRegisterDemandCallsiteFacts *facts = demandFactsForCall(call);
    if (facts == nullptr) {
      continue;
    }
    auto hasLiveReadEvidence = [&](llvm::StringRef name) {
      auto it = facts->ExternalReturn.find(name.str());
      return it != facts->ExternalReturn.end() && !it->second.isZero();
    };
    auto observedMaskForRegister = [&](llvm::StringRef name) -> llvm::APInt {
      auto it = facts->ExternalReturn.find(name.str());
      return it == facts->ExternalReturn.end() ? llvm::APInt() : it->second;
    };
    if (!observedExternalReturns({call}).empty()) {
      addConservativeUnknownReturnSlots(shape, call->getType(), Units, Abi,
                                        hasLiveReadEvidence,
                                        observedMaskForRegister);
    }
  }

  for (llvm::Function &function : Module) {
    if (function.isDeclaration()) {
      continue;
    }
    auto callerShapeIt = Shapes.find(&function);
    if (callerShapeIt == Shapes.end() ||
        callerShapeIt->second.Returns.empty()) {
      continue;
    }
    const SignatureShape &callerShape = callerShapeIt->second;
    for (llvm::BasicBlock &block : function) {
      if (!llvm::isa<llvm::ReturnInst>(block.getTerminator())) {
        continue;
      }
      for (llvm::Instruction &inst : block) {
        auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
        if (call == nullptr || !call->isTailCall() ||
            call->getCalledFunction() != nullptr) {
          continue;
        }
        auto callsiteShapeIt = IndirectCallShapes.find(call);
        if (callsiteShapeIt == IndirectCallShapes.end()) {
          continue;
        }
        SignatureShape &callsiteShape = callsiteShapeIt->second;
        for (const NativeSignatureSlot &slot : callerShape.Returns) {
          if (slot.Unit == nullptr) {
            continue;
          }
          if (slot.Kind != NativeSignatureSlotKind::IntegerRegister &&
              slot.Kind != NativeSignatureSlotKind::FloatRegister) {
            continue;
          }
          if (Abi.Outputs.count(slot.Unit->Name) == 0) {
            continue;
          }
          if (Abi.Unaffected.count(slot.Unit->Name) != 0) {
            continue;
          }
          if (signatureHasReturnForRegister(callsiteShape, *slot.Unit)) {
            continue;
          }
          callsiteShape.Returns.push_back(slot);
        }
      }
    }
  }

  // 用户显式给出的间接调用 params/returns 最后覆写：params 在局部 SSA
  // metadata 缺失时（例如直接从 Phase 2/3 快照起跑）也能生效；returns
  // 包括显式空列表 []，必须压过保守返回槽补全与尾调用继承。Phase 1 固化
  // 的 !notdec.callsite_indirect_returns_hint 在没有 Options.CallsiteHints
  // 时（仅靠 metadata 启动 Phase 3）同样要生效。
  for (llvm::Function &function : Module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr || call->getCalledFunction() != nullptr) {
        continue;
      }
      const NativeCallsiteHint *hint =
          findCallsiteHint(*call, Options.CallsiteHints);
      const bool hasHintParams =
          hint != nullptr && hint->Params.has_value();
      const bool hasHintReturns =
          hint != nullptr && hint->Returns.has_value();
      std::optional<std::vector<NativeRegisterSlotSpec>> metadataReturns;
      if (!hasHintReturns) {
        metadataReturns = readCallsiteIndirectReturnHintMetadata(*call);
      }
      if (!hasHintParams && !hasHintReturns && !metadataReturns.has_value()) {
        continue;
      }
      SignatureShape &shape = IndirectCallShapes[call];
      if (hasHintParams) {
        // 用户槽带显式宽度；Phase 1 metadata 只保留寄存器名，直接按提示
        // 重建才能保留宽度。
        (void)buildSlotsFromSpecs(*hint->Params, shape.Params);
      }
      if (hasHintReturns) {
        (void)buildSlotsFromSpecs(*hint->Returns, shape.Returns);
      } else if (metadataReturns.has_value()) {
        (void)buildSlotsFromSpecs(*metadataReturns, shape.Returns);
      }
    }
  }
}

void InterfaceRewriter::gatherDemandAndShapes() {
  NativeRegisterDemandOptions demandOptions;
  demandOptions.Sound = Options.Sound;
  demandOptions.IgnoredRegisters = Options.IgnoredRegisters;
  demandOptions.ExternalPrototypesJsonPath =
      Options.ExternalPrototypesJsonPath;
  demandOptions.ExternalPrototypes = Options.ExternalPrototypes;
  demandOptions.PinnedSignatures = Options.PinnedSignatures;
  demandOptions.CallsiteHints = Options.CallsiteHints;
  demandOptions.FunctionPreserves = Options.FunctionPreserves;
  demandOptions.ForcedExternalAbiFunctions =
      Options.ForcedExternalAbiFunctions;
  demandOptions.ForcedInternalAbiFunctions =
      Options.ForcedInternalAbiFunctions;
  Demand = runNativeRegisterDemandAnalysis(Module, demandOptions);
  CallsiteDemand.clear();
  for (const NativeRegisterDemandCallsiteFacts &facts : Demand.Callsites) {
    if (facts.Call != nullptr) {
      CallsiteDemand[facts.Call] = &facts;
    }
  }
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
      FactIndexByName[function.FunctionName][name] = &reg;
    }
  }
  Shapes = buildDemandSignatureShapes(Module, Demand, Units, Abi,
                                      /*abiForAllFunctions=*/false);
  applyForcedAbiAndPinnedShapes();
  loadPrototypes();
  InferredExternalDeclShapes = readNativeExternalInputMetadata(Module);
  IndirectCallInputs = readNativeIndirectInputMetadata(Module);
  gatherExternalShapes();
}

void InterfaceRewriter::reportShapes() {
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
