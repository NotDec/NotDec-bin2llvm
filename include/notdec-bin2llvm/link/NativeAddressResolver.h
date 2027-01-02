#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace notdec::bin2llvm {

enum class NativeBinaryKind {
  Executable,
  PieOrShared,
  Relocatable,
  // PE DLLs share the shared-object resolver policy.
  SharedLibrary = PieOrShared
};

enum class ConstantAddressOrigin {
  PcRelativeLea,
  DirectMemoryAddr,
  PicBaseOffset,
  RawImmediate
};

struct ResolvedCallTarget {
  enum class Kind { None, InternalFunction, ExternalFunction, PcThunk };
  Kind TargetKind = Kind::None;
  std::string Name;
};

struct ResolvedIndirectSlot {
  enum class Kind {
    None,
    ExternalFunction,
    RelroInternalFunction,
    MutableRelocatedSlot
  };
  Kind SlotKind = Kind::None;
  std::string Name;
};

struct ResolvedConstant {
  enum class Kind { ScalarInteger, FunctionRef, GlobalDataRef };
  Kind RefKind = Kind::ScalarInteger;
  std::string Name;
  int64_t Offset = 0;
  bool IsExternal = false;
};

struct ResolvedMemorySlot {
  enum class Kind {
    NormalMemory,
    GotExternalFunction,
    GotExternalData,
    CopyExternalData,
    RelroPointerSlot,
    MutableRelocatedSlot
  };
  Kind SlotKind = Kind::NormalMemory;
  std::string Name;
  bool IsRelroImmutable = false;
};

enum class CxxVTableSlotTargetKind {
  Unresolved,
  InternalFunction,
  ExternalFunction,
  PltStub,
  PureVirtual,
};

struct CxxVTableSlotEntry {
  uint32_t Index = 0;
  uint64_t TargetAddress = 0;
  std::string TargetName;
  bool IsPureVirtual = false;
  bool IsExternal = false;
  CxxVTableSlotTargetKind TargetKind = CxxVTableSlotTargetKind::Unresolved;
};

struct CxxVTableSubTableEntry {
  uint64_t HeaderAddress = 0;
  uint64_t AddressPoint = 0;
  // Start of this subtable's contiguous data, including LeadingOffsetWords.
  // Equal to HeaderAddress - LeadingOffsetWords.size() * pointerByteSize.
  uint64_t GroupStartAddress = 0;
  uint64_t HeaderWordIndex = 0;
  uint64_t AddressPointWordIndex = 0;
  int64_t OffsetToTop = 0;
  uint64_t TypeInfoAddress = 0;
  std::string TypeInfoSymbol;
  bool HasRtti = false;
  std::vector<int64_t> LeadingOffsetWords;
  std::vector<CxxVTableSlotEntry> Slots;
};

struct CxxVTableGroupEntry {
  uint64_t HeaderAddress = 0;
  uint64_t TotalWordCount = 0;
  std::vector<CxxVTableSubTableEntry> SubTables;
};

struct ResolvedCxxVTableAddressPoint {
  size_t GroupIndex = 0;
  size_t SubTableIndex = 0;
};

// Zero-LIEF address resolution tables shared by discovery and lowering.
// The loader/link layer (NativeLinkedImage) fills these tables from ELF
// facts; discovery/lowering consumers only query them.
class NativeAddressResolver {
public:
  struct InternalFunctionEntry {
    std::string Name;
    bool IsRuntimeGlue = false;
  };

  struct RelocatedSlotEntry {
    std::string Name;
    bool IsRelroImmutable = false;
  };

  void setBinaryKind(NativeBinaryKind kind) { BinaryKind_ = kind; }
  NativeBinaryKind binaryKind() const { return BinaryKind_; }

  void setHasTextRelocations(bool hasTextRelocations) {
    HasTextRelocations_ = hasTextRelocations;
  }
  bool hasTextRelocations() const { return HasTextRelocations_; }

  void setPointerByteSize(uint32_t pointerByteSize) {
    PointerByteSize_ = pointerByteSize;
  }
  uint32_t pointerByteSize() const { return PointerByteSize_; }

  void addInternalFunction(uint64_t entry, std::string llvmName,
                           bool isRuntimeGlue = false);
  void addExternalPltStub(uint64_t stubVA, std::string llvmName);
  void addPcThunk(uint64_t entry, std::string regName);
  void addIndirectExternalFunctionSlot(uint64_t slotVA, std::string llvmName,
                                       bool isRelroImmutable = false);
  // Alias reflecting the GOT nature of an indirect external-function slot.
  void addGotExternalFunctionSlot(uint64_t slotVA, std::string llvmName,
                                  bool isRelroImmutable = false) {
    addIndirectExternalFunctionSlot(slotVA, std::move(llvmName),
                                    isRelroImmutable);
  }
  void addRelocatedInternalFunctionSlot(uint64_t slotVA, std::string llvmName,
                                        bool isRelroImmutable);
  void addCopyExternalDataSlot(uint64_t slotVA, std::string llvmName);
  void addGotExternalDataSlot(uint64_t slotVA, std::string llvmName);
  // Read-only PT_LOAD bytes (e.g. .rodata) that may be folded at read sites.
  // Bytes are only foldable when the full access fits in one segment and does
  // not overlap any relocation/slot range below.  `executable` marks code
  // segments (.text/.plt); rodata materialization must distinguish those from
  // immutable data segments.
  void addReadOnlyMemorySegment(uint64_t startVA, std::vector<uint8_t> bytes,
                                bool executable = false);
  // Mark an explicit immutable read-only data range (e.g. a non-writable,
  // non-executable .rodata section). Only addresses inside registered ranges
  // are materializable immutable data; ReadOnlyMemorySegments_ only supplies
  // backing bytes (it may also include ELF headers, .dynstr, .eh_frame, etc.).
  void addImmutableDataRange(uint64_t startVA, uint64_t size);
  // Mark [startVA, startVA + size) as a relocated/volatile slot that must never
  // be folded into its file-initialized bytes.
  void addRelocatedSlotRange(uint64_t startVA, uint64_t size);
  void addTextRelocationAddress(uint64_t va);
  void markRuntimeGlueAddress(uint64_t va);
  void addCxxVTableGroup(CxxVTableGroupEntry group);

  bool empty() const;

  ResolvedCallTarget resolveDirectCall(uint64_t targetVA) const;
  ResolvedCallTarget resolveTailBranch(uint64_t targetVA) const;
  ResolvedIndirectSlot resolveIndirectSlot(uint64_t slotVA) const;
  ResolvedConstant resolveConstant(uint64_t value, uint32_t byteSize,
                                   ConstantAddressOrigin origin) const;
  ResolvedMemorySlot resolveStaticMemory(uint64_t slotVA, uint32_t size,
                                         bool isWrite) const;
  // Return the exact little-endian memory bytes for a static scalar access
  // (size in {1, 2, 4, 8, 16}) fully contained in a registered read-only
  // segment and not overlapping any known relocated/external/GOT/PLT slot.
  std::optional<std::vector<uint8_t>>
  readReadOnlyConstantBytes(uint64_t va, uint32_t size) const;
  // True when va lies in materializable immutable read-only data: inside an
  // explicit immutable data range (registered via addImmutableDataRange),
  // backed by registered segment bytes, not inside a relocated slot, and not
  // a function/PLT/thunk/runtime-glue address. Returns false when no immutable
  // data range is registered.
  bool isImmutableDataAddress(uint64_t va) const;
  // True when [va, va + size) overlaps any relocated/external/GOT/PLT slot.
  bool overlapsRelocatedSlot(uint64_t va, uint64_t size) const;
  // Read up to maxSize contiguous immutable data bytes starting at va.  The
  // read is clamped at the explicit immutable range end, the backing segment
  // end, and the next relocated slot boundary.  Returns nullopt when va is not
  // materializable immutable data or no bytes are available.
  std::optional<std::vector<uint8_t>>
  readImmutableDataPrefix(uint64_t va, uint64_t maxSize) const;

  bool isRuntimeGlueAddress(uint64_t va) const;
  bool isPcThunk(uint64_t va) const;
  bool isRelroImmutableSlot(uint64_t slotVA) const;
  const std::vector<CxxVTableGroupEntry> &cxxVTableGroups() const {
    return CxxVTableGroups_;
  }
  const CxxVTableGroupEntry *cxxVTableGroup(size_t index) const {
    return index < CxxVTableGroups_.size() ? &CxxVTableGroups_[index]
                                           : nullptr;
  }
  std::optional<ResolvedCxxVTableAddressPoint>
  findCxxVTableByAddressPoint(uint64_t va) const;
  bool isCxxVTableAddress(uint64_t va) const;

  const std::map<uint64_t, InternalFunctionEntry> &internalFunctions() const {
    return InternalFunctions_;
  }
  const std::map<uint64_t, std::string> &externalPltStubs() const {
    return ExternalPltStubs_;
  }
  const std::map<uint64_t, std::string> &pcThunks() const { return PcThunks_; }
  const std::map<uint64_t, std::string> &
  indirectExternalFunctionSlots() const {
    return IndirectExternalFunctionSlots_;
  }
  const std::map<uint64_t, RelocatedSlotEntry> &
  relocatedInternalFunctionSlots() const {
    return RelocatedInternalFunctionSlots_;
  }
  const std::map<uint64_t, std::string> &copyExternalDataSlots() const {
    return CopyExternalDataSlots_;
  }
  const std::map<uint64_t, std::string> &gotExternalDataSlots() const {
    return GotExternalDataSlots_;
  }
  const std::set<uint64_t> &textRelocationAddresses() const {
    return TextRelocationAddresses_;
  }
  const std::set<uint64_t> &runtimeGlueAddresses() const {
    return RuntimeGlueAddresses_;
  }

private:
  void addCxxVTableRange(uint64_t start, uint64_t end);

  NativeBinaryKind BinaryKind_ = NativeBinaryKind::Executable;
  bool HasTextRelocations_ = false;
  uint32_t PointerByteSize_ = 8;

  std::map<uint64_t, InternalFunctionEntry> InternalFunctions_;
  std::map<uint64_t, std::string> ExternalPltStubs_;
  std::map<uint64_t, std::string> PcThunks_;
  std::map<uint64_t, std::string> IndirectExternalFunctionSlots_;
  std::map<uint64_t, RelocatedSlotEntry> RelocatedInternalFunctionSlots_;
  std::map<uint64_t, std::string> CopyExternalDataSlots_;
  std::map<uint64_t, std::string> GotExternalDataSlots_;
  std::set<uint64_t> TextRelocationAddresses_;
  std::set<uint64_t> RuntimeGlueAddresses_;
  struct ReadOnlyMemorySegment {
    std::vector<uint8_t> Bytes;
    bool Executable = false;
  };
  std::map<uint64_t, ReadOnlyMemorySegment> ReadOnlyMemorySegments_;
  // Sorted, merged half-open immutable data ranges: start -> end.
  std::map<uint64_t, uint64_t> ImmutableDataRanges_;
  // Sorted, merged half-open excluded address ranges: start -> end.
  std::map<uint64_t, uint64_t> RelocatedSlotRanges_;
  std::vector<CxxVTableGroupEntry> CxxVTableGroups_;
  std::map<uint64_t, std::pair<size_t, size_t>> CxxVTableByAddressPoint_;
  std::map<uint64_t, uint64_t> CxxVTableRanges_;
};

} // namespace notdec::bin2llvm
