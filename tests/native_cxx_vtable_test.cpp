#include "notdec-bin2llvm/discovery/NativeAnalysis.h"
#include "notdec-bin2llvm/link/NativeAddressResolver.h"

#include <LIEF/ELF/Binary.hpp>
#include <LIEF/ELF/Parser.hpp>
#include <LIEF/ELF/Relocation.hpp>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

using namespace notdec::bin2llvm;

constexpr uint64_t kTextBase = 0x1000;
constexpr uint64_t kTextSize = 0x200;
constexpr uint64_t kTextUnlikelyBase = 0x1800;
constexpr uint64_t kTextUnlikelySize = 0x100;
constexpr uint64_t kPltBase = 0x1500;
constexpr uint64_t kPltSize = 0x100;
constexpr uint64_t kRodataBase = 0x2000;
constexpr uint64_t kRodataSize = 0x800;
constexpr uint64_t kDataRelroBase = 0x3000;
constexpr uint64_t kDataRelroSize = 0x800;
constexpr uint64_t kDataBase = 0x4000;
constexpr uint64_t kDataSize = 0x400;
constexpr uint64_t kMetadataBase = 0x8000;

constexpr uint8_t kSymbolObject = 1;
constexpr uint8_t kSymbolFunction = 2;

enum class SyntheticArch {
  X86_64,
  I386,
  AArch64,
};

uint32_t relocValue(LIEF::ELF::Relocation::TYPE type) {
  return LIEF::ELF::Relocation::to_value(type);
}

struct SyntheticSymbol {
  std::string Name;
  uint8_t Type = kSymbolFunction;
  bool Defined = false;
  uint64_t Value = 0;
};

struct SyntheticReloc {
  uint64_t Address = 0;
  uint32_t Type = 0;
  uint32_t SymbolIndex = 0;
  int64_t Addend = 0;
};

struct SyntheticElf {
  SyntheticArch Arch = SyntheticArch::X86_64;
  bool NonPie = false;
  bool UseRel = false;
  // Model binaries such as hexx64.so whose .rodata shares the RX PT_LOAD
  // with .text.
  bool RodataInExecSegment = false;
  std::vector<uint8_t> Text =
      std::vector<uint8_t>(kTextSize, 0x90);
  std::vector<uint8_t> TextUnlikely =
      std::vector<uint8_t>(kTextUnlikelySize, 0x90);
  std::vector<uint8_t> Plt =
      std::vector<uint8_t>(kPltSize, 0x00);
  std::vector<uint8_t> Rodata =
      std::vector<uint8_t>(kRodataSize, 0);
  std::vector<uint8_t> DataRelro =
      std::vector<uint8_t>(kDataRelroSize, 0);
  std::vector<uint8_t> Data =
      std::vector<uint8_t>(kDataSize, 0);
  std::vector<SyntheticSymbol> Symbols;
  std::vector<SyntheticReloc> Relocs;
};

bool expectTrue(bool condition, const std::string &label) {
  if (condition) {
    return true;
  }
  std::cerr << "FAIL: " << label << '\n';
  return false;
}

void failTest(const std::string &label) {
  std::cerr << "FAIL: " << label << '\n';
  std::abort();
}

void putU16(std::vector<uint8_t> &bytes, size_t offset, uint16_t value) {
  if (offset + sizeof(value) > bytes.size()) {
    failTest("putU16 out of bounds");
  }
  for (size_t index = 0; index < sizeof(value); ++index) {
    bytes[offset + index] =
        static_cast<uint8_t>((value >> (index * 8)) & 0xff);
  }
}

void putU32(std::vector<uint8_t> &bytes, size_t offset, uint32_t value) {
  if (offset + sizeof(value) > bytes.size()) {
    failTest("putU32 out of bounds");
  }
  for (size_t index = 0; index < sizeof(value); ++index) {
    bytes[offset + index] =
        static_cast<uint8_t>((value >> (index * 8)) & 0xff);
  }
}

void putU64(std::vector<uint8_t> &bytes, size_t offset, uint64_t value) {
  if (offset + sizeof(value) > bytes.size()) {
    failTest("putU64 out of bounds");
  }
  for (size_t index = 0; index < sizeof(value); ++index) {
    bytes[offset + index] =
        static_cast<uint8_t>((value >> (index * 8)) & 0xff);
  }
}

void putPointerWord(std::vector<uint8_t> &bytes, size_t offset, uint64_t value,
                    uint32_t ptrSize) {
  if (ptrSize == 8) {
    putU64(bytes, offset, value);
  } else if (ptrSize == 4) {
    putU32(bytes, offset, static_cast<uint32_t>(value));
  } else {
    failTest("unsupported pointer width");
  }
}

uint32_t ptrSizeFor(const SyntheticElf &elf) {
  return elf.Arch == SyntheticArch::I386 ? 4 : 8;
}

void writeSectionWord(std::vector<uint8_t> &section, uint64_t base,
                      uint64_t address, uint64_t value, uint32_t ptrSize) {
  if (address < base || (ptrSize != 4 && ptrSize != 8)) {
    failTest("writeSectionWord invalid base/width");
  }
  const uint64_t offset = address - base;
  if (offset > section.size() ||
      static_cast<uint64_t>(ptrSize) > section.size() - offset) {
    failTest("writeSectionWord out of bounds at 0x" +
             [&address]() {
               std::string text;
               const char *digits = "0123456789abcdef";
               for (int shift = 60; shift >= 0; shift -= 4) {
                 text.push_back(digits[(address >> shift) & 0xf]);
               }
               return text;
             }());
  }
  putPointerWord(section, static_cast<size_t>(offset), value, ptrSize);
}

void writeDataRelroWord(SyntheticElf &elf, uint64_t address, uint64_t value) {
  writeSectionWord(elf.DataRelro, kDataRelroBase, address, value,
                   ptrSizeFor(elf));
}

void writeRodataWord(SyntheticElf &elf, uint64_t address, uint64_t value) {
  writeSectionWord(elf.Rodata, kRodataBase, address, value, ptrSizeFor(elf));
}

void writeRodataString(SyntheticElf &elf, uint64_t address,
                       const std::string &text) {
  if (address < kRodataBase) {
    failTest("writeRodataString invalid address");
  }
  const uint64_t offset = address - kRodataBase;
  if (offset > elf.Rodata.size() ||
      text.size() + 1 > elf.Rodata.size() - offset) {
    failTest("writeRodataString out of bounds");
  }
  std::memcpy(elf.Rodata.data() + static_cast<size_t>(offset), text.data(),
              text.size());
  elf.Rodata[static_cast<size_t>(offset) + text.size()] = 0;
}

uint32_t addSymbol(SyntheticElf &elf, const std::string &name, uint8_t type,
                   bool defined, uint64_t value) {
  elf.Symbols.push_back(SyntheticSymbol{name, type, defined, value});
  return static_cast<uint32_t>(elf.Symbols.size());
}

uint32_t relativeRelocType(SyntheticArch arch) {
  switch (arch) {
  case SyntheticArch::X86_64:
    return relocValue(LIEF::ELF::Relocation::TYPE::X86_64_RELATIVE);
  case SyntheticArch::I386:
    return relocValue(LIEF::ELF::Relocation::TYPE::X86_RELATIVE);
  case SyntheticArch::AArch64:
    return relocValue(LIEF::ELF::Relocation::TYPE::AARCH64_RELATIVE);
  }
  failTest("unsupported arch");
  return 0;
}

uint32_t absoluteRelocType(SyntheticArch arch) {
  switch (arch) {
  case SyntheticArch::X86_64:
    return relocValue(LIEF::ELF::Relocation::TYPE::X86_64_64);
  case SyntheticArch::I386:
    return relocValue(LIEF::ELF::Relocation::TYPE::X86_32);
  case SyntheticArch::AArch64:
    return relocValue(LIEF::ELF::Relocation::TYPE::AARCH64_ABS64);
  }
  failTest("unsupported arch");
  return 0;
}

void addReloc(SyntheticElf &elf, uint64_t address, uint32_t type,
              uint32_t symbolIndex = 0, int64_t addend = 0) {
  elf.Relocs.push_back(
      SyntheticReloc{address, type, symbolIndex, addend});
}

void addRelativeReloc(SyntheticElf &elf, uint64_t address, uint64_t target) {
  addReloc(elf, address, relativeRelocType(elf.Arch), 0,
           static_cast<int64_t>(target));
}

void addRelativeRelocWithZeroAddend(SyntheticElf &elf, uint64_t address) {
  addReloc(elf, address, relativeRelocType(elf.Arch), 0, 0);
}

void addAbsoluteReloc(SyntheticElf &elf, uint64_t address,
                      uint32_t symbolIndex, int64_t addend = 0) {
  addReloc(elf, address, absoluteRelocType(elf.Arch), symbolIndex, addend);
}

uint64_t alignUp(uint64_t value, uint64_t alignment) {
  return (value + alignment - 1) / alignment * alignment;
}

uint16_t sectionIndexForValue(uint64_t value) {
  if (value >= kTextBase && value < kTextBase + kTextSize) {
    return 1;
  }
  if (value >= kTextUnlikelyBase &&
      value < kTextUnlikelyBase + kTextUnlikelySize) {
    return 2;
  }
  if (value >= kPltBase && value < kPltBase + kPltSize) {
    return 3;
  }
  if (value >= kRodataBase && value < kRodataBase + kRodataSize) {
    return 4;
  }
  if (value >= kDataRelroBase &&
      value < kDataRelroBase + kDataRelroSize) {
    return 5;
  }
  if (value >= kDataBase && value < kDataBase + kDataSize) {
    return 6;
  }
  return 1;
}

std::vector<uint8_t> buildElfBytes(const SyntheticElf &elf) {
  const bool is64 = elf.Arch != SyntheticArch::I386;
  const uint32_t ptrSize = is64 ? 8 : 4;
  const bool useRel = elf.UseRel;
  if (useRel && is64) {
    failTest("REL relocations are only emitted for 32-bit tests");
  }
  const uint32_t relEntSize = is64 ? 24 : (useRel ? 8 : 12);
  const uint32_t symEntSize = is64 ? 24 : 16;
  const uint32_t dynEntSize = is64 ? 16 : 8;
  const uint32_t shEntSize = is64 ? 64 : 40;

  std::vector<uint8_t> dynstr(1, 0);
  std::vector<uint32_t> symbolNameOffsets;
  symbolNameOffsets.reserve(elf.Symbols.size());
  for (const SyntheticSymbol &symbol : elf.Symbols) {
    symbolNameOffsets.push_back(static_cast<uint32_t>(dynstr.size()));
    dynstr.insert(dynstr.end(), symbol.Name.begin(), symbol.Name.end());
    dynstr.push_back(0);
  }

  std::vector<uint8_t> shstr(1, 0);
  auto addShstrName = [&shstr](const char *name) {
    const uint32_t offset = static_cast<uint32_t>(shstr.size());
    shstr.insert(shstr.end(), name, name + std::strlen(name) + 1);
    return offset;
  };
  const uint32_t shText = addShstrName(".text");
  const uint32_t shTextUnlikely = addShstrName(".text.unlikely");
  const uint32_t shPlt = addShstrName(".plt");
  const uint32_t shRodata = addShstrName(".rodata");
  const uint32_t shDataRelro = addShstrName(".data.rel.ro");
  const uint32_t shData = addShstrName(".data");
  const uint32_t shRelocs =
      addShstrName(useRel ? ".rel.dyn" : ".rela.dyn");
  const uint32_t shDynsym = addShstrName(".dynsym");
  const uint32_t shDynstr = addShstrName(".dynstr");
  const uint32_t shDynamic = addShstrName(".dynamic");
  const uint32_t shShstrtab = addShstrName(".shstrtab");

  uint64_t cursor = kMetadataBase;
  const uint64_t relaOff = alignUp(cursor, is64 ? 8 : 4);
  const uint64_t relaSize =
      static_cast<uint64_t>(elf.Relocs.size()) * relEntSize;
  cursor = relaOff + relaSize;
  const uint64_t dynsymOff = alignUp(cursor, is64 ? 8 : 4);
  const uint64_t dynsymSize =
      static_cast<uint64_t>(elf.Symbols.size() + 1) * symEntSize;
  cursor = dynsymOff + dynsymSize;
  const uint64_t dynstrOff = alignUp(cursor, 1);
  cursor = dynstrOff + dynstr.size();
  const uint64_t dynamicOff = alignUp(cursor, is64 ? 8 : 4);
  constexpr size_t kDynamicEntryCount = 8;
  const uint64_t dynamicSize = kDynamicEntryCount * dynEntSize;
  cursor = dynamicOff + dynamicSize;
  const uint64_t shstrOff = alignUp(cursor, 1);
  cursor = shstrOff + shstr.size();
  const uint64_t shoff = alignUp(cursor, is64 ? 8 : 4);
  constexpr uint16_t kSectionCount = 12;
  const uint64_t totalSize =
      shoff + static_cast<uint64_t>(kSectionCount) * shEntSize;

  std::vector<uint8_t> bytes(static_cast<size_t>(totalSize), 0);
  auto copyAt = [&bytes](uint64_t offset, const std::vector<uint8_t> &data) {
    if (offset > bytes.size() || data.size() > bytes.size() - offset) {
      failTest("copyAt out of bounds");
    }
    std::memcpy(bytes.data() + static_cast<size_t>(offset), data.data(),
                data.size());
  };
  copyAt(kTextBase, elf.Text);
  copyAt(kTextUnlikelyBase, elf.TextUnlikely);
  copyAt(kPltBase, elf.Plt);
  copyAt(kRodataBase, elf.Rodata);
  copyAt(kDataRelroBase, elf.DataRelro);
  copyAt(kDataBase, elf.Data);
  copyAt(dynstrOff, dynstr);
  copyAt(shstrOff, shstr);

  for (size_t index = 0; index < elf.Relocs.size(); ++index) {
    const SyntheticReloc &reloc = elf.Relocs[index];
    const uint64_t info =
        is64
            ? (static_cast<uint64_t>(reloc.SymbolIndex) << 32) | reloc.Type
            : (static_cast<uint64_t>(reloc.SymbolIndex) << 8) | reloc.Type;
    if (is64) {
      const size_t base =
          static_cast<size_t>(relaOff + index * relEntSize);
      putU64(bytes, base, reloc.Address);
      putU64(bytes, base + 8, info);
      putU64(bytes, base + 16, static_cast<uint64_t>(reloc.Addend));
    } else if (useRel) {
      const size_t base =
          static_cast<size_t>(relaOff + index * relEntSize);
      putU32(bytes, base, static_cast<uint32_t>(reloc.Address));
      putU32(bytes, base + 4, static_cast<uint32_t>(info));
    } else {
      const size_t base =
          static_cast<size_t>(relaOff + index * relEntSize);
      putU32(bytes, base, static_cast<uint32_t>(reloc.Address));
      putU32(bytes, base + 4, static_cast<uint32_t>(info));
      putU32(bytes, base + 8, static_cast<uint32_t>(reloc.Addend));
    }
  }

  for (size_t index = 0; index < elf.Symbols.size(); ++index) {
    const SyntheticSymbol &symbol = elf.Symbols[index];
    const uint16_t sectionIndex =
        symbol.Defined ? sectionIndexForValue(symbol.Value) : 0;
    const uint8_t info =
        static_cast<uint8_t>((1u << 4) | (symbol.Type & 0xfu));
    if (is64) {
      const size_t base =
          static_cast<size_t>(dynsymOff + (index + 1) * symEntSize);
      putU32(bytes, base, symbolNameOffsets[index]);
      bytes[base + 4] = info;
      bytes[base + 5] = 0;
      putU16(bytes, base + 6, sectionIndex);
      putU64(bytes, base + 8, symbol.Value);
      putU64(bytes, base + 16, 0);
    } else {
      const size_t base =
          static_cast<size_t>(dynsymOff + (index + 1) * symEntSize);
      putU32(bytes, base, symbolNameOffsets[index]);
      putU32(bytes, base + 4, static_cast<uint32_t>(symbol.Value));
      putU32(bytes, base + 8, 0);
      bytes[base + 12] = info;
      bytes[base + 13] = 0;
      putU16(bytes, base + 14, sectionIndex);
    }
  }

  const std::pair<int64_t, uint64_t> dynamicEntries[] = {
      {5, dynstrOff},
      {6, dynsymOff},
      {10, dynstr.size()},
      {11, symEntSize},
      {useRel ? 17 : 7, relaOff},
      {useRel ? 18 : 8, relaSize},
      {useRel ? 19 : 9, relEntSize},
      {0, 0},
  };
  for (size_t index = 0;
       index < sizeof(dynamicEntries) / sizeof(dynamicEntries[0]);
       ++index) {
    const size_t base =
        static_cast<size_t>(dynamicOff + index * dynEntSize);
    if (is64) {
      putU64(bytes, base, static_cast<uint64_t>(dynamicEntries[index].first));
      putU64(bytes, base + 8, dynamicEntries[index].second);
    } else {
      putU32(bytes, base,
             static_cast<uint32_t>(dynamicEntries[index].first));
      putU32(bytes, base + 4,
             static_cast<uint32_t>(dynamicEntries[index].second));
    }
  }

  auto putProgramHeader = [&bytes, is64](size_t index, uint32_t type,
                                         uint32_t flags, uint64_t offset,
                                         uint64_t vaddr, uint64_t fileSize,
                                         uint64_t memorySize,
                                         uint64_t alignment) {
    if (is64) {
      const size_t base = static_cast<size_t>(64 + index * 56);
      putU32(bytes, base, type);
      putU32(bytes, base + 4, flags);
      putU64(bytes, base + 8, offset);
      putU64(bytes, base + 16, vaddr);
      putU64(bytes, base + 24, vaddr);
      putU64(bytes, base + 32, fileSize);
      putU64(bytes, base + 40, memorySize);
      putU64(bytes, base + 48, alignment);
    } else {
      const size_t base = static_cast<size_t>(52 + index * 32);
      putU32(bytes, base, type);
      putU32(bytes, base + 4, static_cast<uint32_t>(offset));
      putU32(bytes, base + 8, static_cast<uint32_t>(vaddr));
      putU32(bytes, base + 12, static_cast<uint32_t>(vaddr));
      putU32(bytes, base + 16, static_cast<uint32_t>(fileSize));
      putU32(bytes, base + 20, static_cast<uint32_t>(memorySize));
      putU32(bytes, base + 24, flags);
      putU32(bytes, base + 28, static_cast<uint32_t>(alignment));
    }
  };

  bytes[0] = 0x7f;
  bytes[1] = 'E';
  bytes[2] = 'L';
  bytes[3] = 'F';
  bytes[4] = is64 ? 2 : 1; // ELFCLASS64 / ELFCLASS32
  bytes[5] = 1;            // ELFDATA2LSB
  bytes[6] = 1;            // EV_CURRENT
  if (is64) {
    putU16(bytes, 16, elf.NonPie ? 2 : 3);
    putU16(bytes, 18,
           elf.Arch == SyntheticArch::AArch64 ? 183 : 62);
    putU32(bytes, 20, 1);
    putU64(bytes, 24, kTextBase);
    putU64(bytes, 32, 64);
    putU64(bytes, 40, shoff);
    putU32(bytes, 48, 0);
    putU16(bytes, 52, 64);
    putU16(bytes, 54, 56);
    putU16(bytes, 56, 4);
    putU16(bytes, 58, 64);
    putU16(bytes, 60, kSectionCount);
    putU16(bytes, 62, 11);
  } else {
    putU16(bytes, 16, elf.NonPie ? 2 : 3);
    putU16(bytes, 18, 3); // EM_386
    putU32(bytes, 20, 1);
    putU32(bytes, 24, static_cast<uint32_t>(kTextBase));
    putU32(bytes, 28, 52);
    putU32(bytes, 32, static_cast<uint32_t>(shoff));
    putU32(bytes, 36, 0);
    putU16(bytes, 40, 52);
    putU16(bytes, 42, 32);
    putU16(bytes, 44, 4);
    putU16(bytes, 46, 40);
    putU16(bytes, 48, kSectionCount);
    putU16(bytes, 50, 11);
  }

  const uint64_t rxFileSize = elf.RodataInExecSegment ? 0x2800 : 0x2000;
  putProgramHeader(0, 1, 5, 0, 0, rxFileSize, rxFileSize, 0x1000); // RX
  putProgramHeader(1, 1, 4, 0x2000, 0x2000, 0x800, 0x800, 0x1000); // R
  putProgramHeader(2, 1, 6, 0x3000, 0x3000, totalSize - 0x3000,
                   totalSize - 0x3000, 0x1000); // RW
  putProgramHeader(3, 2, 6, dynamicOff, dynamicOff, dynamicSize,
                   dynamicSize, is64 ? 8 : 4); // PT_DYNAMIC

  auto putSectionHeader = [&bytes, is64, shoff](
                              size_t index, uint32_t name, uint32_t type,
                              uint64_t flags, uint64_t addr, uint64_t offset,
                              uint64_t size, uint32_t link, uint32_t info,
                              uint64_t alignment, uint64_t entrySize) {
    if (is64) {
      const size_t base = static_cast<size_t>(shoff + index * 64);
      putU32(bytes, base, name);
      putU32(bytes, base + 4, type);
      putU64(bytes, base + 8, flags);
      putU64(bytes, base + 16, addr);
      putU64(bytes, base + 24, offset);
      putU64(bytes, base + 32, size);
      putU32(bytes, base + 40, link);
      putU32(bytes, base + 44, info);
      putU64(bytes, base + 48, alignment);
      putU64(bytes, base + 56, entrySize);
    } else {
      const size_t base = static_cast<size_t>(shoff + index * 40);
      putU32(bytes, base, name);
      putU32(bytes, base + 4, type);
      putU32(bytes, base + 8, static_cast<uint32_t>(flags));
      putU32(bytes, base + 12, static_cast<uint32_t>(addr));
      putU32(bytes, base + 16, static_cast<uint32_t>(offset));
      putU32(bytes, base + 20, static_cast<uint32_t>(size));
      putU32(bytes, base + 24, link);
      putU32(bytes, base + 28, info);
      putU32(bytes, base + 32, static_cast<uint32_t>(alignment));
      putU32(bytes, base + 36, static_cast<uint32_t>(entrySize));
    }
  };
  putSectionHeader(1, shText, 1, 0x2 | 0x4, kTextBase, kTextBase,
                   elf.Text.size(), 0, 0, 16, 0);
  putSectionHeader(2, shTextUnlikely, 1, 0x2 | 0x4, kTextUnlikelyBase,
                   kTextUnlikelyBase, elf.TextUnlikely.size(), 0, 0, 16,
                   0);
  putSectionHeader(3, shPlt, 1, 0x2 | 0x4, kPltBase, kPltBase,
                   elf.Plt.size(), 0, 0, 16, 0);
  putSectionHeader(4, shRodata, 1, 0x2, kRodataBase, kRodataBase,
                   elf.Rodata.size(), 0, 0, 8, 0);
  putSectionHeader(5, shDataRelro, 1, 0x2 | 0x1, kDataRelroBase,
                   kDataRelroBase, elf.DataRelro.size(), 0, 0, 8, 0);
  putSectionHeader(6, shData, 1, 0x2 | 0x1, kDataBase, kDataBase,
                   elf.Data.size(), 0, 0, 8, 0);
  putSectionHeader(7, shRelocs, useRel ? 9 : 4, 0x2, relaOff, relaOff,
                   relaSize, 8, 0, is64 ? 8 : 4, relEntSize);
  putSectionHeader(8, shDynsym, 11, 0x2, dynsymOff, dynsymOff, dynsymSize,
                   9, 1, is64 ? 8 : 4, symEntSize);
  putSectionHeader(9, shDynstr, 3, 0x2, dynstrOff, dynstrOff,
                   dynstr.size(), 0, 0, 1, 0);
  putSectionHeader(10, shDynamic, 6, 0x2 | 0x1, dynamicOff, dynamicOff,
                   dynamicSize, 9, 0, is64 ? 8 : 4, dynEntSize);
  putSectionHeader(11, shShstrtab, 3, 0, 0, shstrOff, shstr.size(), 0, 0,
                   1, 0);
  (void)ptrSize;
  return bytes;
}

std::unique_ptr<LIEF::ELF::Binary> parseBytes(const std::vector<uint8_t> &bytes,
                                              const std::string &tag) {
  static uint64_t counter = 0;
  const std::filesystem::path path =
      std::filesystem::temp_directory_path() /
      ("notdec-native-cxx-vtable-" + tag + "-" +
       std::to_string(counter++) + ".elf");
  {
    std::ofstream output(path, std::ios::binary | std::ios::trunc);
    if (!output) {
      std::cerr << "FAIL: cannot write synthetic ELF " << path << '\n';
      return nullptr;
    }
    output.write(reinterpret_cast<const char *>(bytes.data()),
                 static_cast<std::streamsize>(bytes.size()));
    if (!output) {
      std::cerr << "FAIL: failed writing synthetic ELF " << path << '\n';
      return nullptr;
    }
  }
  std::unique_ptr<LIEF::ELF::Binary> binary;
  try {
    binary = LIEF::ELF::Parser::parse(path.string());
  } catch (const std::exception &error) {
    std::cerr << "FAIL: LIEF parse error for " << tag << ": " << error.what()
              << '\n';
  }
  std::error_code error;
  std::filesystem::remove(path, error);
  return binary;
}

struct FixtureOptions {
  std::vector<uint64_t> FunctionEntries;
  std::vector<std::pair<uint64_t, uint64_t>> FunctionRanges;
};

struct AnalyzedFixture {
  std::unique_ptr<LIEF::ELF::Binary> Binary;
  std::unique_ptr<NativeProgramState> State;
};

AnalyzedFixture analyzeFixture(const SyntheticElf &elf, const std::string &tag,
                               const FixtureOptions &options = {}) {
  AnalyzedFixture fixture;
  fixture.Binary = parseBytes(buildElfBytes(elf), tag);
  if (!fixture.Binary) {
    return fixture;
  }
  fixture.State = std::make_unique<NativeProgramState>(*fixture.Binary);
  for (uint64_t entry : options.FunctionEntries) {
    fixture.State->addFunctionSeed(entry, 0, "", "test-entry",
                                   NativeFunctionConfidence::High);
  }
  for (const auto &[start, end] : options.FunctionRanges) {
    fixture.State->addFunctionSeed(start, 0, "", "test-range",
                                   NativeFunctionConfidence::High);
    fixture.State->addFunctionRange(start, start, end, "test-range");
  }
  NativeAnalysisManager manager;
  manager.addAnalyzer(createRelocationPltAnalyzer());
  manager.addAnalyzer(createCxxVTableAnalyzer());
  manager.run(*fixture.State);
  return fixture;
}

bool testPieSingleInheritanceWithRtti() {
  SyntheticElf elf;
  addSymbol(elf, "_ZTI3Foo", kSymbolObject, true, kRodataBase + 0x40);
  addSymbol(elf, "_ZN3Foo3barEv", kSymbolFunction, true, 0x1010);

  constexpr uint64_t header = kDataRelroBase;
  constexpr uint64_t addressPoint = header + 16;
  addRelativeReloc(elf, header + 8, kRodataBase + 0x40);
  addRelativeReloc(elf, addressPoint, 0x1010);
  addRelativeReloc(elf, addressPoint + 8, 0x1020);

  AnalyzedFixture fixture = analyzeFixture(elf, "pie-rtti");
  bool ok = expectTrue(fixture.State != nullptr, "pie-rtti parsed");
  if (!ok) {
    return false;
  }
  NativeProgramState &state = *fixture.State;
  const NativeCxxVTableStats &stats = state.cxxVTableStats();
  ok &= expectTrue(state.cxxVTables().size() == 1, "pie-rtti vtable count");
  ok &= expectTrue(stats.VTableCount == 1, "pie-rtti stats vtable count");
  ok &= expectTrue(stats.PrimaryVTableCount == 1, "pie-rtti primary count");
  ok &= expectTrue(stats.SecondaryVTableCount == 0,
                   "pie-rtti secondary count");
  ok &= expectTrue(stats.GroupCount == 1, "pie-rtti group count");
  ok &= expectTrue(stats.SlotCount == 2, "pie-rtti slot count");
  ok &= expectTrue(stats.WithRttiCount == 1, "pie-rtti rtti count");
  ok &= expectTrue(stats.WithoutRttiCount == 0, "pie-rtti no-rtti count");
  ok &= expectTrue(stats.AddedSeedCount == 2, "pie-rtti added seeds");
  if (state.cxxVTables().empty()) {
    return false;
  }
  const NativeCxxVTableInfo &vtable = state.cxxVTables().front();
  ok &= expectTrue(vtable.HeaderAddress == header, "pie-rtti header");
  ok &= expectTrue(vtable.AddressPoint == addressPoint,
                   "pie-rtti address point");
  ok &= expectTrue(vtable.GroupStartAddress == header,
                   "pie-rtti group start");
  ok &= expectTrue(vtable.OffsetToTop == 0, "pie-rtti offset-to-top");
  ok &= expectTrue(vtable.TypeInfoAddress == kRodataBase + 0x40,
                   "pie-rtti typeinfo address");
  ok &= expectTrue(vtable.TypeInfoSymbol == "_ZTI3Foo",
                   "pie-rtti typeinfo symbol");
  ok &= expectTrue(vtable.HasRtti, "pie-rtti has rtti");
  ok &= expectTrue(vtable.SectionName == ".data.rel.ro",
                   "pie-rtti section name");
  ok &= expectTrue(vtable.LeadingOffsetWords.empty(),
                   "pie-rtti no leading offset words");
  ok &= expectTrue(vtable.Slots.size() == 2, "pie-rtti slots size");
  if (vtable.Slots.size() == 2) {
    ok &= expectTrue(vtable.Slots[0].Index == 0 &&
                         vtable.Slots[0].SlotAddress == addressPoint &&
                         vtable.Slots[0].TargetAddress == 0x1010 &&
                         vtable.Slots[0].TargetSymbol == "_ZN3Foo3barEv" &&
                         !vtable.Slots[0].IsExternal &&
                         !vtable.Slots[0].IsPureVirtual,
                     "pie-rtti slot 0");
    ok &= expectTrue(vtable.Slots[1].TargetAddress == 0x1020 &&
                         !vtable.Slots[1].IsExternal,
                     "pie-rtti slot 1");
  }
  ok &= expectTrue(state.functionSeeds().size() == 2,
                   "pie-rtti function seed count");
  auto seed0 = state.functionSeeds().find(0x1010);
  ok &= expectTrue(seed0 != state.functionSeeds().end() &&
                       seed0->second.Confidence ==
                           NativeFunctionConfidence::Low &&
                       std::find(seed0->second.Sources.begin(),
                                 seed0->second.Sources.end(),
                                 "cxx-vtable-slot") !=
                           seed0->second.Sources.end(),
                   "pie-rtti slot seed metadata");
  return ok;
}

bool testPieSingleInheritanceWithoutRtti() {
  SyntheticElf elf;
  constexpr uint64_t header = kDataRelroBase;
  constexpr uint64_t addressPoint = header + 16;
  addRelativeReloc(elf, addressPoint, 0x1010);

  FixtureOptions options;
  options.FunctionEntries.push_back(0x1010);
  AnalyzedFixture fixture = analyzeFixture(elf, "pie-nortti", options);
  bool ok = expectTrue(fixture.State != nullptr, "pie-nortti parsed");
  if (!ok) {
    return false;
  }
  NativeProgramState &state = *fixture.State;
  ok &= expectTrue(state.cxxVTables().size() == 1,
                   "pie-nortti vtable count");
  ok &= expectTrue(state.cxxVTableStats().WithoutRttiCount == 1,
                   "pie-nortti without rtti");
  ok &= expectTrue(state.cxxVTableStats().AddedSeedCount == 0,
                   "pie-nortti added seeds");
  ok &= expectTrue(state.functionSeeds().find(0x1010) !=
                           state.functionSeeds().end() &&
                       state.functionSeeds().at(0x1010).Confidence ==
                           NativeFunctionConfidence::High,
                   "pie-nortti anchored by existing entry seed");
  if (!state.cxxVTables().empty()) {
    const NativeCxxVTableInfo &vtable = state.cxxVTables().front();
    ok &= expectTrue(vtable.HeaderAddress == header &&
                         vtable.AddressPoint == addressPoint,
                     "pie-nortti header/address point");
    ok &= expectTrue(!vtable.HasRtti && vtable.TypeInfoAddress == 0 &&
                         vtable.TypeInfoSymbol.empty(),
                     "pie-nortti typeinfo fields");
  }
  return ok;
}

bool testPieMultipleInheritanceGroupingAndPureVirtual() {
  SyntheticElf elf;
  addSymbol(elf, "_ZTI3Foo", kSymbolObject, true, kRodataBase + 0x40);
  const uint32_t pureVirtual =
      addSymbol(elf, "__cxa_pure_virtual", kSymbolFunction, false, 0);

  constexpr uint64_t primaryHeader = kDataRelroBase;
  constexpr uint64_t primaryAddressPoint = primaryHeader + 16;
  addRelativeReloc(elf, primaryHeader + 8, kRodataBase + 0x40);
  addRelativeReloc(elf, primaryAddressPoint, 0x1010);
  addReloc(elf, primaryAddressPoint + 8, absoluteRelocType(elf.Arch),
           pureVirtual);

  constexpr uint64_t secondaryHeader = primaryAddressPoint + 16;
  writeDataRelroWord(
      elf, secondaryHeader,
      static_cast<uint64_t>(static_cast<int64_t>(-16)));
  addRelativeReloc(elf, secondaryHeader + 8, kRodataBase + 0x40);
  addRelativeReloc(elf, secondaryHeader + 16, 0x1020);

  AnalyzedFixture fixture = analyzeFixture(elf, "pie-multiple");
  bool ok = expectTrue(fixture.State != nullptr, "pie-multiple parsed");
  if (!ok) {
    return false;
  }
  NativeProgramState &state = *fixture.State;
  const NativeCxxVTableStats &stats = state.cxxVTableStats();
  ok &= expectTrue(state.cxxVTables().size() == 2,
                   "pie-multiple vtable count");
  ok &= expectTrue(stats.VTableCount == 2 && stats.PrimaryVTableCount == 1 &&
                       stats.SecondaryVTableCount == 1 &&
                       stats.GroupCount == 1 && stats.SlotCount == 3 &&
                       stats.WithRttiCount == 2 &&
                       stats.AddedSeedCount == 2,
                   "pie-multiple stats");
  if (state.cxxVTables().size() != 2) {
    return false;
  }
  const NativeCxxVTableInfo &primary = state.cxxVTables()[0];
  const NativeCxxVTableInfo &secondary = state.cxxVTables()[1];
  ok &= expectTrue(primary.HeaderAddress == primaryHeader &&
                       primary.OffsetToTop == 0,
                   "pie-multiple primary header");
  ok &= expectTrue(secondary.HeaderAddress == secondaryHeader &&
                       secondary.OffsetToTop == -16,
                   "pie-multiple secondary header");
  ok &= expectTrue(primary.GroupId == secondary.GroupId,
                   "pie-multiple shared group id");
  ok &= expectTrue(primary.Slots.size() == 2, "pie-multiple primary slots");
  if (primary.Slots.size() == 2) {
    ok &= expectTrue(primary.Slots[0].TargetAddress == 0x1010 &&
                         !primary.Slots[0].IsPureVirtual,
                     "pie-multiple primary local slot");
    ok &= expectTrue(primary.Slots[1].IsPureVirtual &&
                         primary.Slots[1].IsExternal &&
                         primary.Slots[1].TargetAddress == 0 &&
                         primary.Slots[1].TargetSymbol ==
                             "__cxa_pure_virtual",
                     "pie-multiple pure virtual slot");
  }
  ok &= expectTrue(state.functionSeeds().find(0x1010) !=
                           state.functionSeeds().end() &&
                       state.functionSeeds().find(0x1020) !=
                           state.functionSeeds().end(),
                   "pie-multiple seeds for local slots");
  return ok;
}

bool testNonPieAbsoluteVtables() {
  SyntheticElf elf;
  elf.NonPie = true;
  addSymbol(elf, "_ZTV7NonPie", kSymbolObject, true, kRodataBase + 0x40);
  addSymbol(elf, "_ZTI7NonPie", kSymbolObject, true,
            kRodataBase + 0x180);
  addSymbol(elf, "_ZTV3Data", kSymbolObject, true, kDataRelroBase);
  addSymbol(elf, "cold_raw_fn", kSymbolFunction, true,
            kTextUnlikelyBase + 0x20);

  constexpr uint64_t rodataHeader = kRodataBase + 0x40;
  constexpr uint64_t rodataAddressPoint = rodataHeader + 16;
  writeRodataWord(elf, rodataHeader, 0);
  writeRodataWord(elf, rodataHeader + 8, kRodataBase + 0x180);
  writeRodataWord(elf, rodataAddressPoint, 0x1010);
  writeRodataWord(elf, rodataAddressPoint + 8, kTextUnlikelyBase + 0x20);

  constexpr uint64_t dataHeader = kDataRelroBase;
  constexpr uint64_t dataAddressPoint = dataHeader + 16;
  writeDataRelroWord(elf, dataHeader, 0);
  writeDataRelroWord(elf, dataHeader + 8, 0);
  writeDataRelroWord(elf, dataAddressPoint, 0x1010);

  AnalyzedFixture fixture = analyzeFixture(elf, "nonpie-raw");
  bool ok = expectTrue(fixture.State != nullptr, "nonpie-raw parsed");
  if (!ok) {
    return false;
  }
  NativeProgramState &state = *fixture.State;
  const NativeCxxVTableStats &stats = state.cxxVTableStats();
  ok &= expectTrue(state.cxxVTables().size() == 2,
                   "nonpie-raw vtable count");
  ok &= expectTrue(stats.VTableCount == 2 && stats.GroupCount == 2 &&
                       stats.SlotCount == 3 && stats.WithRttiCount == 1 &&
                       stats.WithoutRttiCount == 1 &&
                       stats.AddedSeedCount == 2,
                   "nonpie-raw stats");
  const NativeCxxVTableInfo *rodataVTable = nullptr;
  const NativeCxxVTableInfo *dataVTable = nullptr;
  for (const NativeCxxVTableInfo &vtable : state.cxxVTables()) {
    if (vtable.SectionName == ".rodata") {
      rodataVTable = &vtable;
    } else if (vtable.SectionName == ".data.rel.ro") {
      dataVTable = &vtable;
    }
  }
  ok &= expectTrue(rodataVTable != nullptr && dataVTable != nullptr,
                   "nonpie-raw sections found");
  if (rodataVTable != nullptr) {
    ok &= expectTrue(rodataVTable->HeaderAddress == rodataHeader &&
                         rodataVTable->HasRtti &&
                         rodataVTable->TypeInfoAddress ==
                             kRodataBase + 0x180 &&
                         rodataVTable->TypeInfoSymbol == "_ZTI7NonPie" &&
                         rodataVTable->Slots.size() == 2 &&
                         rodataVTable->Slots[0].TargetAddress == 0x1010 &&
                         !rodataVTable->Slots[0].IsExternal,
                     "nonpie-raw rodata vtable");
    if (rodataVTable->Slots.size() == 2) {
      ok &= expectTrue(
          rodataVTable->Slots[1].TargetAddress ==
                  kTextUnlikelyBase + 0x20 &&
              rodataVTable->Slots[1].TargetSymbol == "cold_raw_fn" &&
              !rodataVTable->Slots[1].IsExternal,
          "nonpie-raw cold .text.unlikely slot");
    }
  }
  if (dataVTable != nullptr) {
    ok &= expectTrue(!dataVTable->HasRtti &&
                         dataVTable->HeaderAddress == dataHeader &&
                         dataVTable->Slots.size() == 1,
                     "nonpie-raw data.rel.ro vtable");
  }
  return ok;
}

bool testVirtualInheritanceLeadingOffsetsAndGapGrouping() {
  SyntheticElf elf;
  addSymbol(elf, "_ZTV1C", kSymbolObject, true, 0x3000);
  addSymbol(elf, "_ZTI1C", kSymbolObject, true, kRodataBase + 0x40);

  constexpr uint64_t primaryHeader = 0x3008;
  constexpr uint64_t primaryAddressPoint = 0x3018;
  writeDataRelroWord(elf, 0x3000, 16); // leading vbase offset word
  writeDataRelroWord(elf, primaryHeader, 0); // offset-to-top
  addRelativeReloc(elf, primaryHeader + 8, kRodataBase + 0x40);
  addRelativeReloc(elf, primaryAddressPoint, 0x1010);
  addRelativeReloc(elf, primaryAddressPoint + 8, 0x1020);

  constexpr uint64_t primaryEnd = primaryAddressPoint + 16; // 0x3028
  writeDataRelroWord(
      elf, primaryEnd,
      static_cast<uint64_t>(static_cast<int64_t>(-16)));
  writeDataRelroWord(
      elf, primaryEnd + 8,
      static_cast<uint64_t>(static_cast<int64_t>(-24)));
  constexpr uint64_t secondaryHeader = primaryEnd + 16; // 0x3038
  constexpr uint64_t secondaryAddressPoint = secondaryHeader + 16;
  writeDataRelroWord(
      elf, secondaryHeader,
      static_cast<uint64_t>(static_cast<int64_t>(-16)));
  addRelativeReloc(elf, secondaryHeader + 8, kRodataBase + 0x40);
  addRelativeReloc(elf, secondaryAddressPoint, 0x1030);

  AnalyzedFixture fixture = analyzeFixture(elf, "virtual-inheritance");
  bool ok = expectTrue(fixture.State != nullptr,
                       "virtual-inheritance parsed");
  if (!ok) {
    return false;
  }
  NativeProgramState &state = *fixture.State;
  const NativeCxxVTableStats &stats = state.cxxVTableStats();
  ok &= expectTrue(state.cxxVTables().size() == 2,
                   "virtual-inheritance vtable count");
  ok &= expectTrue(stats.VTableCount == 2 &&
                       stats.PrimaryVTableCount == 1 &&
                       stats.SecondaryVTableCount == 1 &&
                       stats.GroupCount == 1 && stats.SlotCount == 3 &&
                       stats.WithRttiCount == 2 &&
                       stats.AddedSeedCount == 3,
                   "virtual-inheritance stats");
  if (state.cxxVTables().size() != 2) {
    return false;
  }
  const NativeCxxVTableInfo &primary = state.cxxVTables()[0];
  const NativeCxxVTableInfo &secondary = state.cxxVTables()[1];
  ok &= expectTrue(primary.HeaderAddress == primaryHeader &&
                       primary.GroupStartAddress == 0x3000 &&
                       primary.LeadingOffsetWords ==
                           std::vector<int64_t>{16} &&
                       primary.GroupId == secondary.GroupId,
                   "virtual-inheritance primary leading offsets");
  ok &= expectTrue(secondary.HeaderAddress == secondaryHeader &&
                       secondary.GroupStartAddress == primaryEnd &&
                       secondary.LeadingOffsetWords ==
                           std::vector<int64_t>{-16, -24} &&
                       secondary.OffsetToTop == -16,
                   "virtual-inheritance secondary gap offsets");

  NativeAddressResolver resolver = buildNativeAddressResolver(state, false);
  ok &= expectTrue(resolver.cxxVTableGroups().size() == 1,
                   "virtual-inheritance resolver group count");
  if (resolver.cxxVTableGroups().empty()) {
    return false;
  }
  const CxxVTableGroupEntry &group = resolver.cxxVTableGroups().front();
  ok &= expectTrue(group.HeaderAddress == 0x3000 &&
                       group.TotalWordCount == 10 &&
                       group.SubTables.size() == 2,
                   "virtual-inheritance resolver group shape");
  if (group.SubTables.size() == 2) {
    const CxxVTableSubTableEntry &primarySub = group.SubTables[0];
    const CxxVTableSubTableEntry &secondarySub = group.SubTables[1];
    ok &= expectTrue(primarySub.HeaderAddress == primaryHeader &&
                         primarySub.AddressPoint == primaryAddressPoint &&
                         primarySub.HeaderWordIndex == 1 &&
                         primarySub.AddressPointWordIndex == 3 &&
                         primarySub.GroupStartAddress == 0x3000 &&
                         primarySub.LeadingOffsetWords ==
                             std::vector<int64_t>{16},
                     "virtual-inheritance primary resolver indices");
    ok &= expectTrue(secondarySub.HeaderAddress == secondaryHeader &&
                         secondarySub.AddressPoint ==
                             secondaryAddressPoint &&
                         secondarySub.HeaderWordIndex == 7 &&
                         secondarySub.AddressPointWordIndex == 9 &&
                         secondarySub.GroupStartAddress == primaryEnd &&
                         secondarySub.LeadingOffsetWords ==
                             std::vector<int64_t>{-16, -24},
                     "virtual-inheritance secondary resolver indices");
  }
  auto primaryPoint =
      resolver.findCxxVTableByAddressPoint(primaryAddressPoint);
  auto secondaryPoint =
      resolver.findCxxVTableByAddressPoint(secondaryAddressPoint);
  ok &= expectTrue(primaryPoint.has_value() &&
                       primaryPoint->GroupIndex == 0 &&
                       primaryPoint->SubTableIndex == 0 &&
                       secondaryPoint.has_value() &&
                       secondaryPoint->GroupIndex == 0 &&
                       secondaryPoint->SubTableIndex == 1,
                   "virtual-inheritance resolver address points");
  ok &= expectTrue(resolver.isCxxVTableAddress(0x3000) &&
                       resolver.isCxxVTableAddress(0x3048) &&
                       !resolver.isCxxVTableAddress(0x2ff8) &&
                       !resolver.isCxxVTableAddress(0x3050),
                   "virtual-inheritance resolver address boundaries");
  return ok;
}

bool testVirtualInheritanceZtvFallbackLeadingSymbol() {
  SyntheticElf elf;
  addSymbol(elf, "_ZTV1D", kSymbolObject, true, 0x3000);
  writeDataRelroWord(elf, 0x3000, 8); // leading vbase offset
  writeDataRelroWord(elf, 0x3008, 0); // offset-to-top
  writeDataRelroWord(elf, 0x3010, 0x1010); // unusual raw typeinfo word
  addRelativeReloc(elf, 0x3018, 0x1020);

  AnalyzedFixture fixture = analyzeFixture(elf, "virtual-ztv-fallback");
  bool ok = expectTrue(fixture.State != nullptr,
                       "virtual-ztv-fallback parsed");
  if (!ok) {
    return false;
  }
  NativeProgramState &state = *fixture.State;
  ok &= expectTrue(state.cxxVTables().size() == 1,
                   "virtual-ztv-fallback vtable count");
  if (!state.cxxVTables().empty()) {
    const NativeCxxVTableInfo &vtable = state.cxxVTables().front();
    ok &= expectTrue(vtable.HeaderAddress == 0x3008 &&
                         vtable.AddressPoint == 0x3018 &&
                         vtable.GroupStartAddress == 0x3000 &&
                         vtable.LeadingOffsetWords ==
                             std::vector<int64_t>{8} &&
                         !vtable.HasRtti &&
                         vtable.TypeInfoAddress == 0 &&
                         vtable.Slots.size() == 1 &&
                         vtable.Slots[0].TargetAddress == 0x1020,
                     "virtual-ztv-fallback leading _ZTV hit");
  }
  return ok;
}

bool testRttiStructureValidation() {
  bool ok = true;
  {
    SyntheticElf elf;
    elf.RodataInExecSegment = true;
    const uint32_t typeInfoVtable = addSymbol(
        elf, "_ZTVN10__cxxabiv117__class_type_infoE", kSymbolObject, false,
        0);
    constexpr uint64_t typeInfoObject = kDataRelroBase + 0x100;
    addReloc(elf, typeInfoObject, absoluteRelocType(elf.Arch),
             typeInfoVtable, 16);
    writeRodataString(elf, kRodataBase + 0x100, "3Foo");
    addRelativeReloc(elf, typeInfoObject + 8, kRodataBase + 0x100);
    constexpr uint64_t header = kDataRelroBase;
    addRelativeReloc(elf, header + 8, typeInfoObject);
    addRelativeReloc(elf, header + 16, 0x1010);

    AnalyzedFixture fixture =
        analyzeFixture(elf, "rtti-structure-valid");
    ok &= expectTrue(fixture.State != nullptr,
                     "rtti-structure-valid parsed");
    if (fixture.State != nullptr) {
      ok &= expectTrue(fixture.State->cxxVTables().size() == 1 &&
                           fixture.State->cxxVTables().front().HasRtti &&
                           fixture.State->cxxVTables()
                                   .front()
                                   .TypeInfoAddress == typeInfoObject &&
                           fixture.State->cxxVTables()
                               .front()
                               .TypeInfoSymbol.empty(),
                       "rtti-structure-valid accepted");
    }
  }
  {
    // Constant table {0, name_ptr, fn_ptr}: typeinfo target is a C string
    // rather than an Itanium type_info object.
    SyntheticElf elf;
    writeRodataString(elf, kRodataBase + 0x100, "3Foo");
    constexpr uint64_t header = kDataRelroBase;
    addRelativeReloc(elf, header + 8, kRodataBase + 0x100);
    addRelativeReloc(elf, header + 16, 0x1010);
    AnalyzedFixture fixture =
        analyzeFixture(elf, "rtti-structure-string-table");
    ok &= expectTrue(fixture.State != nullptr &&
                         fixture.State->cxxVTableStats().VTableCount == 0,
                     "rtti-structure-string-table rejected");
  }
  {
    // Non-_ZTI data symbol in the typeinfo slot must be rejected.
    SyntheticElf elf;
    const uint32_t dataSymbol =
        addSymbol(elf, "not_typeinfo", kSymbolObject, true,
                  kDataBase + 0x20);
    constexpr uint64_t header = kDataRelroBase;
    addReloc(elf, header + 8, absoluteRelocType(elf.Arch), dataSymbol);
    addRelativeReloc(elf, header + 16, 0x1010);
    AnalyzedFixture fixture =
        analyzeFixture(elf, "rtti-structure-non-zti-symbol");
    ok &= expectTrue(fixture.State != nullptr &&
                         fixture.State->cxxVTableStats().VTableCount == 0,
                     "rtti-structure-non-zti-symbol rejected");
  }
  {
    // Typeinfo object word0 symbol relocation to an ordinary data symbol must
    // be rejected even when the symbol resolves into read-only data.
    SyntheticElf elf;
    const uint32_t ordinaryData =
        addSymbol(elf, "ordinary_data", kSymbolObject, true,
                  kRodataBase + 0x200);
    constexpr uint64_t typeInfoObject = kDataRelroBase + 0x100;
    addReloc(elf, typeInfoObject, absoluteRelocType(elf.Arch),
             ordinaryData);
    writeRodataString(elf, kRodataBase + 0x100, "3Foo");
    addRelativeReloc(elf, typeInfoObject + 8, kRodataBase + 0x100);
    constexpr uint64_t header = kDataRelroBase;
    addRelativeReloc(elf, header + 8, typeInfoObject);
    addRelativeReloc(elf, header + 16, 0x1010);
    FixtureOptions options;
    options.FunctionEntries.push_back(0x1010);
    AnalyzedFixture fixture =
        analyzeFixture(elf, "rtti-structure-ordinary-word0-symbol", options);
    ok &= expectTrue(fixture.State != nullptr &&
                         fixture.State->cxxVTableStats().VTableCount == 0,
                     "rtti-structure-ordinary-word0-symbol rejected");
  }
  {
    // {str_ptr1, str_ptr2} in .data.rel.ro mimics a type_info object but its
    // word0 points directly at a printable C string, not a type_info vtable.
    SyntheticElf elf;
    writeRodataString(elf, kRodataBase + 0x100, "3Foo");
    writeRodataString(elf, kRodataBase + 0x120, "3Bar");
    constexpr uint64_t fakeTypeInfo = kDataRelroBase + 0x100;
    addRelativeReloc(elf, fakeTypeInfo, kRodataBase + 0x100);
    addRelativeReloc(elf, fakeTypeInfo + 8, kRodataBase + 0x120);
    constexpr uint64_t header = kDataRelroBase;
    addRelativeReloc(elf, header + 8, fakeTypeInfo);
    addRelativeReloc(elf, header + 16, 0x1010);
    FixtureOptions options;
    options.FunctionEntries.push_back(0x1010);
    AnalyzedFixture fixture =
        analyzeFixture(elf, "rtti-structure-double-string", options);
    ok &= expectTrue(fixture.State != nullptr &&
                         fixture.State->cxxVTableStats().VTableCount == 0,
                     "rtti-structure-double-string rejected");
  }
  {
    // Same {str_ptr1, str_ptr2} masquerade using raw (non-relocated) pointers
    // in non-PIE .rodata.
    SyntheticElf elf;
    elf.NonPie = true;
    writeRodataString(elf, kRodataBase + 0x100, "3Foo");
    writeRodataString(elf, kRodataBase + 0x120, "3Bar");
    constexpr uint64_t fakeTypeInfo = kRodataBase + 0x200;
    writeRodataWord(elf, fakeTypeInfo, kRodataBase + 0x100);
    writeRodataWord(elf, fakeTypeInfo + 8, kRodataBase + 0x120);
    constexpr uint64_t header = kRodataBase + 0x40;
    writeRodataWord(elf, header, 0);
    writeRodataWord(elf, header + 8, fakeTypeInfo);
    writeRodataWord(elf, header + 16, 0x1010);
    AnalyzedFixture fixture =
        analyzeFixture(elf, "rtti-structure-double-string-raw");
    ok &= expectTrue(fixture.State != nullptr &&
                         fixture.State->cxxVTableStats().VTableCount == 0,
                     "rtti-structure-double-string-raw rejected");
  }
  {
    // Typeinfo pointer into writable .data must be rejected.
    SyntheticElf elf;
    constexpr uint64_t header = kDataRelroBase;
    addRelativeReloc(elf, header + 8, kDataBase + 0x20);
    addRelativeReloc(elf, header + 16, 0x1010);
    AnalyzedFixture fixture =
        analyzeFixture(elf, "rtti-structure-data-section");
    ok &= expectTrue(fixture.State != nullptr &&
                         fixture.State->cxxVTableStats().VTableCount == 0,
                     "rtti-structure-data-section rejected");
  }
  {
    // A local _ZTI symbol defined in writable .data is not read-only RTTI.
    SyntheticElf elf;
    const uint32_t dataTypeInfo =
        addSymbol(elf, "_ZTI3Bad", kSymbolObject, true, kDataBase + 0x40);
    constexpr uint64_t header = kDataRelroBase;
    addReloc(elf, header + 8, absoluteRelocType(elf.Arch), dataTypeInfo);
    addRelativeReloc(elf, header + 16, 0x1010);
    AnalyzedFixture fixture =
        analyzeFixture(elf, "rtti-structure-data-zti");
    ok &= expectTrue(fixture.State != nullptr &&
                         fixture.State->cxxVTableStats().VTableCount == 0,
                     "rtti-structure-data-zti rejected");
  }
  return ok;
}

bool testNonPieRodataKnownEntryPath() {
  SyntheticElf elf;
  elf.NonPie = true;
  constexpr uint64_t header = kRodataBase + 0x40;
  writeRodataWord(elf, header, 0);
  writeRodataWord(elf, header + 8, 0);
  writeRodataWord(elf, header + 16, 0x1100);
  FixtureOptions options;
  options.FunctionEntries.push_back(0x1100);
  AnalyzedFixture fixture =
      analyzeFixture(elf, "nonpie-rodata-entry", options);
  bool ok = expectTrue(fixture.State != nullptr,
                       "nonpie-rodata-entry parsed");
  if (!ok) {
    return false;
  }
  ok &= expectTrue(fixture.State->cxxVTables().size() == 1 &&
                       fixture.State->cxxVTables().front().Slots.size() == 1 &&
                       fixture.State->cxxVTables()
                               .front()
                               .Slots[0]
                               .TargetAddress == 0x1100 &&
                       fixture.State->cxxVTableStats().AddedSeedCount == 0 &&
                       fixture.State->functionSeeds().at(0x1100).Confidence ==
                           NativeFunctionConfidence::High,
                   "nonpie .rodata table accepted via known function entry");
  return ok;
}

bool testFunctionRangeAndRuntimeGlueRejection() {
  bool ok = true;
  {
    SyntheticElf elf;
    constexpr uint64_t header = kDataRelroBase;
    addRelativeReloc(elf, header + 16, 0x1010);
    FixtureOptions options;
    options.FunctionRanges.push_back({0x1000, 0x1040});
    AnalyzedFixture fixture =
        analyzeFixture(elf, "function-interior-slot", options);
    ok &= expectTrue(fixture.State != nullptr &&
                         fixture.State->cxxVTableStats().VTableCount == 0 &&
                         fixture.State->functionSeeds().find(0x1010) ==
                             fixture.State->functionSeeds().end(),
                     "slot strictly inside FDE range rejected");
  }
  {
    SyntheticElf elf;
    constexpr uint64_t header = kDataRelroBase;
    addRelativeReloc(elf, header + 16, 0x1100);
    FixtureOptions options;
    options.FunctionEntries.push_back(0x1100);
    AnalyzedFixture fixture =
        analyzeFixture(elf, "function-entry-slot", options);
    ok &= expectTrue(fixture.State != nullptr &&
                         fixture.State->cxxVTableStats().VTableCount == 1 &&
                         fixture.State->cxxVTableStats().AddedSeedCount == 0 &&
                         fixture.State->functionSeeds().at(0x1100).Confidence ==
                             NativeFunctionConfidence::High,
                     "slot at known function entry accepted without reseeding");
  }
  {
    SyntheticElf elf;
    addSymbol(elf, "register_tm_clones", kSymbolFunction, true, 0x1010);
    constexpr uint64_t header = kDataRelroBase;
    addRelativeReloc(elf, header + 16, 0x1010);
    AnalyzedFixture fixture =
        analyzeFixture(elf, "runtime-glue-slot");
    ok &= expectTrue(fixture.State != nullptr &&
                         fixture.State->cxxVTableStats().VTableCount == 0,
                     "runtime glue slot rejected");
  }
  return ok;
}

bool testIRelativeRejected() {
  bool ok = true;
  {
    SyntheticElf elf;
    constexpr uint64_t header = kDataRelroBase;
    addReloc(elf, header + 16,
             relocValue(LIEF::ELF::Relocation::TYPE::X86_64_IRELATIVE), 0,
             0x1010);
    AnalyzedFixture fixture = analyzeFixture(elf, "irelative-slot");
    ok &= expectTrue(fixture.State != nullptr &&
                         fixture.State->cxxVTableStats().VTableCount == 0,
                     "IRELATIVE slot rejected");
  }
  {
    SyntheticElf elf;
    constexpr uint64_t header = kDataRelroBase;
    addReloc(elf, header + 8,
             relocValue(LIEF::ELF::Relocation::TYPE::X86_64_IRELATIVE), 0,
             kRodataBase + 0x40);
    addRelativeReloc(elf, header + 16, 0x1010);
    AnalyzedFixture fixture = analyzeFixture(elf, "irelative-typeinfo");
    ok &= expectTrue(fixture.State != nullptr &&
                         fixture.State->cxxVTableStats().VTableCount == 0,
                     "IRELATIVE typeinfo rejected");
  }
  return ok;
}

bool testRelocationWhitelistNegatives() {
  bool ok = true;
  struct Case {
    const char *Label;
    LIEF::ELF::Relocation::TYPE Type;
    bool NeedFunctionSymbol;
  };
  const Case cases[] = {
      {"reloc-pc32",
       LIEF::ELF::Relocation::TYPE::X86_64_PC32, true},
      {"reloc-x86-64-32",
       LIEF::ELF::Relocation::TYPE::X86_64_32, true},
      {"reloc-x86-64-32s",
       LIEF::ELF::Relocation::TYPE::X86_64_32S, true},
      {"reloc-copy",
       LIEF::ELF::Relocation::TYPE::X86_64_COPY, false},
  };
  for (const Case &testCase : cases) {
    SyntheticElf elf;
    uint32_t symbolIndex = 0;
    if (testCase.NeedFunctionSymbol) {
      symbolIndex = addSymbol(elf, "target_fn", kSymbolFunction, true, 0x1010);
    } else {
      symbolIndex =
          addSymbol(elf, "copy_obj", kSymbolObject, true,
                    kDataBase + 0x10);
    }
    constexpr uint64_t header = kDataRelroBase;
    addReloc(elf, header + 16, relocValue(testCase.Type), symbolIndex);
    AnalyzedFixture fixture = analyzeFixture(elf, testCase.Label);
    ok &= expectTrue(fixture.State != nullptr &&
                         fixture.State->cxxVTableStats().VTableCount == 0,
                     testCase.Label);
  }
  return ok;
}

bool testTextUnlikelyFunctionTargets() {
  bool ok = true;
  {
    SyntheticElf elf;
    const uint32_t coldSymbol =
        addSymbol(elf, "cold_fn", kSymbolFunction, true,
                  kTextUnlikelyBase + 0x10);
    addSymbol(elf, "_ZTV3ColdTest", kSymbolObject, true, kDataRelroBase);
    constexpr uint64_t header = kDataRelroBase;
    addAbsoluteReloc(elf, header + 16, coldSymbol);
    AnalyzedFixture fixture = analyzeFixture(elf, "text-unlikely-symbol");
    ok &= expectTrue(fixture.State != nullptr &&
                         fixture.State->cxxVTables().size() == 1,
                     "text-unlikely-symbol accepted");
    if (fixture.State != nullptr &&
        !fixture.State->cxxVTables().empty()) {
      const NativeCxxVTableInfo &vtable =
          fixture.State->cxxVTables().front();
      ok &= expectTrue(vtable.Slots.size() == 1 &&
                           vtable.Slots[0].TargetAddress ==
                               kTextUnlikelyBase + 0x10 &&
                           vtable.Slots[0].TargetSymbol == "cold_fn" &&
                           !vtable.Slots[0].IsExternal &&
                           fixture.State->functionSeeds().at(0x1810)
                                   .Confidence ==
                               NativeFunctionConfidence::Low,
                       "text-unlikely-symbol local slot classified");
    }
  }
  {
    SyntheticElf elf;
    elf.NonPie = true;
    addSymbol(elf, "_ZTV1Cold", kSymbolObject, true, kRodataBase + 0x40);
    const uint32_t coldSymbol =
        addSymbol(elf, "cold_raw_fn", kSymbolFunction, true,
                  kTextUnlikelyBase + 0x20);
    (void)coldSymbol;
    constexpr uint64_t header = kRodataBase + 0x40;
    writeRodataWord(elf, header, 0);
    writeRodataWord(elf, header + 8, 0);
    writeRodataWord(elf, header + 16, kTextUnlikelyBase + 0x20);

    AnalyzedFixture fixture = analyzeFixture(elf, "text-unlikely-nonpie");
    ok &= expectTrue(fixture.State != nullptr &&
                         fixture.State->cxxVTables().size() == 1,
                     "text-unlikely-nonpie accepted");
    if (fixture.State != nullptr &&
        !fixture.State->cxxVTables().empty()) {
      const NativeCxxVTableInfo &vtable =
          fixture.State->cxxVTables().front();
      ok &= expectTrue(vtable.Slots.size() == 1 &&
                           vtable.Slots[0].TargetAddress ==
                               kTextUnlikelyBase + 0x20 &&
                           vtable.Slots[0].TargetSymbol == "cold_raw_fn" &&
                           !vtable.Slots[0].IsExternal,
                       "text-unlikely-nonpie slot classified");
    }
  }
  return ok;
}

bool testRelativeZeroAddendRawWordFallback() {
  SyntheticElf elf;
  addSymbol(elf, "_ZTI3Rel", kSymbolObject, true, kRodataBase + 0x40);
  constexpr uint64_t header = kDataRelroBase;
  writeDataRelroWord(elf, header + 8, kRodataBase + 0x40);
  addRelativeRelocWithZeroAddend(elf, header + 8);
  writeDataRelroWord(elf, header + 16, 0x1010);
  addRelativeRelocWithZeroAddend(elf, header + 16);
  writeDataRelroWord(elf, header + 24, 0x1020);
  addRelativeRelocWithZeroAddend(elf, header + 24);

  AnalyzedFixture fixture = analyzeFixture(elf, "relative-zero-addend");
  bool ok = expectTrue(fixture.State != nullptr,
                       "relative-zero-addend parsed");
  if (!ok) {
    return false;
  }
  NativeProgramState &state = *fixture.State;
  ok &= expectTrue(state.cxxVTables().size() == 1,
                   "relative-zero-addend vtable count");
  if (!state.cxxVTables().empty()) {
    const NativeCxxVTableInfo &vtable = state.cxxVTables().front();
    ok &= expectTrue(vtable.HasRtti &&
                         vtable.TypeInfoAddress == kRodataBase + 0x40 &&
                         vtable.TypeInfoSymbol == "_ZTI3Rel" &&
                         vtable.Slots.size() == 2 &&
                         vtable.Slots[0].TargetAddress == 0x1010 &&
                         vtable.Slots[1].TargetAddress == 0x1020 &&
                         state.cxxVTableStats().AddedSeedCount == 2,
                     "relative-zero-addend raw fallback targets");
  }
  return ok;
}

bool testI386RelImplicitAddendAndAbsoluteReloc() {
  SyntheticElf elf;
  elf.Arch = SyntheticArch::I386;
  elf.UseRel = true;
  addSymbol(elf, "_ZTI3I386", kSymbolObject, true, kRodataBase + 0x40);
  addSymbol(elf, "_ZN3Foo4coldEv", kSymbolFunction, true,
            kTextUnlikelyBase + 0x10);

  constexpr uint64_t primaryHeader = kDataRelroBase;
  constexpr uint64_t primaryAddressPoint = primaryHeader + 8;
  writeDataRelroWord(elf, primaryHeader, 0);
  writeDataRelroWord(elf, primaryHeader + 4, kRodataBase + 0x40);
  addRelativeRelocWithZeroAddend(elf, primaryHeader + 4);
  writeDataRelroWord(elf, primaryAddressPoint, 0x1010);
  addRelativeRelocWithZeroAddend(elf, primaryAddressPoint);
  writeDataRelroWord(elf, primaryAddressPoint + 4, 0);
  addAbsoluteReloc(elf, primaryAddressPoint + 4, 2);

  constexpr uint64_t secondaryHeader = primaryAddressPoint + 8;
  constexpr uint64_t secondaryAddressPoint = secondaryHeader + 8;
  writeDataRelroWord(
      elf, secondaryHeader,
      static_cast<uint64_t>(static_cast<uint32_t>(-16)));
  writeDataRelroWord(elf, secondaryHeader + 4, kRodataBase + 0x40);
  addRelativeRelocWithZeroAddend(elf, secondaryHeader + 4);
  writeDataRelroWord(elf, secondaryAddressPoint, 0x1020);
  addRelativeRelocWithZeroAddend(elf, secondaryAddressPoint);

  AnalyzedFixture fixture = analyzeFixture(elf, "i386-rel");
  bool ok = expectTrue(fixture.State != nullptr, "i386-rel parsed");
  if (!ok) {
    return false;
  }
  NativeProgramState &state = *fixture.State;
  ok &= expectTrue(state.pointerSize() == 4, "i386-rel pointer size");
  const NativeCxxVTableStats &stats = state.cxxVTableStats();
  ok &= expectTrue(state.cxxVTables().size() == 2 &&
                       stats.VTableCount == 2 &&
                       stats.PrimaryVTableCount == 1 &&
                       stats.SecondaryVTableCount == 1 &&
                       stats.GroupCount == 1 && stats.SlotCount == 3 &&
                       stats.WithRttiCount == 2 &&
                       stats.AddedSeedCount == 3,
                   "i386-rel stats");
  if (state.cxxVTables().size() == 2) {
    const NativeCxxVTableInfo &primary = state.cxxVTables()[0];
    const NativeCxxVTableInfo &secondary = state.cxxVTables()[1];
    ok &= expectTrue(primary.HeaderAddress == primaryHeader &&
                         primary.AddressPoint == primaryAddressPoint &&
                         primary.TypeInfoAddress == kRodataBase + 0x40 &&
                         primary.Slots.size() == 2,
                     "i386-rel primary shape");
    if (primary.Slots.size() == 2) {
      ok &= expectTrue(primary.Slots[0].TargetAddress == 0x1010 &&
                           !primary.Slots[0].IsExternal,
                       "i386-rel R_386_RELATIVE slot");
      ok &= expectTrue(primary.Slots[1].TargetAddress ==
                               kTextUnlikelyBase + 0x10 &&
                           primary.Slots[1].TargetSymbol ==
                               "_ZN3Foo4coldEv" &&
                           !primary.Slots[1].IsExternal,
                       "i386-rel R_386_32 .text.unlikely slot");
    }
    ok &= expectTrue(secondary.HeaderAddress == secondaryHeader &&
                         secondary.OffsetToTop == -16 &&
                         secondary.GroupId == primary.GroupId &&
                         secondary.Slots.size() == 1 &&
                         secondary.Slots[0].TargetAddress == 0x1020,
                     "i386-rel 32-bit negative offset-to-top");
  }
  return ok;
}

bool testAArch64RelativeAndAbs64() {
  SyntheticElf elf;
  elf.Arch = SyntheticArch::AArch64;
  addSymbol(elf, "_ZTIA64Foo", kSymbolObject, true, kRodataBase + 0x40);
  const uint32_t localSymbol =
      addSymbol(elf, "a64_local", kSymbolFunction, true, 0x1010);
  const uint32_t coldSymbol =
      addSymbol(elf, "a64_cold", kSymbolFunction, true,
                kTextUnlikelyBase + 0x20);
  (void)localSymbol;

  constexpr uint64_t header = kDataRelroBase;
  constexpr uint64_t addressPoint = header + 16;
  addRelativeReloc(elf, header + 8, kRodataBase + 0x40);
  addRelativeReloc(elf, addressPoint, 0x1010);
  addAbsoluteReloc(elf, addressPoint + 8, coldSymbol);

  AnalyzedFixture fixture = analyzeFixture(elf, "aarch64");
  bool ok = expectTrue(fixture.State != nullptr, "aarch64 parsed");
  if (!ok) {
    return false;
  }
  NativeProgramState &state = *fixture.State;
  ok &= expectTrue(state.cxxVTables().size() == 1 &&
                       state.cxxVTableStats().VTableCount == 1 &&
                       state.cxxVTableStats().SlotCount == 2 &&
                       state.cxxVTableStats().WithRttiCount == 1 &&
                       state.cxxVTableStats().AddedSeedCount == 2,
                   "aarch64 stats");
  if (!state.cxxVTables().empty()) {
    const NativeCxxVTableInfo &vtable = state.cxxVTables().front();
    ok &= expectTrue(vtable.HeaderAddress == header &&
                         vtable.AddressPoint == addressPoint &&
                         vtable.TypeInfoSymbol == "_ZTIA64Foo" &&
                         vtable.Slots.size() == 2,
                     "aarch64 header and rtti");
    if (vtable.Slots.size() == 2) {
      ok &= expectTrue(vtable.Slots[0].TargetAddress == 0x1010 &&
                           !vtable.Slots[0].IsExternal,
                       "aarch64 RELATIVE slot");
      ok &= expectTrue(vtable.Slots[1].TargetAddress ==
                               kTextUnlikelyBase + 0x20 &&
                           vtable.Slots[1].TargetSymbol == "a64_cold" &&
                           !vtable.Slots[1].IsExternal,
                       "aarch64 ABS64 slot");
    }
  }
  return ok;
}

bool testNormalizedTargetNamesAndKinds() {
  SyntheticElf elf;
  const uint32_t pureVirtual =
      addSymbol(elf, "__cxa_pure_virtual", kSymbolFunction, false, 0);
  const uint32_t externalDash =
      addSymbol(elf, "a-b", kSymbolFunction, false, 0);
  const uint32_t externalPlus =
      addSymbol(elf, "a+b", kSymbolFunction, false, 0);
  const uint32_t pltSymbol =
      addSymbol(elf, "ext-plt", kSymbolFunction, false, 0);

  constexpr uint64_t header = kDataRelroBase;
  constexpr uint64_t addressPoint = header + 16;
  addRelativeReloc(elf, addressPoint, 0x1010); // confirmed internal slot
  addAbsoluteReloc(elf, addressPoint + 8, externalDash);
  addAbsoluteReloc(elf, addressPoint + 16, externalPlus);
  addRelativeReloc(elf, addressPoint + 24, kPltBase + 16); // PLT stub
  addAbsoluteReloc(elf, addressPoint + 32, pureVirtual);
  addRelativeReloc(elf, addressPoint + 40, 0x1030); // unresolved local
  addReloc(elf, kDataBase + 0x100,
           relocValue(LIEF::ELF::Relocation::TYPE::X86_64_JUMP_SLOT),
           pltSymbol);

  AnalyzedFixture fixture = analyzeFixture(elf, "normalized-targets");
  bool ok = expectTrue(fixture.State != nullptr,
                       "normalized-targets parsed");
  if (!ok) {
    return false;
  }
  NativeProgramState &state = *fixture.State;
  ok &= expectTrue(state.cxxVTables().size() == 1 &&
                       state.cxxVTables().front().Slots.size() == 6,
                   "normalized-targets shape");
  if (state.cxxVTables().empty() ||
      state.cxxVTables().front().Slots.size() != 6) {
    return false;
  }
  NativeFunction confirmed;
  confirmed.Entry = 0x1010;
  confirmed.RangeStart = 0x1010;
  confirmed.RangeEnd = 0x1040;
  confirmed.Name = "confirmed_local";
  confirmed.Source = "test";
  ok &= expectTrue(state.addFunction(confirmed),
                   "normalized-targets add function");

  NativeAddressResolver resolver = buildNativeAddressResolver(state, false);
  ok &= expectTrue(resolver.cxxVTableGroups().size() == 1,
                   "normalized-targets resolver group");
  if (resolver.cxxVTableGroups().empty()) {
    return false;
  }
  const CxxVTableSubTableEntry &subTable =
      resolver.cxxVTableGroups().front().SubTables.front();
  ok &= expectTrue(subTable.Slots.size() == 6,
                   "normalized-targets resolver slots");
  if (subTable.Slots.size() != 6) {
    return false;
  }
  const CxxVTableSlotEntry &internal = subTable.Slots[0];
  const CxxVTableSlotEntry &externalA = subTable.Slots[1];
  const CxxVTableSlotEntry &externalB = subTable.Slots[2];
  const CxxVTableSlotEntry &plt = subTable.Slots[3];
  const CxxVTableSlotEntry &pure = subTable.Slots[4];
  const CxxVTableSlotEntry &unresolved = subTable.Slots[5];
  ok &= expectTrue(internal.TargetAddress == 0x1010 &&
                       internal.TargetKind ==
                           CxxVTableSlotTargetKind::InternalFunction &&
                       internal.TargetName == "confirmed_local" &&
                       !internal.IsExternal,
                   "normalized-targets internal TargetKind/name");
  ok &= expectTrue(externalA.TargetKind ==
                           CxxVTableSlotTargetKind::ExternalFunction &&
                       externalA.TargetName == "a_b" &&
                       externalA.IsExternal,
                   "normalized-targets sanitized external name A");
  ok &= expectTrue(externalB.TargetKind ==
                           CxxVTableSlotTargetKind::ExternalFunction &&
                       externalB.TargetName == "a_b_1" &&
                       externalB.IsExternal,
                   "normalized-targets uniquified external name B");
  ok &= expectTrue(plt.TargetKind ==
                           CxxVTableSlotTargetKind::PltStub &&
                       plt.TargetAddress == kPltBase + 16 &&
                       plt.TargetName == "ext_plt" && plt.IsExternal,
                   "normalized-targets PLT TargetKind/name");
  ok &= expectTrue(pure.TargetKind ==
                           CxxVTableSlotTargetKind::PureVirtual &&
                       pure.TargetName == "__cxa_pure_virtual" &&
                       pure.IsPureVirtual && pure.IsExternal,
                   "normalized-targets PureVirtual TargetKind/name");
  ok &= expectTrue(unresolved.TargetKind ==
                           CxxVTableSlotTargetKind::Unresolved &&
                       unresolved.TargetAddress == 0x1030 &&
                       unresolved.TargetName.empty() &&
                       !unresolved.IsExternal,
                   "normalized-targets unresolved local");
  return ok;
}

bool testNegativeCases() {
  bool ok = true;

  {
    SyntheticElf elf;
    constexpr uint64_t header = kDataRelroBase;
    constexpr uint64_t addressPoint = header + 16;
    writeDataRelroWord(elf, header, 16); // illegal positive offset-to-top
    addRelativeReloc(elf, addressPoint, 0x1010);
    AnalyzedFixture fixture = analyzeFixture(elf, "neg-positive-offset");
    ok &= expectTrue(fixture.State != nullptr &&
                         fixture.State->cxxVTableStats().VTableCount == 0,
                     "negative positive offset-to-top rejected");
  }

  {
    SyntheticElf elf;
    constexpr uint64_t header = kDataRelroBase;
    constexpr uint64_t addressPoint = header + 16;
    addRelativeReloc(elf, addressPoint, kRodataBase + 0x40);
    AnalyzedFixture fixture = analyzeFixture(elf, "neg-noncode-slot");
    ok &= expectTrue(fixture.State != nullptr &&
                         fixture.State->cxxVTableStats().VTableCount == 0,
                     "negative non-code slot rejected");
  }

  {
    SyntheticElf elf;
    constexpr uint64_t header = kDataRelroBase;
    constexpr uint64_t addressPoint = header + 16;
    writeDataRelroWord(elf, header, 0);
    writeDataRelroWord(elf, header + 8, 0x1010);
    addRelativeReloc(elf, addressPoint, 0x1010);
    addRelativeReloc(elf, addressPoint + 8, 0x1020);
    AnalyzedFixture fixture =
        analyzeFixture(elf, "neg-pie-pointer-array");
    ok &= expectTrue(fixture.State != nullptr &&
                         fixture.State->cxxVTableStats().VTableCount == 0,
                     "negative PIE pointer array rejected");
  }

  {
    SyntheticElf elf;
    elf.NonPie = true;
    constexpr uint64_t header = kRodataBase;
    constexpr uint64_t arrayStart = header + 16;
    writeRodataWord(elf, header, 0);
    writeRodataWord(elf, header + 8, 0x1010);
    writeRodataWord(elf, arrayStart, 0x1010);
    writeRodataWord(elf, arrayStart + 8, 0x1020);
    writeRodataWord(elf, arrayStart + 16, 0x1030);
    AnalyzedFixture fixture = analyzeFixture(elf, "neg-nonpie-array");
    ok &= expectTrue(fixture.State != nullptr &&
                         fixture.State->cxxVTableStats().VTableCount == 0,
                     "negative non-PIE pointer array rejected");
  }

  {
    SyntheticElf elf;
    elf.NonPie = true;
    constexpr uint64_t header = kRodataBase + 0x40;
    writeRodataWord(elf, header, 0);
    writeRodataWord(elf, header + 8, 0);
    writeRodataWord(elf, header + 16, 0x1010);
    writeRodataWord(elf, header + 24, 0x1020);
    AnalyzedFixture fixture =
        analyzeFixture(elf, "neg-nonpie-rodata-unaligned-array");
    ok &= expectTrue(fixture.State != nullptr &&
                         fixture.State->cxxVTableStats().VTableCount == 0,
                     "negative non-PIE .rodata array without _ZTV/entry rejected");
  }

  {
    // PIE .data.rel.ro [0, 0, unseeded_fn] has no anchor (no _ZTV, no
    // pure-virtual slot, no existing entry seed) and must be rejected.
    SyntheticElf elf;
    constexpr uint64_t header = kDataRelroBase;
    constexpr uint64_t addressPoint = header + 16;
    addRelativeReloc(elf, addressPoint, 0x1010);
    AnalyzedFixture fixture =
        analyzeFixture(elf, "neg-pie-data-relro-array");
    ok &= expectTrue(fixture.State != nullptr &&
                         fixture.State->cxxVTableStats().VTableCount == 0 &&
                         fixture.State->functionSeeds().find(0x1010) ==
                             fixture.State->functionSeeds().end(),
                     "negative PIE .data.rel.ro array without anchor rejected");
  }

  {
    SyntheticElf elf;
    constexpr uint64_t header = kDataRelroBase;
    constexpr uint64_t addressPoint = header + 16;
    addRelativeReloc(elf, header, 0);
    addRelativeReloc(elf, addressPoint, 0x1010);
    AnalyzedFixture fixture =
        analyzeFixture(elf, "neg-relocated-offset");
    ok &= expectTrue(fixture.State != nullptr &&
                         fixture.State->cxxVTableStats().VTableCount == 0,
                     "negative relocated offset-to-top rejected");
  }

  return ok;
}

bool testResolverCxxVTableApi() {
  bool ok = true;
  NativeAddressResolver emptyResolver;
  ok &= expectTrue(emptyResolver.empty(), "default resolver empty");

  NativeAddressResolver resolver;
  resolver.setPointerByteSize(8);
  CxxVTableGroupEntry group;
  group.HeaderAddress = 0x3000;
  group.TotalWordCount = 7;
  CxxVTableSubTableEntry primary;
  primary.HeaderAddress = 0x3000;
  primary.AddressPoint = 0x3010;
  primary.GroupStartAddress = 0x3000;
  primary.HeaderWordIndex = 0;
  primary.AddressPointWordIndex = 2;
  primary.Slots.resize(1);
  CxxVTableSubTableEntry secondary;
  secondary.HeaderAddress = 0x3018;
  secondary.AddressPoint = 0x3028;
  secondary.GroupStartAddress = 0x3018;
  secondary.HeaderWordIndex = 3;
  secondary.AddressPointWordIndex = 5;
  secondary.OffsetToTop = -16;
  secondary.Slots.resize(2);
  group.SubTables.push_back(primary);
  group.SubTables.push_back(secondary);
  resolver.addCxxVTableGroup(group);
  resolver.addCxxVTableGroup(CxxVTableGroupEntry{0x4000, 3, {}});
  const size_t group0Index = std::size_t{0};
  auto primaryPoint = resolver.findCxxVTableByAddressPoint(0x3010);
  ok &= expectTrue(primaryPoint.has_value() &&
                       primaryPoint->GroupIndex == group0Index &&
                       primaryPoint->SubTableIndex == 0,
                   "resolver find primary address point");
  auto secondaryPoint = resolver.findCxxVTableByAddressPoint(0x3028);
  ok &= expectTrue(secondaryPoint.has_value() &&
                       secondaryPoint->GroupIndex == group0Index &&
                       secondaryPoint->SubTableIndex == 1,
                   "resolver find secondary address point");

  // Add enough groups to force vector reallocation; index-based lookups must
  // remain valid and never rely on stored raw pointers.
  for (size_t index = 0; index < 32; ++index) {
    CxxVTableGroupEntry extra;
    extra.HeaderAddress = 0x4000 + index * 0x100;
    extra.TotalWordCount = 4;
    CxxVTableSubTableEntry sub;
    sub.HeaderAddress = extra.HeaderAddress;
    sub.AddressPoint = extra.HeaderAddress + 16;
    sub.GroupStartAddress = extra.HeaderAddress;
    sub.HeaderWordIndex = 0;
    sub.AddressPointWordIndex = 2;
    sub.Slots.resize(1);
    extra.SubTables.push_back(sub);
    resolver.addCxxVTableGroup(extra);
  }
  ok &= expectTrue(resolver.cxxVTableGroups().size() == 33,
                   "resolver multiple group expansion count");
  auto primaryAfter = resolver.findCxxVTableByAddressPoint(0x3010);
  auto latestPoint = resolver.findCxxVTableByAddressPoint(
      0x4000 + 31 * 0x100 + 16);
  ok &= expectTrue(primaryAfter.has_value() &&
                       primaryAfter->GroupIndex == 0 &&
                       primaryAfter->SubTableIndex == 0 &&
                       latestPoint.has_value() &&
                       latestPoint->GroupIndex == 32 &&
                       latestPoint->SubTableIndex == 0,
                   "resolver index lookup survives vector growth");
  ok &= expectTrue(resolver.cxxVTableGroup(0) != nullptr &&
                       resolver.cxxVTableGroup(32) != nullptr &&
                       resolver.cxxVTableGroup(33) == nullptr,
                   "resolver group index accessor bounds");
  ok &= expectTrue(!resolver.findCxxVTableByAddressPoint(0x3018).has_value(),
                   "resolver non-address-point miss");
  ok &= expectTrue(resolver.isCxxVTableAddress(0x3000) &&
                       resolver.isCxxVTableAddress(0x3018) &&
                       resolver.isCxxVTableAddress(0x3030) &&
                       !resolver.isCxxVTableAddress(0x2ff8) &&
                       !resolver.isCxxVTableAddress(0x3038) &&
                       resolver.isCxxVTableAddress(0x4000) &&
                       resolver.isCxxVTableAddress(0x401f) &&
                       !resolver.isCxxVTableAddress(0x4020),
                   "resolver vtable address range exact boundaries");
  ok &= expectTrue(!resolver.isImmutableDataAddress(0x3000) &&
                       !resolver.overlapsRelocatedSlot(0x3000, 8),
                   "resolver vtable group leaves existing address predicates");

  // A group whose subtables are non-contiguous must be split into independent
  // groups instead of spanning the address gap between them.
  CxxVTableGroupEntry gapped;
  gapped.HeaderAddress = 0x7000;
  gapped.TotalWordCount = 35; // 0x7000 .. 0x7118
  CxxVTableSubTableEntry gappedFirst;
  gappedFirst.HeaderAddress = 0x7000;
  gappedFirst.AddressPoint = 0x7010;
  gappedFirst.GroupStartAddress = 0x7000;
  gappedFirst.HeaderWordIndex = 0;
  gappedFirst.AddressPointWordIndex = 2;
  gappedFirst.Slots.resize(1);
  CxxVTableSubTableEntry gappedSecond;
  gappedSecond.HeaderAddress = 0x7100;
  gappedSecond.AddressPoint = 0x7110;
  gappedSecond.GroupStartAddress = 0x7100;
  gappedSecond.HeaderWordIndex = 32;
  gappedSecond.AddressPointWordIndex = 34;
  gappedSecond.Slots.resize(1);
  gapped.SubTables.push_back(gappedFirst);
  gapped.SubTables.push_back(gappedSecond);
  resolver.addCxxVTableGroup(gapped);
  auto gappedFirstPoint = resolver.findCxxVTableByAddressPoint(0x7010);
  auto gappedSecondPoint = resolver.findCxxVTableByAddressPoint(0x7110);
  ok &= expectTrue(resolver.cxxVTableGroups().size() == 35 &&
                       gappedFirstPoint.has_value() &&
                       gappedFirstPoint->GroupIndex == 33 &&
                       gappedFirstPoint->SubTableIndex == 0 &&
                       gappedSecondPoint.has_value() &&
                       gappedSecondPoint->GroupIndex == 34 &&
                       gappedSecondPoint->SubTableIndex == 0,
                   "resolver splits non-contiguous group into independent groups");
  ok &= expectTrue(resolver.isCxxVTableAddress(0x7000) &&
                       !resolver.isCxxVTableAddress(0x7018) &&
                       !resolver.isCxxVTableAddress(0x7050) &&
                       resolver.isCxxVTableAddress(0x7100) &&
                       !resolver.isCxxVTableAddress(0x7118),
                   "resolver split groups do not cover the address gap");
  return ok;
}

bool testResolverBuildPopulatesCxxVTableGroups() {
  SyntheticElf elf;
  addSymbol(elf, "_ZN3Foo3barEv", kSymbolFunction, true, 0x1010);
  const uint32_t externalFn =
      addSymbol(elf, "external_fn", kSymbolFunction, false, 0);
  const uint32_t pureVirtual =
      addSymbol(elf, "__cxa_pure_virtual", kSymbolFunction, false, 0);

  constexpr uint64_t primaryHeader = kDataRelroBase;
  constexpr uint64_t primaryAddressPoint = primaryHeader + 16;
  addRelativeReloc(elf, primaryAddressPoint, 0x1010);
  addAbsoluteReloc(elf, primaryAddressPoint + 8, externalFn);
  addAbsoluteReloc(elf, primaryAddressPoint + 16, pureVirtual);
  addRelativeReloc(elf, primaryAddressPoint + 24, 0x1020);

  constexpr uint64_t secondaryHeader = primaryAddressPoint + 32;
  writeDataRelroWord(
      elf, secondaryHeader,
      static_cast<uint64_t>(static_cast<int64_t>(-16)));
  addRelativeReloc(elf, secondaryHeader + 16, 0x1010);

  FixtureOptions options;
  options.FunctionEntries.push_back(0x1010);
  AnalyzedFixture fixture =
      analyzeFixture(elf, "resolver-build-populate", options);
  bool ok = expectTrue(fixture.State != nullptr, "resolver-build state");
  if (!ok) {
    return false;
  }
  NativeProgramState &state = *fixture.State;
  ok &= expectTrue(state.cxxVTables().size() == 2 &&
                       state.cxxVTables()[0].GroupId ==
                           state.cxxVTables()[1].GroupId,
                   "resolver-build grouped vtables");

  NativeFunction confirmed;
  confirmed.Entry = 0x1010;
  confirmed.RangeStart = 0x1010;
  confirmed.RangeEnd = 0x1040;
  confirmed.Name = "confirmed_local";
  confirmed.Source = "test";
  ok &= expectTrue(state.addFunction(confirmed), "resolver-build add function");

  NativeAddressResolver resolver = buildNativeAddressResolver(state, false);
  ok &= expectTrue(resolver.cxxVTableGroups().size() == 1,
                   "resolver-build group count");
  if (resolver.cxxVTableGroups().empty()) {
    return false;
  }
  const CxxVTableGroupEntry &group = resolver.cxxVTableGroups().front();
  ok &= expectTrue(group.HeaderAddress == primaryHeader &&
                       group.TotalWordCount == 9,
                   "resolver-build group header/word count");
  ok &= expectTrue(group.SubTables.size() == 2,
                   "resolver-build group subtables");
  if (group.SubTables.size() != 2) {
    return false;
  }
  const CxxVTableSubTableEntry &primary = group.SubTables[0];
  const CxxVTableSubTableEntry &secondary = group.SubTables[1];
  ok &= expectTrue(primary.HeaderWordIndex == 0 &&
                       primary.AddressPointWordIndex == 2 &&
                       primary.OffsetToTop == 0 && !primary.HasRtti &&
                       primary.Slots.size() == 4 &&
                       primary.GroupStartAddress == primaryHeader,
                   "resolver-build primary indices");
  ok &= expectTrue(secondary.HeaderWordIndex == 6 &&
                       secondary.AddressPointWordIndex == 8 &&
                       secondary.OffsetToTop == -16 &&
                       secondary.Slots.size() == 1 &&
                       secondary.GroupStartAddress == secondaryHeader,
                   "resolver-build secondary indices");
  if (primary.Slots.size() == 4) {
    ok &= expectTrue(primary.Slots[0].TargetAddress == 0x1010 &&
                         primary.Slots[0].TargetName == "confirmed_local" &&
                         primary.Slots[0].TargetKind ==
                             CxxVTableSlotTargetKind::InternalFunction &&
                         !primary.Slots[0].IsExternal,
                     "resolver-build local confirmed name");
    ok &= expectTrue(primary.Slots[1].IsExternal &&
                         primary.Slots[1].TargetName == "external_fn" &&
                         primary.Slots[1].TargetKind ==
                             CxxVTableSlotTargetKind::ExternalFunction,
                     "resolver-build external symbol name");
    ok &= expectTrue(primary.Slots[2].IsPureVirtual &&
                         primary.Slots[2].IsExternal &&
                         primary.Slots[2].TargetName ==
                             "__cxa_pure_virtual" &&
                         primary.Slots[2].TargetKind ==
                             CxxVTableSlotTargetKind::PureVirtual,
                     "resolver-build pure virtual name");
    ok &= expectTrue(!primary.Slots[3].IsExternal &&
                         primary.Slots[3].TargetName.empty() &&
                         primary.Slots[3].TargetKind ==
                             CxxVTableSlotTargetKind::Unresolved &&
                         primary.Slots[3].TargetAddress == 0x1020,
                     "resolver-build unconfirmed local name empty");
  }
  ok &= expectTrue(secondary.Slots.size() == 1 &&
                       secondary.Slots[0].TargetName == "confirmed_local" &&
                       secondary.Slots[0].TargetKind ==
                           CxxVTableSlotTargetKind::InternalFunction,
                   "resolver-build secondary local name");
  auto found = resolver.findCxxVTableByAddressPoint(secondary.AddressPoint);
  ok &= expectTrue(found.has_value() && found->GroupIndex == 0 &&
                       found->SubTableIndex == 1,
                   "resolver-build find secondary address point");
  ok &= expectTrue(resolver.isCxxVTableAddress(primaryHeader) &&
                       resolver.isCxxVTableAddress(
                           secondary.AddressPoint) &&
                       !resolver.isCxxVTableAddress(
                           secondary.AddressPoint + 8),
                   "resolver-build vtable address range");
  return ok;
}

bool testAddCxxVTableDeduplicationAndStatsConsistency() {
  SyntheticElf elf;
  AnalyzedFixture fixture = analyzeFixture(elf, "add-vtable-state");
  bool ok = expectTrue(fixture.State != nullptr, "add-vtable parsed");
  if (!ok) {
    return false;
  }
  NativeProgramState &state = *fixture.State;
  const NativeCxxVTableStats &stats = state.cxxVTableStats();

  NativeCxxVTableInfo primary;
  primary.HeaderAddress = 0x3000;
  primary.AddressPoint = 0x3010;
  primary.GroupId = 0;
  primary.Slots.resize(1);
  ok &= expectTrue(state.addCxxVTable(primary),
                   "add-vtable primary inserted");
  ok &= expectTrue(stats.VTableCount == 1 &&
                       stats.PrimaryVTableCount == 1 &&
                       stats.SecondaryVTableCount == 0 &&
                       stats.GroupCount == 1 && stats.SlotCount == 1 &&
                       stats.WithRttiCount == 0 &&
                       stats.WithoutRttiCount == 1,
                   "add-vtable primary stats");

  NativeCxxVTableInfo duplicate = primary;
  duplicate.AddressPoint = 0x3018;
  ok &= expectTrue(!state.addCxxVTable(duplicate),
                   "add-vtable duplicate header rejected");
  ok &= expectTrue(stats.VTableCount == 1 && stats.SlotCount == 1,
                   "add-vtable duplicate stats unchanged");

  NativeCxxVTableInfo badHeader = primary;
  badHeader.HeaderAddress = 0;
  ok &= expectTrue(!state.addCxxVTable(badHeader),
                   "add-vtable zero header rejected");

  NativeCxxVTableInfo badAddressPoint = primary;
  badAddressPoint.HeaderAddress = 0x5000;
  badAddressPoint.AddressPoint = 0x5008;
  ok &= expectTrue(!state.addCxxVTable(badAddressPoint),
                   "add-vtable address point before header+2*ptr rejected");

  NativeCxxVTableInfo farAddressPoint = primary;
  farAddressPoint.HeaderAddress = 0x5080;
  farAddressPoint.AddressPoint = 0x50a0;
  ok &= expectTrue(!state.addCxxVTable(farAddressPoint),
                   "add-vtable address point after header+2*ptr rejected");

  NativeCxxVTableInfo emptySlots = primary;
  emptySlots.HeaderAddress = 0x5800;
  emptySlots.AddressPoint = 0x5810;
  emptySlots.Slots.clear();
  ok &= expectTrue(!state.addCxxVTable(emptySlots),
                   "add-vtable empty slots rejected");

  NativeCxxVTableInfo secondary;
  secondary.HeaderAddress = 0x4000;
  secondary.AddressPoint = 0x4010;
  secondary.OffsetToTop = -16;
  secondary.HasRtti = true;
  secondary.GroupId = 1;
  secondary.Slots.resize(2);
  state.setCxxVTableAddedSeedCount(4);
  ok &= expectTrue(state.addCxxVTable(secondary),
                   "add-vtable secondary inserted");
  ok &= expectTrue(stats.VTableCount == 2 &&
                       stats.PrimaryVTableCount == 1 &&
                       stats.SecondaryVTableCount == 1 &&
                       stats.GroupCount == 2 && stats.SlotCount == 3 &&
                       stats.WithRttiCount == 1 &&
                       stats.WithoutRttiCount == 1 &&
                       stats.AddedSeedCount == 4,
                   "add-vtable secondary stats and seed count preserved");

  NativeCxxVTableInfo duplicateAgain = secondary;
  duplicateAgain.Slots.clear();
  ok &= expectTrue(!state.addCxxVTable(duplicateAgain),
                   "add-vtable duplicate invalid still rejected");
  ok &= expectTrue(stats.VTableCount == 2 && stats.SlotCount == 3,
                   "add-vtable failed insert keeps stats consistent");
  ok &= expectTrue(state.cxxVTables().size() == 2 &&
                       state.cxxVTables()[0].HeaderAddress == 0x3000 &&
                       state.cxxVTables()[1].HeaderAddress == 0x4000,
                   "add-vtable maintains sorted header order");
  return ok;
}

bool testPreinsertedDuplicateHeaderDoesNotSeed() {
  SyntheticElf elf;
  addSymbol(elf, "_ZTI3Dup", kSymbolObject, true, kRodataBase + 0x40);
  constexpr uint64_t header = kDataRelroBase;
  constexpr uint64_t addressPoint = header + 16;
  addRelativeReloc(elf, header + 8, kRodataBase + 0x40);
  addRelativeReloc(elf, addressPoint, 0x1010);

  std::unique_ptr<LIEF::ELF::Binary> binary =
      parseBytes(buildElfBytes(elf), "preinsert-dup");
  bool ok = expectTrue(binary != nullptr, "preinsert-dup parsed");
  if (!ok) {
    return false;
  }
  NativeProgramState state(*binary);
  NativeCxxVTableInfo preexisting;
  preexisting.HeaderAddress = header;
  preexisting.AddressPoint = addressPoint;
  preexisting.HasRtti = true;
  preexisting.TypeInfoAddress = kRodataBase + 0x40;
  preexisting.TypeInfoSymbol = "_ZTI3Dup";
  preexisting.SectionName = ".data.rel.ro";
  preexisting.Slots.resize(1);
  ok &= expectTrue(state.addCxxVTable(preexisting),
                   "preinsert-dup existing vtable inserted");

  NativeAnalysisManager manager;
  manager.addAnalyzer(createRelocationPltAnalyzer());
  manager.addAnalyzer(createCxxVTableAnalyzer());
  manager.run(state);
  ok &= expectTrue(state.cxxVTables().size() == 1 &&
                       state.cxxVTableStats().VTableCount == 1 &&
                       state.cxxVTableStats().AddedSeedCount == 0 &&
                       state.functionSeeds().find(0x1010) ==
                           state.functionSeeds().end(),
                   "preinserted duplicate header does not seed or inflate count");
  return ok;
}

bool testResolverBuildSplitsNonContiguousSameGroupId() {
  SyntheticElf elf;
  AnalyzedFixture fixture =
      analyzeFixture(elf, "resolver-split-groupid");
  bool ok = expectTrue(fixture.State != nullptr,
                       "resolver-split-groupid parsed");
  if (!ok) {
    return false;
  }
  NativeProgramState &state = *fixture.State;
  auto makeTable = [](uint64_t header) {
    NativeCxxVTableInfo info;
    info.HeaderAddress = header;
    info.AddressPoint = header + 16;
    info.GroupId = 0; // default GroupId for manually inserted tables
    NativeCxxVTableSlot slot;
    slot.Index = 0;
    slot.SlotAddress = header + 16;
    slot.TargetAddress = 0x1010;
    info.Slots.push_back(slot);
    return info;
  };
  ok &= expectTrue(state.addCxxVTable(makeTable(0x3000)) &&
                       state.addCxxVTable(makeTable(0x5000)),
                   "resolver-split-groupid tables inserted");
  NativeAddressResolver resolver = buildNativeAddressResolver(state, false);
  auto firstPoint = resolver.findCxxVTableByAddressPoint(0x3010);
  auto secondPoint = resolver.findCxxVTableByAddressPoint(0x5010);
  ok &= expectTrue(resolver.cxxVTableGroups().size() == 2 &&
                       firstPoint.has_value() &&
                       firstPoint->GroupIndex == 0 &&
                       secondPoint.has_value() &&
                       secondPoint->GroupIndex == 1,
                   "resolver splits non-adjacent default-GroupId tables");
  ok &= expectTrue(resolver.isCxxVTableAddress(0x3000) &&
                       !resolver.isCxxVTableAddress(0x3018) &&
                       !resolver.isCxxVTableAddress(0x4000) &&
                       resolver.isCxxVTableAddress(0x5000) &&
                       !resolver.isCxxVTableAddress(0x5018),
                   "resolver split groups do not span the inter-table gap");
  return ok;
}

} // namespace

int main() {
  bool ok = true;
  ok &= testPieSingleInheritanceWithRtti();
  ok &= testPieSingleInheritanceWithoutRtti();
  ok &= testPieMultipleInheritanceGroupingAndPureVirtual();
  ok &= testNonPieAbsoluteVtables();
  ok &= testVirtualInheritanceLeadingOffsetsAndGapGrouping();
  ok &= testVirtualInheritanceZtvFallbackLeadingSymbol();
  ok &= testRttiStructureValidation();
  ok &= testNonPieRodataKnownEntryPath();
  ok &= testFunctionRangeAndRuntimeGlueRejection();
  ok &= testIRelativeRejected();
  ok &= testRelocationWhitelistNegatives();
  ok &= testTextUnlikelyFunctionTargets();
  ok &= testRelativeZeroAddendRawWordFallback();
  ok &= testI386RelImplicitAddendAndAbsoluteReloc();
  ok &= testAArch64RelativeAndAbs64();
  ok &= testNormalizedTargetNamesAndKinds();
  ok &= testNegativeCases();
  ok &= testResolverCxxVTableApi();
  ok &= testResolverBuildPopulatesCxxVTableGroups();
  ok &= testAddCxxVTableDeduplicationAndStatsConsistency();
  ok &= testPreinsertedDuplicateHeaderDoesNotSeed();
  ok &= testResolverBuildSplitsNonContiguousSameGroupId();
  if (!ok) {
    std::cerr << "native_cxx_vtable_test: FAILED\n";
    return 1;
  }
  std::cout << "native_cxx_vtable_test: passed\n";
  return 0;
}
