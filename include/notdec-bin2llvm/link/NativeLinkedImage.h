#pragma once

#include "notdec-bin2llvm/link/NativeAddressResolver.h"

#include <LIEF/ELF/Binary.hpp>
#include <LIEF/ELF/Header.hpp>

#include <cstdint>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace LIEF::PE {
class Binary;
} // namespace LIEF::PE

namespace notdec::bin2llvm {

struct NativeLinkedMemoryRange {
  uint64_t Start = 0;
  uint64_t Size = 0;
  bool Readable = false;
  bool Writable = false;
  bool Executable = false;
  std::vector<uint8_t> Bytes;

  uint64_t end() const { return Start + Size; }
  bool contains(uint64_t va) const {
    return Size != 0 && va >= Start && va - Start < Size;
  }
};

struct NativeLinkedSection {
  std::string Name;
  uint64_t Address = 0;
  uint64_t Size = 0;
  bool Executable = false;
  bool Writable = false;
  bool Alloc = false;
};

struct NativeAddressRange {
  uint64_t Start = 0;
  uint64_t End = 0;
  bool contains(uint64_t va) const { return va >= Start && va < End; }
};

struct NativeTlsTemplate {
  uint64_t VirtualAddress = 0;
  uint64_t FileSize = 0;
  uint64_t MemSize = 0;
  uint64_t Alignment = 0;
  bool Present = false;
};

enum class NativeEntityKind {
  InternalFunction,
  InternalData,
  ExternalFunction,
  ExternalData,
  Ifunc,
  TlsObject,
  PltStub,
  Unknown
};

enum class NativeEntityRole { Application, RuntimeGlue, LinkTrampoline };

enum class NativeBinaryFormat { Elf, Pe };

struct NativeLinkedEntity {
  uint64_t Id = 0;
  NativeEntityKind Kind = NativeEntityKind::Unknown;
  NativeEntityRole Role = NativeEntityRole::Application;
  std::optional<uint64_t> Address;
  uint64_t Size = 0;
  std::string Name;
  std::vector<std::string> Aliases;
  bool IsWeak = false;
  bool IsExported = false;
  bool IsDynamic = false;
};

enum class NativeRelocationKind {
  Relative,
  JumpSlot,
  GlobDat,
  Absolute,
  Copy,
  IRelative,
  TlsTpOff,
  TlsDtpMod,
  TlsDtpOff,
  Unsupported
};

struct NativeRelocatedSlot {
  uint64_t SlotAddress = 0;
  uint32_t Width = 0;
  uint32_t RawType = 0;
  std::string RawTypeName;
  std::string TableKind;
  NativeRelocationKind Kind = NativeRelocationKind::Unsupported;
  std::string Status;
  std::optional<uint64_t> TargetEntityId;
  std::string SymbolName;
  uint64_t SymbolValue = 0;
  bool SymbolIsFunction = false;
  bool SymbolIsObject = false;
  int64_t Addend = 0;
  std::optional<uint64_t> ComputedValue;
  bool IsRelroImmutable = false;
  bool IsLazyPlt = false;
};

struct NativeLinkedPltEntry {
  uint64_t StubAddress = 0;
  uint64_t GotAddress = 0;
  std::string SymbolName;
  std::optional<uint64_t> TargetEntityId;
};

struct NativeStartupHooks {
  uint64_t EntryPoint = 0;
  uint64_t DtInit = 0;
  uint64_t DtFini = 0;
  std::vector<uint64_t> PreInitArray;
  std::vector<uint64_t> InitArray;
  std::vector<uint64_t> FiniArray;
};

// Pure ELF load/link image: PT_LOAD bytes (with .bss zero filled),
// sections, PT_GNU_RELRO, PT_TLS, a unified symbol space, classified
// dynamic relocations, PLT/GOT stubs and startup hooks. It depends only
// on LIEF (and the resolver header types); no SLEIGH/GTIRB/LLVM.
class NativeLinkedImage {
public:
  NativeLinkedImage() = default;

  static NativeLinkedImage build(const LIEF::ELF::Binary &binary);
  static NativeLinkedImage build(const LIEF::PE::Binary &binary);

  NativeBinaryFormat format() const { return Format_; }
  NativeBinaryKind binaryKind() const { return BinaryKind_; }
  bool hasTextRelocations() const { return HasTextRelocations_; }
  bool isBindNow() const { return BindNow_; }
  uint32_t pointerSize() const { return PointerSize_; }
  LIEF::ELF::ARCH arch() const { return Arch_; }

  const std::vector<NativeLinkedMemoryRange> &memoryRanges() const {
    return MemoryRanges_;
  }
  const std::vector<NativeLinkedSection> &sections() const {
    return Sections_;
  }
  const std::vector<NativeAddressRange> &relroRanges() const {
    return RelroRanges_;
  }
  const NativeTlsTemplate &tlsTemplate() const { return TlsTemplate_; }
  const std::vector<NativeLinkedEntity> &entities() const {
    return Entities_;
  }
  const std::vector<NativeRelocatedSlot> &relocations() const {
    return Relocations_;
  }
  const NativeRelocatedSlot *relocationAt(uint64_t va) const;
  const std::map<uint64_t, uint64_t> &relocatedPointers() const {
    return RelocatedPointers_;
  }
  const std::vector<NativeLinkedPltEntry> &pltEntries() const {
    return PltEntries_;
  }
  const NativeLinkedPltEntry *pltEntryAtStub(uint64_t va) const;
  const NativeLinkedPltEntry *pltEntryAtGot(uint64_t va) const;
  std::optional<uint64_t> plt0GotSlot() const { return Plt0GotSlot_; }
  const NativeStartupHooks &startupHooks() const { return StartupHooks_; }
  const std::vector<std::string> &notes() const { return Notes_; }

  bool readBytes(uint64_t va, uint64_t size,
                 std::vector<uint8_t> &out) const;
  std::optional<uint64_t> readRawPointer(uint64_t va) const;
  std::optional<uint64_t> readRelocatedPointer(uint64_t va) const;

  bool isMappedAddress(uint64_t va) const;
  bool isExecutableAddress(uint64_t va) const;
  bool isRelroAddress(uint64_t va) const;
  bool isWritableAtRuntime(uint64_t va) const;
  bool isWritableInLoadSegments(uint64_t va) const;
  const NativeLinkedSection *findSection(const std::string &name) const;
  const NativeLinkedEntity *entityAtAddress(uint64_t va) const;
  const NativeLinkedEntity *entityByName(const std::string &name) const;

  static bool isRuntimeGlueName(const std::string &name);
  static bool isRuntimeGlueSectionName(const std::string &name);
  static bool isRuntimeGlueSection(const std::string &name) {
    return isRuntimeGlueSectionName(name);
  }
  bool isRuntimeGlueAddress(uint64_t va) const;

private:
  NativeBinaryFormat Format_ = NativeBinaryFormat::Elf;
  NativeBinaryKind BinaryKind_ = NativeBinaryKind::Executable;
  bool HasTextRelocations_ = false;
  bool BindNow_ = false;
  uint32_t PointerSize_ = 8;
  LIEF::ELF::ARCH Arch_ = LIEF::ELF::ARCH::NONE;

  std::vector<NativeLinkedMemoryRange> MemoryRanges_;
  std::vector<NativeLinkedSection> Sections_;
  std::vector<NativeAddressRange> RelroRanges_;
  NativeTlsTemplate TlsTemplate_;
  std::vector<NativeLinkedEntity> Entities_;
  std::vector<NativeRelocatedSlot> Relocations_;
  std::map<uint64_t, uint64_t> RelocatedPointers_;
  std::map<uint64_t, size_t> RelocationIndexByAddress_;
  std::vector<NativeLinkedPltEntry> PltEntries_;
  std::optional<uint64_t> Plt0GotSlot_;
  NativeStartupHooks StartupHooks_;
  std::vector<std::string> Notes_;
  std::set<uint64_t> RuntimeGlueAddresses_;
};

} // namespace notdec::bin2llvm
