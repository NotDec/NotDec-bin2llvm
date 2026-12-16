#include "notdec-bin2llvm/link/NativeLinkedImage.h"

#include <LIEF/ELF/Relocation.hpp>
#include <LIEF/ELF/Section.hpp>
#include <LIEF/ELF/Segment.hpp>
#include <LIEF/ELF/Symbol.hpp>
#include <LIEF/PE/Binary.hpp>
#include <LIEF/PE/Export.hpp>
#include <LIEF/PE/ExportEntry.hpp>
#include <LIEF/PE/Header.hpp>
#include <LIEF/PE/Import.hpp>
#include <LIEF/PE/ImportEntry.hpp>
#include <LIEF/PE/OptionalHeader.hpp>
#include <LIEF/PE/Section.hpp>

#include <algorithm>
#include <array>
#include <set>
#include <sstream>
#include <stdexcept>
#include <utility>

namespace notdec::bin2llvm {
namespace {

// Declarative per-arch relocation classification, in the spirit of
// tinylinker's tli_Arch relocation tables: each arch declares which raw
// relocation numbers mean Relative/JumpSlot/GlobDat/Absolute/Copy/
// IRelative/TLS, instead of scattering if-chains at every use site.
struct NativeLinkArchTraits {
  struct Entry {
    uint32_t RawType;
    NativeRelocationKind Kind;
    uint32_t Width; // 0 means pointer width
  };

  LIEF::ELF::ARCH Arch = LIEF::ELF::ARCH::NONE;
  std::vector<Entry> Entries;

  NativeRelocationKind classify(uint32_t rawType) const {
    for (const Entry &entry : Entries) {
      if (entry.RawType == rawType) {
        return entry.Kind;
      }
    }
    return NativeRelocationKind::Unsupported;
  }

  uint32_t widthFor(uint32_t rawType, uint32_t pointerSize) const {
    for (const Entry &entry : Entries) {
      if (entry.RawType == rawType) {
        return entry.Width != 0 ? entry.Width : pointerSize;
      }
    }
    return pointerSize;
  }
};

uint32_t relocValue(LIEF::ELF::Relocation::TYPE type) {
  return LIEF::ELF::Relocation::to_value(type);
}

const NativeLinkArchTraits &x86_64Traits() {
  static const NativeLinkArchTraits traits{
      LIEF::ELF::ARCH::X86_64,
      {
          {relocValue(LIEF::ELF::Relocation::TYPE::X86_64_RELATIVE),
           NativeRelocationKind::Relative, 0},
          {relocValue(LIEF::ELF::Relocation::TYPE::X86_64_RELATIVE64),
           NativeRelocationKind::Relative, 0},
          {relocValue(LIEF::ELF::Relocation::TYPE::X86_64_GLOB_DAT),
           NativeRelocationKind::GlobDat, 0},
          {relocValue(LIEF::ELF::Relocation::TYPE::X86_64_JUMP_SLOT),
           NativeRelocationKind::JumpSlot, 0},
          {relocValue(LIEF::ELF::Relocation::TYPE::X86_64_64),
           NativeRelocationKind::Absolute, 8},
          {relocValue(LIEF::ELF::Relocation::TYPE::X86_64_COPY),
           NativeRelocationKind::Copy, 0},
          {relocValue(LIEF::ELF::Relocation::TYPE::X86_64_IRELATIVE),
           NativeRelocationKind::IRelative, 0},
          {relocValue(LIEF::ELF::Relocation::TYPE::X86_64_TPOFF64),
           NativeRelocationKind::TlsTpOff, 8},
          {relocValue(LIEF::ELF::Relocation::TYPE::X86_64_TPOFF32),
           NativeRelocationKind::TlsTpOff, 4},
          {relocValue(LIEF::ELF::Relocation::TYPE::X86_64_DTPMOD64),
           NativeRelocationKind::TlsDtpMod, 8},
          {relocValue(LIEF::ELF::Relocation::TYPE::X86_64_DTPOFF64),
           NativeRelocationKind::TlsDtpOff, 8},
          {relocValue(LIEF::ELF::Relocation::TYPE::X86_64_DTPOFF32),
           NativeRelocationKind::TlsDtpOff, 4},
          {relocValue(LIEF::ELF::Relocation::TYPE::X86_64_TLSGD),
           NativeRelocationKind::TlsDtpMod, 0},
          {relocValue(LIEF::ELF::Relocation::TYPE::X86_64_TLSLD),
           NativeRelocationKind::TlsDtpMod, 0},
          {relocValue(LIEF::ELF::Relocation::TYPE::X86_64_GOTTPOFF),
           NativeRelocationKind::TlsTpOff, 0},
      }};
  return traits;
}

const NativeLinkArchTraits &i386Traits() {
  static const NativeLinkArchTraits traits{
      LIEF::ELF::ARCH::I386,
      {
          {relocValue(LIEF::ELF::Relocation::TYPE::X86_RELATIVE),
           NativeRelocationKind::Relative, 0},
          {relocValue(LIEF::ELF::Relocation::TYPE::X86_GLOB_DAT),
           NativeRelocationKind::GlobDat, 0},
          {relocValue(LIEF::ELF::Relocation::TYPE::X86_JUMP_SLOT),
           NativeRelocationKind::JumpSlot, 0},
          {relocValue(LIEF::ELF::Relocation::TYPE::X86_32),
           NativeRelocationKind::Absolute, 4},
          {relocValue(LIEF::ELF::Relocation::TYPE::X86_COPY),
           NativeRelocationKind::Copy, 0},
          {relocValue(LIEF::ELF::Relocation::TYPE::X86_IRELATIVE),
           NativeRelocationKind::IRelative, 0},
          {relocValue(LIEF::ELF::Relocation::TYPE::X86_TLS_TPOFF),
           NativeRelocationKind::TlsTpOff, 4},
          {relocValue(LIEF::ELF::Relocation::TYPE::X86_TLS_TPOFF32),
           NativeRelocationKind::TlsTpOff, 4},
          {relocValue(LIEF::ELF::Relocation::TYPE::X86_TLS_IE),
           NativeRelocationKind::TlsTpOff, 4},
          {relocValue(LIEF::ELF::Relocation::TYPE::X86_TLS_IE_32),
           NativeRelocationKind::TlsTpOff, 4},
          {relocValue(LIEF::ELF::Relocation::TYPE::X86_TLS_GOTIE),
           NativeRelocationKind::TlsTpOff, 4},
          {relocValue(LIEF::ELF::Relocation::TYPE::X86_TLS_LE),
           NativeRelocationKind::TlsTpOff, 4},
          {relocValue(LIEF::ELF::Relocation::TYPE::X86_TLS_LE_32),
           NativeRelocationKind::TlsTpOff, 4},
          {relocValue(LIEF::ELF::Relocation::TYPE::X86_TLS_GD),
           NativeRelocationKind::TlsDtpMod, 4},
          {relocValue(LIEF::ELF::Relocation::TYPE::X86_TLS_GD_32),
           NativeRelocationKind::TlsDtpMod, 4},
          {relocValue(LIEF::ELF::Relocation::TYPE::X86_TLS_LDM),
           NativeRelocationKind::TlsDtpMod, 4},
          {relocValue(LIEF::ELF::Relocation::TYPE::X86_TLS_LDM_32),
           NativeRelocationKind::TlsDtpMod, 4},
          {relocValue(LIEF::ELF::Relocation::TYPE::X86_TLS_DTPMOD32),
           NativeRelocationKind::TlsDtpMod, 4},
          {relocValue(LIEF::ELF::Relocation::TYPE::X86_TLS_LDO_32),
           NativeRelocationKind::TlsDtpOff, 4},
          {relocValue(LIEF::ELF::Relocation::TYPE::X86_TLS_DTPOFF32),
           NativeRelocationKind::TlsDtpOff, 4},
      }};
  return traits;
}

const NativeLinkArchTraits &aarch64Traits() {
  static const NativeLinkArchTraits traits{
      LIEF::ELF::ARCH::AARCH64,
      {
          {relocValue(LIEF::ELF::Relocation::TYPE::AARCH64_RELATIVE),
           NativeRelocationKind::Relative, 0},
          {relocValue(LIEF::ELF::Relocation::TYPE::AARCH64_GLOB_DAT),
           NativeRelocationKind::GlobDat, 0},
          {relocValue(LIEF::ELF::Relocation::TYPE::AARCH64_JUMP_SLOT),
           NativeRelocationKind::JumpSlot, 0},
          {relocValue(LIEF::ELF::Relocation::TYPE::AARCH64_ABS64),
           NativeRelocationKind::Absolute, 8},
          {relocValue(LIEF::ELF::Relocation::TYPE::AARCH64_COPY),
           NativeRelocationKind::Copy, 0},
          {relocValue(LIEF::ELF::Relocation::TYPE::AARCH64_IRELATIVE),
           NativeRelocationKind::IRelative, 0},
          {relocValue(LIEF::ELF::Relocation::TYPE::AARCH64_TLS_TPREL64),
           NativeRelocationKind::TlsTpOff, 8},
          {relocValue(LIEF::ELF::Relocation::TYPE::AARCH64_TLS_DTPMOD64),
           NativeRelocationKind::TlsDtpMod, 8},
          {relocValue(LIEF::ELF::Relocation::TYPE::AARCH64_TLS_DTPREL64),
           NativeRelocationKind::TlsDtpOff, 8},
          {relocValue(LIEF::ELF::Relocation::TYPE::AARCH64_TLSDESC),
           NativeRelocationKind::TlsDtpMod, 0},
      }};
  return traits;
}

const NativeLinkArchTraits *traitsForArch(LIEF::ELF::ARCH arch) {
  if (arch == LIEF::ELF::ARCH::X86_64) {
    return &x86_64Traits();
  }
  if (arch == LIEF::ELF::ARCH::I386) {
    return &i386Traits();
  }
  if (arch == LIEF::ELF::ARCH::AARCH64) {
    return &aarch64Traits();
  }
  return nullptr;
}

std::string hexAddress(uint64_t address) {
  std::ostringstream stream;
  stream << "0x" << std::hex << address;
  return stream.str();
}

std::string relocationTypeName(const LIEF::ELF::Relocation &relocation) {
  const char *name = LIEF::ELF::to_string(relocation.type());
  if (name == nullptr) {
    return "unknown";
  }
  return name;
}

std::string relocationPurposeName(const LIEF::ELF::Relocation &relocation) {
  switch (relocation.purpose()) {
  case LIEF::ELF::Relocation::PURPOSE::PLTGOT:
    return "pltgot";
  case LIEF::ELF::Relocation::PURPOSE::DYNAMIC:
    return "dynamic";
  case LIEF::ELF::Relocation::PURPOSE::OBJECT:
    return "object";
  case LIEF::ELF::Relocation::PURPOSE::NONE:
    return "none";
  }
  return "unknown";
}

bool hasBytesAt(const NativeLinkedImage &image, uint64_t address,
                const std::vector<uint8_t> &expected) {
  std::vector<uint8_t> bytes;
  if (!image.readBytes(address, expected.size(), bytes)) {
    return false;
  }
  return std::equal(bytes.begin(), bytes.end(), expected.begin());
}

// Mirrors the existing x86-64 glibc _start recognition in discovery:
// endbr64?; xor ebp,ebp; mov r9,rdx; pop rsi; mov rdx,rsp; and rsp,-16;
// push rax; push rsp; r8=...; xor r8d; xor ecx; lea/mov/movabs ...
// then call __libc_start_main / call *disp(%rip).
bool isX86GlibcStartPattern(const NativeLinkedImage &image, uint64_t address) {
  if (image.arch() != LIEF::ELF::ARCH::X86_64) {
    return false;
  }
  uint64_t cursor = address;
  if (hasBytesAt(image, cursor, {0xf3, 0x0f, 0x1e, 0xfa})) {
    cursor += 4;
  }
  if (!hasBytesAt(image, cursor,
                  {0x31, 0xed, 0x49, 0x89, 0xd1, 0x5e, 0x48, 0x89, 0xe2, 0x48,
                   0x83, 0xe4, 0xf0, 0x50, 0x54, 0x45, 0x31, 0xc0, 0x31, 0xc9})) {
    return false;
  }
  cursor += 20;
  if (hasBytesAt(image, cursor, {0x48, 0x8d, 0x3d}) ||
      hasBytesAt(image, cursor, {0x48, 0x8b, 0x3d}) ||
      hasBytesAt(image, cursor, {0x48, 0xc7, 0xc7})) {
    cursor += 7;
  } else if (hasBytesAt(image, cursor, {0x48, 0xbf})) {
    cursor += 10;
  } else {
    return false;
  }
  return hasBytesAt(image, cursor, {0xe8}) ||
         hasBytesAt(image, cursor, {0xff, 0x15});
}

} // namespace

bool NativeLinkedImage::isRuntimeGlueName(const std::string &name) {
  static const std::set<std::string> names = {
      "_start",
      "_init",
      "_fini",
      "_DT_INIT",
      "_DT_FINI",
      "_INIT_0",
      "_FINI_0",
      "deregister_tm_clones",
      "register_tm_clones",
      "__do_global_dtors_aux",
      "frame_dummy",
      "_dl_relocate_static_pie",
  };
  return names.find(name) != names.end();
}

bool NativeLinkedImage::isRuntimeGlueSectionName(const std::string &name) {
  return name == ".plt" || name == ".plt.got" || name == ".plt.sec" ||
         name == ".init" || name == ".fini";
}

bool NativeLinkedImage::readBytes(uint64_t va, uint64_t size,
                                  std::vector<uint8_t> &out) const {
  out.clear();
  if (size == 0) {
    return true;
  }
  for (const NativeLinkedMemoryRange &range : MemoryRanges_) {
    if (!range.Readable || !range.contains(va)) {
      continue;
    }
    uint64_t offset = va - range.Start;
    if (size > range.Bytes.size() || offset > range.Bytes.size() - size) {
      return false;
    }
    out.assign(range.Bytes.begin() + static_cast<size_t>(offset),
               range.Bytes.begin() + static_cast<size_t>(offset + size));
    return true;
  }
  return false;
}

std::optional<uint64_t>
NativeLinkedImage::readRawPointer(uint64_t va) const {
  std::vector<uint8_t> bytes;
  if (!readBytes(va, PointerSize_, bytes) || bytes.size() != PointerSize_) {
    return std::nullopt;
  }
  uint64_t value = 0;
  for (uint32_t index = 0; index < PointerSize_; ++index) {
    value |= static_cast<uint64_t>(bytes[index]) << (index * 8);
  }
  return value;
}

std::optional<uint64_t>
NativeLinkedImage::readRelocatedPointer(uint64_t va) const {
  auto relocated = RelocatedPointers_.find(va);
  if (relocated != RelocatedPointers_.end()) {
    return relocated->second;
  }
  return readRawPointer(va);
}

bool NativeLinkedImage::isMappedAddress(uint64_t va) const {
  for (const NativeLinkedMemoryRange &range : MemoryRanges_) {
    if (range.contains(va)) {
      return true;
    }
  }
  return false;
}

bool NativeLinkedImage::isExecutableAddress(uint64_t va) const {
  for (const NativeLinkedMemoryRange &range : MemoryRanges_) {
    if (range.Executable && range.contains(va)) {
      return true;
    }
  }
  return false;
}

bool NativeLinkedImage::isRelroAddress(uint64_t va) const {
  for (const NativeAddressRange &range : RelroRanges_) {
    if (range.contains(va)) {
      return true;
    }
  }
  return false;
}

bool NativeLinkedImage::isWritableInLoadSegments(uint64_t va) const {
  for (const NativeLinkedMemoryRange &range : MemoryRanges_) {
    if (range.Writable && range.contains(va)) {
      return true;
    }
  }
  return false;
}

bool NativeLinkedImage::isWritableAtRuntime(uint64_t va) const {
  return isWritableInLoadSegments(va) && !isRelroAddress(va);
}

const NativeLinkedSection *
NativeLinkedImage::findSection(const std::string &name) const {
  for (const NativeLinkedSection &section : Sections_) {
    if (section.Name == name) {
      return &section;
    }
  }
  return nullptr;
}

const NativeLinkedEntity *
NativeLinkedImage::entityAtAddress(uint64_t va) const {
  for (const NativeLinkedEntity &entity : Entities_) {
    if (entity.Address && *entity.Address == va) {
      return &entity;
    }
  }
  return nullptr;
}

const NativeLinkedEntity *
NativeLinkedImage::entityByName(const std::string &name) const {
  for (const NativeLinkedEntity &entity : Entities_) {
    if (entity.Name == name) {
      return &entity;
    }
    if (std::find(entity.Aliases.begin(), entity.Aliases.end(), name) !=
        entity.Aliases.end()) {
      return &entity;
    }
  }
  return nullptr;
}

const NativeRelocatedSlot *
NativeLinkedImage::relocationAt(uint64_t va) const {
  auto it = RelocationIndexByAddress_.find(va);
  if (it == RelocationIndexByAddress_.end() || it->second >= Relocations_.size()) {
    return nullptr;
  }
  return &Relocations_[it->second];
}

const NativeLinkedPltEntry *
NativeLinkedImage::pltEntryAtStub(uint64_t va) const {
  for (const NativeLinkedPltEntry &entry : PltEntries_) {
    if (entry.StubAddress == va) {
      return &entry;
    }
  }
  return nullptr;
}

const NativeLinkedPltEntry *
NativeLinkedImage::pltEntryAtGot(uint64_t va) const {
  for (const NativeLinkedPltEntry &entry : PltEntries_) {
    if (entry.GotAddress == va) {
      return &entry;
    }
  }
  return nullptr;
}

bool NativeLinkedImage::isRuntimeGlueAddress(uint64_t va) const {
  if (RuntimeGlueAddresses_.find(va) != RuntimeGlueAddresses_.end()) {
    return true;
  }
  for (const NativeLinkedSection &section : Sections_) {
    if (isRuntimeGlueSectionName(section.Name) &&
        section.Address <= va && va - section.Address < section.Size &&
        section.Size != 0) {
      return true;
    }
  }
  const NativeLinkedEntity *entity = entityAtAddress(va);
  if (entity != nullptr && entity->Role == NativeEntityRole::RuntimeGlue) {
    return true;
  }
  return isX86GlibcStartPattern(*this, va);
}

NativeLinkedImage NativeLinkedImage::build(const LIEF::ELF::Binary &binary) {
  NativeLinkedImage image;
  image.Arch_ = binary.header().machine_type();
  image.PointerSize_ = binary.ptr_size();
  if (image.PointerSize_ == 0) {
    image.PointerSize_ = image.Arch_ == LIEF::ELF::ARCH::I386 ? 4 : 8;
  }

  switch (binary.header().file_type()) {
  case LIEF::ELF::Header::FILE_TYPE::EXEC:
    image.BinaryKind_ = NativeBinaryKind::Executable;
    break;
  case LIEF::ELF::Header::FILE_TYPE::DYN:
    image.BinaryKind_ = NativeBinaryKind::PieOrShared;
    break;
  case LIEF::ELF::Header::FILE_TYPE::REL:
    image.BinaryKind_ = NativeBinaryKind::Relocatable;
    break;
  default:
    image.BinaryKind_ = NativeBinaryKind::Executable;
    break;
  }

  const NativeLinkArchTraits *traits = traitsForArch(image.Arch_);
  if (traits == nullptr) {
    image.Notes_.push_back(
        "native linked image currently classifies relocations for x86-64, "
        "i386, and aarch64 only");
  }

  // PT_LOAD segments, sorted, with .bss (memsz beyond filesz) zero filled.
  for (const LIEF::ELF::Segment &segment : binary.segments()) {
    if (segment.type() == LIEF::ELF::Segment::TYPE::GNU_RELRO) {
      NativeAddressRange range;
      range.Start = segment.virtual_address();
      range.End = range.Start + segment.virtual_size();
      image.RelroRanges_.push_back(range);
      continue;
    }
    if (segment.type() == LIEF::ELF::Segment::TYPE::TLS &&
        !image.TlsTemplate_.Present) {
      image.TlsTemplate_.VirtualAddress = segment.virtual_address();
      image.TlsTemplate_.FileSize = segment.content().size();
      image.TlsTemplate_.MemSize = segment.virtual_size();
      image.TlsTemplate_.Alignment = segment.alignment();
      image.TlsTemplate_.Present = true;
      continue;
    }
    if (segment.type() != LIEF::ELF::Segment::TYPE::LOAD) {
      continue;
    }
    NativeLinkedMemoryRange range;
    range.Start = segment.virtual_address();
    range.Size = segment.virtual_size();
    range.Readable = segment.has(LIEF::ELF::Segment::FLAGS::R);
    range.Writable = segment.has(LIEF::ELF::Segment::FLAGS::W);
    range.Executable = segment.has(LIEF::ELF::Segment::FLAGS::X);
    auto content = segment.content();
    range.Bytes.assign(content.begin(), content.end());
    range.Bytes.resize(static_cast<size_t>(range.Size));
    image.MemoryRanges_.push_back(std::move(range));
  }
  std::sort(image.MemoryRanges_.begin(), image.MemoryRanges_.end(),
            [](const NativeLinkedMemoryRange &lhs,
               const NativeLinkedMemoryRange &rhs) {
              return lhs.Start < rhs.Start;
            });

  for (const LIEF::ELF::Section &section : binary.sections()) {
    NativeLinkedSection info;
    info.Name = section.name();
    info.Address = section.virtual_address();
    info.Size = section.size();
    info.Executable = section.has(LIEF::ELF::Section::FLAGS::EXECINSTR);
    info.Writable = section.has(LIEF::ELF::Section::FLAGS::WRITE);
    info.Alloc = section.has(LIEF::ELF::Section::FLAGS::ALLOC);
    image.Sections_.push_back(std::move(info));
  }

  // Dynamic entries: TEXTREL / BIND_NOW flags and startup hooks.
  uint64_t initArray = 0, initArraySize = 0;
  uint64_t preinitArray = 0, preinitArraySize = 0;
  uint64_t finiArray = 0, finiArraySize = 0;
  image.StartupHooks_.EntryPoint = binary.entrypoint();
  for (const LIEF::ELF::DynamicEntry &entry : binary.dynamic_entries()) {
    const uint64_t value = entry.value();
    // Note: no RTTI downcast to DynamicEntryFlags here (LIEF is built
    // without RTTI); the raw DT_FLAGS / DT_FLAGS_1 values below carry
    // DF_TEXTREL / DF_BIND_NOW / DF_1_NOW in their low bits.
    switch (entry.tag()) {
    case LIEF::ELF::DynamicEntry::TAG::TEXTREL:
      image.HasTextRelocations_ = true;
      break;
    case LIEF::ELF::DynamicEntry::TAG::BIND_NOW:
      image.BindNow_ = true;
      break;
    case LIEF::ELF::DynamicEntry::TAG::FLAGS:
      if ((value & 0x4) != 0) { // DF_TEXTREL
        image.HasTextRelocations_ = true;
      }
      if ((value & 0x8) != 0) { // DF_BIND_NOW
        image.BindNow_ = true;
      }
      break;
    case LIEF::ELF::DynamicEntry::TAG::FLAGS_1:
      if ((value & 0x1) != 0) { // DF_1_NOW
        image.BindNow_ = true;
      }
      break;
    case LIEF::ELF::DynamicEntry::TAG::INIT:
      image.StartupHooks_.DtInit = value;
      break;
    case LIEF::ELF::DynamicEntry::TAG::FINI:
      image.StartupHooks_.DtFini = value;
      break;
    case LIEF::ELF::DynamicEntry::TAG::INIT_ARRAY:
      initArray = value;
      break;
    case LIEF::ELF::DynamicEntry::TAG::INIT_ARRAYSZ:
      initArraySize = value;
      break;
    case LIEF::ELF::DynamicEntry::TAG::PREINIT_ARRAY:
      preinitArray = value;
      break;
    case LIEF::ELF::DynamicEntry::TAG::PREINIT_ARRAYSZ:
      preinitArraySize = value;
      break;
    case LIEF::ELF::DynamicEntry::TAG::FINI_ARRAY:
      finiArray = value;
      break;
    case LIEF::ELF::DynamicEntry::TAG::FINI_ARRAYSZ:
      finiArraySize = value;
      break;
    default:
      break;
    }
  }

  auto findEntityIdByName = [&image](const std::string &name,
                                     bool preferExternalData) -> std::optional<uint64_t> {
    const NativeLinkedEntity *fallback = nullptr;
    for (const NativeLinkedEntity &entity : image.Entities_) {
      bool matches = entity.Name == name ||
                     std::find(entity.Aliases.begin(), entity.Aliases.end(),
                               name) != entity.Aliases.end();
      if (!matches) {
        continue;
      }
      if (preferExternalData &&
          entity.Kind != NativeEntityKind::ExternalData) {
        if (fallback == nullptr) {
          fallback = &entity;
        }
        continue;
      }
      return entity.Id;
    }
    if (fallback != nullptr) {
      return fallback->Id;
    }
    return std::nullopt;
  };

  auto findEntityIdByAddress = [&image](uint64_t address) -> std::optional<uint64_t> {
    for (const NativeLinkedEntity &entity : image.Entities_) {
      if (entity.Address && *entity.Address == address &&
          entity.Kind != NativeEntityKind::PltStub) {
        return entity.Id;
      }
    }
    return std::nullopt;
  };

  // Unified symbol space: .symtab + .dynsym, merged by (address, kind)
  // for defined symbols and by (name, kind) for undefined ones.
  {
    std::map<std::string, size_t> entityIndexByKey;
    auto addSymbol = [&](const LIEF::ELF::Symbol &symbol, bool isDynamic) {
      std::string name = symbol.name();
      if (name.empty()) {
        return;
      }
      // SHN_UNDEF == 0; mirrors SECTION_INDEX::UNDEF without relying on
      // a to_value helper for that enum.
      const bool undef = symbol.shndx() == 0;
      const uint64_t value = symbol.value();
      NativeEntityKind kind = NativeEntityKind::Unknown;
      switch (symbol.type()) {
      case LIEF::ELF::Symbol::TYPE::FUNC:
        kind = undef ? NativeEntityKind::ExternalFunction
                     : NativeEntityKind::InternalFunction;
        break;
      case LIEF::ELF::Symbol::TYPE::GNU_IFUNC:
        kind = NativeEntityKind::Ifunc;
        break;
      case LIEF::ELF::Symbol::TYPE::OBJECT:
      case LIEF::ELF::Symbol::TYPE::COMMON:
        kind = undef ? NativeEntityKind::ExternalData
                     : NativeEntityKind::InternalData;
        break;
      case LIEF::ELF::Symbol::TYPE::TLS:
        kind = NativeEntityKind::TlsObject;
        break;
      default:
        if (!undef && image.isExecutableAddress(value)) {
          kind = NativeEntityKind::InternalFunction;
        } else if (!undef) {
          kind = NativeEntityKind::InternalData;
        } else {
          kind = NativeEntityKind::Unknown;
        }
        break;
      }

      std::string key;
      if (undef) {
        key = "undef:" + name + ":" +
              std::to_string(static_cast<int>(kind));
      } else {
        key = "addr:" + std::to_string(value) + ":" +
              std::to_string(static_cast<int>(kind));
      }
      auto existing = entityIndexByKey.find(key);
      if (existing != entityIndexByKey.end()) {
        NativeLinkedEntity &entity = image.Entities_[existing->second];
        if (entity.Name != name &&
            std::find(entity.Aliases.begin(), entity.Aliases.end(), name) ==
                entity.Aliases.end()) {
          entity.Aliases.push_back(name);
        }
        entity.IsWeak = entity.IsWeak || symbol.is_weak();
        entity.IsExported = entity.IsExported || symbol.is_exported();
        entity.IsDynamic = entity.IsDynamic || isDynamic;
        entity.Size = std::max(entity.Size, symbol.size());
        if (isRuntimeGlueName(name)) {
          entity.Role = NativeEntityRole::RuntimeGlue;
        }
        return;
      }

      NativeLinkedEntity entity;
      entity.Id = image.Entities_.size();
      entity.Kind = kind;
      entity.Role = NativeEntityRole::Application;
      if (!undef) {
        entity.Address = value;
      }
      entity.Size = symbol.size();
      entity.Name = name;
      entity.IsWeak = symbol.is_weak();
      entity.IsExported = symbol.is_exported();
      entity.IsDynamic = isDynamic;
      if (isRuntimeGlueName(name)) {
        entity.Role = NativeEntityRole::RuntimeGlue;
      } else if (entity.Address) {
        for (const NativeLinkedSection &section : image.Sections_) {
          if (isRuntimeGlueSectionName(section.Name) &&
              section.Size != 0 && *entity.Address >= section.Address &&
              *entity.Address - section.Address < section.Size) {
            entity.Role = NativeEntityRole::RuntimeGlue;
            break;
          }
        }
      }
      if (entity.Role == NativeEntityRole::RuntimeGlue && entity.Address) {
        image.RuntimeGlueAddresses_.insert(*entity.Address);
      }
      entityIndexByKey[key] = image.Entities_.size();
      image.Entities_.push_back(std::move(entity));
    };

    for (const LIEF::ELF::Symbol &symbol : binary.symbols()) {
      addSymbol(symbol, false);
    }
    for (const LIEF::ELF::Symbol &symbol : binary.dynamic_symbols()) {
      addSymbol(symbol, true);
    }
  }

  // Relocation engine, driven by the arch traits table.
  for (const LIEF::ELF::Relocation &relocation : binary.relocations()) {
    NativeRelocatedSlot info;
    info.SlotAddress = relocation.address();
    info.RawType = relocValue(relocation.type());
    info.RawTypeName = relocationTypeName(relocation);
    info.TableKind = relocationPurposeName(relocation);
    info.Kind = traits != nullptr ? traits->classify(info.RawType)
                                  : NativeRelocationKind::Unsupported;
    info.Width = traits != nullptr
                     ? traits->widthFor(info.RawType, image.PointerSize_)
                     : image.PointerSize_;
    info.Addend = relocation.addend();

    if (const LIEF::ELF::Symbol *symbol = relocation.symbol()) {
      info.SymbolName = symbol->name();
      info.SymbolValue = symbol->value();
      info.SymbolIsFunction =
          symbol->type() == LIEF::ELF::Symbol::TYPE::FUNC ||
          symbol->type() == LIEF::ELF::Symbol::TYPE::GNU_IFUNC;
      info.SymbolIsObject =
          symbol->type() == LIEF::ELF::Symbol::TYPE::OBJECT ||
          symbol->type() == LIEF::ELF::Symbol::TYPE::COMMON;
    }

    // i386 REL relocations store the addend in the relocated word.
    // For Relative/IRelative slots that word is an unsigned 32-bit
    // link-time virtual address, so it must not be sign-extended.
    auto implicitAddend = [&]() -> std::optional<int64_t> {
      std::optional<uint64_t> raw = image.readRawPointer(info.SlotAddress);
      if (!raw) {
        return std::nullopt;
      }
      return static_cast<int64_t>(*raw);
    };
    auto effectiveAddend = [&]() -> std::optional<int64_t> {
      if (image.Arch_ == LIEF::ELF::ARCH::I386) {
        return implicitAddend();
      }
      return relocation.addend();
    };

    switch (info.Kind) {
    case NativeRelocationKind::Relative: {
      std::optional<int64_t> addend = effectiveAddend();
      if (addend) {
        info.Addend = *addend;
        info.ComputedValue = static_cast<uint64_t>(*addend);
        info.Status = "applied";
        image.RelocatedPointers_[info.SlotAddress] = *info.ComputedValue;
      } else {
        info.Status = "unsupported";
        image.Notes_.push_back("could not read implicit relocation addend at " +
                               hexAddress(info.SlotAddress));
      }
      break;
    }
    case NativeRelocationKind::GlobDat: {
      // i386 Elf32_Rel GLOB_DAT has no addend (formula is just S);
      // never fold the slot contents in as an implicit addend.
      if (info.SymbolValue != 0) {
        info.ComputedValue =
            info.SymbolValue + static_cast<uint64_t>(info.Addend);
        image.RelocatedPointers_[info.SlotAddress] = *info.ComputedValue;
        info.Status = "applied";
      } else {
        info.Status = "external";
      }
      break;
    }
    case NativeRelocationKind::JumpSlot:
      info.Status = "external";
      break;
    case NativeRelocationKind::Absolute: {
      if (image.Arch_ == LIEF::ELF::ARCH::I386) {
        if (auto addend = implicitAddend()) {
          info.Addend = *addend;
        }
      }
      if (info.SymbolValue == 0 && !info.SymbolName.empty()) {
        info.Status = "external";
      } else if (info.SymbolValue != 0) {
        info.ComputedValue =
            info.SymbolValue + static_cast<uint64_t>(info.Addend);
        info.Status = "applied";
        image.RelocatedPointers_[info.SlotAddress] = *info.ComputedValue;
      } else {
        info.Status = "unsupported";
      }
      break;
    }
    case NativeRelocationKind::Copy:
      info.Status = "copy";
      break;
    case NativeRelocationKind::IRelative: {
      std::optional<int64_t> addend = effectiveAddend();
      if (addend) {
        info.Addend = *addend;
        info.ComputedValue = static_cast<uint64_t>(*addend);
        info.Status = "resolver";
      } else {
        info.Status = "unsupported";
        image.Notes_.push_back("could not read implicit resolver addend at " +
                               hexAddress(info.SlotAddress));
      }
      break;
    }
    case NativeRelocationKind::TlsTpOff:
    case NativeRelocationKind::TlsDtpMod:
    case NativeRelocationKind::TlsDtpOff:
      info.Status = "tls";
      break;
    case NativeRelocationKind::Unsupported:
    default:
      info.Status = "unsupported";
      break;
    }

    info.IsRelroImmutable =
        image.isRelroAddress(info.SlotAddress) ||
        !image.isWritableInLoadSegments(info.SlotAddress);
    info.IsLazyPlt = info.Kind == NativeRelocationKind::JumpSlot &&
                     !image.BindNow_;

    if (!info.SymbolName.empty()) {
      info.TargetEntityId = findEntityIdByName(
          info.SymbolName, info.Kind == NativeRelocationKind::Copy);
    }
    if (!info.TargetEntityId && info.ComputedValue &&
        info.Kind == NativeRelocationKind::Relative) {
      info.TargetEntityId = findEntityIdByAddress(*info.ComputedValue);
    }
    if (!info.TargetEntityId && info.SymbolValue != 0) {
      info.TargetEntityId = findEntityIdByAddress(info.SymbolValue);
    }
    if (!info.TargetEntityId && info.Kind == NativeRelocationKind::Copy &&
        info.SlotAddress != 0) {
      // A COPY slot itself is the storage of the external object.
      info.TargetEntityId = findEntityIdByAddress(info.SlotAddress);
    }

    image.RelocationIndexByAddress_[info.SlotAddress] =
        image.Relocations_.size();
    image.Relocations_.push_back(std::move(info));
  }

  // PLT parsing.
  {
    std::vector<const NativeRelocatedSlot *> jumpSlots;
    std::vector<const NativeRelocatedSlot *> globDatFunctions;
    for (const NativeRelocatedSlot &slot : image.Relocations_) {
      if (slot.Kind == NativeRelocationKind::JumpSlot) {
        jumpSlots.push_back(&slot);
      } else if (slot.Kind == NativeRelocationKind::GlobDat &&
                 slot.SymbolIsFunction && !slot.SymbolName.empty()) {
        globDatFunctions.push_back(&slot);
      }
    }
    auto bySlotAddress = [](const NativeRelocatedSlot *lhs,
                            const NativeRelocatedSlot *rhs) {
      return lhs->SlotAddress < rhs->SlotAddress;
    };
    std::sort(jumpSlots.begin(), jumpSlots.end(), bySlotAddress);
    std::sort(globDatFunctions.begin(), globDatFunctions.end(),
              bySlotAddress);

    if (!jumpSlots.empty()) {
      const NativeLinkedSection *pltSec = image.findSection(".plt.sec");
      const NativeLinkedSection *plt = image.findSection(".plt");
      if (image.Arch_ == LIEF::ELF::ARCH::AARCH64) {
        auto readWord = [&image](uint64_t address, uint32_t &value) {
          std::vector<uint8_t> bytes;
          if (!image.readBytes(address, 4, bytes) || bytes.size() != 4) {
            return false;
          }
          value = static_cast<uint32_t>(bytes[0]) |
                  (static_cast<uint32_t>(bytes[1]) << 8) |
                  (static_cast<uint32_t>(bytes[2]) << 16) |
                  (static_cast<uint32_t>(bytes[3]) << 24);
          return true;
        };
        auto findSlot = [&](uint64_t gotAddress) -> const NativeRelocatedSlot * {
          auto match = [gotAddress](const NativeRelocatedSlot *slot) {
            return slot->SlotAddress == gotAddress;
          };
          if (auto it = std::find_if(jumpSlots.begin(), jumpSlots.end(), match);
              it != jumpSlots.end()) {
            return *it;
          }
          if (auto it =
                  std::find_if(globDatFunctions.begin(),
                               globDatFunctions.end(), match);
              it != globDatFunctions.end()) {
            return *it;
          }
          return nullptr;
        };
        std::set<uint64_t> matchedGots;
        auto scanPltSection = [&](const NativeLinkedSection *section) {
          if (section == nullptr || section->Size < 8) {
            return;
          }
          for (uint64_t offset = 0; offset + 4 <= section->Size;
               offset += 4) {
            uint64_t insnAddress = section->Address + offset;
            uint32_t adrp = 0;
            if (!readWord(insnAddress, adrp) ||
                (adrp & 0x9f00001f) != 0x90000010) {
              continue;
            }
            uint32_t ldr = 0;
            if (!readWord(insnAddress + 4, ldr) ||
                (ldr & 0xffc003ff) != 0xf9400211) {
              continue;
            }
            uint32_t immlo = (adrp >> 29) & 0x3;
            uint32_t immhi = (adrp >> 5) & 0x7ffff;
            int64_t pageOffset = static_cast<int64_t>((immhi << 2) | immlo);
            if ((pageOffset & (int64_t{1} << 20)) != 0) {
              pageOffset -= int64_t{1} << 21;
            }
            uint64_t pageAddress =
                (insnAddress & ~uint64_t{0xfff}) +
                (static_cast<uint64_t>(pageOffset) << 12);
            uint32_t uimm12 = (ldr >> 10) & 0xfff;
            uint64_t gotAddress = pageAddress + uint64_t{uimm12} * 8;
            const NativeRelocatedSlot *slot = findSlot(gotAddress);
            if (slot == nullptr || !matchedGots.insert(gotAddress).second) {
              continue;
            }
            uint64_t stubAddress = insnAddress;
            if (offset >= 4) {
              uint32_t previous = 0;
              if (readWord(insnAddress - 4, previous) &&
                  previous == 0xd503245f) {
                stubAddress = insnAddress - 4;
              }
            }
            NativeLinkedPltEntry entry;
            entry.StubAddress = stubAddress;
            entry.GotAddress = gotAddress;
            entry.SymbolName = slot->SymbolName;
            entry.TargetEntityId =
                findEntityIdByName(entry.SymbolName, false);
            image.PltEntries_.push_back(std::move(entry));
          }
        };
        scanPltSection(pltSec);
        scanPltSection(plt);
        if (image.PltEntries_.empty()) {
          // Standard AArch64 .plt layout: a 32-byte PLT0 header followed by
          // 16-byte entries (adrp; ldr; add; br, optionally prefixed by bti).
          bool matched = false;
          if (plt != nullptr && plt->Size >= 32 &&
              (plt->Size - 32) / 16 >= jumpSlots.size()) {
            for (size_t index = 0; index < jumpSlots.size(); ++index) {
              NativeLinkedPltEntry entry;
              entry.StubAddress = plt->Address + 32 + index * 16;
              entry.GotAddress = jumpSlots[index]->SlotAddress;
              entry.SymbolName = jumpSlots[index]->SymbolName;
              entry.TargetEntityId =
                  findEntityIdByName(entry.SymbolName, false);
              image.PltEntries_.push_back(std::move(entry));
            }
            matched = true;
          }
          if (!matched) {
            image.Notes_.push_back(
                "could not match PLT stubs to jump-slot relocations");
          }
        }
      } else {
        uint64_t stubStart = 0;
        bool usesLegacyPlt = false;
        bool matched = false;
        if (pltSec != nullptr && pltSec->Size / 16 >= jumpSlots.size()) {
          stubStart = pltSec->Address;
          matched = true;
        } else if (plt != nullptr && plt->Size >= 32 &&
                   (plt->Size / 16) - 1 >= jumpSlots.size()) {
          stubStart = plt->Address + 16;
          usesLegacyPlt = true;
          matched = true;
        }
        if (!matched) {
          image.Notes_.push_back(
              "could not match PLT stubs to jump-slot relocations");
        } else {
          for (size_t index = 0; index < jumpSlots.size(); ++index) {
            NativeLinkedPltEntry entry;
            entry.StubAddress = stubStart + index * 16;
            entry.GotAddress = jumpSlots[index]->SlotAddress;
            entry.SymbolName = jumpSlots[index]->SymbolName;
            entry.TargetEntityId =
                findEntityIdByName(entry.SymbolName, false);
            image.PltEntries_.push_back(std::move(entry));
          }
          if (usesLegacyPlt) {
            image.Notes_.push_back(
                "PLT external mapping uses legacy .plt entries");
          }
        }
      }
    }

    if (image.Arch_ == LIEF::ELF::ARCH::X86_64 &&
        (!globDatFunctions.empty() || !jumpSlots.empty())) {
      const NativeLinkedSection *pltGot = image.findSection(".plt.got");
      if (pltGot != nullptr) {
        if (pltGot->Size % 8 != 0) {
          image.Notes_.push_back(
              "could not match .plt.got stubs: unexpected section size");
        } else {
          // .plt.got stubs come in two x86-64 forms:
          //  - 16-byte CET: endbr64; jmp *disp(%rip)
          //    (f3 0f 1e fa ff 25 <disp32>), got = stub + 10 + disp;
          //  - 8-byte non-CET: jmp *disp(%rip)
          //    (ff 25 <disp32> 66 90), got = stub + 6 + disp.
          // Scan at 8-byte granularity so mixed sections and odd counts
          // of 8-byte stubs (e.g. a 24-byte .plt.got) are handled; a
          // recognized CET stub advances by its full 16-byte stride.
          // .plt.got slots are normally GLOB_DAT, but also accept a
          // JUMP_SLOT slot address as a fallback.
          std::vector<const NativeRelocatedSlot *> pltGotRelocations =
              globDatFunctions;
          for (const NativeRelocatedSlot *slot : jumpSlots) {
            bool alreadyPresent = std::any_of(
                pltGotRelocations.begin(), pltGotRelocations.end(),
                [slot](const NativeRelocatedSlot *candidate) {
                  return candidate->SlotAddress == slot->SlotAddress;
                });
            if (!alreadyPresent) {
              pltGotRelocations.push_back(slot);
            }
          }
          auto displacementAt = [](const std::vector<uint8_t> &bytes,
                                   size_t dispOffset) {
            uint32_t rawDisplacement = 0;
            for (size_t byteIndex = 0; byteIndex < 4; ++byteIndex) {
              rawDisplacement |=
                  static_cast<uint32_t>(bytes[dispOffset + byteIndex])
                  << (byteIndex * 8);
            }
            return static_cast<int32_t>(rawDisplacement);
          };
          for (uint64_t offset = 0; offset < pltGot->Size;) {
            uint64_t stubAddress = pltGot->Address + offset;
            uint64_t remaining = pltGot->Size - offset;
            uint64_t stride = 8;
            bool recognized = false;
            int64_t instructionLength = 0;
            int32_t displacement = 0;
            std::vector<uint8_t> stubBytes;
            if (remaining >= 10 &&
                image.readBytes(stubAddress, 10, stubBytes) &&
                stubBytes.size() == 10 && stubBytes[0] == 0xf3 &&
                stubBytes[1] == 0x0f && stubBytes[2] == 0x1e &&
                stubBytes[3] == 0xfa && stubBytes[4] == 0xff &&
                stubBytes[5] == 0x25) {
              // endbr64; jmp *disp(%rip)
              recognized = true;
              instructionLength = 10;
              stride = 16;
              displacement = displacementAt(stubBytes, 6);
            } else if (remaining >= 6 &&
                       image.readBytes(stubAddress, 6, stubBytes) &&
                       stubBytes.size() == 6 && stubBytes[0] == 0xff &&
                       stubBytes[1] == 0x25) {
              // jmp *disp(%rip) (non-CET, padded to 8 bytes)
              recognized = true;
              instructionLength = 6;
              stride = 8;
              displacement = displacementAt(stubBytes, 2);
            }
            if (recognized) {
              uint64_t gotAddress = stubAddress + instructionLength +
                                    static_cast<int64_t>(displacement);
              auto relocationIt = std::find_if(
                  pltGotRelocations.begin(), pltGotRelocations.end(),
                  [gotAddress](const NativeRelocatedSlot *slot) {
                    return slot->SlotAddress == gotAddress;
                  });
              if (relocationIt != pltGotRelocations.end()) {
                NativeLinkedPltEntry entry;
                entry.StubAddress = stubAddress;
                entry.GotAddress = gotAddress;
                entry.SymbolName = (*relocationIt)->SymbolName;
                entry.TargetEntityId =
                    findEntityIdByName(entry.SymbolName, false);
                image.PltEntries_.push_back(std::move(entry));
              }
            }
            offset += std::min(stride, remaining);
          }
        }
      }
    }

    if (image.findSection(".plt") != nullptr) {
      if (const NativeLinkedSection *gotPlt =
              image.findSection(".got.plt")) {
        image.Plt0GotSlot_ =
            gotPlt->Address + 2ull * image.PointerSize_;
      } else if (const NativeLinkedSection *got =
                     image.findSection(".got")) {
        image.Plt0GotSlot_ = got->Address + 2ull * image.PointerSize_;
      }
    }

    for (const NativeLinkedPltEntry &entry : image.PltEntries_) {
      NativeLinkedEntity entity;
      entity.Id = image.Entities_.size();
      entity.Kind = NativeEntityKind::PltStub;
      entity.Role = NativeEntityRole::LinkTrampoline;
      entity.Address = entry.StubAddress;
      entity.Size = 16;
      entity.Name = entry.SymbolName;
      entity.IsDynamic = true;
      image.Entities_.push_back(std::move(entity));
    }
  }

  // Startup hooks: read through relocated pointers so RELATIVE entries
  // in init/fini arrays resolve to their link-time targets.
  auto readPointerArray = [&image](uint64_t arrayAddress, uint64_t arraySize,
                                   std::vector<uint64_t> &out) {
    if (arrayAddress == 0 || arraySize == 0 || image.PointerSize_ == 0) {
      return;
    }
    uint64_t count = arraySize / image.PointerSize_;
    out.reserve(static_cast<size_t>(count));
    for (uint64_t index = 0; index < count; ++index) {
      std::optional<uint64_t> value =
          image.readRelocatedPointer(arrayAddress + index * image.PointerSize_);
      if (value) {
        out.push_back(*value);
      }
    }
  };
  readPointerArray(preinitArray, preinitArraySize,
                   image.StartupHooks_.PreInitArray);
  readPointerArray(initArray, initArraySize, image.StartupHooks_.InitArray);
  readPointerArray(finiArray, finiArraySize, image.StartupHooks_.FiniArray);

  auto markRuntimeGlue = [&image](uint64_t address) {
    if (address != 0) {
      image.RuntimeGlueAddresses_.insert(address);
    }
  };
  markRuntimeGlue(image.StartupHooks_.EntryPoint);
  markRuntimeGlue(image.StartupHooks_.DtInit);
  markRuntimeGlue(image.StartupHooks_.DtFini);
  for (uint64_t address : image.StartupHooks_.PreInitArray) {
    markRuntimeGlue(address);
  }
  for (uint64_t address : image.StartupHooks_.InitArray) {
    markRuntimeGlue(address);
  }
  for (uint64_t address : image.StartupHooks_.FiniArray) {
    markRuntimeGlue(address);
  }
  for (NativeLinkedEntity &entity : image.Entities_) {
    if (entity.Address &&
        image.RuntimeGlueAddresses_.find(*entity.Address) !=
            image.RuntimeGlueAddresses_.end() &&
        entity.Kind != NativeEntityKind::PltStub) {
      entity.Role = NativeEntityRole::RuntimeGlue;
    }
  }

  return image;
}

NativeLinkedImage NativeLinkedImage::build(const LIEF::PE::Binary &binary) {
  NativeLinkedImage image;
  image.Format_ = NativeBinaryFormat::Pe;
  if (binary.header().machine() != LIEF::PE::Header::MACHINE_TYPES::AMD64) {
    throw std::runtime_error(
        "NativeLinkedImage::build(PE) supports AMD64 PE32+ only");
  }
  image.PointerSize_ = 8;
  image.Arch_ = LIEF::ELF::ARCH::X86_64;
  if (binary.header().has_characteristic(
          LIEF::PE::Header::CHARACTERISTICS::DLL)) {
    image.BinaryKind_ = NativeBinaryKind::SharedLibrary;
  } else {
    image.BinaryKind_ = NativeBinaryKind::Executable;
  }

  const uint64_t imageBase = binary.optional_header().imagebase();

  for (const LIEF::PE::Section &section : binary.sections()) {
    const uint64_t address = imageBase + section.virtual_address();
    auto content = section.content();
    const uint64_t size =
        std::max<uint64_t>(section.virtual_size(), content.size());

    NativeLinkedMemoryRange range;
    range.Start = address;
    range.Size = size;
    range.Readable = section.has_characteristic(
        LIEF::PE::Section::CHARACTERISTICS::MEM_READ);
    range.Writable = section.has_characteristic(
        LIEF::PE::Section::CHARACTERISTICS::MEM_WRITE);
    range.Executable = section.has_characteristic(
        LIEF::PE::Section::CHARACTERISTICS::MEM_EXECUTE);
    range.Bytes.assign(content.begin(), content.end());
    range.Bytes.resize(static_cast<size_t>(size), 0);
    image.MemoryRanges_.push_back(std::move(range));

    NativeLinkedSection info;
    info.Name = section.name();
    info.Address = address;
    info.Size = size;
    info.Executable = image.MemoryRanges_.back().Executable;
    info.Writable = image.MemoryRanges_.back().Writable;
    info.Alloc = true;
    image.Sections_.push_back(std::move(info));
  }
  std::sort(image.MemoryRanges_.begin(), image.MemoryRanges_.end(),
            [](const NativeLinkedMemoryRange &lhs,
               const NativeLinkedMemoryRange &rhs) {
              return lhs.Start < rhs.Start;
            });

  // IAT slots: LIEF 0.16.6 ImportEntry::iat_address() returns an RVA (the
  // import address table RVA plus the entry index), so add the image base.
  std::map<std::string, uint64_t> externalEntityIds;
  auto externalEntityIdFor = [&](const std::string &name) -> uint64_t {
    auto found = externalEntityIds.find(name);
    if (found != externalEntityIds.end()) {
      return found->second;
    }
    NativeLinkedEntity entity;
    entity.Id = image.Entities_.size();
    entity.Kind = NativeEntityKind::ExternalFunction;
    entity.Role = NativeEntityRole::Application;
    entity.Name = name;
    entity.IsDynamic = true;
    image.Entities_.push_back(std::move(entity));
    externalEntityIds.emplace(name, image.Entities_.size() - 1);
    return image.Entities_.size() - 1;
  };

  for (const LIEF::PE::Import &import : binary.imports()) {
    const std::string &dllName = import.name();
    for (const LIEF::PE::ImportEntry &entry : import.entries()) {
      std::string symbolName = entry.name();
      if (symbolName.empty() && entry.is_ordinal()) {
        symbolName = "ord_" + dllName + "_" +
                     std::to_string(entry.ordinal());
      }
      if (symbolName.empty()) {
        continue;
      }
      const uint64_t iatRva = entry.iat_address();
      if (iatRva == 0) {
        continue;
      }
      const uint64_t slotAddress = imageBase + iatRva;
      const uint64_t entityId = externalEntityIdFor(symbolName);

      NativeRelocatedSlot slot;
      slot.SlotAddress = slotAddress;
      slot.Width = 8;
      slot.RawTypeName = "PE_IAT";
      slot.TableKind = "iat";
      slot.Kind = NativeRelocationKind::GlobDat;
      slot.Status = "external";
      slot.TargetEntityId = entityId;
      slot.SymbolName = symbolName;
      slot.SymbolIsFunction = true;
      slot.IsRelroImmutable = true;
      image.RelocationIndexByAddress_[slotAddress] = image.Relocations_.size();
      image.Relocations_.push_back(std::move(slot));
    }
  }

  if (const LIEF::PE::Export *exports = binary.get_export()) {
    std::map<uint64_t, uint64_t> entityIdByAddress;
    for (const LIEF::PE::ExportEntry &entry : exports->entries()) {
      if (entry.is_forwarded()) {
        continue;
      }
      const uint32_t rva = entry.address();
      if (rva == 0) {
        continue;
      }
      const uint64_t address = imageBase + rva;
      if (!image.isExecutableAddress(address)) {
        continue;
      }
      std::string name = entry.name();
      if (name.empty()) {
        name = "export_" + std::to_string(entry.ordinal());
      }
      auto existing = entityIdByAddress.find(address);
      if (existing != entityIdByAddress.end()) {
        NativeLinkedEntity &entity = image.Entities_[existing->second];
        if (entity.Name != name &&
            std::find(entity.Aliases.begin(), entity.Aliases.end(), name) ==
                entity.Aliases.end()) {
          entity.Aliases.push_back(name);
        }
        entity.IsExported = true;
        continue;
      }
      NativeLinkedEntity entity;
      entity.Id = image.Entities_.size();
      entity.Kind = NativeEntityKind::InternalFunction;
      entity.Role = NativeEntityRole::Application;
      entity.Address = address;
      entity.Name = name;
      entity.IsExported = true;
      entity.IsDynamic = true;
      entityIdByAddress.emplace(address, entity.Id);
      image.Entities_.push_back(std::move(entity));
    }
  }

  const uint32_t entryRva = binary.optional_header().addressof_entrypoint();
  if (entryRva != 0) {
    image.StartupHooks_.EntryPoint = imageBase + entryRva;
  }
  if (image.StartupHooks_.EntryPoint != 0) {
    image.RuntimeGlueAddresses_.insert(image.StartupHooks_.EntryPoint);
    for (NativeLinkedEntity &entity : image.Entities_) {
      if (entity.Address &&
          *entity.Address == image.StartupHooks_.EntryPoint &&
          entity.Kind != NativeEntityKind::PltStub) {
        entity.Role = NativeEntityRole::RuntimeGlue;
      }
    }
  }

  return image;
}

} // namespace notdec::bin2llvm
