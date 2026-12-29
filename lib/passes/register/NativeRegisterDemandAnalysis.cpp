#include "RegisterDemandInternal.h"

namespace notdec::bin2llvm {

namespace demand_detail {

unsigned valueBitWidth(llvm::Value *value) {
  if (value == nullptr) {
    return 0;
  }
  llvm::Type *type = value->getType();
  if (type == nullptr || !type->isSized()) {
    return 0;
  }
  if (auto *integer = llvm::dyn_cast<llvm::IntegerType>(type)) {
    return integer->getBitWidth();
  }
  if (type->isIntegerTy() || type->isFloatingPointTy()) {
    return type->getScalarSizeInBits();
  }
  return 0;
}

llvm::APInt fullMaskFor(llvm::Value *value) {
  unsigned width = valueBitWidth(value);
  return width == 0 ? llvm::APInt() : llvm::APInt::getAllOnes(width);
}

llvm::APInt parseHexMask(llvm::StringRef text) {
  if (!text.consume_front("0x") || text.empty()) {
    return llvm::APInt();
  }
  unsigned width = static_cast<unsigned>(text.size()) * 4;
  if (width <= 64) {
    uint64_t value = 0;
    bool valid = true;
    for (char character : text) {
      unsigned digit = 0;
      if (character >= '0' && character <= '9') {
        digit = static_cast<unsigned>(character - '0');
      } else if (character >= 'a' && character <= 'f') {
        digit = static_cast<unsigned>(character - 'a' + 10);
      } else if (character >= 'A' && character <= 'F') {
        digit = static_cast<unsigned>(character - 'A' + 10);
      } else {
        valid = false;
        break;
      }
      value = (value << 4) | digit;
    }
    if (valid) {
      return llvm::APInt(width, value);
    }
  }
  return llvm::APInt(width, text, 16);
}

unsigned unitWidth(const RegisterUnit &unit) {
  auto *type = llvm::dyn_cast<llvm::IntegerType>(unit.Global->getValueType());
  return type == nullptr ? 0 : type->getBitWidth();
}

llvm::APInt rangeMask(unsigned width, uint64_t offset, unsigned partWidth) {
  if (width == 0 || partWidth == 0 || offset + partWidth > width) {
    return llvm::APInt(width, 0);
  }
  return llvm::APInt::getLowBitsSet(width, partWidth)
      .shl(offset)
      .zextOrTrunc(width);
}

llvm::APInt normalize(const llvm::APInt &mask, unsigned width) {
  if (width == 0) {
    return llvm::APInt();
  }
  return mask.zextOrTrunc(width);
}

// 从 bit 0 开始的标量整数 ABI 槽自然宽度包络（与
// RegisterSignatureSlots.cpp 的 naturalAbiWidth 保持一致）：位级被观察
// 集合可能是稀疏/中段子集，但接口形参通道从 bit 0 起算，槽宽必须覆盖最高
// 被观察位并圆整到 ABI 自然宽度。
unsigned naturalAbiEnvelopeWidth(unsigned activeBits, unsigned registerBits) {
  if (registerBits == 0 || activeBits == 0) {
    return 0;
  }
  if (registerBits < 8) {
    return registerBits;
  }
  for (unsigned width : {8u, 16u, 32u, 64u}) {
    if (width >= activeBits && width <= registerBits) {
      return width;
    }
  }
  return registerBits;
}

// !notdec.register.summary 的读取端：Phase 1 pre-pass 写好的结构效应事实。
std::map<llvm::Function *, FunctionSummaryFacts>
readRegisterSummaryFacts(llvm::Module &module) {
  std::map<llvm::Function *, FunctionSummaryFacts> result;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    FunctionSummaryFacts facts;
    facts.NoReturn =
        function.hasFnAttribute(llvm::Attribute::NoReturn) ||
        function.getMetadata("notdec.register.summary.noreturn") != nullptr;
    if (llvm::MDNode *summary =
            function.getMetadata("notdec.register.summary")) {
      for (const llvm::MDOperand &operand : summary->operands()) {
        auto *node = llvm::dyn_cast_or_null<llvm::MDNode>(operand.get());
        if (node == nullptr) {
          continue;
        }
        std::string name;
        SummaryRegisterFact fact;
        for (const llvm::MDOperand &field : node->operands()) {
          auto *text = llvm::dyn_cast_or_null<llvm::MDString>(field.get());
          if (text == nullptr) {
            continue;
          }
          llvm::StringRef value = text->getString();
          if (value.consume_front("name=")) {
            name = value.str();
          } else if (value.consume_front("may_use_entry_mask=")) {
            fact.MayUseEntryMask = parseHexMask(value);
            fact.RawMayUseEntryMask = fact.MayUseEntryMask;
          } else if (value.consume_front("may_be_entry_mask=")) {
            fact.MayBeEntryMask = parseHexMask(value);
          } else if (value.consume_front("may_be_defined_mask=")) {
            fact.MayBeDefinedMask = parseHexMask(value);
          } else if (value.consume_front("live_out_mask=")) {
            fact.LiveOutMask = parseHexMask(value);
          } else if (value.consume_front("may_use_entry=")) {
            fact.MayUseEntry = value == "true";
          } else if (value.consume_front("may_be_entry=")) {
            fact.MayBeEntry = value == "true";
          } else if (value.consume_front("may_be_defined=")) {
            fact.MayBeDefined = value == "true";
          } else if (value.consume_front("live_out=")) {
            fact.LiveOut = value == "true";
          } else if (value.consume_front("exit_origin_facts=")) {
            fact.HasExitOriginFacts = value == "true";
          } else if (value.consume_front("exit_only_non_abi_clobber=")) {
            fact.ExitOnlyNonAbiClobberOrEntry = value == "true";
          } else if (value.consume_front("exit_only_non_float_clobber=")) {
            fact.ExitOnlyNonFloatClobberOrEntry = value == "true";
          } else if (value.consume_front("exit_only_secondary_int_clobber=")) {
            fact.ExitOnlySecondaryIntClobberOrEntry = value == "true";
          }
        }
        if (!name.empty()) {
          facts.Registers[name] = std::move(fact);
        }
      }
    }
    result[&function] = std::move(facts);
  }
  return result;
}

// 找 boundary 节点所属的真实调用。同一个调用点会按 range 生成多条 call_in /
// call_out，它们是连续的：call_in 在调用前一段、call_out 在调用后一段。所以
// 要跳过同类的 boundary 调用，找到真正的那条调用。
llvm::CallBase *owningCall(llvm::CallInst &node,
                           NativeRegisterBoundaryKind kind) {
  bool forward = kind == NativeRegisterBoundaryKind::CallIn;
  llvm::Instruction *candidate =
      forward ? node.getNextNode() : node.getPrevNode();
  unsigned budget = 4096;
  while (candidate != nullptr && budget-- != 0) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(candidate);
    if (call == nullptr) {
      if (!forward && candidate->isEHPad()) {
        return nullptr;
      }
      candidate = forward ? candidate->getNextNode() : candidate->getPrevNode();
      continue;
    }
    if (parseNativeRegisterBoundary(*call).has_value()) {
      candidate = forward ? call->getNextNode() : call->getPrevNode();
      continue;
    }
    return isAnalyzableCall(*call) ? call : nullptr;
  }
  return nullptr;
}

std::optional<CallsiteVarArgHintCounts>
readCallsiteVarArgHint(const llvm::CallBase &call) {
  llvm::MDNode *node = call.getMetadata("notdec.callsite_vararg_hint");
  if (node == nullptr || node->getNumOperands() != 2) {
    return std::nullopt;
  }
  auto readCount = [&](unsigned index) -> std::optional<int64_t> {
    auto *constant = llvm::dyn_cast_or_null<llvm::ConstantAsMetadata>(
        node->getOperand(index).get());
    if (constant == nullptr) {
      return std::nullopt;
    }
    auto *integer =
        llvm::dyn_cast_or_null<llvm::ConstantInt>(constant->getValue());
    if (integer == nullptr) {
      return std::nullopt;
    }
    return integer->getSExtValue();
  };
  std::optional<int64_t> intCount = readCount(0);
  std::optional<int64_t> floatCount = readCount(1);
  if (!intCount || !floatCount) {
    return std::nullopt;
  }
  CallsiteVarArgHintCounts counts;
  counts.Int = *intCount;
  counts.Float = *floatCount;
  return counts;
}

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


} // namespace demand_detail

using namespace demand_detail;

NativeRegisterDemandSummary
runNativeRegisterDemandAnalysis(llvm::Module &module,
                                const NativeRegisterDemandOptions &options) {
  DemandAnalyzer analyzer(module, options);
  NativeRegisterDemandSummary summary = analyzer.run();
  if (options.PrintSummary) {
    printNativeRegisterDemandSummary(summary, llvm::errs());
  }
  return summary;
}

void printNativeRegisterDemandSummary(
    const NativeRegisterDemandSummary &summary, llvm::raw_ostream &os) {
  os << "Native register demand: functions=" << summary.Functions.size()
     << " demanded_values=" << summary.DemandedValues
     << " call_out_edges=" << summary.CallOutEdges
     << " external_boundary_read_bits=" << summary.ExternalBoundaryReadBits
     << " missing_entry_channel_bits=" << summary.MissingEntryChannelBits
     << " ir_unchanged=" << (summary.IrUnchanged ? "true" : "false") << "\n";
  uint64_t params = 0;
  uint64_t returns = 0;
  uint64_t varargs = 0;
  uint64_t internalShapes = 0;
  for (const auto &shape : summary.Shapes) {
    ++internalShapes;
    params += shape.Params;
    returns += shape.Returns;
    varargs += shape.VarArg ? 1 : 0;
  }
  os << "Native register demand shapes: internal_functions=" << internalShapes
     << " params=" << params << " returns=" << returns
     << " varargs=" << varargs << "\n";
  const char *dumpName = ::getenv("NOTDEC_DEMAND_DUMP");
  if (dumpName != nullptr) {
    for (const auto &function : summary.Functions) {
      if (function.FunctionName != dumpName) {
        continue;
      }
      os << "demand dump fn=" << function.FunctionName << "\n";
      for (const auto &[name, reg] : function.Registers) {
        auto hex = [](const llvm::APInt &mask) {
          if (mask.getBitWidth() == 0 || mask.isZero()) {
            return std::string("0");
          }
          llvm::SmallVector<char, 32> text;
          mask.toStringUnsigned(text, 16);
          return std::string(text.begin(), text.end());
        };
        os << "  " << name << " def=0x" << hex(reg.MayBeDefined)
           << " entry=0x" << hex(reg.MayBeEntry) << " use=0x"
           << hex(reg.MayUseEntry) << " demanded=0x" << hex(reg.EntryDemanded)
           << " liveout=0x" << hex(reg.LiveOut) << " returnEntry=0x"
           << hex(reg.ReturnEntry) << " boundary=0x" << hex(reg.BoundaryRead)
           << " ext=0x" << hex(reg.ExternalReturn) << "\n";
      }
    }
  }
  for (const auto &shape : summary.Shapes) {
    os << "  shape " << shape.FunctionName << " params=" << shape.Params
       << " returns=" << shape.Returns;
    if (!shape.ParamWidths.empty()) {
      os << " p:[";
      for (const auto &[name, bits] : shape.ParamWidths) {
        os << name << "=" << bits << " ";
      }
      os << "]";
    }
    if (!shape.ReturnWidths.empty()) {
      os << " r:[";
      for (const auto &[name, bits] : shape.ReturnWidths) {
        os << name << "=" << bits << " ";
      }
      os << "]";
    }
    os << "\n";
  }
}


void synthesizeDemandFactsInPlace(
    std::map<llvm::Function *, FunctionSummaryFacts> &facts,
    llvm::Module &module, const NativeRegisterDemandSummary &demand,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units) {
  std::map<std::string, const NativeRegisterDemandFunctionFacts *> byName;
  for (const auto &function : demand.Functions) {
    byName.emplace(function.FunctionName, &function);
  }
  auto widthOf = [&](llvm::GlobalVariable *global) {
    for (auto &[candidate, unit] : units) {
      if (candidate != global) {
        continue;
      }
      auto *type = llvm::dyn_cast<llvm::IntegerType>(global->getValueType());
      return type == nullptr ? 0u : type->getBitWidth();
    }
    return 0u;
  };
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    FunctionSummaryFacts &fn = facts[&function];
    auto demandIt = byName.find(function.getName().str());
    for (auto &[global, unit] : units) {
      unsigned width = widthOf(global);
      if (width == 0) {
        continue;
      }
      SummaryRegisterFact &reg = fn.Registers[unit.Name];
      if (reg.MayBeDefinedMask.getBitWidth() == 0) {
        reg.MayBeDefinedMask = llvm::APInt(width, 0);
        reg.MayBeEntryMask = llvm::APInt::getAllOnes(width);
        reg.MayUseEntryMask = llvm::APInt(width, 0);
      }
      const NativeRegisterDemandRegisterFacts *demandReg = nullptr;
      if (demandIt != byName.end()) {
        auto regIt = demandIt->second->Registers.find(unit.Name);
        if (regIt != demandIt->second->Registers.end()) {
          demandReg = &regIt->second;
        }
      }
      llvm::APInt entry = llvm::APInt(width, 0);
      llvm::APInt live = llvm::APInt(width, 0);
      if (demandReg != nullptr) {
        entry = normalize(demandReg->EntryDemanded, width);
        live = normalize(demandReg->LiveOut, width);
      }
      llvm::APInt defined = normalize(reg.MayBeDefinedMask, width);
      llvm::APInt mayEntry = normalize(reg.MayBeEntryMask, width);
      // 保留 Phase 1 的原始结构效应入口读集合，供接口重建区分"真正的入口
      // 参数"与"低位已被局部写覆盖的中段读"。这里不能拿已经裁剪的位级
      // EntryDemanded 当这个判据：`and %rdi, 0x600` 的 EntryDemanded 只有
      // bits 9..10，但原始 MayUseEntry 明确从 bit 0 开始。
      llvm::APInt rawUseEntry = normalize(
          reg.RawMayUseEntryMask.getBitWidth() != 0
              ? reg.RawMayUseEntryMask
              : reg.MayUseEntryMask,
          width);
      if (rawUseEntry.getBitWidth() == 0) {
        // 结构效应明确"没有入口读"时也留下一个零值（位宽完整）的原始集合，
        // 让接口重建知道这是 Phase 2 的完整事实（返回槽仍可能从 MayBeDefined
        // 从 bit 0 起闭合成形），而不是旧路径缺少原始字段。
        rawUseEntry = llvm::APInt(width, 0);
      }
      // 显式跨寄存器 Entry 变参尾参 / 闭合 ReturnEntry 以 bit 0 起点包络后
      // 可能覆盖 Phase 1 结构效应未记到的位；这些位已经由 Phase 2 的显式
      // 接口使用闭合，起点判据必须接受它们，不能再按原始中段读裁掉形参。
      rawUseEntry |= entry;
      reg.RawMayUseEntryMask = rawUseEntry;
      reg.MayUseEntryMask = entry;
      reg.MayUseEntry = !entry.isZero();
      reg.LiveOutMask = live;
      reg.LiveOut = !live.isZero();
      // 只把真正已被入口形参闭合承载的 ReturnEntry 位交给签名侧：用
      // EntryDemanded（已按原始入口读 + 调用点 call_in 覆盖闭合）与
      // MayBeEntry/MayBeDefined 求交，不能再用 LiveOut，否则
      // RegisterSignatureSlots 会把未闭合的 live 位重新并进 paramMask。
      reg.ReturnEntryMask = entry & mayEntry & defined;
    }
  }
}

std::map<llvm::Function *, FunctionSummaryFacts>
synthesizeDemandFacts(
    llvm::Module &module, const NativeRegisterDemandSummary &demand,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi) {
  (void)abi;
  std::map<llvm::Function *, FunctionSummaryFacts> facts =
      readRegisterSummaryFacts(module);
  synthesizeDemandFactsInPlace(facts, module, demand, units);
  return facts;
}

std::map<llvm::Function *, SignatureShape>
buildDemandSignatureShapesFromFacts(
    llvm::Module &module,
    const std::map<llvm::Function *, FunctionSummaryFacts> &facts,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi, bool abiForAllFunctions) {
  std::map<llvm::Function *, SignatureShape> shapes;
  for (llvm::Function &function : module) {
    if (function.isDeclaration() || function.isIntrinsic() ||
        function.getName().starts_with("notdec.")) {
      continue;
    }
    AbiConvention own = abiConventionFor(function, abiForAllFunctions);
    shapes[&function] =
        shapeForInternalFunction(function, units, facts, abi, own, false);
  }
  return shapes;
}

std::map<llvm::Function *, SignatureShape>
buildDemandSignatureShapes(
    llvm::Module &module, const NativeRegisterDemandSummary &demand,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi, bool abiForAllFunctions) {
  std::map<llvm::Function *, FunctionSummaryFacts> facts =
      synthesizeDemandFacts(module, demand, units, abi);
  return buildDemandSignatureShapesFromFacts(module, facts, units, abi,
                                             abiForAllFunctions);
}

} // namespace notdec::bin2llvm
