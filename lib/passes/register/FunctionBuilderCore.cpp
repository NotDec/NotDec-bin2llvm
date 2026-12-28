#include "RegisterEliminationInternal.h"

namespace notdec::bin2llvm {

namespace {

// Mirrors the local consumed-before-call check: the loaded value flows through
// optional casts into a store (spill / argument home), so it is not waiting in
// the register for the call.
bool registerLoadValueIsMovedAway(const llvm::LoadInst &load) {
  llvm::SmallVector<const llvm::Value *, 8> worklist{&load};
  llvm::SmallPtrSet<const llvm::Value *, 8> seen;
  unsigned budget = 16;
  while (!worklist.empty() && budget-- != 0) {
    const llvm::Value *value = worklist.pop_back_val();
    if (!seen.insert(value).second) {
      continue;
    }
    for (const llvm::User *user : value->users()) {
      if (llvm::isa<llvm::StoreInst>(user)) {
        return true;
      }
      if (auto *cast = llvm::dyn_cast<llvm::CastInst>(user)) {
        worklist.push_back(cast);
      }
    }
  }
  return false;
}

} // namespace

FunctionBuilder::FunctionBuilder(
    llvm::Function &function,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const std::map<llvm::Function *, FunctionSummaryFacts> &summaryFacts,
    const AbiFacts &abiFacts, const LocalRangeBuilderOptions &options,
    LocalRangeBuilderStats &summary, LocalSsaBuilderState &builderState)
    : Function(function), Units(units), SummaryFacts(summaryFacts),
      Abi(abiFacts), Options(options), Summary(summary),
      BuilderState(builderState) {
  unsigned rank = 0;
  for (llvm::BasicBlock &block : Function) {
    BlockRanks.try_emplace(&block, rank++);
  }
  if (llvm::Module *module = Function.getParent()) {
    rank = 0;
    for (const RegisterUnit *unit : unitsInCreationOrder(*module, Units)) {
      UnitCreationRanks.try_emplace(unit->Global, rank++);
    }
  }
}

void FunctionBuilder::run() {
  Summary.FunctionName = Function.getName().str();
  // 函数内局部 Range SSA：不消费函数签名，只把寄存器读写换成 SSA 值，
  // 调用点的寄存器前后状态用 notdec.reg.call_in / call_out 占位。
  foldLow32ZeroExtendPartialWrites();
  collectAccesses();
  planRegisterRanges();
  computeFloatWrittenBlockEntries();
  computeExplicitWrittenBlockEntries();
  preScanConsumedBeforeCall();
  rewritePartialReads();
  foldDuplicatePartialReadXors();
  rewriteLoads();
  // 读是 demand-driven 的：块尾的调用（最后一次读之后）必须显式扫到，
  // 否则它的证据锚点/调用后状态链不会生成，寄存器实参的值会丢。
  sweepLocalCallBoundaries();
  finalizePendingPhis();
  // 出口锚点必须在所有读解析完之后生成：它要把"最后一个写"的 SSA 值
  // 钉在 ret 上，之后原来的寄存器 store/partial_write 才可以全部删除。
  emitLocalExitAnchors();
  if (Options.EnableResidueRemoval) {
    removeDeadStoresByLiveness();
    removeDeadPartialReads();
    removeDeadFoldedZeroXors();
    removeDeadReplacedLoads();
    removeDeadEntryReads();
  }
  eraseDeadPhis();
  if (Options.AttachMetadata) {
    attachMetadata();
  }
}

void FunctionBuilder::preScanConsumedBeforeCall() {
  ConsumedBeforeCall.clear();
  // 0 = no decisive event in the current call window, 1 = written (store /
  // partial_write), 2 = loaded and moved away.
  for (llvm::BasicBlock &block : Function) {
    llvm::DenseMap<llvm::GlobalVariable *, unsigned> state;
    for (llvm::Instruction &inst : block) {
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        RegisterAccess access = registerStore(*store, Units);
        if (access.Unit != nullptr && access.Unit->Global != nullptr) {
          state[access.Unit->Global] = 1;
        }
        continue;
      }
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        llvm::GlobalVariable *global = llvm::dyn_cast<llvm::GlobalVariable>(
            load->getPointerOperand()->stripPointerCasts());
        if (global == nullptr || Units.count(global) == 0) {
          continue;
        }
        if (registerLoadValueIsMovedAway(*load)) {
          state[global] = 2;
        }
        continue;
      }
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr) {
        continue;
      }
      if (std::optional<NativeRegisterPartialWriteInfo> partial =
              parseNativeRegisterPartialWrite(*call)) {
        if (partial->Global != nullptr) {
          state[partial->Global] = 1;
        }
        continue;
      }
      if (!isAnalyzableCall(*call)) {
        continue;
      }
      llvm::Function *callee = call->getCalledFunction();
      const bool isCandidate =
          callee == nullptr || callee->isDeclaration() ||
          isNativeVarArgFunction(*callee);
      if (isCandidate) {
        std::set<llvm::GlobalVariable *> consumed;
        for (const auto &[global, event] : state) {
          if (event == 2) {
            consumed.insert(global);
          }
        }
        if (!consumed.empty()) {
          ConsumedBeforeCall.emplace(call, std::move(consumed));
        }
      }
      // A new call starts a fresh same-block window.
      state.clear();
    }
  }
}

unsigned FunctionBuilder::valueBitWidth(llvm::Value *value) {
  if (value == nullptr) {
    return 0;
  }
  llvm::Type *type = value->getType();
  if (type == nullptr || !type->isSized()) {
    return 0;
  }
  if (auto *integerType = llvm::dyn_cast<llvm::IntegerType>(type)) {
    return integerType->getBitWidth();
  }
  return type->getScalarSizeInBits();
}

bool FunctionBuilder::callPreservesRegisterByAbi(
    const RegisterUnit &unit) const {
  return isSegmentBaseUnit(unit.Name) || Abi.Unaffected.count(unit.Name) != 0;
}

llvm::Value *FunctionBuilder::insertBitsIntoInteger(
    llvm::Value *base, llvm::Value *value, unsigned writeWidth,
    uint64_t bitOffset, llvm::Instruction *before, llvm::Twine name) {
  if (base == nullptr || value == nullptr || before == nullptr ||
      writeWidth == 0) {
    return nullptr;
  }
  auto *baseType = llvm::dyn_cast<llvm::IntegerType>(base->getType());
  if (baseType == nullptr || value->getType() == nullptr ||
      !value->getType()->isIntegerTy() ||
      value->getType()->getIntegerBitWidth() != writeWidth ||
      writeWidth > baseType->getBitWidth() ||
      bitOffset > baseType->getBitWidth() - writeWidth) {
    return nullptr;
  }
  if (bitOffset == 0 && writeWidth == baseType->getBitWidth() &&
      value->getType() == baseType) {
    return value;
  }

  llvm::IRBuilder<> builder(before);
  // 用标准位运算展开区间拼装，让 InstCombine/BDCE 能按位优化。
  llvm::APInt writeMask =
      llvm::APInt::getLowBitsSet(baseType->getBitWidth(), writeWidth);
  llvm::Value *wide = value;
  if (writeWidth < baseType->getBitWidth()) {
    wide = builder.CreateZExt(value, baseType, name + ".wide");
  }
  llvm::Value *shifted = builder.CreateShl(
      wide, llvm::ConstantInt::get(baseType, bitOffset), name + ".shl");
  llvm::APInt keepMask =
      ~(writeMask.shl(bitOffset)).zextOrTrunc(baseType->getBitWidth());
  llvm::Value *kept = builder.CreateAnd(
      base, llvm::ConstantInt::get(baseType, keepMask), name + ".keep");
  return builder.CreateOr(kept, shifted, name);
}

llvm::Value *FunctionBuilder::extractBitsFromIntegerValue(
    llvm::Value *value, unsigned readWidth, uint64_t bitOffset,
    llvm::Instruction *before, llvm::Twine name) {
  if (value == nullptr || before == nullptr) {
    return nullptr;
  }
  auto *sourceType = llvm::dyn_cast<llvm::IntegerType>(value->getType());
  if (sourceType == nullptr || readWidth == 0 ||
      bitOffset + readWidth > sourceType->getBitWidth()) {
    return nullptr;
  }
  auto *resultType = llvm::IntegerType::get(Function.getContext(), readWidth);
  if (bitOffset == 0 && resultType == sourceType) {
    return value;
  }

  llvm::IRBuilder<> builder(before);
  llvm::Value *shifted = value;
  if (bitOffset != 0) {
    shifted = builder.CreateLShr(
        value, llvm::ConstantInt::get(sourceType, bitOffset), name + ".shr");
  }
  if (readWidth == sourceType->getBitWidth()) {
    return shifted;
  }
  return builder.CreateTrunc(shifted, resultType, name);
}

llvm::Value *FunctionBuilder::extractBitsFromInteger(
    llvm::Value *value, unsigned readWidth, uint64_t bitOffset,
    llvm::Instruction *before, llvm::Twine name) {
  if (value == nullptr || before == nullptr) {
    return nullptr;
  }
  auto *sourceType = llvm::dyn_cast<llvm::IntegerType>(value->getType());
  if (sourceType == nullptr || readWidth == 0 ||
      bitOffset + readWidth > sourceType->getBitWidth()) {
    return nullptr;
  }
  return extractBitsFromIntegerValue(value, readWidth, bitOffset, before, name);
}

llvm::LoadInst *FunctionBuilder::entryRegisterLoad(
    const RegisterUnit &unit, llvm::Instruction &insertBefore) {
  if (auto cached = EntryRegisterLoads.find(unit.Global);
      cached != EntryRegisterLoads.end()) {
    return cached->second;
  }

  llvm::IRBuilder<> builder(&insertBefore);
  llvm::LoadInst *load = builder.CreateLoad(
      unit.Global->getValueType(), unit.Global, unit.Name + ".entry");
  load->setMetadata("notdec.register.access",
                    registerAccessNode(Function.getContext(), unit));
  load->setMetadata("notdec.register.summary_ssa.entry", markerNode("true"));
  EntryRegisterLoads.emplace(unit.Global, load);
  return load;
}

llvm::Value *FunctionBuilder::entryBoundaryValue(const RegisterUnit &unit) {
  if (auto cached = EntryBoundaryValues.find(unit.Global);
      cached != EntryBoundaryValues.end()) {
    return resolve(cached->second);
  }
  auto *baseType =
      llvm::dyn_cast<llvm::IntegerType>(unit.Global->getValueType());
  unsigned fullWidth = registerBitWidth(unit);
  if (baseType == nullptr || fullWidth == 0) {
    return nullptr;
  }
  llvm::Instruction *insertBefore =
      &*Function.getEntryBlock().getFirstInsertionPt();
  if (insertBefore == nullptr) {
    return nullptr;
  }
  llvm::IRBuilder<> builder(insertBefore);
  llvm::CallInst *entry = createNativeRegisterBoundary(
      builder, NativeRegisterBoundaryKind::Entry, unit.Global, baseType,
      fullWidth, /*bitOffset=*/0, /*value=*/nullptr, unit.Name + ".entry");
  EntryBoundaryValues.emplace(unit.Global, entry);
  ++Summary.RangeEntryInputs;
  return entry;
}

llvm::Value *FunctionBuilder::entryRangeInput(llvm::BasicBlock &block,
                                              const RegisterRangeKey &range) {
  if (auto cached = EntryRangeInputs.find(range);
      cached != EntryRangeInputs.end()) {
    return resolve(cached->second);
  }
  const RegisterUnit *unit = unitForRange(range);
  if (unit == nullptr) {
    return nullptr;
  }
  if (isAbiBoundaryZeroRegister(unit->Name)) {
    // DF 在函数入口按 ABI 就是 0（见 isAbiBoundaryZeroRegister 注释）：走到
    // 入口解析说明这条路径上没有本函数写过的 DF 定义（cld/std 会写），按 ABI
    // 直接给常量 0，不要退化成 unknown。
    llvm::Value *zero = llvm::ConstantInt::get(rangeType(range), 0);
    EntryRangeInputs.emplace(range, zero);
    ++Summary.RangeEntryInputs;
    return zero;
  }
  if (Options.IgnoredRegisters.count(unit->Name) != 0) {
    // 栈指针等 IgnoredRegisters 不是接口值，入口读保持普通 `load @ESP` /
    // `load @RSP`，窄区间也从同一条整宽 load 里切位，保留可分析的 SP 坐标。
    llvm::Instruction *insertBefore =
        &*Function.getEntryBlock().getFirstInsertionPt();
    if (insertBefore == nullptr) {
      RangeLossCause cause;
      cause.Reason = "entry_value_unavailable";
      RangeLossCauses[{&block, range}] = cause;
      return nullptr;
    }
    llvm::Value *full = entryRegisterLoad(*unit, *insertBefore);
    llvm::Value *value = full;
    unsigned fullWidth = registerBitWidth(*unit);
    if (range.BitOffset != 0 || range.BitWidth != fullWidth) {
      auto *entryInst = llvm::dyn_cast<llvm::Instruction>(full);
      llvm::Instruction *sliceInsert =
          entryInst != nullptr && entryInst->getNextNode() != nullptr
              ? entryInst->getNextNode()
              : insertBefore;
      value = extractBitsFromIntegerValue(full, range.BitWidth,
                                          range.BitOffset, sliceInsert,
                                          unit->Name + ".entry_part");
    }
    if (value == nullptr) {
      RangeLossCause cause;
      cause.Reason = "entry_value_unavailable";
      RangeLossCauses[{&block, range}] = cause;
      return nullptr;
    }
    EntryRangeInputs.emplace(range, value);
    ++Summary.RangeEntryInputs;
    return value;
  }

  // 函数入口读用整宽 notdec.reg.entry 表示，区间读从它切。
  llvm::Value *full = entryBoundaryValue(*unit);
  if (full == nullptr) {
    RangeLossCause cause;
    cause.Reason = "entry_value_unavailable";
    RangeLossCauses[{&block, range}] = cause;
    return nullptr;
  }
  // 切片必须插在 entry 节点之后（entry 节点本身插在入口块首）。
  llvm::Instruction *entryInst = llvm::dyn_cast<llvm::Instruction>(full);
  llvm::Instruction *insertBefore =
      entryInst != nullptr && entryInst->getNextNode() != nullptr
          ? entryInst->getNextNode()
          : &*Function.getEntryBlock().getFirstInsertionPt();
  llvm::Value *value = full;
  unsigned fullWidth = registerBitWidth(*unit);
  if (range.BitOffset != 0 || range.BitWidth != fullWidth) {
    value = extractBitsFromIntegerValue(full, range.BitWidth, range.BitOffset,
                                        insertBefore,
                                        unit->Name + ".entry_part");
  }
  if (value == nullptr) {
    RangeLossCause cause;
    cause.Reason = "entry_value_unavailable";
    RangeLossCauses[{&block, range}] = cause;
    return nullptr;
  }
  EntryRangeInputs.emplace(range, value);
  return value;
}

bool FunctionBuilder::calleeNeverWritesRange(
    const llvm::CallBase &call, const RegisterRangeKey &range) const {
  llvm::Function *callee = call.getCalledFunction();
  if (callee == nullptr || callee->isDeclaration()) {
    return false;
  }
  auto fnIt = SummaryFacts.find(callee);
  if (fnIt == SummaryFacts.end()) {
    return false;
  }
  const RegisterUnit *unit = unitForRange(range);
  if (unit == nullptr) {
    return false;
  }
  auto regIt = fnIt->second.Registers.find(unit->Name);
  if (regIt == fnIt->second.Registers.end()) {
    return false;
  }
  const SummaryRegisterFact &fact = regIt->second;
  if (!fact.MayBeDefined || fact.MayBeDefinedMask.getBitWidth() == 0) {
    return true;
  }
  unsigned width = registerBitWidth(*unit);
  if (width == 0) {
    return false;
  }
  llvm::APInt mask = fact.MayBeDefinedMask.zextOrTrunc(width);
  if (range.BitOffset + range.BitWidth > width) {
    return false;
  }
  return mask.extractBits(range.BitWidth, range.BitOffset).isZero();
}

void FunctionBuilder::eraseDeadPartialWriteCall(llvm::CallBase *call) {
  eraseInstructionFromParent(*call);
  ++Summary.DeadStoresRemoved;
}

void FunctionBuilder::collectAccesses() {
  for (llvm::BasicBlock &block : Function) {
    for (llvm::Instruction &inst : block) {
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        RegisterAccess access =
            registerLoad(*load, Units,
                         RegisterReadOptions{/*IncludeX87WindowShift=*/true});
        if (access.Unit != nullptr) {
          ++Summary.LoadsSeen;
          if (access.IsStorageValue &&
              load->getMetadata("notdec.register.summary_ssa.entry") ==
                  nullptr &&
              load->getMetadata("notdec.register.summary_ssa.vararg_read") ==
                  nullptr &&
              load->getMetadata(
                  "notdec.register.summary_ssa.call_effect_read") == nullptr) {
            Loads.push_back(load);
          }
        }
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        RegisterAccess access = registerStore(*store, Units);
        if (access.Unit != nullptr) {
          ++Summary.StoresSeen;
        }
        continue;
      }
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
        std::optional<NativeRegisterPartialReadInfo> partialRead =
            parseNativeRegisterPartialRead(*call);
        if (partialRead && Units.count(partialRead->Global) != 0) {
          ++Summary.LoadsSeen;
          if (call->getMetadata("notdec.register.summary_ssa.range_entry") !=
                  nullptr ||
              call->getMetadata("notdec.register.summary_ssa.vararg_read") !=
                  nullptr ||
              call->getMetadata(
                  "notdec.register.summary_ssa.call_effect_read") != nullptr) {
            continue;
          }
          PartialReads.push_back(call);
          continue;
        }
        std::optional<NativeRegisterPartialWriteInfo> partial =
            parseNativeRegisterPartialWrite(*call);
        if (partial && Units.count(partial->Global) != 0) {
          ++Summary.StoresSeen;
        }
      }
    }
  }
}

llvm::MDNode *FunctionBuilder::markerNode(llvm::StringRef value) const {
  llvm::Metadata *fields[] = {
      llvm::MDString::get(Function.getContext(), value),
  };
  return llvm::MDNode::get(Function.getContext(), fields);
}

void FunctionBuilder::attachMetadata() {
  uint64_t phisRemaining = 0;
  for (const auto &blockEntry : PendingRangePhi) {
    for (const auto &rangeEntry : blockEntry.second) {
      llvm::PHINode *phi = rangeEntry.second;
      if (DeadPhis.count(phi) == 0 && phi->getParent() != nullptr) {
        ++phisRemaining;
      }
    }
  }
  llvm::Metadata *fields[] = {
      llvm::MDString::get(Function.getContext(),
                          "loads_replaced=" +
                              std::to_string(Summary.LoadsReplaced)),
      llvm::MDString::get(Function.getContext(),
                          "phis_remaining=" + std::to_string(phisRemaining)),
      llvm::MDString::get(Function.getContext(),
                          "range_registers_planned=" +
                              std::to_string(Summary.RangeRegistersPlanned)),
      llvm::MDString::get(Function.getContext(),
                          "range_segments_planned=" +
                              std::to_string(Summary.RangeSegmentsPlanned)),
      llvm::MDString::get(Function.getContext(),
                          "range_read_events=" +
                              std::to_string(Summary.RangeReadEvents)),
      llvm::MDString::get(Function.getContext(),
                          "range_write_events=" +
                              std::to_string(Summary.RangeWriteEvents)),
      llvm::MDString::get(Function.getContext(),
                          "range_clobber_events=" +
                              std::to_string(Summary.RangeClobberEvents)),
  };
  Function.setMetadata("notdec.register.summary_ssa",
                       llvm::MDNode::get(Function.getContext(), fields));
}

} // namespace notdec::bin2llvm
