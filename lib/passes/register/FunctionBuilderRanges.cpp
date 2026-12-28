#include "RegisterEliminationInternal.h"

#include <cassert>

namespace notdec::bin2llvm {

// 同一基本块内的相对顺序判断：不调用 Instruction::comesBefore，避免其在
// 频繁插删指令的大基本块中触发 BasicBlock::renumberInstructions() 的 O(B)
// 重编号。双向交替步进，复杂度 O(min(dist(A, B), dist(B, end)))，与
// Instruction::comesBefore 语义严格等价。
bool sameBlockComesBefore(const llvm::Instruction *A,
                          const llvm::Instruction *B) {
  if (A == B) {
    return false;
  }
  assert(A != nullptr && B != nullptr);
  assert(A->getParent() != nullptr && A->getParent() == B->getParent());
  const bool aIsPhi = llvm::isa<llvm::PHINode>(A);
  const bool bIsPhi = llvm::isa<llvm::PHINode>(B);
  if (aIsPhi != bIsPhi) {
    return aIsPhi;
  }
  const auto end = A->getParent()->end();
  auto itA = A->getIterator();
  auto itB = B->getIterator();
  while (true) {
    ++itA;
    if (itA == end) {
      return false;
    }
    if (&*itA == B) {
      return true;
    }
    ++itB;
    if (itB == end) {
      return true;
    }
    if (&*itB == A) {
      return false;
    }
  }
}

unsigned FunctionBuilder::registerBitWidth(const RegisterUnit &unit) const {
    auto *type = llvm::dyn_cast<llvm::IntegerType>(unit.Global->getValueType());
    return type == nullptr ? 0 : type->getBitWidth();
  }

void FunctionBuilder::addRangeBoundary(llvm::GlobalVariable *global, uint64_t offset,
                        uint64_t width) {
    auto unitIt = Units.find(global);
    if (unitIt == Units.end() || width == 0) {
      return;
    }
    unsigned fullWidth = registerBitWidth(unitIt->second);
    if (fullWidth == 0 || offset > fullWidth || offset + width > fullWidth) {
      return;
    }
    std::set<uint64_t> &boundaries = RangeBoundaries[global];
    boundaries.insert(0);
    boundaries.insert(fullWidth);
    boundaries.insert(offset);
    boundaries.insert(offset + width);
  }

const RegisterUnit *FunctionBuilder::unitForName(llvm::StringRef name) const {
    for (const auto &[global, unit] : Units) {
      (void)global;
      if (unit.Name == name) {
        return &unit;
      }
    }
    return nullptr;
  }

void FunctionBuilder::addRangeBoundaryForSlot(const AbiFacts::RegisterSlot &slot) {
    const RegisterUnit *unit = unitForName(slot.UnitName);
    if (unit == nullptr) {
      return;
    }
    addRangeBoundary(unit->Global, slot.OffsetBits, slot.SizeBits);
  }

void FunctionBuilder::addRangeBoundariesForMask(llvm::GlobalVariable *global,
                                 const llvm::APInt &mask) {
    if (mask.getBitWidth() == 0 || mask.isZero()) {
      return;
    }
    auto unitIt = Units.find(global);
    if (unitIt == Units.end()) {
      return;
    }
    unsigned fullWidth = registerBitWidth(unitIt->second);
    if (fullWidth == 0) {
      return;
    }
    llvm::APInt trimmed = mask.zextOrTrunc(fullWidth);
    unsigned bit = 0;
    while (bit < fullWidth) {
      while (bit < fullWidth && !trimmed[bit]) {
        ++bit;
      }
      unsigned start = bit;
      while (bit < fullWidth && trimmed[bit]) {
        ++bit;
      }
      if (start < bit) {
        addRangeBoundary(global, start, bit - start);
      }
    }
  }

void FunctionBuilder::recordRangeEvent(llvm::GlobalVariable *global, uint64_t offset,
                        uint32_t width, RangeEventKind kind) {
    auto ranges = plannedRangesCovering(global, offset, width);
    uint64_t count = ranges.empty() ? 1 : ranges.size();
    switch (kind) {
    case RangeEventKind::Read:
      Summary.RangeReadEvents += count;
      break;
    case RangeEventKind::Write:
      Summary.RangeWriteEvents += count;
      break;
    case RangeEventKind::Clobber:
      Summary.RangeClobberEvents += count;
      break;
    }
  }

void FunctionBuilder::addAbiRangeBoundaries() {
    for (const AbiFacts::RegisterSlot &slot : Abi.IntegerInputsInOrder) {
      addRangeBoundaryForSlot(slot);
    }
    for (const AbiFacts::RegisterSlot &slot : Abi.FloatInputsInOrder) {
      addRangeBoundaryForSlot(slot);
    }
    for (const AbiFacts::RegisterSlot &slot : Abi.IntegerOutputsInOrder) {
      addRangeBoundaryForSlot(slot);
    }
    for (const AbiFacts::RegisterSlot &slot : Abi.FloatOutputsInOrder) {
      addRangeBoundaryForSlot(slot);
    }
    for (const std::string &name : Abi.KilledByCall) {
      if (const RegisterUnit *unit = unitForName(name)) {
        addRangeBoundary(unit->Global, 0, registerBitWidth(*unit));
      }
    }
    for (const std::string &name : Abi.Unaffected) {
      if (const RegisterUnit *unit = unitForName(name)) {
        addRangeBoundary(unit->Global, 0, registerBitWidth(*unit));
      }
    }
  }

void FunctionBuilder::addSummaryLiveOutRangeBoundaries() {
    auto factsIt = SummaryFacts.find(&Function);
    if (factsIt == SummaryFacts.end()) {
      return;
    }
    for (const auto &[global, unit] : Units) {
      auto regIt = factsIt->second.Registers.find(unit.Name);
      if (regIt == factsIt->second.Registers.end()) {
        continue;
      }
      // Scalar registers (<=64 bits) do not need sub-register range boundaries
      // from entry reads: local SSA effect summary and Phase 2 liveness both
      // propagate demanded/used bits precisely through trunc/lshr on full-width
      // entry values, whereas splitting the whole function on a narrow entry
      // read forces unrelated full-width values in the same register to slice.
      if (registerBitWidth(unit) > 64) {
        addRangeBoundariesForMask(global, regIt->second.MayUseEntryMask);
      }
      addRangeBoundariesForMask(global, regIt->second.LiveOutMask);
    }
  }

void FunctionBuilder::foldLow32ZeroExtendPartialWrites() {
    for (llvm::BasicBlock &block : Function) {
      llvm::SmallDenseMap<llvm::GlobalVariable *, llvm::CallBase *, 8>
          pendingLow32;
      llvm::SmallVector<std::pair<llvm::CallBase *, llvm::CallBase *>, 8>
          pairsToFold;
      for (llvm::Instruction &inst : block) {
        if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
          RegisterAccess access = registerStore(*store, Units);
          if (access.Unit != nullptr) {
            pendingLow32.erase(access.Unit->Global);
          }
          continue;
        }
        if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
          RegisterAccess access = registerLoad(*load, Units);
          if (access.Unit != nullptr) {
            pendingLow32.erase(access.Unit->Global);
          }
          continue;
        }
        auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
        if (call == nullptr) {
          continue;
        }
        if (std::optional<NativeRegisterPartialReadInfo> partial =
                parseNativeRegisterPartialRead(*call)) {
          pendingLow32.erase(partial->Global);
          continue;
        }
        if (std::optional<NativeRegisterPartialWriteInfo> partial =
                parseNativeRegisterPartialWrite(*call)) {
          auto unitIt = Units.find(partial->Global);
          if (unitIt == Units.end() ||
              registerBitWidth(unitIt->second) != 64 ||
              partial->FullWidth != 64 || partial->WriteWidth != 32) {
            pendingLow32.erase(partial->Global);
            continue;
          }
          if (partial->BitOffset == 0) {
            pendingLow32[partial->Global] = call;
            continue;
          }
          if (partial->BitOffset == 32) {
            auto *zero = llvm::dyn_cast<llvm::ConstantInt>(partial->Value);
            auto it = pendingLow32.find(partial->Global);
            if (zero != nullptr && zero->isZero() && it != pendingLow32.end()) {
              pairsToFold.emplace_back(it->second, call);
              pendingLow32.erase(it);
              continue;
            }
          }
          pendingLow32.erase(partial->Global);
          continue;
        }
        if (isAnalyzableCall(*call)) {
          pendingLow32.clear();
        }
      }

      for (auto [loCall, hiCall] : pairsToFold) {
        std::optional<NativeRegisterPartialWriteInfo> loInfo =
            parseNativeRegisterPartialWrite(*loCall);
        if (!loInfo || loInfo->Value == nullptr ||
            !loInfo->Value->getType()->isIntegerTy(32)) {
          continue;
        }
        llvm::IRBuilder<> builder(loCall);
        llvm::Type *i64Type = llvm::Type::getInt64Ty(Function.getContext());
        llvm::Value *wide = builder.CreateZExt(loInfo->Value, i64Type);
        llvm::StoreInst *fullStore =
            builder.CreateStore(wide, loInfo->Global);
        if (llvm::MDNode *accessMd =
                loCall->getMetadata("notdec.register.access")) {
          fullStore->setMetadata("notdec.register.access", accessMd);
        }
        if (llvm::MDNode *floatMd =
                loCall->getMetadata("notdec.register.float_write")) {
          fullStore->setMetadata("notdec.register.float_write", floatMd);
        }
        loCall->eraseFromParent();
        hiCall->eraseFromParent();
      }
    }
  }

void FunctionBuilder::planRegisterRanges() {
    RangeBoundaries.clear();
    PlannedRanges.clear();
    PlannedRangeCoveringCache.clear();
    PlannedRangeCoveringStorage.clear();
    for (const auto &[global, unit] : Units) {
      unsigned fullWidth = registerBitWidth(unit);
      if (fullWidth == 0) {
        continue;
      }
      RangeBoundaries[global].insert(0);
      RangeBoundaries[global].insert(fullWidth);
    }

    for (llvm::Instruction &inst : llvm::instructions(Function)) {
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        RegisterAccess access = registerLoad(*load, Units);
        if (access.Unit != nullptr && access.IsStorageValue) {
          addRangeBoundary(access.Unit->Global, 0,
                           registerBitWidth(*access.Unit));
        }
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        RegisterAccess access = registerStore(*store, Units);
        if (access.Unit != nullptr && access.IsStorageValue) {
          addRangeBoundary(access.Unit->Global, 0,
                           registerBitWidth(*access.Unit));
        }
        continue;
      }
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr) {
        continue;
      }
      if (std::optional<NativeRegisterPartialReadInfo> partial =
              parseNativeRegisterPartialRead(*call)) {
        // Only partial writes create independent sub-register write lifetimes.
        // Scalar (<=64-bit) partial reads (such as AL/EAX checks or dead PF
        // ctpop(low8(RSP)) reads) can extract directly from a coarser range at
        // the read site without splitting PHIs/call boundaries across the whole
        // function. Keep partial-read boundaries for >64-bit vector registers
        // so scalar SSE lanes do not inflate 512-bit ZMM PHIs.
        auto unitIt = Units.find(partial->Global);
        if (unitIt != Units.end() && registerBitWidth(unitIt->second) > 64) {
          addRangeBoundary(partial->Global, partial->BitOffset,
                           partial->ReadWidth);
        }
        continue;
      }
      if (std::optional<NativeRegisterPartialWriteInfo> partial =
              parseNativeRegisterPartialWrite(*call)) {
        auto unitIt = Units.find(partial->Global);
        if (unitIt != Units.end() &&
            isX64Low32GprWrite(*partial, unitIt->second)) {
          // x86-64 writing E* clears the upper 32 bits: it is a full-width
          // write and must not introduce a fake bit-32 range boundary.
          addRangeBoundary(partial->Global, 0,
                           registerBitWidth(unitIt->second));
        } else {
          addRangeBoundary(partial->Global, partial->BitOffset,
                           partial->WriteWidth);
        }
      }
    }

    addAbiRangeBoundaries();
    addSummaryLiveOutRangeBoundaries();

    // Iterate registers in name order, not std::map<GlobalVariable*> order:
    // PlannedRanges is a vector, and the order in which its segments are later
    // materialized determines every generated value name.
    for (const RegisterUnit *unitPtr : unitsInCreationOrder(*Function.getParent(), Units)) {
      llvm::GlobalVariable *global = unitPtr->Global;
      auto boundariesIt = RangeBoundaries.find(global);
      if (boundariesIt == RangeBoundaries.end()) {
        continue;
      }
      const std::set<uint64_t> &boundaries = boundariesIt->second;
      if (boundaries.size() < 2) {
        continue;
      }
      llvm::SmallVector<RegisterRangeKey, 4> &ranges = PlannedRanges[global];
      auto previous = boundaries.begin();
      for (auto current = std::next(previous); current != boundaries.end();
           previous = current, ++current) {
        if (*current > *previous) {
          ranges.push_back(RegisterRangeKey{
              global, *previous, static_cast<uint32_t>(*current - *previous)});
        }
      }
    }

    for (const auto &[global, ranges] : PlannedRanges) {
      if (!ranges.empty()) {
        ++Summary.RangeRegistersPlanned;
        Summary.RangeSegmentsPlanned += ranges.size();
      }
    }

    for (llvm::Instruction &inst : llvm::instructions(Function)) {
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        RegisterAccess access = registerLoad(*load, Units);
        if (access.Unit != nullptr && access.IsStorageValue) {
          recordRangeEvent(access.Unit->Global, 0,
                           registerBitWidth(*access.Unit),
                           RangeEventKind::Read);
        }
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        RegisterAccess access = registerStore(*store, Units);
        if (access.Unit != nullptr && access.IsStorageValue) {
          recordRangeEvent(access.Unit->Global, 0,
                           registerBitWidth(*access.Unit),
                           RangeEventKind::Write);
        }
        continue;
      }
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr) {
        continue;
      }
      if (std::optional<NativeRegisterPartialReadInfo> partial =
              parseNativeRegisterPartialRead(*call)) {
        recordRangeEvent(partial->Global, partial->BitOffset,
                         partial->ReadWidth, RangeEventKind::Read);
        continue;
      }
      if (std::optional<NativeRegisterPartialWriteInfo> partial =
              parseNativeRegisterPartialWrite(*call)) {
        recordRangeEvent(partial->Global, partial->BitOffset,
                         partial->WriteWidth, RangeEventKind::Write);
      }
    }
  }

PlannedRangeCoveringResult
  FunctionBuilder::plannedRangesCovering(llvm::GlobalVariable *global, uint64_t offset,
                        uint32_t width) const {
    if (width == 0) {
      return {};
    }
    PlannedRangeLookupKey lookup{global, offset, width};
    if (auto cached = PlannedRangeCoveringCache.find(lookup);
        cached != PlannedRangeCoveringCache.end()) {
      const auto &stored = PlannedRangeCoveringStorage[cached->second];
      return PlannedRangeCoveringResult{
          llvm::ArrayRef<RegisterRangeKey>(stored.data(), stored.size())};
    }
    llvm::SmallVector<RegisterRangeKey, 4> result;
    auto rangesIt = PlannedRanges.find(global);
    if (rangesIt == PlannedRanges.end()) {
      PlannedRangeCoveringCache.try_emplace(
          lookup, PlannedRangeCoveringStorage.size());
      PlannedRangeCoveringStorage.push_back(std::move(result));
      const auto &stored = PlannedRangeCoveringStorage.back();
      return PlannedRangeCoveringResult{
          llvm::ArrayRef<RegisterRangeKey>(stored.data(), stored.size())};
    }

    uint64_t cursor = offset;
    uint64_t end = offset + width;
    for (const RegisterRangeKey &range : rangesIt->second) {
      if (range.BitOffset + range.BitWidth <= cursor) {
        continue;
      }
      if (range.BitOffset != cursor || range.BitOffset >= end) {
        break;
      }
      if (range.BitOffset + range.BitWidth > end) {
        break;
      }
      result.push_back(range);
      cursor = range.BitOffset + range.BitWidth;
      if (cursor == end) {
        PlannedRangeCoveringCache.try_emplace(
            lookup, PlannedRangeCoveringStorage.size());
        PlannedRangeCoveringStorage.push_back(std::move(result));
        const auto &stored = PlannedRangeCoveringStorage.back();
        return PlannedRangeCoveringResult{
            llvm::ArrayRef<RegisterRangeKey>(stored.data(), stored.size())};
      }
    }
    result.clear();
    PlannedRangeCoveringCache.try_emplace(
        lookup, PlannedRangeCoveringStorage.size());
    PlannedRangeCoveringStorage.push_back(std::move(result));
    const auto &stored = PlannedRangeCoveringStorage.back();
    return PlannedRangeCoveringResult{
        llvm::ArrayRef<RegisterRangeKey>(stored.data(), stored.size())};
  }

llvm::SmallVector<RegisterRangeKey, 4>
FunctionBuilder::plannedRangesOverlapping(llvm::GlobalVariable *global,
                                          uint64_t offset,
                                          uint32_t width) const {
    llvm::SmallVector<RegisterRangeKey, 4> result;
    if (width == 0) {
      return result;
    }
    auto rangesIt = PlannedRanges.find(global);
    if (rangesIt == PlannedRanges.end()) {
      return result;
    }
    const uint64_t end = offset + width;
    for (const RegisterRangeKey &range : rangesIt->second) {
      if (range.BitOffset + range.BitWidth <= offset) {
        continue;
      }
      if (range.BitOffset >= end) {
        break;
      }
      if (!result.empty() &&
          result.back().BitOffset + result.back().BitWidth !=
              range.BitOffset) {
        result.clear();
        return result;
      }
      result.push_back(range);
    }
    if (result.empty() || result.front().BitOffset > offset ||
        result.back().BitOffset + result.back().BitWidth < end) {
      result.clear();
    }
    return result;
  }

bool FunctionBuilder::rangeContains(const RegisterRangeKey &outer,
                            const RegisterRangeKey &inner) {
    return outer.Global == inner.Global && outer.BitOffset <= inner.BitOffset &&
           inner.BitOffset + inner.BitWidth <= outer.BitOffset + outer.BitWidth;
  }

bool FunctionBuilder::rangeContainsAccess(const RegisterRangeKey &range,
                                  llvm::GlobalVariable *global, uint64_t offset,
                                  uint32_t width) {
    return range.Global == global && range.BitOffset <= offset &&
           offset + width <= range.BitOffset + range.BitWidth;
  }

llvm::Value *FunctionBuilder::materializeCoveredAccess(const RangedSSAValue &def,
                                        uint64_t readOffset, uint32_t readWidth,
                                        llvm::Instruction *before,
                                        llvm::Twine name) {
    llvm::Value *value = resolve(def.Value);
    if (value == nullptr || before == nullptr ||
        valueBitWidth(value) != def.CoveredRange.BitWidth ||
        !rangeContainsAccess(def.CoveredRange, def.CoveredRange.Global,
                             readOffset, readWidth)) {
      return nullptr;
    }
    if (def.CoveredRange.BitOffset == readOffset &&
        def.CoveredRange.BitWidth == readWidth) {
      return value;
    }
    return extractBitsFromIntegerValue(value, readWidth,
                                       readOffset - def.CoveredRange.BitOffset,
                                       before, name);
  }

llvm::Value *FunctionBuilder::tryCurrentCoveredAccess(llvm::GlobalVariable *global,
                                       uint64_t readOffset, uint32_t readWidth,
                                       llvm::Instruction *before,
                                       llvm::Twine name) {
    if (global == nullptr || before == nullptr || readWidth == 0 ||
        before->getParent() == nullptr) {
      return nullptr;
    }
    auto exactRanges = plannedRangesCovering(global, readOffset, readWidth);
    llvm::SmallVector<RegisterRangeKey, 4> fallbackRanges;
    llvm::ArrayRef<RegisterRangeKey> ranges(exactRanges.begin(),
                                            exactRanges.end());
    if (ranges.empty()) {
      fallbackRanges = plannedRangesOverlapping(global, readOffset, readWidth);
      ranges = fallbackRanges;
    }
    if (ranges.empty() ||
        !transferRangeBlockUntil(*before->getParent(), before)) {
      return nullptr;
    }

    const RangedSSAValue *first = nullptr;
    llvm::Value *firstValue = nullptr;
    for (const RegisterRangeKey &range : ranges) {
      const RangedSSAValue *cached =
          fb_detail::lookupBlockRange(CurrentDef, {before->getParent(), range});
      if (cached == nullptr) {
        return nullptr;
      }
      llvm::Value *value = resolve(cached->Value);
      if (value == nullptr ||
          !rangeContainsAccess(cached->CoveredRange, global, readOffset,
                               readWidth)) {
        return nullptr;
      }
      if (first == nullptr) {
        first = cached;
        firstValue = value;
        continue;
      }
      if (firstValue != value ||
          !(first->CoveredRange == cached->CoveredRange)) {
        return nullptr;
      }
    }
    return first == nullptr ? nullptr
                            : materializeCoveredAccess(*first, readOffset,
                                                       readWidth, before, name);
  }

llvm::Value *
  FunctionBuilder::tryCommonExtractSourceAccess(llvm::ArrayRef<RegisterRangeKey> ranges,
                               llvm::ArrayRef<llvm::Value *> segments,
                               uint64_t readOffset, uint32_t readWidth,
                               llvm::Instruction *before, llvm::Twine name) {
    if (ranges.empty() || ranges.size() != segments.size() ||
        before == nullptr || readWidth == 0) {
      return nullptr;
    }
    struct BitSlice {
      llvm::Value *Source = nullptr;
      uint32_t SourceWidth = 0;
      uint64_t SourceBitOffset = 0;
      uint32_t Width = 0;
    };
    auto parseSlice = [](llvm::Value *value) -> std::optional<BitSlice> {
      if (value == nullptr) {
        return std::nullopt;
      }
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(value)) {
        std::optional<NativeRegisterValueExtractInfo> extract =
            parseNativeRegisterValueExtract(*call);
        if (!extract) {
          return std::nullopt;
        }
        auto *sourceType = llvm::dyn_cast<llvm::IntegerType>(
            extract->FullValue->getType());
        auto *resultType =
            llvm::dyn_cast<llvm::IntegerType>(value->getType());
        if (sourceType == nullptr || resultType == nullptr ||
            extract->ReadWidth != resultType->getBitWidth() ||
            extract->ReadWidth == 0 ||
            extract->BitOffset + extract->ReadWidth > extract->FullWidth ||
            extract->FullWidth != sourceType->getBitWidth()) {
          return std::nullopt;
        }
        return BitSlice{extract->FullValue, extract->FullWidth,
                        extract->BitOffset, extract->ReadWidth};
      }
      auto *trunc = llvm::dyn_cast<llvm::TruncInst>(value);
      if (trunc == nullptr) {
        return std::nullopt;
      }
      auto *resultType = llvm::dyn_cast<llvm::IntegerType>(trunc->getType());
      if (resultType == nullptr || resultType->getBitWidth() == 0) {
        return std::nullopt;
      }
      unsigned width = resultType->getBitWidth();
      llvm::Value *inner = trunc->getOperand(0);
      auto *innerType = llvm::dyn_cast<llvm::IntegerType>(inner->getType());
      if (innerType == nullptr || innerType->getBitWidth() <= width) {
        return std::nullopt;
      }
      unsigned innerWidth = innerType->getBitWidth();
      uint64_t offset = 0;
      if (auto *shift = llvm::dyn_cast<llvm::BinaryOperator>(inner)) {
        if (shift->getOpcode() == llvm::Instruction::LShr) {
          auto *amount = llvm::dyn_cast<llvm::ConstantInt>(shift->getOperand(1));
          if (amount == nullptr || !amount->getValue().ult(innerWidth)) {
            return std::nullopt;
          }
          offset = amount->getValue().getZExtValue();
          if (offset + width > innerWidth) {
            return std::nullopt;
          }
          inner = shift->getOperand(0);
          innerType = llvm::dyn_cast<llvm::IntegerType>(inner->getType());
          if (innerType == nullptr ||
              innerType->getBitWidth() != innerWidth ||
              innerType->getBitWidth() <= width) {
            return std::nullopt;
          }
        }
      }
      return BitSlice{inner, innerWidth, offset, width};
    };

    llvm::Value *commonSource = nullptr;
    uint32_t commonSourceWidth = 0;
    int64_t sourceDelta = 0;
    bool hasSourceDelta = false;
    bool allConstants = true;
    llvm::APInt constantValue(readWidth, 0);
    std::vector<bool> covered(readWidth, false);
    std::vector<bool> sourceCovered(readWidth, false);
    for (auto it : llvm::enumerate(ranges)) {
      const RegisterRangeKey &range = it.value();
      if (range.BitWidth == 0 || range.BitOffset < readOffset ||
          range.BitOffset + range.BitWidth > readOffset + readWidth) {
        return nullptr;
      }
      llvm::Value *segment = resolve(segments[it.index()]);
      if (segment == nullptr) {
        return nullptr;
      }
      if (auto *constant = llvm::dyn_cast<llvm::ConstantInt>(segment)) {
        if (constant->getBitWidth() != range.BitWidth) {
          return nullptr;
        }
        for (uint32_t bit = 0; bit < range.BitWidth; ++bit) {
          unsigned outputBit =
              static_cast<unsigned>(range.BitOffset - readOffset + bit);
          if (covered[outputBit]) {
            return nullptr;
          }
          covered[outputBit] = true;
          if (constant->getValue()[bit]) {
            constantValue.setBit(outputBit);
          }
        }
        continue;
      }
      std::optional<BitSlice> slice = parseSlice(segment);
      if (!slice || slice->Width != range.BitWidth) {
        return nullptr;
      }
      llvm::Value *candidate = resolve(slice->Source);
      if (candidate == nullptr) {
        return nullptr;
      }
      auto *candidateType =
          llvm::dyn_cast<llvm::IntegerType>(candidate->getType());
      if (candidateType == nullptr ||
          candidateType->getBitWidth() != slice->SourceWidth) {
        return nullptr;
      }
      int64_t delta =
          static_cast<int64_t>(slice->SourceBitOffset) -
          static_cast<int64_t>(range.BitOffset);
      if (commonSource == nullptr) {
        commonSource = candidate;
        commonSourceWidth = slice->SourceWidth;
        sourceDelta = delta;
        hasSourceDelta = true;
      } else if (commonSource != candidate ||
                 commonSourceWidth != slice->SourceWidth ||
                 (hasSourceDelta && sourceDelta != delta)) {
        return nullptr;
      }
      for (uint32_t bit = 0; bit < range.BitWidth; ++bit) {
        unsigned outputBit =
            static_cast<unsigned>(range.BitOffset - readOffset + bit);
        if (covered[outputBit]) {
          return nullptr;
        }
        covered[outputBit] = true;
        sourceCovered[outputBit] = true;
      }
      allConstants = false;
    }
    for (bool bitCovered : covered) {
      if (!bitCovered) {
        return nullptr;
      }
    }
    if (allConstants) {
      return llvm::ConstantInt::get(
          llvm::IntegerType::get(Function.getContext(), readWidth),
          constantValue);
    }
    if (commonSource == nullptr || !hasSourceDelta) {
      return nullptr;
    }
    bool hasConstantBits = false;
    bool constantBitsAreUpperZero = true;
    for (unsigned outputBit = 0; outputBit < readWidth; ++outputBit) {
      if (!sourceCovered[outputBit]) {
        hasConstantBits = true;
        uint64_t registerBit = readOffset + outputBit;
        if (registerBit < commonSourceWidth ||
            constantValue[outputBit]) {
          constantBitsAreUpperZero = false;
        }
      }
    }
    if (!hasConstantBits) {
      int64_t sourceStart =
          static_cast<int64_t>(readOffset) + sourceDelta;
      if (sourceStart < 0 ||
          static_cast<uint64_t>(sourceStart) + readWidth >
              commonSourceWidth) {
        return nullptr;
      }
      if (sourceStart == 0 &&
          readWidth == commonSourceWidth) {
        return commonSource;
      }
      return extractBitsFromIntegerValue(
          commonSource, readWidth, static_cast<uint64_t>(sourceStart),
          before, name);
    }
    // The only mixed constant/source shape we can prove from a source alone is
    // zero-extension beyond the source width: source bits cover [readOffset,
    // sourceWidth) and every higher output bit is a constant zero.
    if (sourceDelta != 0 || !constantBitsAreUpperZero ||
        readOffset > commonSourceWidth) {
      return nullptr;
    }
    if (readOffset == 0) {
      auto *resultType =
          llvm::IntegerType::get(Function.getContext(), readWidth);
      if (resultType == commonSource->getType()) {
        return commonSource;
      }
      llvm::IRBuilder<> builder(before);
      return builder.CreateZExt(commonSource, resultType, name);
    }
    unsigned lowerWidth = commonSourceWidth - readOffset;
    if (lowerWidth == 0) {
      return llvm::ConstantInt::get(
          llvm::IntegerType::get(Function.getContext(), readWidth), 0);
    }
    llvm::Value *lower = extractBitsFromIntegerValue(
        commonSource, lowerWidth, readOffset, before, name);
    if (lower == nullptr) {
      return nullptr;
    }
    llvm::IRBuilder<> builder(before);
    return builder.CreateZExt(
        lower, llvm::IntegerType::get(Function.getContext(), readWidth), name);
  }

bool FunctionBuilder::valueDominatesUse(llvm::Value *value, llvm::Instruction *use,
                         llvm::DominatorTree &domTree) const {
    value = resolve(value);
    if (value == nullptr || use == nullptr) {
      return false;
    }
    auto *inst = llvm::dyn_cast<llvm::Instruction>(value);
    if (inst == nullptr) {
      return true;
    }
    if (inst->getParent() == nullptr || use->getParent() == nullptr) {
      return false;
    }
    if (inst->getFunction() != use->getFunction()) {
      return false;
    }
    if (inst->getParent() == use->getParent()) {
      return sameBlockComesBefore(inst, use);
    }
    return domTree.dominates(inst->getParent(), use->getParent());
  }

llvm::Value *FunctionBuilder::assembleRangeReadIfDominating(
      llvm::ArrayRef<RegisterRangeKey> ranges, uint64_t readOffset,
      uint32_t readWidth, llvm::Instruction *before, llvm::Twine name,
      llvm::DominatorTree &domTree, bool allowUnknownSegments ,
      bool entryFallback ) {
    if (ranges.empty() || before == nullptr || readWidth == 0) {
      return nullptr;
    }
    std::vector<llvm::Value *> segments;
    segments.reserve(ranges.size());
    for (const RegisterRangeKey &range : ranges) {
      llvm::Value *segment = resolve(
          readRangeBefore(*before->getParent(), range, before, domTree));
      if (entryFallback &&
          (segment == nullptr || segment->getType() != rangeType(range) ||
           !valueDominatesUse(segment, before, domTree))) {
        // 新准则（Arch2.md §13）：range 状态答不上来时退到函数入口值（寄存器读），
        // 不要直接落 unknown。入口闸门仍然生效（判为填充/junk 的位拿不到值）。
        segment = resolve(entryRangeInput(*before->getParent(), range));
      }
      if (segment == nullptr || segment->getType() != rangeType(range) ||
          !valueDominatesUse(segment, before, domTree)) {
        if (!allowUnknownSegments ||
            fb_detail::containsBlockRange(UnknownCurrentDef,
                                          {before->getParent(), range})) {
          return nullptr;
        }
        segment = attributedRangeUnknown(*before, range, ".range_unknown");
        if (segment == nullptr || segment->getType() != rangeType(range) ||
            !valueDominatesUse(segment, before, domTree)) {
          return nullptr;
        }
      }
      segments.push_back(segment);
    }

    if (ranges.size() == 1 && ranges.front().BitOffset == readOffset &&
        ranges.front().BitWidth == readWidth) {
      return segments.front();
    }

    if (llvm::Value *common = tryCommonExtractSourceAccess(
            ranges, segments, readOffset, readWidth, before,
            name + ".common_extract")) {
      return common;
    }

    auto *resultType = llvm::IntegerType::get(Function.getContext(), readWidth);
    llvm::Value *result = llvm::ConstantInt::get(resultType, 0);
    for (auto it : llvm::enumerate(ranges)) {
      const RegisterRangeKey &range = it.value();
      if (range.BitOffset < readOffset || range.BitWidth > readWidth ||
          range.BitOffset - readOffset > readWidth - range.BitWidth) {
        return nullptr;
      }
      result = insertBitsIntoInteger(
          result, segments[it.index()], range.BitWidth,
          range.BitOffset - readOffset, before, name + ".part_insert");
      if (result == nullptr) {
        return nullptr;
      }
    }
    return result;
  }

llvm::Value *
  FunctionBuilder::readAccessRangeIfDominating(llvm::GlobalVariable *global, uint64_t readOffset,
                              uint32_t readWidth, llvm::Instruction *before,
                              llvm::Twine name, llvm::DominatorTree &domTree,
                              bool allowUnknownSegments ) {
    if (llvm::Value *covered = tryCurrentCoveredAccess(
            global, readOffset, readWidth, before, name + ".covered")) {
      covered = resolve(covered);
      return covered != nullptr && valueDominatesUse(covered, before, domTree)
                 ? covered
                 : nullptr;
    }
    auto ranges = plannedRangesCovering(global, readOffset, readWidth);
    if (!ranges.empty()) {
      return assembleRangeReadIfDominating(ranges, readOffset, readWidth, before,
                                           name, domTree, allowUnknownSegments);
    }
    auto overlapping = plannedRangesOverlapping(global, readOffset, readWidth);
    if (overlapping.empty()) {
      return nullptr;
    }
    const uint64_t coverStart = overlapping.front().BitOffset;
    const uint64_t coverEnd =
        overlapping.back().BitOffset + overlapping.back().BitWidth;
    if (coverStart > readOffset || readOffset + readWidth > coverEnd ||
        coverEnd <= coverStart) {
      return nullptr;
    }
    llvm::Value *assembled = assembleRangeReadIfDominating(
        overlapping, coverStart, static_cast<uint32_t>(coverEnd - coverStart),
        before, name + ".cover", domTree, allowUnknownSegments);
    assembled = resolve(assembled);
    if (assembled == nullptr ||
        !valueDominatesUse(assembled, before, domTree)) {
      return nullptr;
    }
    if (coverStart == readOffset && coverEnd - coverStart == readWidth) {
      return assembled;
    }
    return extractBitsFromIntegerValue(assembled, readWidth,
                                       readOffset - coverStart, before, name);
  }

llvm::Value *FunctionBuilder::readFullRangeValueBefore(llvm::BasicBlock &block,
                                        const RegisterUnit &unit,
                                        llvm::Instruction *before,
                                        llvm::DominatorTree &domTree,
                                        bool allowUnknownSegments ) {
    (void)block;
    unsigned fullWidth = registerBitWidth(unit);
    llvm::Value *value = readAccessRangeIfDominating(
        unit.Global, 0, fullWidth, before,
        llvm::Twine(unit.Name) + ".full_range", domTree, allowUnknownSegments);
    value = resolve(value);
    if (value == nullptr || value->getType() != unit.Global->getValueType()) {
      return nullptr;
    }
    return value;
  }

bool FunctionBuilder::hasReplacementMetadata(const llvm::Instruction &inst) const {
    return inst.getMetadata("notdec.register.summary_ssa.replaced") != nullptr;
  }

void FunctionBuilder::removeReplacementSource(llvm::Value *target, llvm::Value *key) {
    auto sourcesIt = ReplacementSources.find(target);
    if (sourcesIt == ReplacementSources.end()) {
      return;
    }
    auto &keys = sourcesIt->second;
    keys.erase(std::remove(keys.begin(), keys.end(), key), keys.end());
    if (keys.empty()) {
      ReplacementSources.erase(sourcesIt);
    }
  }

void FunctionBuilder::recordReplacement(llvm::Value *key, llvm::Value *target) {
    auto it = Replacement.find(key);
    if (it != Replacement.end()) {
      if (it->second == target) {
        return;
      }
      removeReplacementSource(it->second, key);
      it->second = target;
    } else {
      Replacement.try_emplace(key, target);
    }
    ReplacementSources[target].push_back(key);
  }

void FunctionBuilder::forgetReplacementValue(llvm::Value *value) {
    if (auto it = Replacement.find(value); it != Replacement.end()) {
      removeReplacementSource(it->second, value);
      Replacement.erase(it);
    }
    auto sourcesIt = ReplacementSources.find(value);
    if (sourcesIt == ReplacementSources.end()) {
      return;
    }
    std::vector<llvm::Value *> keys = std::move(sourcesIt->second);
    ReplacementSources.erase(sourcesIt);
    for (llvm::Value *key : keys) {
      Replacement.erase(key);
    }
  }

void FunctionBuilder::eraseInstructionFromParent(llvm::Instruction &inst) {
    forgetReplacementValue(&inst);
    inst.eraseFromParent();
  }

void FunctionBuilder::rewritePartialReads() {
    llvm::DominatorTree domTree(Function);
    for (llvm::WeakVH &handle : PartialReads) {
      auto *call = llvm::dyn_cast_or_null<llvm::CallBase>(handle);
      if (call == nullptr) {
        continue;
      }
      if (call->getParent() == nullptr) {
        continue;
      }
      std::optional<NativeRegisterPartialReadInfo> partial =
          parseNativeRegisterPartialRead(*call);
      if (!partial) {
        continue;
      }
      auto unitIt = Units.find(partial->Global);
      if (unitIt == Units.end()) {
        continue;
      }
      llvm::Value *value = readAccessRangeIfDominating(
          partial->Global, partial->BitOffset, partial->ReadWidth, call,
          unitIt->second.Name + ".partial_range", domTree,
          /*allowUnknownSegments=*/true);
      if (value == nullptr || value->getType() != call->getType()) {
        continue;
      }
      recordReplacement(call, value);
      call->replaceAllUsesWith(value);
      call->setMetadata("notdec.register.summary_ssa.replaced",
                        markerNode("true"));
      ReplacedPartialReads.push_back(call);
      ++Summary.LoadsReplaced;
    }
  }

void FunctionBuilder::rewriteLoads() {
    for (llvm::LoadInst *load : Loads) {
      RegisterAccess access = registerLoad(*load, Units);
      bool x87WindowShift = false;
      if (access.Unit == nullptr) {
        access = registerLoad(*load, Units,
                             RegisterReadOptions{/*IncludeX87WindowShift=*/true});
        x87WindowShift = access.Unit != nullptr;
      }
      if (access.Unit == nullptr || !access.IsStorageValue) {
        continue;
      }
      llvm::Value *value = nullptr;
      if (x87WindowShift) {
        // 搬移读先只看本块（不触发 entry/phi 解析、不造 unknown）；本块没有定义时
        // 再退回完整 range 解析，让跨块的已知值（phi）也能替换掉读 global 的形态。
        value = readBlockLocalValueBefore(*load, *access.Unit);
      }
      if (value == nullptr) {
        value = readValueBefore(*load->getParent(), *access.Unit, load);
      }
      value = resolve(value);
      if (value == nullptr || value == load ||
          value->getType() != load->getType()) {
        continue;
      }
      recordReplacement(load, value);
      load->replaceAllUsesWith(value);
      load->setMetadata("notdec.register.summary_ssa.replaced",
                        markerNode("true"));
      ReplacedLoads.push_back(load);
      ++Summary.LoadsReplaced;
    }
  }

void FunctionBuilder::removeDeadPartialReads() {
    // 候选按记录顺序（IR 扫描顺序）遍历，而不是 SmallPtrSet 的指针顺序：
    // 删除一条读会让它的操作数变死，不同删除顺序会留下不同的死链，最终只
    // 表现为编号和 IR 字节漂移。
    llvm::SmallPtrSet<llvm::CallBase *, 16> seen;
    std::vector<llvm::CallBase *> candidates;
    auto appendCandidate = [&](llvm::WeakVH &handle) {
      auto *call = llvm::dyn_cast_or_null<llvm::CallBase>(handle);
      if (call != nullptr && seen.insert(call).second) {
        candidates.push_back(call);
      }
    };
    for (llvm::WeakVH &handle : ReplacedPartialReads) {
      appendCandidate(handle);
    }
    for (llvm::WeakVH &handle : PartialReads) {
      appendCandidate(handle);
    }
    for (llvm::CallBase *call : candidates) {
      if (call->getParent() == nullptr || !call->use_empty()) {
        continue;
      }
      eraseInstructionFromParent(*call);
      ++Summary.DeadLoadsRemoved;
    }
  }

void FunctionBuilder::removeDeadFoldedZeroXors() {
    for (llvm::WeakVH &handle : FoldedZeroXors) {
      auto *op = llvm::dyn_cast_or_null<llvm::BinaryOperator>(handle);
      if (op == nullptr) {
        continue;
      }
      if (op->getParent() == nullptr || !op->use_empty()) {
        continue;
      }
      eraseInstructionFromParent(*op);
    }
    FoldedZeroXors.clear();
  }

void FunctionBuilder::removeDeadEntryReads() {
    std::vector<llvm::Instruction *> deadReads;
    for (llvm::Instruction &inst : llvm::instructions(Function)) {
      if (!inst.use_empty()) {
        continue;
      }
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        if (load->getMetadata("notdec.register.summary_ssa.entry") != nullptr) {
          deadReads.push_back(load);
        }
        continue;
      }
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr ||
          call->getMetadata("notdec.register.summary_ssa.range_entry") ==
              nullptr ||
          !parseNativeRegisterPartialRead(*call)) {
        continue;
      }
      deadReads.push_back(call);
    }

    for (llvm::Instruction *inst : deadReads) {
      if (inst->getParent() == nullptr || !inst->use_empty()) {
        continue;
      }
      eraseInstructionFromParent(*inst);
      ++Summary.DeadLoadsRemoved;
    }
  }

void FunctionBuilder::foldDuplicatePartialReadXors() {
    std::vector<llvm::BinaryOperator *> zeroXors;

    for (llvm::Instruction &inst : llvm::instructions(Function)) {
      auto *op = llvm::dyn_cast<llvm::BinaryOperator>(&inst);
      if (op == nullptr || op->getOpcode() != llvm::Instruction::Xor) {
        continue;
      }

      auto *lhs = llvm::dyn_cast<llvm::CallBase>(op->getOperand(0));
      auto *rhs = llvm::dyn_cast<llvm::CallBase>(op->getOperand(1));
      if (lhs == nullptr || rhs == nullptr || lhs == rhs ||
          lhs->getParent() != rhs->getParent() ||
          lhs->getParent() != op->getParent()) {
        continue;
      }

      std::optional<NativeRegisterPartialReadInfo> lhsRead =
          parseNativeRegisterPartialRead(*lhs);
      std::optional<NativeRegisterPartialReadInfo> rhsRead =
          parseNativeRegisterPartialRead(*rhs);
      if (!samePartialReadRange(lhsRead, rhsRead) ||
          hasInterveningWriteToPartialReadRange(*lhs, *rhs, *lhsRead)) {
        continue;
      }

      zeroXors.push_back(op);
    }

    for (llvm::BinaryOperator *op : zeroXors) {
      if (op->getParent() == nullptr) {
        continue;
      }
      auto *zero = llvm::ConstantInt::get(op->getType(), 0);
      recordReplacement(op, zero);
      op->replaceAllUsesWith(zero);
      FoldedZeroXors.push_back(op);
      ++Summary.LoadsReplaced;
    }
  }

bool FunctionBuilder::samePartialReadRange(
      const std::optional<NativeRegisterPartialReadInfo> &lhs,
      const std::optional<NativeRegisterPartialReadInfo> &rhs) {
    return lhs && rhs && lhs->Global == rhs->Global &&
           lhs->FullWidth == rhs->FullWidth &&
           lhs->ReadWidth == rhs->ReadWidth && lhs->BitOffset == rhs->BitOffset;
  }

bool FunctionBuilder::hasInterveningWriteToPartialReadRange(
      llvm::CallBase &first, llvm::CallBase &second,
      const NativeRegisterPartialReadInfo &read) const {
    bool afterFirst = false;
    uint64_t readEnd = read.BitOffset + read.ReadWidth;
    for (llvm::Instruction &inst : *first.getParent()) {
      if (&inst == &first) {
        afterFirst = true;
        continue;
      }
      if (&inst == &second) {
        return false;
      }
      if (!afterFirst) {
        continue;
      }

      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        RegisterAccess access = registerStore(*store, Units);
        if (access.Unit != nullptr && access.Unit->Global == read.Global &&
            access.IsStorageValue) {
          return true;
        }
        continue;
      }

      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr) {
        continue;
      }
      if (parseNativeRegisterPartialRead(*call)) {
        continue;
      }
      if (std::optional<NativeRegisterPartialWriteInfo> write =
              parseNativeRegisterPartialWrite(*call)) {
        uint64_t writeEnd = write->BitOffset + write->WriteWidth;
        if (write->Global == read.Global && read.BitOffset < writeEnd &&
            write->BitOffset < readEnd) {
          return true;
        }
        continue;
      }
      if (isAnalyzableCall(*call)) {
        return true;
      }
    }
    return true;
  }

void FunctionBuilder::removeDeadReplacedLoads() {
    for (llvm::WeakVH &handle : ReplacedLoads) {
      auto *load = llvm::dyn_cast_or_null<llvm::LoadInst>(handle);
      if (load == nullptr) {
        continue;
      }
      if (load->getParent() == nullptr || !load->use_empty()) {
        continue;
      }
      eraseInstructionFromParent(*load);
      ++Summary.DeadLoadsRemoved;
    }
  }

void FunctionBuilder::removeDeadStoresByLiveness() {
    std::map<llvm::BasicBlock *, LiveRegisterRanges> liveIn;
    std::map<llvm::BasicBlock *, LiveRegisterRanges> liveOut;
    std::vector<llvm::BasicBlock *> blocks;
    for (llvm::BasicBlock &block : Function) {
      blocks.push_back(&block);
    }

    bool changed = true;
    while (changed) {
      changed = false;
      for (auto blockIt = blocks.rbegin(); blockIt != blocks.rend();
           ++blockIt) {
        llvm::BasicBlock &block = **blockIt;
        LiveRegisterRanges out;
        for (llvm::BasicBlock *succ : llvm::successors(&block)) {
          auto succLive = liveIn.find(succ);
          if (succLive != liveIn.end()) {
            out.insert(succLive->second.begin(), succLive->second.end());
          }
        }
        // 局部 SSA 的出口状态已经由 notdec.reg.exit 锚点显式承载，寄存器
        // store 不再需要因出口而保持活跃。
        LiveRegisterRanges in = transferBlockLiveness(block, out);
        changed |= liveOut[&block] != out || liveIn[&block] != in;
        liveOut[&block] = std::move(out);
        liveIn[&block] = std::move(in);
      }
    }

    for (llvm::BasicBlock &block : Function) {
      auto outIt = liveOut.find(&block);
      LiveRegisterRanges live =
          outIt == liveOut.end() ? LiveRegisterRanges{} : outIt->second;
      eraseDeadStoresInBlock(block, live);
    }
  }

LiveRegisterRanges FunctionBuilder::transferBlockLiveness(llvm::BasicBlock &block,
                                           LiveRegisterRanges live) {
    for (auto it = block.rbegin(); it != block.rend(); ++it) {
      llvm::Instruction &inst = *it;
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        transferStoreLiveness(*store, live);
        continue;
      }
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        transferLoadLiveness(*load, live);
        continue;
      }
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
        if (transferPartialReadLiveness(*call, live)) {
          continue;
        }
        if (transferPartialWriteLiveness(*call, live)) {
          continue;
        }
        continue;
      }
    }
    return live;
  }

void FunctionBuilder::eraseDeadStoresInBlock(llvm::BasicBlock &block,
                              LiveRegisterRanges live) {
    std::vector<llvm::StoreInst *> deadStores;
    std::vector<llvm::CallBase *> deadPartialWrites;
    for (auto it = block.rbegin(); it != block.rend(); ++it) {
      llvm::Instruction &inst = *it;
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        RegisterAccess access = registerStore(*store, Units);
        if (access.Unit != nullptr && access.IsStorageValue &&
            !hasLiveWriteRange(live, *access.Unit)) {
          deadStores.push_back(store);
        }
        transferStoreLiveness(*store, live);
        continue;
      }
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        transferLoadLiveness(*load, live);
        continue;
      }
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
        if (transferPartialReadLiveness(*call, live)) {
          continue;
        }
        if (std::optional<NativeRegisterPartialWriteInfo> partial =
                parseNativeRegisterPartialWrite(*call)) {
          if (Units.count(partial->Global) != 0 &&
              !hasLivePartialRange(live, partial->Global, partial->BitOffset,
                                   partial->WriteWidth)) {
            deadPartialWrites.push_back(call);
          }
          transferPartialWriteLiveness(*call, live);
          continue;
        }
        continue;
      }
    }
    for (llvm::StoreInst *store : deadStores) {
      eraseInstructionFromParent(*store);
      ++Summary.DeadStoresRemoved;
    }
    for (llvm::CallBase *call : deadPartialWrites) {
      eraseDeadPartialWriteCall(call);
    }
  }

void FunctionBuilder::transferStoreLiveness(llvm::StoreInst &store,
                             LiveRegisterRanges &live) const {
    RegisterAccess access = registerStore(store, Units);
    if (access.Unit != nullptr && access.IsStorageValue) {
      eraseGlobalRanges(live, access.Unit->Global);
    }
  }

void FunctionBuilder::transferLoadLiveness(llvm::LoadInst &load,
                            LiveRegisterRanges &live) const {
    RegisterAccess access = registerLoad(load, Units);
    if (access.Unit != nullptr && access.IsStorageValue) {
      // Entry/replaced loads are scaffolding.  Only still-raw register loads
      // should keep earlier register stores live.
      if (load.getMetadata("notdec.register.summary_ssa.entry") != nullptr ||
          hasReplacementMetadata(load)) {
        return;
      }
      insertGlobalRanges(live, access.Unit->Global);
    }
  }

bool FunctionBuilder::transferPartialReadLiveness(llvm::CallBase &call,
                                   LiveRegisterRanges &live) const {
    std::optional<NativeRegisterPartialReadInfo> partial =
        parseNativeRegisterPartialRead(call);
    if (!partial || Units.count(partial->Global) == 0) {
      return false;
    }
    if (hasReplacementMetadata(call) ||
        call.getMetadata("notdec.register.summary_ssa.range_entry") !=
            nullptr) {
      return true;
    }
    insertPartialRanges(live, partial->Global, partial->BitOffset,
                        partial->ReadWidth);
    return true;
  }

bool FunctionBuilder::transferPartialWriteLiveness(llvm::CallBase &call,
                                    LiveRegisterRanges &live) const {
    std::optional<NativeRegisterPartialWriteInfo> partial =
        parseNativeRegisterPartialWrite(call);
    if (!partial || Units.count(partial->Global) == 0) {
      return false;
    }
    // The helper defines only the written bit range.  Untouched ranges remain
    // live, but the written range itself no longer needs an earlier definition.
    erasePartialRanges(live, partial->Global, partial->BitOffset,
                       partial->WriteWidth);
    return true;
  }

} // namespace notdec::bin2llvm
