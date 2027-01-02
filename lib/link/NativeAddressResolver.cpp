#include "notdec-bin2llvm/link/NativeAddressResolver.h"

#include <iterator>
#include <limits>
#include <utility>

namespace notdec::bin2llvm {

void NativeAddressResolver::addInternalFunction(uint64_t entry,
                                                std::string llvmName,
                                                bool isRuntimeGlue) {
  InternalFunctions_[entry] = InternalFunctionEntry{std::move(llvmName),
                                                    isRuntimeGlue};
  if (isRuntimeGlue) {
    RuntimeGlueAddresses_.insert(entry);
  }
}

void NativeAddressResolver::addExternalPltStub(uint64_t stubVA,
                                               std::string llvmName) {
  ExternalPltStubs_[stubVA] = std::move(llvmName);
}

void NativeAddressResolver::addPcThunk(uint64_t entry, std::string regName) {
  PcThunks_[entry] = std::move(regName);
}

void NativeAddressResolver::addIndirectExternalFunctionSlot(
    uint64_t slotVA, std::string llvmName, bool isRelroImmutable) {
  addRelocatedSlotRange(slotVA, PointerByteSize_);
  IndirectExternalFunctionSlots_[slotVA] = std::move(llvmName);
  if (!isRelroImmutable) {
    return;
  }
  RelocatedInternalFunctionSlots_[slotVA] =
      RelocatedSlotEntry{IndirectExternalFunctionSlots_[slotVA], true};
}

void NativeAddressResolver::addRelocatedInternalFunctionSlot(
    uint64_t slotVA, std::string llvmName, bool isRelroImmutable) {
  addRelocatedSlotRange(slotVA, PointerByteSize_);
  RelocatedInternalFunctionSlots_[slotVA] =
      RelocatedSlotEntry{std::move(llvmName), isRelroImmutable};
}

void NativeAddressResolver::addCopyExternalDataSlot(uint64_t slotVA,
                                                    std::string llvmName) {
  addRelocatedSlotRange(slotVA, PointerByteSize_);
  CopyExternalDataSlots_[slotVA] = std::move(llvmName);
}

void NativeAddressResolver::addGotExternalDataSlot(uint64_t slotVA,
                                                   std::string llvmName) {
  addRelocatedSlotRange(slotVA, PointerByteSize_);
  GotExternalDataSlots_[slotVA] = std::move(llvmName);
}

void NativeAddressResolver::addReadOnlyMemorySegment(
    uint64_t startVA, std::vector<uint8_t> bytes, bool executable) {
  if (bytes.empty()) {
    return;
  }
  if (bytes.size() - 1 > std::numeric_limits<uint64_t>::max() - startVA) {
    return;
  }
  ReadOnlyMemorySegments_[startVA] =
      ReadOnlyMemorySegment{std::move(bytes), executable};
}

void NativeAddressResolver::addImmutableDataRange(uint64_t startVA,
                                                  uint64_t size) {
  if (size == 0) {
    return;
  }
  uint64_t endVA = startVA + size;
  if (endVA < startVA) {
    endVA = std::numeric_limits<uint64_t>::max();
  }
  auto it = ImmutableDataRanges_.lower_bound(startVA);
  if (it != ImmutableDataRanges_.begin()) {
    auto previous = std::prev(it);
    if (previous->second >= startVA) {
      startVA = previous->first;
      if (previous->second > endVA) {
        endVA = previous->second;
      }
      it = ImmutableDataRanges_.erase(previous);
    }
  }
  while (it != ImmutableDataRanges_.end() && it->first <= endVA) {
    if (it->second > endVA) {
      endVA = it->second;
    }
    it = ImmutableDataRanges_.erase(it);
  }
  ImmutableDataRanges_.emplace(startVA, endVA);
}

void NativeAddressResolver::addRelocatedSlotRange(uint64_t startVA,
                                                  uint64_t size) {
  if (size == 0) {
    return;
  }
  uint64_t endVA = startVA + size;
  if (endVA < startVA) {
    endVA = std::numeric_limits<uint64_t>::max();
  }
  auto it = RelocatedSlotRanges_.lower_bound(startVA);
  if (it != RelocatedSlotRanges_.begin()) {
    auto previous = std::prev(it);
    if (previous->second >= startVA) {
      startVA = previous->first;
      if (previous->second > endVA) {
        endVA = previous->second;
      }
      it = RelocatedSlotRanges_.erase(previous);
    }
  }
  while (it != RelocatedSlotRanges_.end() && it->first <= endVA) {
    if (it->second > endVA) {
      endVA = it->second;
    }
    it = RelocatedSlotRanges_.erase(it);
  }
  RelocatedSlotRanges_.emplace(startVA, endVA);
}

void NativeAddressResolver::addTextRelocationAddress(uint64_t va) {
  TextRelocationAddresses_.insert(va);
}

void NativeAddressResolver::markRuntimeGlueAddress(uint64_t va) {
  RuntimeGlueAddresses_.insert(va);
}

void NativeAddressResolver::addCxxVTableGroup(CxxVTableGroupEntry group) {
  if (group.SubTables.empty() || group.HeaderAddress == 0) {
    return;
  }
  const uint64_t wordSize = PointerByteSize_ != 0 ? PointerByteSize_ : 8;
  auto checkedAdd = [](uint64_t lhs, uint64_t rhs, uint64_t &out) {
    if (rhs > std::numeric_limits<uint64_t>::max() - lhs) {
      return false;
    }
    out = lhs + rhs;
    return true;
  };
  auto checkedMul = [](uint64_t lhs, uint64_t rhs, uint64_t &out) {
    if (lhs != 0 && rhs > std::numeric_limits<uint64_t>::max() / lhs) {
      return false;
    }
    out = lhs * rhs;
    return true;
  };
  bool hasGroupRange = false;
  uint64_t groupEnd = 0;
  if (group.TotalWordCount != 0) {
    uint64_t byteCount = 0;
    if (!checkedMul(group.TotalWordCount, wordSize, byteCount) ||
        !checkedAdd(group.HeaderAddress, byteCount, groupEnd)) {
      return;
    }
    hasGroupRange = true;
  }
  struct ValidatedSubTable {
    uint64_t Header = 0;
    uint64_t Start = 0;
    uint64_t AddressPoint = 0;
    uint64_t End = 0;
  };
  std::vector<ValidatedSubTable> shapes;
  shapes.reserve(group.SubTables.size());
  for (const CxxVTableSubTableEntry &subTable : group.SubTables) {
    uint64_t leadingBytes = 0;
    if (!checkedMul(
            static_cast<uint64_t>(subTable.LeadingOffsetWords.size()),
            wordSize, leadingBytes)) {
      return;
    }
    const uint64_t header = subTable.HeaderAddress != 0
                                ? subTable.HeaderAddress
                                : group.HeaderAddress;
    if (header < leadingBytes) {
      return;
    }
    const uint64_t start = header - leadingBytes;
    if (start < group.HeaderAddress || subTable.AddressPoint == 0) {
      return;
    }
    if (subTable.GroupStartAddress != 0 &&
        subTable.GroupStartAddress != start) {
      return;
    }
    uint64_t headerBytes = 0;
    uint64_t expectedAddressPoint = 0;
    if (!checkedMul(2, wordSize, headerBytes) ||
        !checkedAdd(header, headerBytes, expectedAddressPoint) ||
        subTable.AddressPoint != expectedAddressPoint) {
      return;
    }
    if (header < group.HeaderAddress ||
        subTable.AddressPoint < group.HeaderAddress) {
      return;
    }
    const uint64_t headerDiff = header - group.HeaderAddress;
    const uint64_t addressPointDiff =
        subTable.AddressPoint - group.HeaderAddress;
    if (headerDiff % wordSize != 0 || addressPointDiff % wordSize != 0 ||
        subTable.HeaderWordIndex != headerDiff / wordSize ||
        subTable.AddressPointWordIndex != addressPointDiff / wordSize) {
      return;
    }
    uint64_t slotBytes = 0;
    uint64_t subTableEnd = 0;
    if (!checkedMul(static_cast<uint64_t>(subTable.Slots.size()), wordSize,
                    slotBytes) ||
        !checkedAdd(subTable.AddressPoint, slotBytes, subTableEnd)) {
      return;
    }
    if (hasGroupRange && subTableEnd > groupEnd) {
      return;
    }
    shapes.push_back(
        ValidatedSubTable{header, start, subTable.AddressPoint, subTableEnd});
  }
  auto storeGroup = [&](CxxVTableGroupEntry storedGroup) {
    bool storedHasRange = false;
    uint64_t storedEnd = 0;
    if (storedGroup.TotalWordCount != 0) {
      uint64_t byteCount = 0;
      if (!checkedMul(storedGroup.TotalWordCount, wordSize, byteCount) ||
          !checkedAdd(storedGroup.HeaderAddress, byteCount, storedEnd)) {
        return;
      }
      storedHasRange = true;
    }
    const size_t groupIndex = CxxVTableGroups_.size();
    CxxVTableGroups_.push_back(std::move(storedGroup));
    const CxxVTableGroupEntry &stored = CxxVTableGroups_.back();
    for (size_t index = 0; index < stored.SubTables.size(); ++index) {
      const CxxVTableSubTableEntry &subTable = stored.SubTables[index];
      if (subTable.AddressPoint != 0) {
        CxxVTableByAddressPoint_[subTable.AddressPoint] = {groupIndex, index};
      }
    }
    if (storedHasRange) {
      addCxxVTableRange(stored.HeaderAddress, storedEnd);
      return;
    }
    // Compatibility fallback for callers that do not fill TotalWordCount:
    // derive a byte range from each subtable's header/offset words and slots.
    for (const CxxVTableSubTableEntry &subTable : stored.SubTables) {
      uint64_t leadingBytes = 0;
      if (subTable.LeadingOffsetWords.size() >
          std::numeric_limits<uint64_t>::max() / wordSize) {
        continue;
      }
      leadingBytes =
          static_cast<uint64_t>(subTable.LeadingOffsetWords.size()) *
          wordSize;
      uint64_t start = stored.HeaderAddress;
      if (subTable.HeaderAddress != 0) {
        if (subTable.HeaderAddress < leadingBytes) {
          continue;
        }
        start = subTable.HeaderAddress - leadingBytes;
      }
      if (subTable.AddressPoint == 0 ||
          subTable.Slots.size() >
              (std::numeric_limits<uint64_t>::max() -
               subTable.AddressPoint) /
                  wordSize) {
        continue;
      }
      uint64_t end =
          subTable.AddressPoint +
          static_cast<uint64_t>(subTable.Slots.size()) * wordSize;
      if (end > start) {
        addCxxVTableRange(start, end);
      }
    }
  };

  // Split subtables that are not contiguous with their predecessor into
  // independent groups so default GroupId=0 insertions cannot span arbitrary
  // address gaps.
  std::vector<std::pair<size_t, size_t>> runs;
  size_t runBegin = 0;
  for (size_t index = 1; index < shapes.size(); ++index) {
    if (shapes[index].Start != shapes[index - 1].End) {
      runs.emplace_back(runBegin, index);
      runBegin = index;
    }
  }
  runs.emplace_back(runBegin, shapes.size());
  if (runs.size() == 1) {
    storeGroup(std::move(group));
    return;
  }
  for (size_t runIndex = 0; runIndex < runs.size(); ++runIndex) {
    const size_t begin = runs[runIndex].first;
    const size_t end = runs[runIndex].second;
    if (begin >= end) {
      continue;
    }
    CxxVTableGroupEntry splitGroup;
    splitGroup.HeaderAddress =
        runIndex == 0 ? group.HeaderAddress : shapes[begin].Start;
    if (group.TotalWordCount != 0) {
      uint64_t runEnd = shapes[end - 1].End;
      if (runIndex + 1 == runs.size() && groupEnd > runEnd) {
        runEnd = groupEnd;
      }
      if (runEnd < splitGroup.HeaderAddress ||
          (runEnd - splitGroup.HeaderAddress) % wordSize != 0) {
        return;
      }
      splitGroup.TotalWordCount =
          (runEnd - splitGroup.HeaderAddress) / wordSize;
    }
    for (size_t index = begin; index < end; ++index) {
      CxxVTableSubTableEntry subTable =
          std::move(group.SubTables[index]);
      const ValidatedSubTable &shape = shapes[index];
      if (shape.Header < splitGroup.HeaderAddress ||
          shape.AddressPoint < splitGroup.HeaderAddress) {
        return;
      }
      const uint64_t headerDiff =
          shape.Header - splitGroup.HeaderAddress;
      const uint64_t addressPointDiff =
          shape.AddressPoint - splitGroup.HeaderAddress;
      if (headerDiff % wordSize != 0 || addressPointDiff % wordSize != 0) {
        return;
      }
      subTable.HeaderAddress = shape.Header;
      subTable.HeaderWordIndex = headerDiff / wordSize;
      subTable.AddressPointWordIndex = addressPointDiff / wordSize;
      splitGroup.SubTables.push_back(std::move(subTable));
    }
    storeGroup(std::move(splitGroup));
  }
}

void NativeAddressResolver::addCxxVTableRange(uint64_t start, uint64_t end) {
  if (start >= end) {
    return;
  }
  auto it = CxxVTableRanges_.lower_bound(start);
  if (it != CxxVTableRanges_.begin()) {
    auto previous = std::prev(it);
    if (previous->second >= start) {
      start = previous->first;
      if (previous->second > end) {
        end = previous->second;
      }
      it = CxxVTableRanges_.erase(previous);
    }
  }
  while (it != CxxVTableRanges_.end() && it->first <= end) {
    if (it->second > end) {
      end = it->second;
    }
    it = CxxVTableRanges_.erase(it);
  }
  CxxVTableRanges_.emplace(start, end);
}

bool NativeAddressResolver::empty() const {
  return InternalFunctions_.empty() && ExternalPltStubs_.empty() &&
         PcThunks_.empty() && IndirectExternalFunctionSlots_.empty() &&
         RelocatedInternalFunctionSlots_.empty() &&
         CopyExternalDataSlots_.empty() && GotExternalDataSlots_.empty() &&
         TextRelocationAddresses_.empty() && RuntimeGlueAddresses_.empty() &&
         ReadOnlyMemorySegments_.empty() && ImmutableDataRanges_.empty() &&
         RelocatedSlotRanges_.empty() && CxxVTableGroups_.empty();
}

bool NativeAddressResolver::isRuntimeGlueAddress(uint64_t va) const {
  if (RuntimeGlueAddresses_.find(va) != RuntimeGlueAddresses_.end()) {
    return true;
  }
  auto it = InternalFunctions_.find(va);
  return it != InternalFunctions_.end() && it->second.IsRuntimeGlue;
}

bool NativeAddressResolver::isPcThunk(uint64_t va) const {
  return PcThunks_.find(va) != PcThunks_.end();
}

bool NativeAddressResolver::isRelroImmutableSlot(uint64_t slotVA) const {
  auto it = RelocatedInternalFunctionSlots_.find(slotVA);
  return it != RelocatedInternalFunctionSlots_.end() &&
         it->second.IsRelroImmutable;
}

std::optional<ResolvedCxxVTableAddressPoint>
NativeAddressResolver::findCxxVTableByAddressPoint(uint64_t va) const {
  auto it = CxxVTableByAddressPoint_.find(va);
  if (it == CxxVTableByAddressPoint_.end()) {
    return std::nullopt;
  }
  return ResolvedCxxVTableAddressPoint{it->second.first, it->second.second};
}

bool NativeAddressResolver::isCxxVTableAddress(uint64_t va) const {
  auto it = CxxVTableRanges_.upper_bound(va);
  if (it == CxxVTableRanges_.begin()) {
    return false;
  }
  --it;
  return it->first <= va && va < it->second;
}

ResolvedCallTarget
NativeAddressResolver::resolveDirectCall(uint64_t targetVA) const {
  ResolvedCallTarget result;
  auto thunk = PcThunks_.find(targetVA);
  if (thunk != PcThunks_.end()) {
    result.TargetKind = ResolvedCallTarget::Kind::PcThunk;
    result.Name = thunk->second;
    return result;
  }
  auto plt = ExternalPltStubs_.find(targetVA);
  if (plt != ExternalPltStubs_.end()) {
    result.TargetKind = ResolvedCallTarget::Kind::ExternalFunction;
    result.Name = plt->second;
    return result;
  }
  auto internal = InternalFunctions_.find(targetVA);
  if (internal != InternalFunctions_.end()) {
    result.TargetKind = ResolvedCallTarget::Kind::InternalFunction;
    result.Name = internal->second.Name;
    return result;
  }
  return result;
}

ResolvedCallTarget
NativeAddressResolver::resolveTailBranch(uint64_t targetVA) const {
  ResolvedCallTarget result;
  auto plt = ExternalPltStubs_.find(targetVA);
  if (plt != ExternalPltStubs_.end()) {
    result.TargetKind = ResolvedCallTarget::Kind::ExternalFunction;
    result.Name = plt->second;
    return result;
  }
  auto internal = InternalFunctions_.find(targetVA);
  if (internal != InternalFunctions_.end()) {
    result.TargetKind = ResolvedCallTarget::Kind::InternalFunction;
    result.Name = internal->second.Name;
    return result;
  }
  return result;
}

ResolvedIndirectSlot
NativeAddressResolver::resolveIndirectSlot(uint64_t slotVA) const {
  ResolvedIndirectSlot result;
  auto external = IndirectExternalFunctionSlots_.find(slotVA);
  if (external != IndirectExternalFunctionSlots_.end()) {
    result.SlotKind = ResolvedIndirectSlot::Kind::ExternalFunction;
    result.Name = external->second;
    return result;
  }
  auto relocated = RelocatedInternalFunctionSlots_.find(slotVA);
  if (relocated != RelocatedInternalFunctionSlots_.end()) {
    result.SlotKind = relocated->second.IsRelroImmutable
                          ? ResolvedIndirectSlot::Kind::RelroInternalFunction
                          : ResolvedIndirectSlot::Kind::MutableRelocatedSlot;
    result.Name = relocated->second.Name;
    return result;
  }
  return result;
}

ResolvedConstant NativeAddressResolver::resolveConstant(
    uint64_t value, uint32_t byteSize, ConstantAddressOrigin origin) const {
  ResolvedConstant result;

  // Only pointer-width constants can denote an address. The caller
  // guarantees byteSize matches the binary pointer size.
  if (byteSize != 4 && byteSize != 8) {
    return result;
  }

  // Defence 1: a raw immediate in a PIE/shared object without text
  // relocations is an ordinary scalar (e.g. movl $0x2000, %edx for
  // BUFSIZ), never a symbolized address.
  if (origin == ConstantAddressOrigin::RawImmediate &&
      BinaryKind_ == NativeBinaryKind::PieOrShared &&
      !HasTextRelocations_) {
    return result;
  }

  // Defence 2: PC thunks and runtime glue are never symbolized as
  // ordinary application functions/data.
  if (PcThunks_.find(value) != PcThunks_.end()) {
    return result;
  }

  // PLT stubs are LinkTrampoline entities, not RuntimeGlue, even
  // though they live in .plt* sections. Check them before the
  // runtime-glue truncation below so `lea foo@PLT(%rip)` can still
  // resolve to an external FunctionRef.
  auto plt = ExternalPltStubs_.find(value);
  if (plt != ExternalPltStubs_.end() &&
      (origin == ConstantAddressOrigin::PcRelativeLea ||
       origin == ConstantAddressOrigin::PicBaseOffset ||
       (BinaryKind_ == NativeBinaryKind::Executable &&
         origin == ConstantAddressOrigin::RawImmediate))) {
    result.RefKind = ResolvedConstant::Kind::FunctionRef;
    result.Name = plt->second;
    result.Offset = 0;
    result.IsExternal = true;
    return result;
  }

  if (isRuntimeGlueAddress(value)) {
    return result;
  }

  auto internal = InternalFunctions_.find(value);
  if (internal != InternalFunctions_.end()) {
    if (internal->second.IsRuntimeGlue) {
      return result;
    }
    result.RefKind = ResolvedConstant::Kind::FunctionRef;
    result.Name = internal->second.Name;
    result.Offset = 0;
    result.IsExternal = false;
    return result;
  }

  auto copySlot = CopyExternalDataSlots_.find(value);
  if (copySlot != CopyExternalDataSlots_.end() &&
      (origin == ConstantAddressOrigin::PcRelativeLea ||
       origin == ConstantAddressOrigin::PicBaseOffset ||
       origin == ConstantAddressOrigin::DirectMemoryAddr)) {
    result.RefKind = ResolvedConstant::Kind::GlobalDataRef;
    result.Name = copySlot->second;
    result.Offset = 0;
    result.IsExternal = true;
    return result;
  }

  return result;
}

ResolvedMemorySlot NativeAddressResolver::resolveStaticMemory(
    uint64_t slotVA, uint32_t size, bool isWrite) const {
  (void)size;
  ResolvedMemorySlot result;

  auto copySlot = CopyExternalDataSlots_.find(slotVA);
  if (copySlot != CopyExternalDataSlots_.end()) {
    result.SlotKind = ResolvedMemorySlot::Kind::CopyExternalData;
    result.Name = copySlot->second;
    result.IsRelroImmutable = false;
    return result;
  }

  // A GOT slot holding &external_data only denotes the external object
  // on reads; a write to the slot itself is ordinary memory.
  auto gotData = GotExternalDataSlots_.find(slotVA);
  if (gotData != GotExternalDataSlots_.end() && !isWrite) {
    result.SlotKind = ResolvedMemorySlot::Kind::GotExternalData;
    result.Name = gotData->second;
    result.IsRelroImmutable = false;
    return result;
  }

  auto externalFn = IndirectExternalFunctionSlots_.find(slotVA);
  if (externalFn != IndirectExternalFunctionSlots_.end()) {
    result.SlotKind = ResolvedMemorySlot::Kind::GotExternalFunction;
    result.Name = externalFn->second;
    auto relocated = RelocatedInternalFunctionSlots_.find(slotVA);
    result.IsRelroImmutable =
        relocated != RelocatedInternalFunctionSlots_.end() &&
        relocated->second.IsRelroImmutable;
    return result;
  }

  auto relocated = RelocatedInternalFunctionSlots_.find(slotVA);
  if (relocated != RelocatedInternalFunctionSlots_.end()) {
    result.SlotKind = relocated->second.IsRelroImmutable
                          ? ResolvedMemorySlot::Kind::RelroPointerSlot
                          : ResolvedMemorySlot::Kind::MutableRelocatedSlot;
    result.Name = relocated->second.Name;
    result.IsRelroImmutable = relocated->second.IsRelroImmutable;
    return result;
  }

  return result;
}

std::optional<std::vector<uint8_t>>
NativeAddressResolver::readReadOnlyConstantBytes(uint64_t va,
                                                 uint32_t size) const {
  if (size != 1 && size != 2 && size != 4 && size != 8 && size != 16) {
    return std::nullopt;
  }
  const uint64_t endVA = va + size;
  if (endVA < va) {
    return std::nullopt;
  }

  auto segment = ReadOnlyMemorySegments_.upper_bound(va);
  if (segment == ReadOnlyMemorySegments_.begin()) {
    return std::nullopt;
  }
  --segment;
  const uint64_t offset = va - segment->first;
  const std::vector<uint8_t> &bytes = segment->second.Bytes;
  if (offset > bytes.size() || size > bytes.size() - offset) {
    return std::nullopt;
  }

  auto overlapsExplicitRange = [this, va, endVA]() {
    auto it = RelocatedSlotRanges_.upper_bound(va);
    if (it != RelocatedSlotRanges_.begin()) {
      auto previous = std::prev(it);
      if (previous->second > va) {
        return true;
      }
    }
    return it != RelocatedSlotRanges_.end() && it->first < endVA;
  };
  if (overlapsExplicitRange()) {
    return std::nullopt;
  }

  auto overlapsSlotMap = [this, va, endVA](const auto &slots) {
    const uint64_t slotSize = PointerByteSize_;
    auto it = slots.upper_bound(va);
    if (it != slots.begin()) {
      auto previous = std::prev(it);
      if (va - previous->first < slotSize) {
        return true;
      }
    }
    if (it == slots.end() || it->first >= endVA) {
      return false;
    }
    return slotSize > 0;
  };
  if (overlapsSlotMap(CopyExternalDataSlots_) ||
      overlapsSlotMap(GotExternalDataSlots_) ||
      overlapsSlotMap(IndirectExternalFunctionSlots_) ||
      overlapsSlotMap(RelocatedInternalFunctionSlots_)) {
    return std::nullopt;
  }

  return std::vector<uint8_t>(bytes.begin() + static_cast<std::size_t>(offset),
                              bytes.begin() +
                                  static_cast<std::size_t>(offset + size));
}

bool NativeAddressResolver::overlapsRelocatedSlot(uint64_t va,
                                                  uint64_t size) const {
  if (size == 0) {
    size = 1;
  }
  uint64_t endVA = va + size;
  if (endVA < va) {
    endVA = std::numeric_limits<uint64_t>::max();
  }

  auto it = RelocatedSlotRanges_.upper_bound(va);
  if (it != RelocatedSlotRanges_.begin()) {
    auto previous = std::prev(it);
    if (previous->second > va) {
      return true;
    }
  }
  if (it != RelocatedSlotRanges_.end() && it->first < endVA) {
    return true;
  }

  auto overlapsSlotMap = [this, va, endVA](const auto &slots) {
    const uint64_t slotSize = PointerByteSize_;
    auto slot = slots.upper_bound(va);
    if (slot != slots.begin()) {
      auto previous = std::prev(slot);
      if (va - previous->first < slotSize) {
        return true;
      }
    }
    if (slot == slots.end() || slot->first >= endVA) {
      return false;
    }
    return slotSize > 0;
  };
  return overlapsSlotMap(CopyExternalDataSlots_) ||
         overlapsSlotMap(GotExternalDataSlots_) ||
         overlapsSlotMap(IndirectExternalFunctionSlots_) ||
         overlapsSlotMap(RelocatedInternalFunctionSlots_);
}

bool NativeAddressResolver::isImmutableDataAddress(uint64_t va) const {
  // Only explicitly registered immutable data ranges are materializable.
  // ReadOnlyMemorySegments_ may also contain ELF headers, .dynstr, .eh_frame,
  // etc. and must never be used as an implicit fallback.
  if (ImmutableDataRanges_.empty()) {
    return false;
  }
  auto range = ImmutableDataRanges_.upper_bound(va);
  if (range == ImmutableDataRanges_.begin()) {
    return false;
  }
  --range;
  if (va >= range->second) {
    return false;
  }

  auto segment = ReadOnlyMemorySegments_.upper_bound(va);
  if (segment == ReadOnlyMemorySegments_.begin()) {
    return false;
  }
  --segment;
  const uint64_t offset = va - segment->first;
  if (offset >= segment->second.Bytes.size()) {
    return false;
  }
  if (overlapsRelocatedSlot(va, 1)) {
    return false;
  }
  if (resolveDirectCall(va).TargetKind != ResolvedCallTarget::Kind::None ||
      isPcThunk(va) || isRuntimeGlueAddress(va) ||
      ExternalPltStubs_.find(va) != ExternalPltStubs_.end()) {
    return false;
  }
  return true;
}

std::optional<std::vector<uint8_t>>
NativeAddressResolver::readImmutableDataPrefix(uint64_t va,
                                               uint64_t maxSize) const {
  if (maxSize == 0 || !isImmutableDataAddress(va)) {
    return std::nullopt;
  }

  auto range = ImmutableDataRanges_.upper_bound(va);
  if (range == ImmutableDataRanges_.begin()) {
    return std::nullopt;
  }
  --range;
  if (va >= range->second) {
    return std::nullopt;
  }
  uint64_t limit = range->second;

  auto segment = ReadOnlyMemorySegments_.upper_bound(va);
  if (segment == ReadOnlyMemorySegments_.begin()) {
    return std::nullopt;
  }
  --segment;
  const uint64_t offset = va - segment->first;
  const std::vector<uint8_t> &bytes = segment->second.Bytes;
  if (offset >= bytes.size()) {
    return std::nullopt;
  }
  uint64_t segmentEnd = segment->first + bytes.size();
  if (segmentEnd < segment->first) {
    segmentEnd = std::numeric_limits<uint64_t>::max();
  }
  if (segmentEnd < limit) {
    limit = segmentEnd;
  }

  auto relocated = RelocatedSlotRanges_.upper_bound(va);
  if (relocated != RelocatedSlotRanges_.end() &&
      relocated->first < limit) {
    limit = relocated->first;
  }
  if (limit <= va) {
    return std::nullopt;
  }

  uint64_t length = limit - va;
  if (length > maxSize) {
    length = maxSize;
  }
  if (length > bytes.size() - offset) {
    length = bytes.size() - offset;
  }
  if (length == 0) {
    return std::nullopt;
  }
  return std::vector<uint8_t>(
      bytes.begin() + static_cast<std::size_t>(offset),
      bytes.begin() + static_cast<std::size_t>(offset + length));
}

} // namespace notdec::bin2llvm
