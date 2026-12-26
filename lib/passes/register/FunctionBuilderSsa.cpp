#include "RegisterEliminationInternal.h"
#include "RegisterSummaryInternal.h"

#include "llvm/ADT/BitVector.h"

namespace notdec::bin2llvm {

bool sameBlockComesBefore(const llvm::Instruction *A,
                          const llvm::Instruction *B);

namespace {

bool rangeKeyLessByCreation(
    const RegisterRangeKey &lhs, const RegisterRangeKey &rhs,
    const llvm::DenseMap<llvm::GlobalVariable *, unsigned> &unitRanks) {
  auto lhsRank = unitRanks.find(lhs.Global);
  auto rhsRank = unitRanks.find(rhs.Global);
  unsigned lhsValue =
      lhsRank == unitRanks.end() ? ~0u : lhsRank->second;
  unsigned rhsValue =
      rhsRank == unitRanks.end() ? ~0u : rhsRank->second;
  if (lhsValue != rhsValue) {
    return lhsValue < rhsValue;
  }
  if (lhs.BitOffset != rhs.BitOffset) {
    return lhs.BitOffset < rhs.BitOffset;
  }
  if (lhs.BitWidth != rhs.BitWidth) {
    return lhs.BitWidth < rhs.BitWidth;
  }
  if (lhs.Global == rhs.Global) {
    return false;
  }
  if (lhs.Global == nullptr || rhs.Global == nullptr) {
    return lhs.Global == nullptr;
  }
  return lhs.Global->getName() < rhs.Global->getName();
}

} // namespace

llvm::SmallVector<llvm::BasicBlock *, 8>
FunctionBuilder::orderedPredecessors(llvm::BasicBlock &block) const {
  llvm::SmallVector<llvm::BasicBlock *, 8> preds;
  for (llvm::BasicBlock *pred : llvm::predecessors(&block)) {
    preds.push_back(pred);
  }
  std::stable_sort(
      preds.begin(), preds.end(),
      [&](llvm::BasicBlock *lhs, llvm::BasicBlock *rhs) {
        auto lhsIt = BlockRanks.find(lhs);
        auto rhsIt = BlockRanks.find(rhs);
        unsigned lhsRank = lhsIt == BlockRanks.end() ? ~0u : lhsIt->second;
        unsigned rhsRank = rhsIt == BlockRanks.end() ? ~0u : rhsIt->second;
        if (lhsRank != rhsRank) {
          return lhsRank < rhsRank;
        }
        return lhs->getName() < rhs->getName();
      });
  return preds;
}

bool FunctionBuilder::rangesOverlap(const RegisterRangeKey &lhs,
                     const RegisterRangeKey &rhs) const {
    if (lhs.Global != rhs.Global) {
      return false;
    }
    uint64_t lhsEnd = lhs.BitOffset + lhs.BitWidth;
    uint64_t rhsEnd = rhs.BitOffset + rhs.BitWidth;
    return lhs.BitOffset < rhsEnd && rhs.BitOffset < lhsEnd;
  }

void FunctionBuilder::insertMaskRanges(LiveRegisterRanges &live, llvm::GlobalVariable *global,
                        const llvm::APInt &mask) const {
    auto unitIt = Units.find(global);
    if (unitIt == Units.end()) {
      return;
    }
    unsigned width = registerBitWidth(unitIt->second);
    if (width == 0) {
      return;
    }
    if (mask.getBitWidth() == 0 || mask.isZero()) {
      insertGlobalRanges(live, global);
      return;
    }
    llvm::APInt trimmed = mask.zextOrTrunc(width);
    unsigned bit = 0;
    while (bit < width) {
      while (bit < width && !trimmed[bit]) {
        ++bit;
      }
      unsigned start = bit;
      while (bit < width && trimmed[bit]) {
        ++bit;
      }
      if (start < bit) {
        insertPartialRanges(live, global, start, bit - start);
      }
    }
  }

void FunctionBuilder::eraseRegisterEffectRanges(LiveRegisterRanges &live,
                                 const RegisterUnit &unit) const {
    if (isFloatAbiOutputUnit(Abi, unit.Name)) {
      if (const AbiFacts::RegisterSlot *slot =
              floatAbiOutputSlotForUnit(Abi, unit.Name)) {
        erasePartialRanges(live, unit.Global, slot->OffsetBits, slot->SizeBits);
        return;
      }
    }
    eraseGlobalRanges(live, unit.Global);
  }

void FunctionBuilder::insertGlobalRanges(LiveRegisterRanges &live,
                          llvm::GlobalVariable *global) const {
    auto rangesIt = PlannedRanges.find(global);
    if (rangesIt == PlannedRanges.end() || rangesIt->second.empty()) {
      auto unitIt = Units.find(global);
      if (unitIt == Units.end()) {
        return;
      }
      unsigned width = registerBitWidth(unitIt->second);
      if (width != 0) {
        live.insert(RegisterRangeKey{global, 0, width});
      }
      return;
    }
    live.insert(rangesIt->second.begin(), rangesIt->second.end());
  }

void FunctionBuilder::eraseGlobalRanges(LiveRegisterRanges &live,
                         llvm::GlobalVariable *global) const {
    for (auto it = live.begin(); it != live.end();) {
      if (it->Global == global) {
        it = live.erase(it);
      } else {
        ++it;
      }
    }
  }

void FunctionBuilder::insertPartialRanges(LiveRegisterRanges &live,
                           llvm::GlobalVariable *global, uint64_t offset,
                           uint32_t width) const {
    auto ranges = plannedRangesCovering(global, offset, width);
    if (ranges.empty()) {
      insertGlobalRanges(live, global);
      return;
    }
    live.insert(ranges.begin(), ranges.end());
  }

void FunctionBuilder::erasePartialRanges(LiveRegisterRanges &live,
                          llvm::GlobalVariable *global, uint64_t offset,
                          uint32_t width) const {
    auto ranges = plannedRangesCovering(global, offset, width);
    if (ranges.empty()) {
      return;
    }
    for (const RegisterRangeKey &range : ranges) {
      live.erase(range);
    }
  }

bool FunctionBuilder::hasLiveGlobalRange(const LiveRegisterRanges &live,
                          llvm::GlobalVariable *global) const {
    for (const RegisterRangeKey &range : live) {
      if (range.Global == global) {
        return true;
      }
    }
    return false;
  }

bool FunctionBuilder::hasLivePartialRange(const LiveRegisterRanges &live,
                           llvm::GlobalVariable *global, uint64_t offset,
                           uint32_t width) const {
    auto ranges = plannedRangesCovering(global, offset, width);
    if (ranges.empty()) {
      return hasLiveGlobalRange(live, global);
    }
    for (const RegisterRangeKey &range : ranges) {
      if (live.count(range) != 0) {
        return true;
      }
    }
    return false;
  }

bool FunctionBuilder::hasLiveWriteRange(const LiveRegisterRanges &live,
                         const RegisterUnit &unit) const {
    unsigned width = registerBitWidth(unit);
    if (width == 0) {
      return false;
    }
    auto written = plannedRangesCovering(unit.Global, 0, width);
    if (written.empty()) {
      return hasLiveGlobalRange(live, unit.Global);
    }
    for (const RegisterRangeKey &writeRange : written) {
      for (const RegisterRangeKey &liveRange : live) {
        if (rangesOverlap(writeRange, liveRange)) {
          return true;
        }
      }
    }
    return false;
  }

const RegisterUnit *FunctionBuilder::unitForRange(const RegisterRangeKey &range) const {
    auto unitIt = Units.find(range.Global);
    return unitIt == Units.end() ? nullptr : &unitIt->second;
  }

llvm::IntegerType *FunctionBuilder::rangeType(const RegisterRangeKey &range) const {
    return llvm::IntegerType::get(Function.getContext(), range.BitWidth);
  }

llvm::Value *FunctionBuilder::unknownRangeBefore(llvm::Instruction &insertBefore,
                                  const RegisterRangeKey &range,
                                  llvm::Twine suffix,
                                  llvm::StringRef callee ) {
    const RegisterUnit *unit = unitForRange(range);
    if (unit == nullptr || range.BitWidth == 0) {
      return nullptr;
    }
    llvm::Value *value =
        unknownValueBefore(insertBefore, rangeType(range), unit->Name + suffix);
    std::string reason = suffix.str();
    if (!reason.empty() && reason.front() == '.') {
      reason.erase(reason.begin());
    }
    if (reason.empty()) {
      reason = "range_unknown";
    }
    std::string detail = "offset=" + std::to_string(range.BitOffset) +
                         ",width=" + std::to_string(range.BitWidth);
    attachUnknownValueMetadata(value, reason, Function.getName(), callee,
                               unit->Name, "range_ssa", detail);
    return value;
  }

llvm::Value *FunctionBuilder::attributedRangeUnknown(llvm::Instruction &insertBefore,
                                      const RegisterRangeKey &range,
                                      llvm::StringRef fallbackReason) {
    const RangeLossCause *cause =
        rangeLossCause({insertBefore.getParent(), range});
    // 混合态（callee MayBeDefined && MayBeEntry）且签名里没有该范围的返回槽：
    // 调用点答不出这个值。按寄存器值的表示准则（Arch2 §8：接口值 > 寄存器读 >
    // unknown）退成"调用后这一刻的寄存器读"——寄存器读就是硬件在这一刻的真实
    // 内容，而且保留了寄存器/位/位置（后续还能提成实参/返回槽）；unknown 只能
    // 靠人重新分析。这里只改"怎么落值"：callEffect 的分类、活跃性里"入口值
    // 可能活过这次调用"那条都不动。
    if (cause != nullptr && cause->Reason == "call_effect_mixed") {
      const RegisterUnit *unit = unitForRange(range);
      unsigned fullWidth = unit != nullptr ? registerBitWidth(*unit) : 0;
      if (unit != nullptr && fullWidth != 0 &&
          range.BitOffset + range.BitWidth <= fullWidth) {
        llvm::LLVMContext &context = Function.getContext();
        llvm::IRBuilder<> builder(&insertBefore);
        llvm::Value *read = nullptr;
        if (range.BitOffset == 0 && range.BitWidth == fullWidth) {
          read = builder.CreateLoad(unit->Global->getValueType(), unit->Global,
                                    unit->Name + ".call_read");
        } else {
          llvm::Function *partialRead = getOrInsertNativeRegisterPartialRead(
              *Function.getParent(), unit->Global->getType(), rangeType(range),
              fullWidth, range.BitWidth);
          llvm::Value *offset = llvm::ConstantInt::get(
              llvm::Type::getInt64Ty(context), range.BitOffset);
          read = builder.CreateCall(partialRead, {unit->Global, offset},
                                    unit->Name + ".call_read");
        }
        auto *readInst = llvm::cast<llvm::Instruction>(read);
        readInst->setMetadata("notdec.register.access",
                              registerAccessNode(context, *unit));
        llvm::Metadata *fields[] = {
            llvm::MDString::get(context, "reason=call_effect_mixed")};
        readInst->setMetadata(
            "notdec.register.summary_ssa.call_effect_read",
            llvm::MDNode::get(context, fields));
        // 这个读定义在 insertBefore 之前、同一块内，后续同块读复用它。
        fb_detail::setBlockRange(CurrentDef,
                                 {insertBefore.getParent(), range},
                                 RangedSSAValue{read, range});
        fb_detail::eraseBlockRange(UnknownCurrentDef,
                                   {insertBefore.getParent(), range});
        return read;
      }
    }
    if (cause == nullptr || cause->Reason.empty()) {
      return unknownRangeBefore(insertBefore, range, fallbackReason);
    }
    return unknownRangeBefore(insertBefore, range, cause->Reason, cause->Callee);
  }

llvm::Value *FunctionBuilder::uncarriedCallBareRead(
    llvm::Instruction &insertBefore, const RegisterRangeKey &range,
    llvm::StringRef callee) {
    if (llvm::isa<llvm::PHINode>(insertBefore) ||
        insertBefore.getParent() == nullptr) {
      return nullptr;
    }
    const RegisterUnit *unit = unitForRange(range);
    if (unit == nullptr || range.BitWidth == 0) {
      return nullptr;
    }
    unsigned fullWidth = registerBitWidth(*unit);
    if (fullWidth == 0 || range.BitOffset + range.BitWidth > fullWidth) {
      return nullptr;
    }
    if (isX87StackRegisterName(unit->Name)) {
      // x87 是窗口模型（栈顶搬移），寄存器读没有"空槽"语义，保持占位路径。
      return nullptr;
    }
    if (isAbiBoundaryZeroRegister(unit->Name)) {
      return llvm::ConstantInt::get(rangeType(range), 0);
    }
    llvm::LLVMContext &context = Function.getContext();
    llvm::IRBuilder<> builder(&insertBefore);
    llvm::Value *value = nullptr;
    if (range.BitOffset == 0 && range.BitWidth == fullWidth) {
      llvm::LoadInst *load = builder.CreateLoad(
          unit->Global->getValueType(), unit->Global, unit->Name + ".call_read");
      load->setMetadata("notdec.register.access",
                        registerAccessNode(context, *unit));
      value = load;
    } else {
      llvm::Function *read = getOrInsertNativeRegisterPartialRead(
          *Function.getParent(), unit->Global->getType(), rangeType(range),
          fullWidth, range.BitWidth);
      llvm::Value *offset = llvm::ConstantInt::get(
          llvm::Type::getInt64Ty(context), range.BitOffset);
      llvm::CallInst *call = builder.CreateCall(
          read, {unit->Global, offset}, unit->Name + ".call_read");
      call->setMetadata("notdec.register.access",
                        registerAccessNode(context, *unit));
      value = call;
    }
    llvm::Metadata *fields[] = {
        llvm::MDString::get(context, "reason=call_effect_uncarried"),
        llvm::MDString::get(context, "callee=" + callee.str()),
        llvm::MDString::get(context, "name=" + unit->Name),
        llvm::MDString::get(context,
                            "bit_offset=" + std::to_string(range.BitOffset)),
        llvm::MDString::get(context,
                            "bit_width=" + std::to_string(range.BitWidth))};
    llvm::cast<llvm::Instruction>(value)->setMetadata(
        "notdec.register.summary_ssa.call_effect_read",
        llvm::MDNode::get(context, fields));
    return value;
  }

llvm::Value *FunctionBuilder::rangeTypedValueOrUnknown(llvm::Value *value,
                                        const RegisterRangeKey &range,
                                        llvm::Instruction *insertBefore,
                                        llvm::Twine suffix) {
    value = resolve(value);
    if (value == nullptr) {
      return nullptr;
    }
    if (value->getType() == rangeType(range)) {
      return value;
    }
    if (insertBefore != nullptr) {
      return unknownRangeBefore(*insertBefore, range, suffix);
    }
    return llvm::UndefValue::get(rangeType(range));
  }

llvm::Value *FunctionBuilder::extractRangeValue(const RegisterRangeKey &range,
                                 llvm::Value *source, uint64_t sourceBitOffset,
                                 llvm::Instruction *before, llvm::Twine name) {
    if (source == nullptr || before == nullptr || range.BitWidth == 0) {
      return nullptr;
    }
    if (range.BitOffset < sourceBitOffset) {
      return nullptr;
    }
    return extractBitsFromInteger(source, range.BitWidth,
                                  range.BitOffset - sourceBitOffset, before,
                                  name);
  }

llvm::Instruction *
  FunctionBuilder::rangeWriteInsertPoint(llvm::Instruction &writeInst,
                        llvm::Instruction *readBefore) const {
    if (llvm::Instruction *next = writeInst.getNextNode()) {
      return next;
    }
    return readBefore;
  }

llvm::Value *FunctionBuilder::coerceStoreValueToRangeWidth(llvm::Value *value,
                                            const RegisterUnit &unit,
                                            llvm::Instruction *insertBefore) {
    value = resolve(value);
    if (value == nullptr || insertBefore == nullptr) {
      return nullptr;
    }
    llvm::Type *type = value->getType();
    if (type == nullptr ||
        (!type->isIntegerTy() && !type->isFloatingPointTy())) {
      return nullptr;
    }
    unsigned width = registerBitWidth(unit);
    if (width == 0 || valueBitWidth(value) != width) {
      return nullptr;
    }
    auto *integerType = llvm::IntegerType::get(Function.getContext(), width);
    if (type == integerType) {
      return value;
    }
    llvm::IRBuilder<> builder(insertBefore);
    return builder.CreateBitCast(value, integerType,
                                 unit.Name + ".range_store.bits");
  }

llvm::Value *FunctionBuilder::writeSegment(llvm::Instruction &writeInst,
                            const RegisterRangeKey &range, llvm::Value *value) {
    fb_detail::eraseBlockRange(LocalCallChains, {writeInst.getParent(), range});
    value = resolve(value);
    if (value == nullptr || value->getType() != rangeType(range)) {
      return nullptr;
    }
    fb_detail::setBlockRange(CurrentDef, {writeInst.getParent(), range},
                             RangedSSAValue{value, range});
    fb_detail::eraseBlockRange(UnknownCurrentDef,
                               {writeInst.getParent(), range});
    RangeLossCauses.erase({writeInst.getParent(), range});
    return value;
  }

bool FunctionBuilder::writeCoveredValue(llvm::Instruction &writeInst,
                         const RegisterRangeKey &coveredRange,
                         llvm::Value *value) {
    value = resolve(value);
    if (value == nullptr || valueBitWidth(value) != coveredRange.BitWidth) {
      return false;
    }
    auto ranges = plannedRangesCovering(
        coveredRange.Global, coveredRange.BitOffset, coveredRange.BitWidth);
    if (ranges.empty()) {
      return false;
    }
    for (const RegisterRangeKey &range : ranges) {
      // 只清掉这次写真正覆盖的 range 的待物化调用链；同寄存器别的 range 的
      // 调用后状态仍然有效（否则它们的 call_out 会被静默丢弃）。
      fb_detail::eraseBlockRange(LocalCallChains,
                                 {writeInst.getParent(), range});
      fb_detail::setBlockRange(CurrentDef, {writeInst.getParent(), range},
                               RangedSSAValue{value, coveredRange});
      fb_detail::eraseBlockRange(UnknownCurrentDef,
                                 {writeInst.getParent(), range});
      RangeLossCauses.erase({writeInst.getParent(), range});
    }
    return true;
  }

bool FunctionBuilder::writeAccessRange(llvm::Instruction &writeInst,
                        llvm::GlobalVariable *global, uint64_t writeOffset,
                        uint32_t writeWidth, llvm::Value *source,
                        uint64_t sourceBitOffset,
                        llvm::Instruction *insertBefore, llvm::Twine name) {
    if (source == nullptr || insertBefore == nullptr || writeWidth == 0) {
      return false;
    }
    auto ranges = plannedRangesCovering(global, writeOffset, writeWidth);
    if (ranges.empty()) {
      return false;
    }
  const bool isFloatWrite =
        writeInst.getMetadata("notdec.register.float_write") != nullptr;
  const bool trackExplicitWrite =
      LocalBoundary && SignatureState.DeferCallsiteEvidenceInference;
  auto recordExplicitWrite = [&]() {
    if (trackExplicitWrite) {
      updateExplicitWrittenRange(writeInst, global, writeOffset, writeWidth,
                                 true);
    }
  };
  if (valueBitWidth(source) == writeWidth && sourceBitOffset == writeOffset) {
      if (isFloatWrite && !llvm::isa<llvm::Constant>(source)) {
        SignatureState.FloatWrittenValues.insert(source);
      }
      RegisterRangeKey coveredRange{global, writeOffset, writeWidth};
      if (writeCoveredValue(writeInst, coveredRange, source)) {
        recordExplicitWrite();
        updateFloatWrittenRange(writeInst, global, writeOffset, writeWidth,
                                isFloatWrite);
        return true;
      }
    }
    for (const RegisterRangeKey &range : ranges) {
      llvm::Value *segment =
          extractRangeValue(range, source, sourceBitOffset, insertBefore, name);
      if (isFloatWrite && segment != nullptr &&
          !llvm::isa<llvm::Constant>(segment)) {
        SignatureState.FloatWrittenValues.insert(segment);
      }
      if (writeSegment(writeInst, range, segment) == nullptr) {
        return false;
      }
    }
    recordExplicitWrite();
    updateFloatWrittenRange(writeInst, global, writeOffset, writeWidth,
                            isFloatWrite);
    return true;
  }

llvm::Value *FunctionBuilder::currentSegment(llvm::BasicBlock &block,
                              const RegisterRangeKey &range,
                              llvm::Instruction *before) {
    const RangedSSAValue *cached =
        fb_detail::lookupBlockRange(CurrentDef, {&block, range});
    if (cached == nullptr) {
      return nullptr;
    }
    const RangedSSAValue &def = *cached;
    llvm::Value *value = resolve(def.Value);
    if (value == nullptr) {
      return nullptr;
    }
    if (def.CoveredRange == range) {
      return value->getType() == rangeType(range) ? value : nullptr;
    }
    if (!rangeContains(def.CoveredRange, range)) {
      return nullptr;
    }
    return materializeCoveredAccess(def, range.BitOffset, range.BitWidth,
                                    before, "range_segment");
  }

void FunctionBuilder::clearBlockRangeDefs(llvm::BasicBlock &block,
                           llvm::GlobalVariable *global) {
    fb_detail::clearBlockRangeGlobal(LocalCallChains, block, global);
  fb_detail::clearBlockRangeGlobal(CurrentDef, block, global);
  fb_detail::clearBlockRangeGlobal(UnknownCurrentDef, block, global);
  if (LocalBoundary && HasAnyFloatWrite) {
    fb_detail::clearBlockRangeGlobal(FloatWrittenRanges, block, global);
  }
  if (LocalBoundary && SignatureState.DeferCallsiteEvidenceInference &&
      HasAnyExplicitWrite) {
    fb_detail::clearBlockRangeGlobal(ExplicitWrittenRanges, block, global);
  }
}

void FunctionBuilder::clearAllBlockRangeDefs(llvm::BasicBlock &block) {
    fb_detail::clearBlockRanges(LocalCallChains, block);
    fb_detail::clearBlockRanges(CurrentDef, block);
    fb_detail::clearBlockRanges(UnknownCurrentDef, block);
    resetFloatWrittenBlock(block);
    resetExplicitWrittenBlock(block);
    CurrentDefPosition.erase(&block);
  }

void FunctionBuilder::markBlockRangeUnknown(llvm::BasicBlock &block,
                             const RegisterRangeKey &range,
                             const RangeLossCause &cause ) {
    fb_detail::eraseBlockRange(CurrentDef, {&block, range});
    fb_detail::insertBlockRange(UnknownCurrentDef, {&block, range});
    if (LocalBoundary && HasAnyFloatWrite) {
      fb_detail::eraseBlockRange(FloatWrittenRanges, {&block, range});
    }
    if (LocalBoundary && SignatureState.DeferCallsiteEvidenceInference &&
        HasAnyExplicitWrite) {
      fb_detail::eraseBlockRange(ExplicitWrittenRanges, {&block, range});
    }
    if (!cause.Reason.empty()) {
      RangeLossCauses[{&block, range}] = cause;
    }
}

void FunctionBuilder::resetFloatWrittenBlock(llvm::BasicBlock &block) {
  if (!LocalBoundary || !HasAnyFloatWrite) {
    return;
  }
  auto it = FloatWrittenBlockEntry.find(&block);
  if (it != FloatWrittenBlockEntry.end() && !it->second.empty()) {
    FloatWrittenRanges[&block] = it->second;
  } else {
    FloatWrittenRanges.erase(&block);
  }
}

void FunctionBuilder::updateFloatWrittenRange(llvm::Instruction &writeInst,
                                               llvm::GlobalVariable *global,
                                               uint64_t offset, uint32_t width,
                                               bool isFloatWrite) {
  if (!LocalBoundary || !HasAnyFloatWrite || global == nullptr || width == 0) {
    return;
  }
  llvm::BasicBlock *block = writeInst.getParent();
  if (block == nullptr) {
    return;
  }
  auto ranges = plannedRangesCovering(global, offset, width);
  if (ranges.empty()) {
    return;
  }
  RegisterRangeSet &state = FloatWrittenRanges[block];
  for (const RegisterRangeKey &range : ranges) {
    if (isFloatWrite) {
      state.insert(range);
    } else {
      state.erase(range);
    }
  }
}

bool FunctionBuilder::isFloatWrittenRange(llvm::BasicBlock &block,
                                           const RegisterRangeKey &range) const {
  if (!HasAnyFloatWrite) {
    return false;
  }
  auto outerIt = FloatWrittenRanges.find(&block);
  return outerIt != FloatWrittenRanges.end() &&
         outerIt->second.count(range) != 0;
}

void FunctionBuilder::computeFloatWrittenBlockEntries() {
  FloatWrittenBlockEntry.clear();
  HasAnyFloatWrite = false;
  if (Function.empty()) {
    return;
  }
  llvm::SmallPtrSet<llvm::GlobalVariable *, 8> floatGlobals;
  for (llvm::Instruction &inst : llvm::instructions(Function)) {
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      if (store->getMetadata("notdec.register.float_write") == nullptr) {
        continue;
      }
      RegisterAccess access = registerStore(*store, Units);
      if (access.Unit != nullptr && access.Unit->Global != nullptr) {
        floatGlobals.insert(access.Unit->Global);
      }
      continue;
    }
    auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call == nullptr ||
        call->getMetadata("notdec.register.float_write") == nullptr) {
      continue;
    }
    if (std::optional<NativeRegisterPartialWriteInfo> partial =
            parseNativeRegisterPartialWrite(*call)) {
      if (partial->Global != nullptr) {
        floatGlobals.insert(partial->Global);
      }
    }
  }
  if (floatGlobals.empty()) {
    return;
  }
  HasAnyFloatWrite = true;
  llvm::SmallVector<RegisterRangeKey, 16> ranges;
  llvm::DenseMap<llvm::GlobalVariable *, llvm::SmallVector<unsigned, 4>>
      rangeIndicesByGlobal;
  for (const auto &[global, globalRanges] : PlannedRanges) {
    if (floatGlobals.count(global) == 0) {
      continue;
    }
    for (const RegisterRangeKey &range : globalRanges) {
      unsigned index = static_cast<unsigned>(ranges.size());
      ranges.push_back(range);
      rangeIndicesByGlobal[global].push_back(index);
    }
  }
  if (ranges.empty()) {
    HasAnyFloatWrite = false;
    return;
  }
  llvm::DenseMap<RegisterRangeKey, unsigned, RegisterRangeKeyDenseMapInfo>
      rangeIndex;
  for (unsigned index = 0; index < ranges.size(); ++index) {
    rangeIndex.try_emplace(ranges[index], index);
  }
  const unsigned rangeCount = static_cast<unsigned>(ranges.size());
  auto clearGlobal = [&](llvm::BitVector &state,
                         llvm::GlobalVariable *global) {
    auto it = rangeIndicesByGlobal.find(global);
    if (it == rangeIndicesByGlobal.end()) {
      return;
    }
    for (unsigned index : it->second) {
      state[index] = false;
    }
  };
  auto applyCoveredRanges = [&](llvm::BitVector &state,
                                llvm::GlobalVariable *global,
                                uint64_t offset, uint32_t width, bool value) {
    auto covering = plannedRangesCovering(global, offset, width);
    for (const RegisterRangeKey &range : covering) {
      auto it = rangeIndex.find(range);
      if (it != rangeIndex.end()) {
        state[it->second] = value;
      }
    }
  };
  auto transferBlock = [&](llvm::BasicBlock &block,
                           llvm::BitVector state) {
    for (llvm::Instruction &inst : block) {
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        RegisterAccess access = registerStore(*store, Units);
        if (access.Unit != nullptr &&
            floatGlobals.count(access.Unit->Global) != 0) {
          const bool isFloatWrite =
              store->getMetadata("notdec.register.float_write") != nullptr;
          applyCoveredRanges(state, access.Unit->Global, 0,
                             registerBitWidth(*access.Unit), isFloatWrite);
        }
        continue;
      }
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr || parseNativeRegisterPartialRead(*call)) {
        continue;
      }
      if (std::optional<NativeRegisterPartialWriteInfo> partial =
              parseNativeRegisterPartialWrite(*call)) {
        auto unitIt = Units.find(partial->Global);
        if (unitIt == Units.end() ||
            floatGlobals.count(partial->Global) == 0) {
          continue;
        }
        const bool isFloatWrite =
            call->getMetadata("notdec.register.float_write") != nullptr;
        uint64_t writeOffset = partial->BitOffset;
        uint32_t writeWidth = partial->WriteWidth;
        if (isX64Low32GprWrite(*partial, unitIt->second)) {
          writeOffset = 0;
          writeWidth = registerBitWidth(unitIt->second);
        }
        applyCoveredRanges(state, partial->Global, writeOffset, writeWidth,
                           isFloatWrite);
        continue;
      }
      if (!isAnalyzableCall(*call)) {
        continue;
      }
      for (const RegisterUnit *unitPtr :
           unitsInCreationOrder(*Function.getParent(), Units)) {
        const RegisterUnit &unit = *unitPtr;
        if (floatGlobals.count(unit.Global) == 0) {
          continue;
        }
        if (Options.IgnoredRegisters.count(unit.Name) != 0 ||
            isSegmentBaseUnit(unit.Name) ||
            callPreservesRegisterByAbi(unit) ||
            (isX87StackRegisterName(unit.Name) &&
             Abi.Outputs.count(unit.Name) == 0)) {
          continue;
        }
        auto ranges =
            plannedRangesCovering(unit.Global, 0, registerBitWidth(unit));
        if (ranges.empty()) {
          clearGlobal(state, unit.Global);
          continue;
        }
        if (isAbiBoundaryZeroRegister(unit.Name)) {
          applyCoveredRanges(state, unit.Global, 0, registerBitWidth(unit),
                             false);
          continue;
        }
        for (const RegisterRangeKey &range : ranges) {
          if (!calleeNeverWritesRange(*call, range)) {
            auto it = rangeIndex.find(range);
            if (it != rangeIndex.end()) {
              state[it->second] = false;
            }
          }
        }
      }
    }
    return state;
  };
  llvm::SmallPtrSet<llvm::BasicBlock *, 16> reachable;
  llvm::SmallVector<llvm::BasicBlock *, 16> reachWork{
      &Function.getEntryBlock()};
  while (!reachWork.empty()) {
    llvm::BasicBlock *block = reachWork.pop_back_val();
    if (!reachable.insert(block).second) {
      continue;
    }
    for (llvm::BasicBlock *successor : llvm::successors(block)) {
      reachWork.push_back(successor);
    }
  }
  llvm::DenseMap<llvm::BasicBlock *, llvm::BitVector> outStates;
  llvm::BasicBlock &entry = Function.getEntryBlock();
  llvm::DenseMap<llvm::BasicBlock *, llvm::BitVector> bitInStates;
  llvm::BitVector emptyState(rangeCount, false);
  llvm::BitVector universe(rangeCount, true);
  bitInStates[&entry] = emptyState;
  outStates[&entry] = transferBlock(entry, emptyState);
  llvm::SmallVector<llvm::BasicBlock *, 16> worklist;
  for (llvm::BasicBlock &block : Function) {
    if (&block == &entry || reachable.count(&block) == 0) {
      continue;
    }
    bitInStates[&block] = universe;
    outStates[&block] = universe;
    worklist.push_back(&block);
  }
  while (!worklist.empty()) {
    llvm::BasicBlock *block = worklist.back();
    worklist.pop_back();
    llvm::BitVector newIn(rangeCount, true);
    bool firstPred = true;
    for (llvm::BasicBlock *pred : llvm::predecessors(block)) {
      if (reachable.count(pred) == 0) {
        continue;
      }
      auto outIt = outStates.find(pred);
      if (outIt == outStates.end()) {
        continue;
      }
      if (firstPred) {
        newIn = outIt->second;
        firstPred = false;
      } else {
        newIn &= outIt->second;
      }
    }
    if (firstPred) {
      newIn.reset();
    }
    if (bitInStates[block] == newIn) {
      continue;
    }
    bitInStates[block] = std::move(newIn);
    llvm::BitVector newOut = transferBlock(*block, bitInStates[block]);
    if (outStates[block] == newOut) {
      continue;
    }
    outStates[block] = std::move(newOut);
    for (llvm::BasicBlock *successor : llvm::successors(block)) {
      if (reachable.count(successor) != 0) {
        worklist.push_back(successor);
      }
    }
  }
  for (llvm::BasicBlock &block : Function) {
    auto inIt = bitInStates.find(&block);
    if (inIt != bitInStates.end() && inIt->second.any()) {
      RegisterRangeSet &entrySet = FloatWrittenBlockEntry[&block];
      for (unsigned index : inIt->second.set_bits()) {
        entrySet.insert(ranges[index]);
      }
    }
  }
}

void FunctionBuilder::resetExplicitWrittenBlock(llvm::BasicBlock &block) {
  if (!LocalBoundary || !HasAnyExplicitWrite) {
    return;
  }
  auto it = ExplicitWrittenBlockEntry.find(&block);
  if (it != ExplicitWrittenBlockEntry.end() && !it->second.empty()) {
    ExplicitWrittenRanges[&block] = it->second;
  } else {
    ExplicitWrittenRanges.erase(&block);
  }
}

void FunctionBuilder::updateExplicitWrittenRange(
    llvm::Instruction &writeInst, llvm::GlobalVariable *global,
    uint64_t offset, uint32_t width, bool isExplicitWrite) {
  if (!LocalBoundary || !HasAnyExplicitWrite || global == nullptr ||
      width == 0) {
    return;
  }
  llvm::BasicBlock *block = writeInst.getParent();
  if (block == nullptr) {
    return;
  }
  auto ranges = plannedRangesCovering(global, offset, width);
  if (ranges.empty()) {
    return;
  }
  RegisterRangeSet &state = ExplicitWrittenRanges[block];
  for (const RegisterRangeKey &range : ranges) {
    if (isExplicitWrite) {
      state.insert(range);
    } else {
      state.erase(range);
    }
  }
}

bool FunctionBuilder::isExplicitWrittenRange(
    llvm::BasicBlock &block, const RegisterRangeKey &range) const {
  if (!HasAnyExplicitWrite) {
    return false;
  }
  auto outerIt = ExplicitWrittenRanges.find(&block);
  return outerIt != ExplicitWrittenRanges.end() &&
         outerIt->second.count(range) != 0;
}

void FunctionBuilder::computeExplicitWrittenBlockEntries() {
  ExplicitWrittenBlockEntry.clear();
  HasAnyExplicitWrite = false;
  if (!LocalBoundary || !SignatureState.DeferCallsiteEvidenceInference ||
      Function.empty()) {
    return;
  }
  llvm::SmallPtrSet<llvm::GlobalVariable *, 8> writtenGlobals;
  llvm::SmallPtrSet<llvm::GlobalVariable *, 8> trackedAll;
  for (const auto &[global, ranges] : PlannedRanges) {
    (void)ranges;
    trackedAll.insert(global);
  }
  bool hasCandidateCall = false;
  for (llvm::Instruction &inst : llvm::instructions(Function)) {
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      RegisterAccess access = registerStore(*store, Units);
      if (access.Unit != nullptr && access.Unit->Global != nullptr &&
          trackedAll.count(access.Unit->Global) != 0) {
        writtenGlobals.insert(access.Unit->Global);
      }
      continue;
    }
    auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call == nullptr) {
      continue;
    }
    if (std::optional<NativeRegisterPartialWriteInfo> partial =
            parseNativeRegisterPartialWrite(*call)) {
      if (partial->Global != nullptr &&
          trackedAll.count(partial->Global) != 0) {
        writtenGlobals.insert(partial->Global);
      }
      continue;
    }
    if (!hasCandidateCall && isAnalyzableCall(*call)) {
      llvm::Function *callee = call->getCalledFunction();
      hasCandidateCall = callee == nullptr || callee->isDeclaration() ||
                         isNativeVarArgFunction(*callee);
    }
  }
  if (writtenGlobals.empty() || !hasCandidateCall) {
    return;
  }
  llvm::SmallVector<RegisterRangeKey, 16> ranges;
  llvm::DenseMap<llvm::GlobalVariable *, llvm::SmallVector<unsigned, 4>>
      rangeIndicesByGlobal;
  for (const auto &[global, globalRanges] : PlannedRanges) {
    if (writtenGlobals.count(global) == 0) {
      continue;
    }
    for (const RegisterRangeKey &range : globalRanges) {
      unsigned index = static_cast<unsigned>(ranges.size());
      ranges.push_back(range);
      rangeIndicesByGlobal[global].push_back(index);
    }
  }
  if (ranges.empty()) {
    return;
  }
  llvm::DenseMap<RegisterRangeKey, unsigned, RegisterRangeKeyDenseMapInfo>
      rangeIndex;
  for (unsigned index = 0; index < ranges.size(); ++index) {
    rangeIndex.try_emplace(ranges[index], index);
  }
  HasAnyExplicitWrite = true;
  const unsigned rangeCount = static_cast<unsigned>(ranges.size());
  auto clearGlobal = [&](llvm::BitVector &state,
                         llvm::GlobalVariable *global) {
    auto it = rangeIndicesByGlobal.find(global);
    if (it == rangeIndicesByGlobal.end()) {
      return;
    }
    for (unsigned index : it->second) {
      state[index] = false;
    }
  };
  auto applyCoveredRanges = [&](llvm::BitVector &state,
                                llvm::GlobalVariable *global,
                                uint64_t offset, uint32_t width, bool value) {
    auto covering = plannedRangesCovering(global, offset, width);
    for (const RegisterRangeKey &range : covering) {
      auto it = rangeIndex.find(range);
      if (it != rangeIndex.end()) {
        state[it->second] = value;
      }
    }
  };
  auto transferBlock = [&](llvm::BasicBlock &block,
                           llvm::BitVector state) {
    for (llvm::Instruction &inst : block) {
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        RegisterAccess access = registerStore(*store, Units);
        if (access.Unit != nullptr &&
            writtenGlobals.count(access.Unit->Global) != 0) {
          applyCoveredRanges(state, access.Unit->Global, 0,
                             registerBitWidth(*access.Unit), true);
        }
        continue;
      }
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr || parseNativeRegisterPartialRead(*call)) {
        continue;
      }
      if (std::optional<NativeRegisterPartialWriteInfo> partial =
              parseNativeRegisterPartialWrite(*call)) {
        auto unitIt = Units.find(partial->Global);
        if (unitIt == Units.end() ||
            writtenGlobals.count(partial->Global) == 0) {
          continue;
        }
        uint64_t writeOffset = partial->BitOffset;
        uint32_t writeWidth = partial->WriteWidth;
        if (isX64Low32GprWrite(*partial, unitIt->second)) {
          writeOffset = 0;
          writeWidth = registerBitWidth(unitIt->second);
        }
        applyCoveredRanges(state, partial->Global, writeOffset, writeWidth,
                           true);
        continue;
      }
      if (!isAnalyzableCall(*call)) {
        continue;
      }
      for (const RegisterUnit *unitPtr :
           unitsInCreationOrder(*Function.getParent(), Units)) {
        const RegisterUnit &unit = *unitPtr;
        if (writtenGlobals.count(unit.Global) == 0) {
          continue;
        }
        if (Options.IgnoredRegisters.count(unit.Name) != 0 ||
            isSegmentBaseUnit(unit.Name) ||
            callPreservesRegisterByAbi(unit) ||
            (isX87StackRegisterName(unit.Name) &&
             Abi.Outputs.count(unit.Name) == 0)) {
          continue;
        }
        auto covering =
            plannedRangesCovering(unit.Global, 0, registerBitWidth(unit));
        if (covering.empty()) {
          clearGlobal(state, unit.Global);
          continue;
        }
        if (isAbiBoundaryZeroRegister(unit.Name)) {
          applyCoveredRanges(state, unit.Global, 0, registerBitWidth(unit),
                             false);
          continue;
        }
        for (const RegisterRangeKey &range : covering) {
          if (!calleeNeverWritesRange(*call, range)) {
            auto it = rangeIndex.find(range);
            if (it != rangeIndex.end()) {
              state[it->second] = false;
            }
          }
        }
      }
    }
    return state;
  };
  llvm::SmallPtrSet<llvm::BasicBlock *, 16> reachable;
  llvm::SmallVector<llvm::BasicBlock *, 16> reachWork{
      &Function.getEntryBlock()};
  while (!reachWork.empty()) {
    llvm::BasicBlock *block = reachWork.pop_back_val();
    if (!reachable.insert(block).second) {
      continue;
    }
    for (llvm::BasicBlock *successor : llvm::successors(block)) {
      reachWork.push_back(successor);
    }
  }
  llvm::BitVector emptyState(rangeCount, false);
  llvm::BitVector universe(rangeCount, true);
  llvm::DenseMap<llvm::BasicBlock *, llvm::BitVector> inStates;
  llvm::DenseMap<llvm::BasicBlock *, llvm::BitVector> outStates;
  llvm::BasicBlock &entry = Function.getEntryBlock();
  inStates[&entry] = emptyState;
  outStates[&entry] = transferBlock(entry, emptyState);
  llvm::SmallVector<llvm::BasicBlock *, 16> worklist;
  for (llvm::BasicBlock &block : Function) {
    if (&block == &entry || reachable.count(&block) == 0) {
      continue;
    }
    inStates[&block] = universe;
    outStates[&block] = universe;
    worklist.push_back(&block);
  }
  while (!worklist.empty()) {
    llvm::BasicBlock *block = worklist.back();
    worklist.pop_back();
    llvm::BitVector newIn(rangeCount, true);
    bool firstPred = true;
    for (llvm::BasicBlock *pred : llvm::predecessors(block)) {
      if (reachable.count(pred) == 0) {
        continue;
      }
      auto outIt = outStates.find(pred);
      if (outIt == outStates.end()) {
        continue;
      }
      if (firstPred) {
        newIn = outIt->second;
        firstPred = false;
      } else {
        newIn &= outIt->second;
      }
    }
    if (firstPred) {
      newIn.reset();
    }
    if (inStates[block] == newIn) {
      continue;
    }
    inStates[block] = std::move(newIn);
    llvm::BitVector newOut = transferBlock(*block, inStates[block]);
    if (outStates[block] == newOut) {
      continue;
    }
    outStates[block] = std::move(newOut);
    for (llvm::BasicBlock *successor : llvm::successors(block)) {
      if (reachable.count(successor) != 0) {
        worklist.push_back(successor);
      }
    }
  }
  for (llvm::BasicBlock &block : Function) {
    auto inIt = inStates.find(&block);
    if (inIt != inStates.end() && inIt->second.any()) {
      RegisterRangeSet &entrySet = ExplicitWrittenBlockEntry[&block];
      for (unsigned index : inIt->second.set_bits()) {
        entrySet.insert(ranges[index]);
      }
    }
  }
}

void FunctionBuilder::inheritRangeLossCause(const BlockRangeKey &dst,
                             const BlockRangeKey &src) {
    if (RangeLossCauses.count(dst) != 0) {
      return;
    }
    auto it = RangeLossCauses.find(src);
    if (it != RangeLossCauses.end()) {
      RangeLossCause cause = it->second;
      RangeLossCauses.try_emplace(dst, std::move(cause));
    }
  }

const RangeLossCause *FunctionBuilder::rangeLossCause(const BlockRangeKey &key) const {
    auto it = RangeLossCauses.find(key);
    return it == RangeLossCauses.end() ? nullptr : &it->second;
  }

bool FunctionBuilder::transferRangeInstruction(llvm::Instruction &inst,
                                llvm::Instruction *readBefore,
                                llvm::DominatorTree *domTree) {
    llvm::BasicBlock &block = *inst.getParent();
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      RegisterAccess access = registerStore(*store, Units);
      if (access.Unit != nullptr) {
        const bool isFloatWrite =
            store->getMetadata("notdec.register.float_write") != nullptr;
        if (isFloatWrite &&
            !llvm::isa<llvm::Constant>(store->getValueOperand())) {
          SignatureState.FloatWrittenValues.insert(store->getValueOperand());
        }
        llvm::Instruction *insertBefore =
            rangeWriteInsertPoint(*store, readBefore);
        llvm::Value *source =
            access.IsStorageValue
                ? resolve(store->getValueOperand())
                : coerceStoreValueToRangeWidth(store->getValueOperand(),
                                               *access.Unit, insertBefore);
        if (source != nullptr) {
          if (isFloatWrite && !llvm::isa<llvm::Constant>(source)) {
            SignatureState.FloatWrittenValues.insert(source);
          }
          (void)writeAccessRange(
              *store, access.Unit->Global, 0, registerBitWidth(*access.Unit),
              source, 0, insertBefore, access.Unit->Name + ".range_store");
        }
      }
      return true;
    }

    auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call == nullptr || parseNativeRegisterPartialRead(*call)) {
      return true;
    }
    if (std::optional<NativeRegisterPartialWriteInfo> partial =
            parseNativeRegisterPartialWrite(*call)) {
      auto unitIt = Units.find(partial->Global);
      if (unitIt != Units.end()) {
        const bool isFloatWrite =
            call->getMetadata("notdec.register.float_write") != nullptr;
        if (isFloatWrite && !llvm::isa<llvm::Constant>(partial->Value)) {
          SignatureState.FloatWrittenValues.insert(partial->Value);
        }
        llvm::Instruction *insertBefore = rangeWriteInsertPoint(*call, readBefore);
        if (isX64Low32GprWrite(*partial, unitIt->second)) {
          // x86-64：写 EAX/EDI 等低 32 位会清零对应 R* 的高 32 位。按整宽
          // 零扩展写处理，未写高位不保留入口值——旧路径同样按此规则处理
          // 否则 partial write 之后的高位入口读会变成假形参/寄存器读。
          unsigned fullWidth = registerBitWidth(unitIt->second);
          llvm::Value *wide = partial->Value;
          if (valueBitWidth(wide) < fullWidth) {
            llvm::IRBuilder<> builder(insertBefore);
            wide = builder.CreateZExt(wide,
                                      llvm::IntegerType::get(insertBefore->getContext(),
                                                             fullWidth));
          }
          if (isFloatWrite && !llvm::isa<llvm::Constant>(wide)) {
            SignatureState.FloatWrittenValues.insert(wide);
          }
          (void)writeAccessRange(*call, partial->Global, 0, fullWidth, wide, 0,
                                 insertBefore,
                                 unitIt->second.Name + ".low32_zext_write");
        } else {
          (void)writeAccessRange(*call, partial->Global, partial->BitOffset,
                                 partial->WriteWidth, partial->Value,
                                 partial->BitOffset, insertBefore,
                                 unitIt->second.Name + ".range_partial_write");
        }
      }
      return true;
    }
    if (!isAnalyzableCall(*call)) {
      return true;
    }
    if (LocalBoundary) {
      handleLocalCallBoundary(*call);
      return true;
    }

    bool countedUnknownCall = false;
    // Register order decides the order of the post-call placeholders created
    // below (and therefore every generated value name); keep it name-stable
    // instead of relying on std::map<GlobalVariable*> pointer order.
    for (const RegisterUnit *unitPtr : unitsInCreationOrder(*Function.getParent(), Units)) {
      llvm::GlobalVariable *global = unitPtr->Global;
      const RegisterUnit &unit = *unitPtr;
      CallRegisterEffect effect = callEffect(*call, unit);
      if (effect == CallRegisterEffect::Preserve) {
        continue;
      }
      bool mixed = effect != CallRegisterEffect::ReturnValue &&
                   effect != CallRegisterEffect::Clobber;
      if (mixed && !countedUnknownCall) {
        ++Summary.UnknownCallEffects;
        countedUnknownCall = true;
      }
      auto ranges = plannedRangesCovering(global, 0, registerBitWidth(unit));
      if (ranges.empty()) {
        clearBlockRangeDefs(block, global);
        continue;
      }
      // Mixed（出口既可能保留入口值、也可能是新值）。按"第一遍统一生成
      // 调用后状态占位、是不是返回由签名决定"的原则，这不该直接判丢：只要签名
      // 说这个寄存器在 callee 的返回槽里，就照 Clobber 一样生成可替换占位，
      // 重写 / 清理遍再按签名解析成真实返回值（就是调用后寄存器真实持有的值，
      // 包含"原样保留入口值"的路径）。注意这里只动分派、不动 callEffect 的
      // 分类：活跃性里"入口值可能活过这次调用"那条仍然保留。
      // 不在返回槽里才保持原来的"判丢 + 归因"路径，省掉一次无意义的占位。
      bool carried = signatureReturnUsesUnit(*call, unit);
      RangeLossCause cause =
          mixed ? unknownCallEffectCause(*call) : RangeLossCause();
      for (const RegisterRangeKey &range : ranges) {
        // 按位细化：callee 从不写这些位，出口值就等于入口值，调用者自己的调用
        // 前值就是答案（Arch2.md 第 13 节第二/三行）。整寄存器的 Mixed 布尔在
        // 这里被拆到每一位，这是"返回槽只覆盖真写过的位"能成立的前提。
        if (calleeNeverWritesRange(*call, range)) {
          continue;
        }
        if (mixed && !carried) {
          markBlockRangeUnknown(block, range, cause);
          continue;
        }
        llvm::Value *value = callRangeValue(*call, range);
        value = resolve(value);
        if (value != nullptr && value->getType() == rangeType(range)) {
          fb_detail::setBlockRange(CurrentDef, {&block, range},
                                   RangedSSAValue{value, range});
          fb_detail::eraseBlockRange(UnknownCurrentDef, {&block, range});
          RangeLossCauses.erase({&block, range});
        }
      }
    }
    return true;
  }

bool FunctionBuilder::transferRangeBlockUntil(llvm::BasicBlock &block,
                               llvm::Instruction *before,
                               llvm::DominatorTree *domTree) {
    if (before == nullptr || before->getParent() != &block) {
      return false;
    }

    llvm::Instruction *position = nullptr;
    if (auto posIt = CurrentDefPosition.find(&block);
        posIt != CurrentDefPosition.end()) {
      position = posIt->second;
    }
    if (position != nullptr && position->getParent() != &block) {
      clearAllBlockRangeDefs(block);
      position = nullptr;
    }
    if (position != nullptr && !sameBlockComesBefore(position, before)) {
      clearAllBlockRangeDefs(block);
      position = nullptr;
    }
    if (position == nullptr) {
      resetFloatWrittenBlock(block);
      resetExplicitWrittenBlock(block);
    }
    auto it = position == nullptr ? block.begin()
                                  : std::next(position->getIterator());
    for (; it != block.end() && &*it != before; ++it) {
      (void)transferRangeInstruction(*it, before, domTree);
      CurrentDefPosition[&block] = &*it;
    }
    return true;
  }

llvm::Value *FunctionBuilder::readRangeBefore(llvm::BasicBlock &block,
                               const RegisterRangeKey &range,
                               llvm::Instruction *before,
                               llvm::DominatorTree &domTree) {
    const RegisterUnit *unit = unitForRange(range);
    if (unit == nullptr || before == nullptr || range.BitWidth == 0) {
      return nullptr;
    }

    if (!transferRangeBlockUntil(block, before, &domTree)) {
      return nullptr;
    }
    if (llvm::Value *value = materializeLocalCallChain(block, range, before)) {
      return value;
    }
    if (llvm::Value *value = currentSegment(block, range, before)) {
      return value;
    }
    if (fb_detail::containsBlockRange(UnknownCurrentDef, {&block, range})) {
      return nullptr;
    }
    return readRangeEntry(block, range, domTree);
  }

llvm::Value *FunctionBuilder::readRangeEntry(llvm::BasicBlock &block,
                              const RegisterRangeKey &range,
                              llvm::DominatorTree &domTree) {
    BlockRangeKey key{&block, range};
    if (auto *cached = fb_detail::lookupBlockRange(EntryRangeValue, key)) {
      return resolve(*cached);
    }
    if (ResolvingRangeEntry.count(key) != 0) {
      return ensureRangePhi(block, range);
    }

    ResolvingRangeEntry.insert(key);
    std::vector<llvm::BasicBlock *> preds(llvm::pred_begin(&block),
                                          llvm::pred_end(&block));
    llvm::Value *value = nullptr;
    if (preds.empty()) {
      value = entryRangeInput(block, range);
    } else if (preds.size() == 1) {
      value = readRangeExit(*preds.front(), range, domTree);
      if (fb_detail::containsBlockRange(PendingRangePhi, key)) {
        value = completeRangePhi(block, range, domTree);
      }
    } else {
      value = completeRangePhi(block, range, domTree);
    }
    ResolvingRangeEntry.erase(key);
    llvm::Value *&entryValue =
        fb_detail::getOrCreateBlockRange(EntryRangeValue, key);
    entryValue = resolve(value);
    if (entryValue == nullptr) {
      // 值丢失时把成因沿 pred 传上来，phi 兜底才能指名到具体调用点。
      for (llvm::BasicBlock *pred : preds) {
        inheritRangeLossCause(key, {pred, range});
      }
    }
    return entryValue;
  }

llvm::Value *FunctionBuilder::readRangeExit(llvm::BasicBlock &block,
                             const RegisterRangeKey &range,
                             llvm::DominatorTree &domTree) {
    BlockRangeKey key{&block, range};
    if (auto *cached = fb_detail::lookupBlockRange(ExitRangeValue, key)) {
      return resolve(*cached);
    }
    llvm::Instruction *terminator = block.getTerminator();
    llvm::Value *value =
        terminator == nullptr
            ? readRangeEntry(block, range, domTree)
            : readRangeBefore(block, range, terminator, domTree);
    value = resolve(value);
    if (terminator == nullptr ||
        valueDominatesUse(value, terminator, domTree)) {
      fb_detail::setBlockRange(ExitRangeValue, key, value);
    }
    return value;
  }

llvm::PHINode *FunctionBuilder::ensureRangePhi(llvm::BasicBlock &block,
                                const RegisterRangeKey &range) {
    const RegisterUnit *unit = unitForRange(range);
    if (unit == nullptr) {
      return nullptr;
    }
    BlockRangeKey key{&block, range};
    if (auto *existing = fb_detail::lookupBlockRange(PendingRangePhi, key)) {
      return *existing;
    }
    llvm::IRBuilder<> builder(&block, block.getFirstNonPHIIt());
    llvm::PHINode *phi = builder.CreatePHI(rangeType(range), 0,
                                           unit->Name + ".range_summary_ssa");
    llvm::Metadata *phiFields[] = {
        llvm::MDString::get(Function.getContext(), "name=" + unit->Name),
        llvm::ConstantAsMetadata::get(llvm::ConstantInt::get(
            llvm::Type::getInt64Ty(Function.getContext()), range.BitOffset)),
    };
    phi->setMetadata("notdec.register.summary_ssa.phi",
                     llvm::MDNode::get(Function.getContext(), phiFields));
    fb_detail::setBlockRange(PendingRangePhi, key, phi);
    fb_detail::setBlockRange(EntryRangeValue, key, static_cast<llvm::Value *>(phi));
    ++Summary.PhisCreated;
    return phi;
  }

llvm::Value *FunctionBuilder::completeRangePhi(llvm::BasicBlock &block,
                                const RegisterRangeKey &range,
                                llvm::DominatorTree &domTree) {
    llvm::PHINode *phi = ensureRangePhi(block, range);
    if (phi == nullptr) {
      return nullptr;
    }
    llvm::SmallDenseMap<llvm::BasicBlock *, unsigned, 4> existingIncoming;
    for (unsigned index = 0; index < phi->getNumIncomingValues(); ++index) {
      ++existingIncoming[phi->getIncomingBlock(index)];
    }
    llvm::SmallDenseMap<llvm::BasicBlock *, unsigned, 4> requiredIncoming;
    // 同一个前驱在 CFG 里可能出现多次（重复边：switch 多个 case 指向同一块、
    // 条件分支两边同目标等）。LLVM 要求同一前驱的多个 incoming **值相同**，所以本轮
    // 为同一个 pred 补的多个槽必须复用同一个值——否则每条边各造一个 unknown 会得到
    // 非法 phi（实测 tmux 上偶发 verifier 报 "multiple entries for the same basic
    // block with different incoming values"，是随堆布局变化的偶发失败）。
    llvm::SmallDenseMap<llvm::BasicBlock *, llvm::Value *, 4> appendedIncoming;
    for (llvm::BasicBlock *pred : orderedPredecessors(block)) {
      unsigned requiredCount = ++requiredIncoming[pred];
      if (existingIncoming[pred] >= requiredCount) {
        continue;
      }
      if (auto cached = appendedIncoming.find(pred);
          cached != appendedIncoming.end()) {
        phi->addIncoming(cached->second, pred);
        continue;
      }
      llvm::Instruction *terminator = pred->getTerminator();
      llvm::Value *incoming =
          rangeTypedValueOrUnknown(readRangeExit(*pred, range, domTree), range,
                                   terminator, ".range_type_mismatch");
      if (incoming != nullptr &&
          !valueDominatesUse(incoming, terminator, domTree)) {
        incoming = nullptr;
      }
      if (incoming == nullptr) {
        incoming =
            terminator != nullptr
                ? attributedRangeUnknown(*terminator, range, ".range_unknown")
                : llvm::UndefValue::get(rangeType(range));
      }
      appendedIncoming.try_emplace(pred, incoming);
      phi->addIncoming(incoming, pred);
    }
    return simplifyRangePhi(*phi, range);
  }

llvm::Value *FunctionBuilder::simplifyRangePhi(llvm::PHINode &phi,
                                const RegisterRangeKey &range) {
    if (!isCompletePhi(phi)) {
      return &phi;
    }
    llvm::Value *same = nullptr;
    for (llvm::Value *incoming : phi.incoming_values()) {
      incoming = resolve(incoming);
      if (incoming == &phi) {
        continue;
      }
      if (same == nullptr) {
        same = incoming;
        continue;
      }
      if (same != incoming) {
        return &phi;
      }
    }
    if (same == nullptr) {
      auto insertIt = phi.getParent()->getFirstInsertionPt();
      if (insertIt == phi.getParent()->end()) {
        return &phi;
      }
      same = unknownRangeBefore(*insertIt, range, ".range_phi_unknown");
      if (same == nullptr) {
        return &phi;
      }
    }
    recordReplacement(&phi, same);
    phi.replaceAllUsesWith(same);
    DeadPhis.insert(&phi);
    ++Summary.PhisSimplified;
    return same;
  }

llvm::Value *FunctionBuilder::readValueBefore(llvm::BasicBlock &block,
                               const RegisterUnit &unit,
                               llvm::Instruction *before) {
    llvm::Value *rangeValue = nullptr;
    if (LocalBoundary) {
      rangeValue = readFullRangeValueBefore(
          block, unit, before, localBoundaryDomTree(),
          /*allowUnknownSegments=*/true);
    } else {
      llvm::DominatorTree domTree(Function);
      rangeValue = readFullRangeValueBefore(
          block, unit, before, domTree, /*allowUnknownSegments=*/true);
    }
    rangeValue = resolve(rangeValue);
    if (rangeValue != nullptr &&
        rangeValue->getType() == unit.Global->getValueType()) {
      return rangeValue;
    }
    return nullptr;
  }

llvm::Value *FunctionBuilder::readBlockLocalValueBefore(llvm::LoadInst &load,
                                         const RegisterUnit &unit) {
    llvm::BasicBlock &block = *load.getParent();
    if (!transferRangeBlockUntil(block, &load)) {
      return nullptr;
    }
    auto ranges =
        plannedRangesCovering(unit.Global, 0, registerBitWidth(unit));
    if (ranges.size() != 1) {
      return nullptr;
    }
    llvm::Value *rangeValue =
        resolve(currentSegment(block, ranges.front(), &load));
    if (rangeValue == nullptr) {
      return nullptr;
    }
    if (rangeValue->getType() != load.getType()) {
      return nullptr;
    }
    return rangeValue;
  }

bool FunctionBuilder::isCompletePhi(const llvm::PHINode &phi) const {
    const llvm::BasicBlock *block = phi.getParent();
    return block != nullptr &&
           phi.getNumIncomingValues() == llvm::pred_size(block);
  }

void FunctionBuilder::finalizePendingPhis() {
    bool changed = true;
    while (changed) {
      changed = false;
      std::vector<BlockRangeKey> rangeWork;
      for (const auto &blockEntry : PendingRangePhi) {
        for (const auto &rangeEntry : blockEntry.second) {
          llvm::PHINode *phi = rangeEntry.second;
          if (DeadPhis.count(phi) == 0 && !isCompletePhi(*phi)) {
            rangeWork.push_back({blockEntry.first, rangeEntry.first});
          }
        }
      }
      // PHI completion order affects generated instruction order/names.  Sort
      // by IR block order and deterministic register range order instead of
      // pointer order (DenseMap/std::map pointer keys vary with allocator and
      // ASLR).  BlockRanks/UnitCreationRanks are cached once per builder.
      std::sort(rangeWork.begin(), rangeWork.end(),
                [&](const BlockRangeKey &lhs, const BlockRangeKey &rhs) {
                  if (lhs.first != rhs.first) {
                    auto lhsIt = BlockRanks.find(lhs.first);
                    auto rhsIt = BlockRanks.find(rhs.first);
                    unsigned lhsRank =
                        lhsIt == BlockRanks.end() ? ~0u : lhsIt->second;
                    unsigned rhsRank =
                        rhsIt == BlockRanks.end() ? ~0u : rhsIt->second;
                    if (lhsRank != rhsRank) {
                      return lhsRank < rhsRank;
                    }
                    return lhs.first->getName() < rhs.first->getName();
                  }
                  return rangeKeyLessByCreation(lhs.second, rhs.second,
                                                UnitCreationRanks);
                });
      for (const BlockRangeKey &key : rangeWork) {
        llvm::PHINode *phi =
            *fb_detail::lookupBlockRange(PendingRangePhi, key);
        unsigned before = phi->getNumIncomingValues();
        if (LocalBoundary) {
          (void)completeRangePhi(*key.first, key.second,
                                 localBoundaryDomTree());
        } else {
          llvm::DominatorTree domTree(Function);
          (void)completeRangePhi(*key.first, key.second, domTree);
        }
        changed |= phi->getNumIncomingValues() != before;
      }
    }
}

void FunctionBuilder::eraseDeadPhis() {
    std::vector<llvm::PHINode *> phis;
    for (llvm::Instruction &inst : llvm::instructions(Function)) {
      if (auto *phi = llvm::dyn_cast<llvm::PHINode>(&inst)) {
        if (DeadPhis.count(phi) != 0) {
          phis.push_back(phi);
        }
      }
    }
    for (llvm::PHINode *phi : phis) {
      if (phi->use_empty()) {
        phi->eraseFromParent();
      }
    }
  }

llvm::Value *FunctionBuilder::resolve(llvm::Value *value) const {
    while (value != nullptr) {
      auto it = Replacement.find(value);
      if (it == Replacement.end() || it->second == value) {
        return value;
      }
      value = it->second;
    }
    return nullptr;
  }

llvm::GlobalVariable *FunctionBuilder::stackPointerGlobal() const {
    if (Abi.StackPointer.empty()) {
      return nullptr;
    }
    for (const auto &[global, unit] : Units) {
      if (unit.Name == Abi.StackPointer) {
        return global;
      }
    }
    return nullptr;
  }

std::pair<llvm::Argument *, const NativeSignatureSlot *>
  FunctionBuilder::entryArgumentSlot(const RegisterUnit &unit) const {
    auto shapeIt = SignatureState.Shapes.find(&Function);
    if (shapeIt == SignatureState.Shapes.end()) {
      return {nullptr, nullptr};
    }
    llvm::Argument *arg = Function.arg_begin();
    for (const NativeSignatureSlot &slot : shapeIt->second.Params) {
      if (arg == Function.arg_end()) {
        return {nullptr, nullptr};
      }
      if (slot.Unit != nullptr &&
          (slot.Unit == &unit || slot.Unit->Global == unit.Global)) {
        return {arg, &slot};
      }
      ++arg;
    }
    return {nullptr, nullptr};
  }


llvm::DominatorTree &FunctionBuilder::localBoundaryDomTree() {
    if (!LocalBoundaryDomTree) {
      LocalBoundaryDomTree = std::make_unique<llvm::DominatorTree>(Function);
    }
    return *LocalBoundaryDomTree;
  }

llvm::Value *FunctionBuilder::localRangeValueAtCall(llvm::BasicBlock &block,
                                                    const RegisterRangeKey &range,
                                                    llvm::CallBase &call) {
    llvm::Value *value = resolve(currentSegment(block, range, &call));
    if (value == nullptr) {
      if (fb_detail::containsBlockRange(LocalCallChains, {&block, range})) {
        value = materializeLocalCallChain(block, range, &call);
      } else {
        value = localBlockEntryValue(block, range);
      }
    }
    value = resolve(value);
    if (value == nullptr || value->getType() != rangeType(range)) {
      return nullptr;
    }
    return value;
  }

namespace {
// 值是否"调用后状态派生"：同一个寄存器的 call_out（或包含它的 phi/select/
// 位运算）。这类值在给定的调用点只是"上一次调用弄脏的"，按旧证据分类是
// CallClobber/Mixed，不需要（也不该）为了证据把整条调用链物化出来。
bool isCallClobberDerived(llvm::Value *value, llvm::GlobalVariable *global) {
  llvm::SmallVector<llvm::Value *, 32> worklist{value};
  llvm::SmallPtrSet<llvm::Value *, 32> seen;
  unsigned budget = 512;
  while (!worklist.empty() && budget-- != 0) {
    llvm::Value *current = worklist.pop_back_val();
    if (current == nullptr || !seen.insert(current).second) {
      continue;
    }
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(current)) {
      std::optional<NativeRegisterBoundaryInfo> info =
          parseNativeRegisterBoundary(*call);
      if (info && info->Kind == NativeRegisterBoundaryKind::CallOut &&
          info->Global == global) {
        return true;
      }
      continue;
    }
    auto *inst = llvm::dyn_cast<llvm::Instruction>(current);
    if (inst == nullptr) {
      continue;
    }
    switch (inst->getOpcode()) {
    case llvm::Instruction::Trunc:
    case llvm::Instruction::ZExt:
    case llvm::Instruction::SExt:
    case llvm::Instruction::BitCast:
    case llvm::Instruction::Freeze:
      worklist.push_back(inst->getOperand(0));
      break;
    case llvm::Instruction::And:
    case llvm::Instruction::Or:
    case llvm::Instruction::Xor:
    case llvm::Instruction::LShr:
    case llvm::Instruction::Shl:
    case llvm::Instruction::Select:
    case llvm::Instruction::PHI:
      for (llvm::Value *operand : inst->operand_values()) {
        worklist.push_back(operand);
      }
      break;
    default:
      break;
    }
  }
  return false;
}

// 值是否是"本函数内定义"的（旧 summary 的 LocalDefinition）。用于内部
// vararg 调用点没有 preSummary 证据时的保守回退：未触碰的入口值/上一次调用
// 残留不是实参，只有本地计算或本地显式写才发 call_in。
bool isLocallyDefinedValue(llvm::Value *value, llvm::SmallPtrSetImpl<llvm::Value *> &seen) {
  if (value == nullptr || !seen.insert(value).second) {
    return true;
  }
  if (llvm::isa<llvm::Constant>(value) || llvm::isa<llvm::GlobalValue>(value)) {
    return true;
  }
  if (llvm::isa<llvm::Argument>(value)) {
    return false;
  }
  if (auto *call = llvm::dyn_cast<llvm::CallBase>(value)) {
    return !parseNativeRegisterBoundary(*call).has_value();
  }
  if (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
    return isLocallyDefinedValue(cast->getOperand(0), seen);
  }
  if (auto *freeze = llvm::dyn_cast<llvm::FreezeInst>(value)) {
    return isLocallyDefinedValue(freeze->getOperand(0), seen);
  }
  if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
    for (llvm::Value *incoming : phi->incoming_values()) {
      if (!isLocallyDefinedValue(incoming, seen)) {
        return false;
      }
    }
    return true;
  }
  if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
    return isLocallyDefinedValue(select->getTrueValue(), seen) &&
           isLocallyDefinedValue(select->getFalseValue(), seen);
  }
  if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
    // 位型变换（常量掩码/移位/位或）保留"来自入口"这个事实；普通算术是本
    // 函数新算出的值，算本地定义。
    switch (binary->getOpcode()) {
    case llvm::Instruction::And:
    case llvm::Instruction::Or:
    case llvm::Instruction::Xor:
    case llvm::Instruction::Shl:
    case llvm::Instruction::LShr:
    case llvm::Instruction::AShr:
      if (llvm::isa<llvm::Constant>(binary->getOperand(0)) ||
          llvm::isa<llvm::Constant>(binary->getOperand(1))) {
        llvm::Value *other = llvm::isa<llvm::Constant>(binary->getOperand(0))
                                 ? binary->getOperand(1)
                                 : binary->getOperand(0);
        return isLocallyDefinedValue(other, seen);
      }
      return true;
    default:
      return true;
    }
  }
  return true;
}

bool isLocallyDefinedValue(llvm::Value *value) {
  llvm::SmallPtrSet<llvm::Value *, 32> seen;
  return isLocallyDefinedValue(value, seen);
}

// 间接调用的输入通道：Phase 1 已把推断出的逐调用点输入槽写进
// !notdec.indirect_inputs（格式见 RegisterExternalShapes.cpp 的
// attachNativeIndirectInputMetadata：单个 MDString "inputs=R,RDX,,0,0,0,0,64,0;..."）。
// 这些槽是调用点真实写过的实参，即使值来自上一次调用也必须保留。
bool isIndirectArgumentChannel(
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    llvm::CallBase *owner, llvm::GlobalVariable *global) {
  if (owner == nullptr || global == nullptr ||
      owner->getCalledFunction() != nullptr) {
    return false;
  }
  llvm::MDNode *node = owner->getMetadata("notdec.indirect_inputs");
  if (node == nullptr) {
    return false;
  }
  auto unitIt = units.find(global);
  if (unitIt == units.end() || unitIt->second.Name.empty()) {
    return false;
  }
  llvm::StringRef wanted = unitIt->second.Name;
  for (const llvm::MDOperand &operand : node->operands()) {
    auto *text = llvm::dyn_cast_or_null<llvm::MDString>(operand.get());
    if (text == nullptr) {
      continue;
    }
    llvm::StringRef value = text->getString();
    if (!value.consume_front("inputs=")) {
      continue;
    }
    llvm::SmallVector<llvm::StringRef, 16> entries;
    value.split(entries, ';');
    for (llvm::StringRef entry : entries) {
      llvm::SmallVector<llvm::StringRef, 10> fields;
      entry.split(fields, ',');
      if (fields.size() >= 2 && fields[0] == "R" && fields[1] == wanted) {
        return true;
      }
    }
  }
  return false;
}
} // namespace

void FunctionBuilder::assignLocalCallsiteIds() {
    LocalCallsiteIds.clear();
    LocalCallsitesById.clear();
    std::vector<llvm::CallBase *> calls;
    for (llvm::Instruction &inst : llvm::instructions(Function)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call != nullptr && isAnalyzableCall(*call)) {
        calls.push_back(call);
      }
    }
    // 保留输入 IR 上已有的合法编号（重跑本 pass 时 call_in/call_out 仍绑定
    // 同一个 call），重复编号的后者重新分配。
    std::set<uint64_t> used;
    for (llvm::CallBase *call : calls) {
      uint64_t id = getNativeRegisterCallsiteId(*call);
      if (id == 0 || !used.insert(id).second) {
        continue;
      }
      LocalCallsiteIds[call] = id;
      LocalCallsitesById[id] = call;
      setNativeRegisterCallsiteId(*call, id);
    }
    NextLocalCallsiteId = 1;
    for (llvm::CallBase *call : calls) {
      if (LocalCallsiteIds.count(call) != 0) {
        continue;
      }
      while (used.count(NextLocalCallsiteId) != 0) {
        ++NextLocalCallsiteId;
      }
      uint64_t id = NextLocalCallsiteId++;
      used.insert(id);
      LocalCallsiteIds[call] = id;
      LocalCallsitesById[id] = call;
      setNativeRegisterCallsiteId(*call, id);
    }
  }

uint64_t FunctionBuilder::callsiteIdFor(llvm::CallBase &call) {
    auto it = LocalCallsiteIds.find(&call);
    if (it != LocalCallsiteIds.end()) {
      return it->second;
    }
    uint64_t existing = getNativeRegisterCallsiteId(call);
    if (existing != 0 && LocalCallsitesById.count(existing) == 0) {
      LocalCallsiteIds[&call] = existing;
      LocalCallsitesById[existing] = &call;
      return existing;
    }
    while (LocalCallsitesById.count(NextLocalCallsiteId) != 0) {
      ++NextLocalCallsiteId;
    }
    uint64_t id = NextLocalCallsiteId++;
    LocalCallsiteIds[&call] = id;
    LocalCallsitesById[id] = &call;
    setNativeRegisterCallsiteId(call, id);
    return id;
  }

llvm::CallBase *
FunctionBuilder::callsiteOwner(uint64_t callsiteId) const {
    auto it = LocalCallsitesById.find(callsiteId);
    return it == LocalCallsitesById.end() ? nullptr : it->second;
  }

void FunctionBuilder::emitLocalCallEvidence(llvm::CallBase &call) {
    llvm::BasicBlock *block = call.getParent();
    if (block == nullptr) {
      return;
    }
    // 动态 SP 调用点：调用瞬间的全宽 SP SSA 值经临时锚点固化，Phase 2/3
    // 靠它按仿射偏移找回压栈实参。这里不能用 readRangeBefore——它会经
    // transferRangeBlockUntil 重入当前块的 transfer 并可能物化调用链，
    // 当前正处在 transferRangeBlockUntil 的回调里；先试已覆盖的当前值，
    // 否则逐段取 localRangeValueAtCall 再拼装。
    if (SignatureState.DynamicSpCallsites.count(&call) != 0 &&
        EmittedCallsiteSp.insert(&call).second) {
      const RegisterUnit *spUnit = unitForName(Abi.StackPointer);
      if (spUnit != nullptr) {
        unsigned fullWidth = registerBitWidth(*spUnit);
        llvm::Value *spValue = nullptr;
        if (fullWidth != 0) {
          spValue = resolve(tryCurrentCoveredAccess(
              spUnit->Global, 0, fullWidth, &call,
              "RSP.callsite_sp.covered"));
          if (spValue == nullptr) {
            auto ranges =
                plannedRangesCovering(spUnit->Global, 0, fullWidth);
            std::vector<llvm::Value *> segments;
            segments.reserve(ranges.size());
            bool complete = !ranges.empty();
            for (const RegisterRangeKey &range : ranges) {
              llvm::Value *segment =
                  localRangeValueAtCall(*block, range, call);
              if (segment == nullptr ||
                  segment->getType() != rangeType(range)) {
                complete = false;
                break;
              }
              segments.push_back(segment);
            }
            if (complete) {
              if (ranges.size() == 1 && ranges.front().BitOffset == 0 &&
                  ranges.front().BitWidth == fullWidth) {
                spValue = segments.front();
              } else if (llvm::Value *common =
                             tryCommonExtractSourceAccess(
                                 ranges, segments, 0, fullWidth, &call,
                                 "RSP.callsite_sp.common")) {
                spValue = resolve(common);
              } else {
                auto *resultType =
                    llvm::IntegerType::get(Function.getContext(), fullWidth);
                llvm::Value *result =
                    llvm::ConstantInt::get(resultType, 0);
                bool assembled = true;
                for (size_t index = 0; index < ranges.size(); ++index) {
                  const RegisterRangeKey &range = ranges[index];
                  result = insertBitsIntoInteger(
                      result, segments[index], range.BitWidth,
                      range.BitOffset, &call, "RSP.callsite_sp.part_insert");
                  if (result == nullptr) {
                    assembled = false;
                    break;
                  }
                }
                if (assembled) {
                  spValue = resolve(result);
                }
              }
            }
          }
        }
        if (spValue != nullptr && spValue->getType()->isIntegerTy()) {
          llvm::IRBuilder<> builder(&call);
          (void)createNativeCallsiteSp(builder, spValue,
                                       callsiteIdFor(call));
        }
      }
    }
    llvm::Function *callee = call.getCalledFunction();
    // 需要调用前值的 range 分三类：
    // 1) callee 可能读的位（内部函数按 facts 的 MayUseEntry；这是实参值本身，
    //    不生成就会丢掉"寄存器传参"这个语义）；
    // 2) 已知外部原型的输入槽；
    // 3) 未知外部 / 间接 / vararg 调用的 ABI 候选输入槽（证据采集）。
    std::set<RegisterRangeKey> wanted;
    // Phase 1 推断出的 vararg 尾巴槽所覆盖的 range：其 call_in 会挂
    // !notdec.vararg_forwarded_entry，供 Phase 2/3 与未触碰入口寄存器区分。
    std::set<RegisterRangeKey> varargTailRanges;
    auto addUnitRanges = [&](const RegisterUnit &unit, uint64_t offset,
                             uint32_t width, bool useMayUseEntry,
                             std::set<RegisterRangeKey> *recorded = nullptr) {
      if (width == 0) {
        return;
      }
      auto coverage = plannedRangesCovering(unit.Global, offset, width);
      llvm::SmallVector<RegisterRangeKey, 4> ranges(coverage.begin(),
                                                    coverage.end());
      if (ranges.empty()) {
        // PlannedRanges 可能比请求的槽位更粗（例如 32 位零扩展写合并成
        // [0:64)，或 32 位写切出 [0:32)+[32:64) 而没有 bit 8 边界）。
        // 精确拼接失败时回退收集所有与槽位重叠的分段，由下游
        // assembleRange 从宽分段中切出所需的低位宽。
        auto plannedIt = PlannedRanges.find(unit.Global);
        if (plannedIt != PlannedRanges.end()) {
          const uint64_t end = offset + width;
          for (const RegisterRangeKey &range : plannedIt->second) {
            if (range.BitOffset < end &&
                offset < range.BitOffset + range.BitWidth) {
              ranges.push_back(range);
            }
          }
        }
      }
      if (ranges.empty() && offset == 0 && width == registerBitWidth(unit)) {
        auto fullWidthRanges =
            plannedRangesCovering(unit.Global, 0, registerBitWidth(unit));
        ranges.assign(fullWidthRanges.begin(), fullWidthRanges.end());
      }
      for (const RegisterRangeKey &range : ranges) {
        if (useMayUseEntry && callee != nullptr && !callee->isDeclaration()) {
          auto fnIt = SummaryFacts.find(callee);
          if (fnIt == SummaryFacts.end()) {
            return;
          }
          auto regIt = fnIt->second.Registers.find(unit.Name);
          if (regIt == fnIt->second.Registers.end()) {
            return;
          }
          unsigned fullWidth = registerBitWidth(unit);
          llvm::APInt mask =
              regIt->second.MayUseEntryMask.zextOrTrunc(fullWidth);
          llvm::APInt rangeMask =
              llvm::APInt::getLowBitsSet(fullWidth, range.BitWidth)
                  .shl(range.BitOffset)
                  .zextOrTrunc(fullWidth);
          if ((mask & rangeMask).isZero()) {
            // 这一段被调函数不读：跳过这一段，不要放弃后面更高位的段
            // （否则 [0:8) 没读就连带 [8:16) 的实参通道也丢了）。
            continue;
          }
        }
        wanted.insert(range);
        if (recorded != nullptr) {
          recorded->insert(range);
        }
      }
    };

    const NativeExternalCallShape *shape = nullptr;
    if (SignatureState.LocalExternalCallsiteShapes != nullptr) {
      auto callsiteIt =
          SignatureState.LocalExternalCallsiteShapes->find(&call);
      if (callsiteIt != SignatureState.LocalExternalCallsiteShapes->end()) {
        shape = &callsiteIt->second;
      }
    }
    if (shape == nullptr && callee != nullptr &&
        SignatureState.LocalExternalShapes != nullptr) {
      auto shapeIt =
          SignatureState.LocalExternalShapes->find(callee->getName().str());
      if (shapeIt != SignatureState.LocalExternalShapes->end()) {
        shape = &shapeIt->second;
      }
    }

    // 间接调用：只用逐调用点推断出的输入槽。空列表表示 0 参，必须吃掉这个
    // 分支，不能落回 LocalEvidenceSlots（那会把 14 个 ABI 槽全部变成 call_in）。
    const std::vector<NativeRegisterCallInputSlot> *indirectInputs = nullptr;
    if (callee == nullptr) {
      auto indirectIt = SignatureState.IndirectCallInputs.find(&call);
      if (indirectIt != SignatureState.IndirectCallInputs.end()) {
        indirectInputs = &indirectIt->second;
      }
    }

    const bool internalVarArg =
        callee != nullptr && !callee->isDeclaration() &&
        isNativeVarArgFunction(*callee);
    if (internalVarArg) {
      // 内部 vararg 调用点不能盲发全部 14 个 ABI 证据槽：固定形参按 callee
      // 的 MayUseEntryMask 收集；`...` 尾巴按旧路径的逐调用点证据
      // （InternalVarArgCallsites）收窄，浮点尾巴还受 AL（SseVarArgCount）
      // 约束。两条通道分开，固定通道后续不受 clobber 过滤。
      std::set<llvm::GlobalVariable *> fixedUnits;
      auto fnIt = SummaryFacts.find(callee);
      if (fnIt != SummaryFacts.end()) {
        // 固定形参必须是 ABI 输入序列的连续前缀：vararg 函数的固定参数仍
        // 按 SysV 顺序占寄存器。只按 MayUseEntryMask 逐个收集会把 R9/RAX/DF
        // 这类“零散被读位”也算成固定通道；接口重建的 shape 只收连续前缀，
        // 这些孤立的 call_in 随后会被 appendVarArgTails 误当成 `...` 尾巴。
        auto addFixedPrefix = [&](const auto &abiSlots) {
          for (const AbiFacts::RegisterSlot &regSlot : abiSlots) {
            const RegisterUnit *unit = unitForName(regSlot.UnitName);
            if (unit == nullptr ||
                Options.IgnoredRegisters.count(unit->Name) != 0 ||
                isSegmentBaseUnit(unit->Name) ||
                isX87StackRegisterName(unit->Name)) {
              break;
            }
            auto regIt = fnIt->second.Registers.find(unit->Name);
            if (regIt == fnIt->second.Registers.end() ||
                regIt->second.MayUseEntryMask.isZero()) {
              break;
            }
            fixedUnits.insert(unit->Global);
            addUnitRanges(*unit, 0, registerBitWidth(*unit), true);
          }
        };
        addFixedPrefix(Abi.IntegerInputsInOrder);
        addFixedPrefix(Abi.FloatInputsInOrder);
      }

      auto infoIt = SignatureState.InternalVarArgCallsites.find(&call);
      if (infoIt != SignatureState.InternalVarArgCallsites.end()) {
        const NativeRegisterExternalCallsite &evidence =
            infoIt->second.Evidence;
        std::vector<NativeRegisterCallsiteSlotEvidence> integerSlots;
        std::vector<NativeRegisterCallsiteSlotEvidence> floatSlots;
        for (NativeRegisterCallsiteSlotEvidence slot : evidence.Slots) {
          if (slot.Kind != NativeRegisterCallInputSlotKind::Register) {
            continue;
          }
          const RegisterUnit *unit = unitForName(slot.UnitName);
          if (unit == nullptr || fixedUnits.count(unit->Global) != 0) {
            continue;
          }
          if (slot.Float) {
            slot.Index = floatSlots.size();
            floatSlots.push_back(std::move(slot));
          } else {
            slot.Index = integerSlots.size();
            integerSlots.push_back(std::move(slot));
          }
        }

        const unsigned integerCount = localDefinitionPrefix(integerSlots);
        for (unsigned index = 0; index < integerCount; ++index) {
          const RegisterUnit *unit =
              unitForName(integerSlots[index].UnitName);
          if (unit != nullptr && fixedUnits.count(unit->Global) == 0) {
            addUnitRanges(*unit, 0, registerBitWidth(*unit), false);
          }
        }

        auto addFloatTail =
            [&](const NativeRegisterCallsiteSlotEvidence &slot) {
              const RegisterUnit *unit = unitForName(slot.UnitName);
              if (unit == nullptr || fixedUnits.count(unit->Global) != 0) {
                return;
              }
              // 按真实 ABI 位宽收窄（AL=1 的 ZMM0 只读 [0:64)，不能发整宽
              // i512 call_in 把 ZMM 低位的 512 位读膨胀拉回来）。
              NativeRegisterCallInputSlot input = callInputSlot(slot);
              addUnitRanges(*unit, input.OffsetBits, input.SizeBits, false);
            };

        const std::optional<unsigned> &sseVarArgs =
            infoIt->second.SseVarArgCount;
        if (sseVarArgs.has_value()) {
          // 与 appendNarrowedInternalVarArgSlots 完全一致：AL 给出浮点尾巴
          // 个数，只取连续的 LocalDefinition 浮点槽；AL=0 时一个都不取。
          const unsigned wanted =
              std::min<unsigned>(*sseVarArgs, floatSlots.size());
          unsigned added = 0;
          for (const NativeRegisterCallsiteSlotEvidence &slot : floatSlots) {
            if (added >= wanted ||
                slot.Origin !=
                    NativeRegisterCallsiteValueOrigin::LocalDefinition) {
              break;
            }
            addFloatTail(slot);
            ++added;
          }
        } else {
          const unsigned floatCount = localDefinitionPrefix(floatSlots);
          for (unsigned index = 0; index < floatCount; ++index) {
            addFloatTail(floatSlots[index]);
          }
        }
      } else {
        if (SignatureState.DeferCallsiteEvidenceInference) {
          // V7 单引擎：builder 在调用点证据推断之前运行。除固定前缀外，
          // 对所有 ABI 证据寄存器槽发候选 call_in，稍后由证据提取器精确
          // 分类并由 pruneUnselectedLocalCallIns 裁剪。
          for (const NativeRegisterCallInputSlot &slot :
               SignatureState.LocalEvidenceSlots) {
            if (slot.Kind != NativeRegisterCallInputSlotKind::Register) {
              continue;
            }
            const RegisterUnit *unit = unitForName(slot.UnitName);
            if (unit == nullptr ||
                Options.IgnoredRegisters.count(unit->Name) != 0 ||
                isSegmentBaseUnit(unit->Name) ||
                isX87StackRegisterName(unit->Name) ||
                fixedUnits.count(unit->Global) != 0) {
              continue;
            }
            addUnitRanges(*unit, slot.OffsetBits, slot.SizeBits, false);
          }
        } else {
          // 没有 preSummary 证据（例如直接跑在手写测试 IR 上）：只对调用点
          // 已经是本地定义值的 ABI 输入槽发 call_in。未触碰的入口值不是实参，
          // 绝不能把 ZMM0..7 全变成 call_in。
          for (const NativeRegisterCallInputSlot &slot :
               SignatureState.LocalEvidenceSlots) {
            if (slot.Kind != NativeRegisterCallInputSlotKind::Register) {
              continue;
            }
            const RegisterUnit *unit = unitForName(slot.UnitName);
            if (unit == nullptr ||
                Options.IgnoredRegisters.count(unit->Name) != 0 ||
                isSegmentBaseUnit(unit->Name) ||
                isX87StackRegisterName(unit->Name)) {
              continue;
            }
            auto coverage = plannedRangesCovering(
                unit->Global, slot.OffsetBits, slot.SizeBits);
            llvm::SmallVector<RegisterRangeKey, 4> ranges(coverage.begin(),
                                                          coverage.end());
            if (ranges.empty()) {
              auto fullWidthRanges = plannedRangesCovering(
                  unit->Global, 0, registerBitWidth(*unit));
              ranges.assign(fullWidthRanges.begin(), fullWidthRanges.end());
            }
            for (const RegisterRangeKey &range : ranges) {
              llvm::Value *value =
                  localRangeValueAtCall(*block, range, call);
              if (value != nullptr && isLocallyDefinedValue(value)) {
                wanted.insert(range);
              }
            }
          }
        }
      }
    } else if (indirectInputs != nullptr) {
      for (const NativeRegisterCallInputSlot &slot : *indirectInputs) {
        if (slot.Kind != NativeRegisterCallInputSlotKind::Register) {
          continue;
        }
        const RegisterUnit *unit = unitForName(slot.UnitName);
        if (unit != nullptr) {
          addUnitRanges(*unit, slot.OffsetBits, slot.SizeBits, false);
        }
      }
    } else if (shape != nullptr) {
      // 只物化推断出的实参槽。VarArgInputs 是“候选尾巴”，其中大量槽是
      // 根本没被触碰的入口寄存器（FUN_4750: open(path, 0) 的 RDX）；把它们
      // 全变成 call_in 会被下游误当成第 3 个变参。
      // inferExternalCallShapes 把逐调用点已接受为 vararg 尾巴的槽记在
      // !notdec.vararg_tail_inputs 上（Phase 1 内部交接 metadata）：
      // 只有这些槽的 call_in 需要携带 !notdec.vararg_forwarded_entry，
      // 让 Phase 2/3 不再用查不到来源证据的 isNativeLocalDefinitionValue
      // 二次误删（入口值经 callee-saved 转发后就是同寄存器 entry）。
      struct VarArgTailSlotKey {
        std::string UnitName;
        uint64_t OffsetBits = 0;
        uint32_t SizeBits = 0;
        bool Float = false;
      };
      std::vector<VarArgTailSlotKey> acceptedTailSlots;
      if (shape->VarArg) {
        if (llvm::MDNode *node =
                call.getMetadata("notdec.vararg_tail_inputs")) {
          for (const llvm::MDOperand &operand : node->operands()) {
            auto *text = llvm::dyn_cast_or_null<llvm::MDString>(operand.get());
            if (text == nullptr) {
              continue;
            }
            llvm::SmallVector<llvm::StringRef, 4> fields;
            text->getString().split(fields, ',');
            if (fields.size() != 4) {
              continue;
            }
            VarArgTailSlotKey key;
            key.UnitName = fields[0].str();
            if (fields[1].getAsInteger(10, key.OffsetBits) ||
                fields[2].getAsInteger(10, key.SizeBits)) {
              continue;
            }
            key.Float = fields[3] == "1";
            acceptedTailSlots.push_back(std::move(key));
          }
        }
      }
      auto isAcceptedTailSlot =
          [&](const NativeRegisterCallInputSlot &slot) {
            for (const VarArgTailSlotKey &key : acceptedTailSlots) {
              if (key.UnitName == slot.UnitName &&
                  key.OffsetBits == slot.OffsetBits &&
                  key.SizeBits == slot.SizeBits && key.Float == slot.Float) {
                return true;
              }
            }
            return false;
          };
      for (const NativeRegisterCallInputSlot &slot : shape->Inputs) {
        if (slot.Kind != NativeRegisterCallInputSlotKind::Register) {
          continue;
        }
        const RegisterUnit *unit = unitForName(slot.UnitName);
        if (unit != nullptr) {
          const bool acceptedTail =
              shape->VarArg && isAcceptedTailSlot(slot);
          addUnitRanges(*unit, slot.OffsetBits, slot.SizeBits, false,
                        acceptedTail ? &varargTailRanges : nullptr);
        }
      }
      if (SignatureState.DeferCallsiteEvidenceInference && shape->VarArg) {
        // V7 单引擎：已知外部 vararg 的精确尾巴尚未推断，先发全部候选槽。
        for (const NativeRegisterCallInputSlot &slot : shape->VarArgInputs) {
          if (slot.Kind != NativeRegisterCallInputSlotKind::Register) {
            continue;
          }
          const RegisterUnit *unit = unitForName(slot.UnitName);
          if (unit != nullptr) {
            addUnitRanges(*unit, slot.OffsetBits, slot.SizeBits, false);
          }
        }
      }
    } else if (callee != nullptr && !callee->isDeclaration() &&
               SummaryFacts.count(callee) != 0 &&
               !isNativeVarArgFunction(*callee)) {
      // 内部函数：按 callee 的入口读事实收集，覆盖"寄存器传参"。
      for (const RegisterUnit *unitPtr :
           unitsInCreationOrder(*Function.getParent(), Units)) {
        const RegisterUnit &unit = *unitPtr;
        if (Options.IgnoredRegisters.count(unit.Name) != 0 ||
            isSegmentBaseUnit(unit.Name) || isX87StackRegisterName(unit.Name)) {
          continue;
        }
        addUnitRanges(unit, 0, registerBitWidth(unit), true);
      }
    } else {
      for (const NativeRegisterCallInputSlot &slot :
           SignatureState.LocalEvidenceSlots) {
        if (slot.Kind != NativeRegisterCallInputSlotKind::Register) {
          continue;
        }
        const RegisterUnit *unit = unitForName(slot.UnitName);
        if (unit == nullptr) {
          continue;
        }
        if (Options.IgnoredRegisters.count(unit->Name) != 0 ||
            isX87StackRegisterName(unit->Name)) {
          continue;
        }
        addUnitRanges(*unit, slot.OffsetBits, slot.SizeBits, false);
      }
    }

    std::vector<RegisterRangeKey> orderedWanted(wanted.begin(), wanted.end());
    std::sort(orderedWanted.begin(), orderedWanted.end(),
              [&](const RegisterRangeKey &lhs,
                  const RegisterRangeKey &rhs) {
                return rangeKeyLessByCreation(lhs, rhs, UnitCreationRanks);
              });
    for (const RegisterRangeKey &range : orderedWanted) {
      if (!EmittedCallEvidence
               .insert(CallRangeEvidenceKey{&call, range})
               .second) {
        continue;
      }
      llvm::Value *value = localRangeValueAtCall(*block, range, call);
      if (value == nullptr) {
        continue;
      }
      const RegisterUnit *unit = unitForRange(range);
      if (unit == nullptr) {
        continue;
      }
      // 调用前值本身就是"上一次调用弄脏的"：旧证据分类是 CallClobber/Mixed，
      // 不是实参候选。不为它物化整条 call_out 链（否则 loop 里的外部调用会
      // 把每个 ABI 输入槽的链都拉出来）。
      // 例外：内部 callee 的入口读位和外部声明的固定输入槽都是**真实实参**，
      // 值即使来自上一次调用也必须传下去，否则调用点的参数通道丢失（Phase 3
      // 只能落寄存器读）。
      bool internalArgumentChannel =
          callee != nullptr && !callee->isDeclaration() &&
          SummaryFacts.count(callee) != 0 &&
          (!isNativeVarArgFunction(*callee) ||
           isInternalFixedArgumentRange(callee, range.Global,
                                        range.BitOffset, range.BitWidth));
      bool externalFixedArgumentChannel = isExternalFixedArgumentChannel(
          &call, range.Global, range.BitOffset, range.BitWidth);
      // 间接调用的输入槽已是逐调用点确认要物化的实参，和
      // pruneClobberDerivedCallEvidence 的 isIndirectArgumentChannel 保持一致：
      // 即使值混有上一次调用的高位，也不能在这里丢掉整个实参通道。
      bool indirectArgumentChannel = indirectInputs != nullptr;
      if (!internalArgumentChannel && !externalFixedArgumentChannel &&
          !indirectArgumentChannel &&
          !SignatureState.DeferCallsiteEvidenceInference &&
          isCallClobberDerived(value, unit->Global)) {
        continue;
      }
      llvm::IRBuilder<> builder(&call);
      llvm::CallInst *node = createNativeRegisterBoundary(
          builder, NativeRegisterBoundaryKind::CallIn, range.Global,
          rangeType(range), range.BitWidth, range.BitOffset, value,
          unit->Name + ".call_in", callsiteIdFor(call));
      if (node != nullptr) {
        if (varargTailRanges.count(range) != 0) {
          node->setMetadata("notdec.vararg_forwarded_entry",
                            llvm::MDNode::get(call.getContext(), {}));
        }
        if (LocalBoundary && isFloatWrittenRange(*block, range)) {
          node->setMetadata("notdec.register.float_write",
                            llvm::MDNode::get(call.getContext(), {}));
        }
        if (LocalBoundary &&
            SignatureState.DeferCallsiteEvidenceInference) {
          if (isExplicitWrittenRange(*block, range)) {
            node->setMetadata("notdec.register.explicit_copy",
                              llvm::MDNode::get(call.getContext(), {}));
          }
          auto consumedIt = ConsumedBeforeCall.find(&call);
          if (consumedIt != ConsumedBeforeCall.end() &&
              consumedIt->second.count(range.Global) != 0) {
            node->setMetadata("notdec.register.consumed_local",
                              llvm::MDNode::get(call.getContext(), {}));
          }
        }
      }
    }
  }

void FunctionBuilder::sweepLocalCallBoundaries() {
    if (!LocalBoundary) {
      return;
    }
    llvm::DominatorTree domTree(Function);
    for (llvm::BasicBlock &block : Function) {
      llvm::Instruction *terminator = block.getTerminator();
      if (terminator == nullptr) {
        continue;
      }
      (void)transferRangeBlockUntil(block, terminator, &domTree);
    }
  }

bool FunctionBuilder::isInternalFixedArgumentRange(
    llvm::Function *callee, llvm::GlobalVariable *global, uint64_t bitOffset,
    uint32_t bitWidth) const {
    if (callee == nullptr || callee->isDeclaration() || global == nullptr ||
        bitWidth == 0) {
      return false;
    }
    auto fnIt = SummaryFacts.find(callee);
    if (fnIt == SummaryFacts.end()) {
      return false;
    }
    auto unitIt = Units.find(global);
    if (unitIt == Units.end()) {
      return false;
    }
    unsigned fullWidth = registerBitWidth(unitIt->second);
    if (fullWidth == 0 || bitOffset + bitWidth > fullWidth) {
      return false;
    }
    auto regIt = fnIt->second.Registers.find(unitIt->second.Name);
    if (regIt == fnIt->second.Registers.end()) {
      return false;
    }
    llvm::APInt mask =
        regIt->second.MayUseEntryMask.zextOrTrunc(fullWidth);
    llvm::APInt rangeMask = llvm::APInt::getLowBitsSet(fullWidth, bitWidth)
                                .shl(bitOffset)
                                .zextOrTrunc(fullWidth);
    // 固定形参通道只要求 range 与入口读集合有交集：emitLocalCallEvidence
    // 生成固定通道时就是按这个 mask 过滤的，变参尾槽则来自未被固定单元覆盖的
    // 候选槽，不会落进这里。尾巴的 clobber 过滤仍由调用点单独处理。
    return !(mask & rangeMask).isZero();
  }

bool FunctionBuilder::isExternalFixedArgumentChannel(
    llvm::CallBase *owner, llvm::GlobalVariable *global, uint64_t bitOffset,
    uint32_t bitWidth) const {
    if (owner == nullptr || global == nullptr || bitWidth == 0) {
      return false;
    }
    const NativeExternalCallShape *shape = nullptr;
    if (SignatureState.LocalExternalCallsiteShapes != nullptr) {
      auto callsiteIt =
          SignatureState.LocalExternalCallsiteShapes->find(owner);
      if (callsiteIt != SignatureState.LocalExternalCallsiteShapes->end()) {
        shape = &callsiteIt->second;
      }
    }
    if (shape == nullptr) {
      llvm::Function *callee = owner->getCalledFunction();
      if (callee != nullptr && SignatureState.LocalExternalShapes != nullptr) {
        auto shapeIt =
            SignatureState.LocalExternalShapes->find(callee->getName().str());
        if (shapeIt != SignatureState.LocalExternalShapes->end()) {
          shape = &shapeIt->second;
        }
      }
    }
    if (shape == nullptr) {
      return false;
    }
    for (const NativeRegisterCallInputSlot &slot : shape->Inputs) {
      if (slot.Kind != NativeRegisterCallInputSlotKind::Register ||
          slot.SizeBits == 0) {
        continue;
      }
      const RegisterUnit *unit = unitForName(slot.UnitName);
      if (unit == nullptr || unit->Global != global) {
        continue;
      }
      uint64_t slotBegin = slot.OffsetBits;
      uint64_t slotEnd = slotBegin + slot.SizeBits;
      if (slotBegin <= bitOffset && bitOffset + bitWidth <= slotEnd) {
        return true;
      }
    }
    return false;
  }

llvm::CallBase *FunctionBuilder::evidenceCallsiteOwner(
    llvm::CallInst &node) const {
    std::optional<NativeRegisterBoundaryInfo> nodeInfo =
        parseNativeRegisterBoundary(node);
    // 显式调用点绑定优先：call_in 即使被优化搬到别处，也能直接找到真实 call。
    if (nodeInfo && nodeInfo->CallsiteId != 0) {
      if (llvm::CallBase *owner = callsiteOwner(nodeInfo->CallsiteId)) {
        return owner;
      }
    }
    llvm::Instruction *cursor = node.getNextNode();
    unsigned budget = 4096;
    while (cursor != nullptr && budget-- != 0) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(cursor);
      if (call == nullptr) {
        // 证据节点和调用之间可能被实参计算指令（trunc/lshr/…）隔开。
        if (cursor->isTerminator()) {
          return nullptr;
        }
        cursor = cursor->getNextNode();
        continue;
      }
      if (parseNativeRegisterBoundary(*call).has_value()) {
        cursor = call->getNextNode();
        continue;
      }
      return call;
    }
    return nullptr;
  }

bool FunctionBuilder::isInternalArgumentChannel(llvm::CallInst &node) const {
    std::optional<NativeRegisterBoundaryInfo> nodeInfo =
        parseNativeRegisterBoundary(node);
    auto isChannelFor = [&](llvm::Function *callee) {
      if (callee == nullptr || callee->isDeclaration() ||
          SummaryFacts.count(callee) == 0) {
        return false;
      }
      if (!isNativeVarArgFunction(*callee)) {
        return true;
      }
      // 内部 vararg 调用点里只有固定形参通道免受 clobber 过滤；`...` 尾巴
      // 仍按旧证据分类处理（来自上一次调用返回值就删掉）。
      return nodeInfo.has_value() &&
             isInternalFixedArgumentRange(callee, nodeInfo->Global,
                                          nodeInfo->BitOffset,
                                          nodeInfo->BitWidth);
    };
    llvm::CallBase *owner = evidenceCallsiteOwner(node);
    return owner != nullptr && isChannelFor(owner->getCalledFunction());
  }

void FunctionBuilder::pruneClobberDerivedCallEvidence() {
    if (SignatureState.DeferCallsiteEvidenceInference) {
      // V7 单引擎：候选 call_in 留给外层证据提取器分类，统一裁剪。
      return;
    }
    // 证据是在前向 transfer 过程中生成的，那时 loop header 的块入口 phi 还没
    // 补全，看不到"这个值其实来自上一次调用"。等 finalizePendingPhis 把 phi
    // 补全、simplify 之后再做一次判定：值确实是调用后状态派生的（CallClobber/
    // Mixed），就删掉证据锚点；它引出的死 phi/链由后面的 InstCombine/DCE 收掉。
    std::vector<llvm::CallInst *> toErase;
    for (llvm::Instruction &inst : llvm::instructions(Function)) {
      auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (call == nullptr) {
        continue;
      }
      std::optional<NativeRegisterBoundaryInfo> info =
          parseNativeRegisterBoundary(*call);
      if (!info || info->Kind != NativeRegisterBoundaryKind::CallIn) {
        continue;
      }
      llvm::CallBase *owner = evidenceCallsiteOwner(*call);
      if (!isInternalArgumentChannel(*call) &&
          !isExternalFixedArgumentChannel(owner, info->Global,
                                          info->BitOffset, info->BitWidth) &&
          !isIndirectArgumentChannel(Units, owner, info->Global) &&
          isCallClobberDerived(info->Value, info->Global)) {
        toErase.push_back(call);
      }
    }
    for (llvm::CallInst *call : toErase) {
      call->eraseFromParent();
    }
  }

void FunctionBuilder::handleLocalCallBoundary(llvm::CallBase &call) {
    llvm::BasicBlock *block = call.getParent();
    if (block == nullptr) {
      return;
    }
    // 第一次进入调用边界时按函数指令顺序给所有可分析调用点分配编号；之后
    // 生成的 call_in/call_out 都复用同一编号。
    if (LocalCallsiteIds.empty()) {
      assignLocalCallsiteIds();
    }
    // 先记录调用前的证据锚点（用的是调用前那一刻的状态），再记录调用后的
    // 边界链。证据锚点只对外部/间接/vararg 调用生成。
    emitLocalCallEvidence(call);
    // invoke/callbr 的调用后状态不在同一块内，局部 SSA 暂时不支持（native
    // 提升层不产生这两种指令）；保守起见保持原寄存器读，不制造边界值。
    if (llvm::isa<llvm::InvokeInst>(call) || llvm::isa<llvm::CallBrInst>(call)) {
      for (const RegisterUnit *unitPtr :
           unitsInCreationOrder(*Function.getParent(), Units)) {
        if (Options.IgnoredRegisters.count(unitPtr->Name) == 0) {
          clearBlockRangeDefs(*block, unitPtr->Global);
        }
      }
      return;
    }
    for (const RegisterUnit *unitPtr :
         unitsInCreationOrder(*Function.getParent(), Units)) {
      const RegisterUnit &unit = *unitPtr;
      if (Options.IgnoredRegisters.count(unit.Name) != 0 ||
          isSegmentBaseUnit(unit.Name) ||
          callPreservesRegisterByAbi(unit) ||
          // ST0 是 SysV x87 浮点返回输出槽，必须为它生成 call_out；
          // ST1..ST7 只是窗口内部状态，不参与 ABI。
          (isX87StackRegisterName(unit.Name) &&
           Abi.Outputs.count(unit.Name) == 0)) {
        continue;
      }
      auto ranges =
          plannedRangesCovering(unit.Global, 0, registerBitWidth(unit));
      if (ranges.empty()) {
        clearBlockRangeDefs(*block, unit.Global);
        continue;
      }
      if (isAbiBoundaryZeroRegister(unit.Name)) {
        // ABI 规定调用返回后 DF 恒为 0：不生成边界节点，直接给常量。
        for (const RegisterRangeKey &range : ranges) {
          writeSegment(call, range,
                       llvm::ConstantInt::get(rangeType(range), 0));
          fb_detail::eraseBlockRange(LocalCallChains, {block, range});
          if (LocalBoundary && HasAnyFloatWrite) {
            fb_detail::eraseBlockRange(FloatWrittenRanges, {block, range});
          }
          if (LocalBoundary &&
              SignatureState.DeferCallsiteEvidenceInference &&
              HasAnyExplicitWrite) {
            fb_detail::eraseBlockRange(ExplicitWrittenRanges, {block, range});
          }
        }
        continue;
      }
      for (const RegisterRangeKey &range : ranges) {
        if (calleeNeverWritesRange(call, range)) {
          // callee 从不写这些位：调用后值就是调用前的值，不生成节点。
          continue;
        }
        if (LocalBoundary && HasAnyFloatWrite) {
          fb_detail::eraseBlockRange(FloatWrittenRanges, {block, range});
        }
        if (LocalBoundary &&
            SignatureState.DeferCallsiteEvidenceInference &&
            HasAnyExplicitWrite) {
          fb_detail::eraseBlockRange(ExplicitWrittenRanges, {block, range});
        }
        // 只记录边界链；真正的 call_out 在有人读这个 range（或出口锚点）时
        // 才物化（见 materializeLocalCallChain）。
        PendingLocalCallChain &chain =
            fb_detail::getOrCreateBlockRange(LocalCallChains, {block, range});
        if (std::find(chain.Calls.begin(), chain.Calls.end(), &call) !=
            chain.Calls.end()) {
          continue;
        }
        if (chain.Calls.empty()) {
          chain.PreAtStart = resolve(currentSegment(*block, range, &call));
        }
        chain.Calls.push_back(&call);
        fb_detail::eraseBlockRange(CurrentDef, {block, range});
        fb_detail::eraseBlockRange(UnknownCurrentDef, {block, range});
        RangeLossCauses.erase({block, range});
      }
    }
  }

llvm::Value *FunctionBuilder::localBlockEntryValue(llvm::BasicBlock &block,
                                                   const RegisterRangeKey &range) {
    if (auto *cached =
            fb_detail::lookupBlockRange(EntryRangeValue, {&block, range})) {
      if (llvm::Value *value = resolve(*cached)) {
        return value;
      }
    }
    if (llvm::pred_empty(&block)) {
      return entryRangeInput(block, range);
    }
    // 非入口块：用一个块首占位 phi 表示块入口值。phi 的入边由
    // finalizePendingPhis 补齐（那里已经不在前向 transfer 里，允许回读本块出口），
    // 因此这里不会把本块的 transfer 位置推到调用之后。
    return ensureRangePhi(block, range);
  }

llvm::Value *FunctionBuilder::materializeLocalCallChain(
      llvm::BasicBlock &block, const RegisterRangeKey &range,
      llvm::Instruction *before) {
    PendingLocalCallChain *chainPtr =
        fb_detail::lookupBlockRange(LocalCallChains, {&block, range});
    if (chainPtr == nullptr) {
      return nullptr;
    }
    PendingLocalCallChain chain = std::move(*chainPtr);
    fb_detail::eraseBlockRange(LocalCallChains, {&block, range});
    const RegisterUnit *unit = unitForRange(range);
    if (unit == nullptr) {
      return nullptr;
    }
    llvm::Value *pre = resolve(chain.PreAtStart);
    if (pre == nullptr) {
      pre = localBlockEntryValue(block, range);
    }
    pre = resolve(pre);
    if (pre == nullptr || pre->getType() != rangeType(range)) {
      return nullptr;
    }
    for (llvm::CallBase *call : chain.Calls) {
      if (call->getParent() != &block || call->getNextNode() == nullptr) {
        return nullptr;
      }
      llvm::IRBuilder<> builder(call->getNextNode());
      llvm::CallInst *post = createNativeRegisterBoundary(
          builder, NativeRegisterBoundaryKind::CallOut, range.Global,
          rangeType(range), range.BitWidth, range.BitOffset, pre,
          unit->Name + ".call_out", callsiteIdFor(*call));
      fb_detail::setBlockRange(CurrentDef, {&block, range},
                               RangedSSAValue{post, range});
      fb_detail::eraseBlockRange(UnknownCurrentDef, {&block, range});
      RangeLossCauses.erase({&block, range});
      pre = post;
    }
    (void)before;
    return pre;
  }

void FunctionBuilder::emitLocalExitAnchors() {
    llvm::DominatorTree &domTree = localBoundaryDomTree();
    for (llvm::BasicBlock &block : Function) {
      auto *ret = llvm::dyn_cast<llvm::ReturnInst>(block.getTerminator());
      if (ret == nullptr) {
        continue;
      }
      for (const RegisterUnit *unitPtr :
           unitsInCreationOrder(*Function.getParent(), Units)) {
        const RegisterUnit &unit = *unitPtr;
        if (Options.IgnoredRegisters.count(unit.Name) != 0 ||
            isSegmentBaseUnit(unit.Name) ||
            // 与 handleLocalCallBoundary 一致：ST0 是 ABI 输出槽，内部函数
            // 返回 long double 时必须发 exit 锚点；ST1..ST7 仍跳过。
            (isX87StackRegisterName(unit.Name) &&
             Abi.Outputs.count(unit.Name) == 0) ||
            isAbiBoundaryZeroRegister(unit.Name)) {
          continue;
        }
        unsigned width = registerBitWidth(unit);
        if (width == 0) {
          continue;
        }
        llvm::APInt defined;
        auto fnIt = SummaryFacts.find(&Function);
        if (fnIt != SummaryFacts.end()) {
          auto regIt = fnIt->second.Registers.find(unit.Name);
          if (regIt != fnIt->second.Registers.end()) {
            defined = regIt->second.MayBeDefinedMask.zextOrTrunc(width);
          }
        }
        if (Options.ExitAnchorsUseLiveOut && fnIt != SummaryFacts.end()) {
          auto regIt = fnIt->second.Registers.find(unit.Name);
          if (regIt != fnIt->second.Registers.end()) {
            defined &= regIt->second.LiveOutMask.zextOrTrunc(width);
          } else {
            defined = llvm::APInt(width, 0);
          }
        }
        if (defined.getBitWidth() == 0 || defined.isZero()) {
          // 函数内完全没写过（也没有调用可能写），或者没人观察这些位：
          // 纯入口透传/死出口，不需要锚点。
          continue;
        }
        auto ranges =
            plannedRangesCovering(unit.Global, 0, width);
        for (const RegisterRangeKey &range : ranges) {
          llvm::APInt rangeMask =
              llvm::APInt::getLowBitsSet(width, range.BitWidth)
                  .shl(range.BitOffset)
                  .zextOrTrunc(width);
          if ((defined & rangeMask).isZero()) {
            continue;
          }
          llvm::Value *value = readRangeBefore(block, range, ret, domTree);
          value = resolve(value);
          if (value == nullptr || value->getType() != rangeType(range)) {
            continue;
          }
          // 纯入口值：隐式 MayBeDefined = 0 / MayBeEntry = 1，不生成锚点。
          auto entryIt = EntryRangeInputs.find(range);
          if (entryIt != EntryRangeInputs.end() && resolve(entryIt->second) == value) {
            continue;
          }
          // 出口锚点必须承载"被调函数留下的值"：call_out 的 pre 操作数里带着
          // 被调函数没写的位（through 位），不发锚点这些位就随死值删除而丢失，
          // Phase 2 只能落寄存器读（而寄存器全局里并没有这个值）。
          // 只对"纯入口值"省略（隐式 MayBeDefined=0 / MayBeEntry=1）。
          llvm::IRBuilder<> builder(ret);
          createNativeRegisterBoundary(
              builder, NativeRegisterBoundaryKind::Exit, unit.Global,
              rangeType(range), range.BitWidth, range.BitOffset, value,
              unit.Name + ".exit");
        }
      }
    }
    // Phase 1 内部的逐调用点 vararg 尾巴交接 metadata 已消费完，立即清掉
    // （call_in 上的 !notdec.vararg_forwarded_entry 继续供 Phase 2/3 使用，
    // 由 Phase 3 cleanup / call_in 擦除一并清除）。
    for (llvm::Instruction &inst : llvm::instructions(Function)) {
      if (inst.getMetadata("notdec.vararg_tail_inputs") != nullptr) {
        inst.setMetadata("notdec.vararg_tail_inputs", nullptr);
      }
    }
  }

} // namespace notdec::bin2llvm
