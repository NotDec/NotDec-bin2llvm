#include "RegisterEliminationInternal.h"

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
    if (!ranges.empty()) {
      live.insert(ranges.begin(), ranges.end());
      return;
    }
    auto overlapping = plannedRangesOverlapping(global, offset, width);
    if (!overlapping.empty()) {
      live.insert(overlapping.begin(), overlapping.end());
      return;
    }
    insertGlobalRanges(live, global);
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
    if (!ranges.empty()) {
      for (const RegisterRangeKey &range : ranges) {
        if (live.count(range) != 0) {
          return true;
        }
      }
      return false;
    }
    auto overlapping = plannedRangesOverlapping(global, offset, width);
    if (!overlapping.empty()) {
      for (const RegisterRangeKey &range : overlapping) {
        if (live.count(range) != 0) {
          return true;
        }
      }
      return false;
    }
    return hasLiveGlobalRange(live, global);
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
  auto recordExplicitWrite = [&]() {
    updateExplicitWrittenRange(writeInst, global, writeOffset, writeWidth,
                               true);
  };
  if (valueBitWidth(source) == writeWidth && sourceBitOffset == writeOffset) {
      if (isFloatWrite && !llvm::isa<llvm::Constant>(source)) {
        BuilderState.FloatWrittenValues.insert(source);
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
        BuilderState.FloatWrittenValues.insert(segment);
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
  if (HasAnyFloatWrite) {
    fb_detail::clearBlockRangeGlobal(FloatWrittenRanges, block, global);
  }
  if (HasAnyExplicitWrite) {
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
    if (HasAnyFloatWrite) {
      fb_detail::eraseBlockRange(FloatWrittenRanges, {&block, range});
    }
    if (HasAnyExplicitWrite) {
      fb_detail::eraseBlockRange(ExplicitWrittenRanges, {&block, range});
    }
    if (!cause.Reason.empty()) {
      RangeLossCauses[{&block, range}] = cause;
    }
}

void FunctionBuilder::resetFloatWrittenBlock(llvm::BasicBlock &block) {
  if (!HasAnyFloatWrite) {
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
  if (!HasAnyFloatWrite || global == nullptr || width == 0) {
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
  if (!HasAnyExplicitWrite) {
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
  if (!HasAnyExplicitWrite || global == nullptr || width == 0) {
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
  if (Function.empty()) {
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
    (void)domTree;
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      RegisterAccess access = registerStore(*store, Units);
      if (access.Unit != nullptr) {
        const bool isFloatWrite =
            store->getMetadata("notdec.register.float_write") != nullptr;
        if (isFloatWrite &&
            !llvm::isa<llvm::Constant>(store->getValueOperand())) {
          BuilderState.FloatWrittenValues.insert(store->getValueOperand());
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
            BuilderState.FloatWrittenValues.insert(source);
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
          BuilderState.FloatWrittenValues.insert(partial->Value);
        }
        llvm::Instruction *insertBefore = rangeWriteInsertPoint(*call, readBefore);
        if (isX64Low32GprWrite(*partial, unitIt->second)) {
          // x86-64：写 EAX/EDI 等低 32 位会清零对应 R* 的高 32 位。按整宽
          // 零扩展写处理，未写高位不保留入口值，否则 partial write 之后的高位
          // 入口读会变成假形参/寄存器读。
          unsigned fullWidth = registerBitWidth(unitIt->second);
          llvm::Value *wide = partial->Value;
          if (valueBitWidth(wide) < fullWidth) {
            llvm::IRBuilder<> builder(insertBefore);
            wide = builder.CreateZExt(wide,
                                      llvm::IntegerType::get(insertBefore->getContext(),
                                                             fullWidth));
          }
          if (isFloatWrite && !llvm::isa<llvm::Constant>(wide)) {
            BuilderState.FloatWrittenValues.insert(wide);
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
    handleLocalCallBoundary(*call);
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
    llvm::Value *rangeValue = readFullRangeValueBefore(
        block, unit, before, localBoundaryDomTree(),
        /*allowUnknownSegments=*/true);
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
        (void)completeRangePhi(*key.first, key.second, localBoundaryDomTree());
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
    if (BuilderState.DynamicSpCallsites.count(&call) != 0 &&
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
    auto addUnitRanges = [&](const RegisterUnit &unit, uint64_t offset,
                             uint32_t width, bool useMayUseEntry) {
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
      }
    };

    const NativeExternalCallShape *shape = nullptr;
    if (callee != nullptr && BuilderState.LocalExternalShapes != nullptr) {
      auto shapeIt =
          BuilderState.LocalExternalShapes->find(callee->getName().str());
      if (shapeIt != BuilderState.LocalExternalShapes->end()) {
        shape = &shapeIt->second;
      }
    }

    const bool internalVarArg =
        callee != nullptr && !callee->isDeclaration() &&
        isNativeVarArgFunction(*callee);
    if (internalVarArg) {
      // 固定形参按 callee 的 MayUseEntryMask 连续前缀收集；其余 ABI 候选槽
      // 先发出 call_in，随后由外层证据提取与精确裁剪收窄。
      std::set<llvm::GlobalVariable *> fixedUnits;
      auto fnIt = SummaryFacts.find(callee);
      if (fnIt != SummaryFacts.end()) {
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

      for (const NativeRegisterCallInputSlot &slot :
           BuilderState.LocalEvidenceSlots) {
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
    } else if (shape != nullptr) {
      for (const NativeRegisterCallInputSlot &slot : shape->Inputs) {
        if (slot.Kind != NativeRegisterCallInputSlotKind::Register) {
          continue;
        }
        const RegisterUnit *unit = unitForName(slot.UnitName);
        if (unit != nullptr) {
          addUnitRanges(*unit, slot.OffsetBits, slot.SizeBits, false);
        }
      }
      if (shape->VarArg) {
        // 已知外部 vararg 的精确尾巴随后由证据提取器推断，先发全部候选槽。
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
           BuilderState.LocalEvidenceSlots) {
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
      llvm::IRBuilder<> builder(&call);
      llvm::CallInst *node = createNativeRegisterBoundary(
          builder, NativeRegisterBoundaryKind::CallIn, range.Global,
          rangeType(range), range.BitWidth, range.BitOffset, value,
          unit->Name + ".call_in", callsiteIdFor(call));
      if (node != nullptr) {
        if (isFloatWrittenRange(*block, range)) {
          node->setMetadata("notdec.register.float_write",
                            llvm::MDNode::get(call.getContext(), {}));
        }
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

void FunctionBuilder::sweepLocalCallBoundaries() {
    llvm::DominatorTree domTree(Function);
    for (llvm::BasicBlock &block : Function) {
      llvm::Instruction *terminator = block.getTerminator();
      if (terminator == nullptr) {
        continue;
      }
      (void)transferRangeBlockUntil(block, terminator, &domTree);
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
          if (HasAnyFloatWrite) {
            fb_detail::eraseBlockRange(FloatWrittenRanges, {block, range});
          }
          if (HasAnyExplicitWrite) {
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
        if (HasAnyFloatWrite) {
          fb_detail::eraseBlockRange(FloatWrittenRanges, {block, range});
        }
        if (HasAnyExplicitWrite) {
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
