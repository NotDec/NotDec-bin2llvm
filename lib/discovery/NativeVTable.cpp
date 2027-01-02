#include "NativeAnalysisInternal.h"

#include <LIEF/ELF/Relocation.hpp>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace notdec::bin2llvm {
namespace {

constexpr int64_t MaxOffsetToTopMagnitude = 0x100000;
constexpr uint64_t MaxLeadingOffsetWords = 32;

bool startsWith(const std::string &text, const char *prefix) {
  const size_t length = std::char_traits<char>::length(prefix);
  return text.size() >= length && text.compare(0, length, prefix) == 0;
}

enum class VTableRelocationKind {
  Invalid,
  Relative,
  Symbol,
};

struct RelocationClassification {
  VTableRelocationKind Kind = VTableRelocationKind::Invalid;
};

struct SymbolFacts {
  bool Defined = false;
  uint64_t Value = 0;
  bool IsFunction = false;
  bool IsObject = false;
};

struct AddressRange {
  uint64_t Start = 0;
  uint64_t Size = 0;
};

struct SlotClassification {
  bool Valid = false;
  uint64_t TargetAddress = 0;
  std::string TargetSymbol;
  bool IsPureVirtual = false;
  bool IsExternal = false;
};

} // namespace

class CxxVTableAnalyzer final : public NativeAnalyzer {
public:
  std::string name() const override { return "CxxVTableAnalyzer"; }
  // Runs after EhFrameAnalyzer (50), so FDE ranges are available to reject
  // interior labels/jump-table targets, and before
  // GtirbFunctionFactsAnalyzer (55) so Medium slot seeds can coexist with
  // later GTIRB function facts without being promoted to fake High boundaries.
  int priority() const override { return 52; }

  void run(NativeProgramState &state, NativeAnalysisManager &) override {
    if (!state.isElf()) {
      return;
    }
    const uint8_t ptrSize = state.pointerSize();
    if (ptrSize != 4 && ptrSize != 8) {
      return;
    }
    if (!supportsRelocationPltAnalysis(state.arch())) {
      return;
    }

    const LIEF::ELF::ARCH arch = state.arch();
    const NativeLinkedImage &image = state.linkedImage();
    const bool nonPie = image.binaryKind() == NativeBinaryKind::Executable;

    std::vector<const NativeSectionInfo *> pltSections;
    std::vector<AddressRange> codeRanges;
    std::vector<AddressRange> rttiRanges;
    for (const NativeSectionInfo &section : state.sections()) {
      if (startsWith(section.Name, ".plt") ||
          startsWith(section.Name, ".iplt")) {
        if (section.Size != 0) {
          pltSections.push_back(&section);
        }
      } else if (section.Executable && section.Size != 0 &&
                 section.Name != ".init" && section.Name != ".fini") {
        codeRanges.push_back({section.Address, section.Size});
      }
      if (section.Name == ".data.rel.ro" ||
          section.Name == ".data.rel.ro.local" ||
          section.Name == ".rodata") {
        if (section.Size != 0) {
          rttiRanges.push_back({section.Address, section.Size});
        }
      }
    }

    std::set<uint64_t> pltStubAddresses;
    std::map<std::string, uint64_t> pltStubBySymbol;
    for (const NativeLinkedPltEntry &entry : image.pltEntries()) {
      pltStubAddresses.insert(entry.StubAddress);
      if (!entry.SymbolName.empty()) {
        pltStubBySymbol[entry.SymbolName] = entry.StubAddress;
      }
    }
    for (const NativePltEntry &entry : state.pltEntries()) {
      pltStubAddresses.insert(entry.StubAddress);
      if (!entry.SymbolName.empty()) {
        pltStubBySymbol[entry.SymbolName] = entry.StubAddress;
      }
    }
    auto isPltAddress = [&](uint64_t address) {
      if (address == 0) {
        return false;
      }
      if (pltStubAddresses.find(address) != pltStubAddresses.end() ||
          image.pltEntryAtStub(address) != nullptr ||
          state.lookupPltExternal(address).has_value()) {
        return true;
      }
      for (const NativeSectionInfo *section : pltSections) {
        if (containsAddress(section->Address, section->Size, address)) {
          return true;
        }
      }
      return false;
    };
    auto isRttiTargetAddress = [&rttiRanges](uint64_t address) {
      for (const AddressRange &range : rttiRanges) {
        if (containsAddress(range.Start, range.Size, address)) {
          return true;
        }
      }
      return false;
    };
    auto isCodeSectionAddress = [&codeRanges](uint64_t address) {
      for (const AddressRange &range : codeRanges) {
        if (containsAddress(range.Start, range.Size, address)) {
          return true;
        }
      }
      return false;
    };
    auto isReadOnlyCStringTarget = [&state](uint64_t address) {
      for (const NativeMemoryRange &range : state.memoryRanges()) {
        if (range.Start > address) {
          break;
        }
        if (!range.Readable || range.Writable ||
            !containsAddress(range.Start, range.Size, address)) {
          continue;
        }
        if (range.Executable) {
          // .rodata frequently shares the read-only executable PT_LOAD with
          // .text; allow it only when the containing section itself is
          // non-executable.
          bool inNonExecutableSection = false;
          bool foundSection = false;
          for (const NativeSectionInfo &section : state.sections()) {
            if (containsAddress(section.Address, section.Size, address)) {
              foundSection = true;
              inNonExecutableSection = !section.Executable;
              break;
            }
          }
          if (!foundSection || !inNonExecutableSection) {
            continue;
          }
        }
        const uint64_t offset = address - range.Start;
        if (offset >= range.Bytes.size()) {
          return false;
        }
        constexpr size_t kMaxProbeBytes = 256;
        const size_t limit = static_cast<size_t>(std::min<uint64_t>(
            kMaxProbeBytes, range.Bytes.size() - offset));
        size_t printableLength = 0;
        for (size_t index = 0; index < limit; ++index) {
          const uint8_t byte = range.Bytes[offset + index];
          if (byte == 0) {
            return printableLength >= 2;
          }
          if (byte < 0x20 || byte > 0x7e) {
            return false;
          }
          ++printableLength;
        }
        return false;
      }
      return false;
    };

    // Snapshot known FDE/function seed ranges before adding any new seeds.
    std::vector<AddressRange> seedRanges;
    for (const auto &[address, seed] : state.functionSeeds()) {
      (void)address;
      if (seed.RangeStart < seed.RangeEnd) {
        seedRanges.push_back(
            {seed.RangeStart, seed.RangeEnd - seed.RangeStart});
      }
    }
    std::sort(seedRanges.begin(), seedRanges.end(),
              [](const AddressRange &lhs, const AddressRange &rhs) {
                if (lhs.Start != rhs.Start) {
                  return lhs.Start < rhs.Start;
                }
                return lhs.Size < rhs.Size;
              });
    std::vector<AddressRange> mergedFunctionRanges;
    for (const AddressRange &range : seedRanges) {
      const uint64_t end = range.Start + range.Size;
      if (mergedFunctionRanges.empty() ||
          range.Start >= mergedFunctionRanges.back().Start +
                             mergedFunctionRanges.back().Size) {
        mergedFunctionRanges.push_back(range);
      } else {
        AddressRange &last = mergedFunctionRanges.back();
        const uint64_t lastEnd = last.Start + last.Size;
        if (end > lastEnd) {
          last.Size = end - last.Start;
        }
      }
    }
    auto isInsideKnownFunctionRange = [&](uint64_t target) {
      if (mergedFunctionRanges.empty()) {
        return false;
      }
      auto iterator = std::upper_bound(
          mergedFunctionRanges.begin(), mergedFunctionRanges.end(), target,
          [](uint64_t value, const AddressRange &range) {
            return value < range.Start;
          });
      if (iterator == mergedFunctionRanges.begin()) {
        return false;
      }
      --iterator;
      const uint64_t rangeEnd = iterator->Start + iterator->Size;
      return target > iterator->Start && target < rangeEnd;
    };

    std::map<std::string, SymbolFacts> symbolsByName;
    std::map<uint64_t, std::vector<std::pair<bool, std::string>>>
        definedSymbolsByAddress;
    auto addSymbol = [&](const LIEF::ELF::Symbol &symbol) {
      const std::string symbolName = symbol.name();
      if (symbolName.empty()) {
        return;
      }
      const bool defined = symbol.shndx() != 0;
      const bool isFunction =
          symbol.type() == LIEF::ELF::Symbol::TYPE::FUNC ||
          symbol.type() == LIEF::ELF::Symbol::TYPE::GNU_IFUNC;
      const bool isObject = symbol.type() == LIEF::ELF::Symbol::TYPE::OBJECT ||
                            symbol.type() == LIEF::ELF::Symbol::TYPE::COMMON;
      SymbolFacts &facts = symbolsByName[symbolName];
      facts.Defined = facts.Defined || defined;
      if (symbol.value() != 0 || facts.Value == 0) {
        facts.Value = symbol.value();
      }
      facts.IsFunction = facts.IsFunction || isFunction;
      facts.IsObject = facts.IsObject || isObject;
      if (defined && symbol.value() != 0) {
        auto &entries = definedSymbolsByAddress[symbol.value()];
        const std::pair<bool, std::string> entry{isFunction, symbolName};
        if (std::find(entries.begin(), entries.end(), entry) ==
            entries.end()) {
          entries.push_back(entry);
        }
      }
    };
    for (const LIEF::ELF::Symbol &symbol : state.elfBinary()->symbols()) {
      addSymbol(symbol);
    }
    for (const LIEF::ELF::Symbol &symbol :
         state.elfBinary()->dynamic_symbols()) {
      addSymbol(symbol);
    }

    auto localDefinedSymbolName = [&definedSymbolsByAddress](
                                      uint64_t address) -> std::string {
      if (address == 0) {
        return {};
      }
      auto iterator = definedSymbolsByAddress.find(address);
      if (iterator == definedSymbolsByAddress.end() ||
          iterator->second.empty()) {
        return {};
      }
      const std::pair<bool, std::string> *best = nullptr;
      for (const std::pair<bool, std::string> &entry : iterator->second) {
        if (best == nullptr || (entry.first && !best->first) ||
            (entry.first == best->first && entry.second < best->second)) {
          best = &entry;
        }
      }
      return best != nullptr ? best->second : std::string();
    };
    auto localDefinedRttiSymbolName = [&definedSymbolsByAddress](
                                          uint64_t address) -> std::string {
      if (address == 0) {
        return {};
      }
      auto iterator = definedSymbolsByAddress.find(address);
      if (iterator == definedSymbolsByAddress.end()) {
        return {};
      }
      std::string best;
      for (const auto &[isFunction, name] : iterator->second) {
        (void)isFunction;
        if (!startsWith(name, "_ZTI")) {
          continue;
        }
        if (best.empty() || name < best) {
          best = name;
        }
      }
      return best;
    };
    auto countZtvSymbolsAt = [&definedSymbolsByAddress](uint64_t address) {
      auto iterator = definedSymbolsByAddress.find(address);
      if (iterator == definedSymbolsByAddress.end()) {
        return 0;
      }
      int count = 0;
      for (const auto &[isFunction, name] : iterator->second) {
        (void)isFunction;
        if (startsWith(name, "_ZTV")) {
          ++count;
        }
      }
      return count;
    };
    auto hasZtvSymbol = [&](uint64_t header, uint64_t addressPoint,
                            uint64_t groupStart) {
      if (countZtvSymbolsAt(header) != 0 ||
          countZtvSymbolsAt(addressPoint) != 0) {
        return true;
      }
      return groupStart != 0 && countZtvSymbolsAt(groupStart) != 0;
    };

    std::map<uint64_t, const NativeRelocationInfo *> relocsByAddress;
    for (const NativeRelocationInfo &relocation : state.relocations()) {
      relocsByAddress[relocation.Address] = &relocation;
    }
    const std::map<uint64_t, uint64_t> &relocatedPointers =
        state.relocatedPointers();

    auto relativeTargetFor = [&](uint64_t address,
                                 const NativeRelocationInfo &relocation)
        -> std::optional<uint64_t> {
      auto relocated = relocatedPointers.find(address);
      if (relocated != relocatedPointers.end() && relocated->second != 0) {
        return relocated->second;
      }
      if (relocation.ComputedValue && *relocation.ComputedValue != 0) {
        return *relocation.ComputedValue;
      }
      if (relocation.Addend > 0) {
        return static_cast<uint64_t>(relocation.Addend);
      }
      if (relocation.Addend == 0) {
        // RELR and implicit-addend REL relative relocations carry the target
        // in the raw slot word rather than in an explicit addend.
        auto raw = state.readRawPointer(address);
        if (raw && *raw != 0) {
          return *raw;
        }
      }
      return std::nullopt;
    };

    auto symbolTargetFor = [&](uint64_t address,
                               const NativeRelocationInfo &relocation)
        -> std::optional<uint64_t> {
      auto relocated = relocatedPointers.find(address);
      if (relocated != relocatedPointers.end() && relocated->second != 0) {
        return relocated->second;
      }
      if (relocation.ComputedValue && *relocation.ComputedValue != 0) {
        return *relocation.ComputedValue;
      }
      auto combine = [](uint64_t base, int64_t addend)
          -> std::optional<uint64_t> {
        if (addend >= 0) {
          const uint64_t magnitude = static_cast<uint64_t>(addend);
          if (magnitude >
              std::numeric_limits<uint64_t>::max() - base) {
            return std::nullopt;
          }
          const uint64_t value = base + magnitude;
          if (value != 0) {
            return value;
          }
          return std::nullopt;
        }
        const uint64_t magnitude =
            static_cast<uint64_t>(-(addend + 1)) + 1;
        if (magnitude > base) {
          return std::nullopt;
        }
        const uint64_t value = base - magnitude;
        if (value != 0) {
          return value;
        }
        return std::nullopt;
      };
      if (relocation.SymbolValue != 0) {
        if (auto target =
                combine(relocation.SymbolValue, relocation.Addend)) {
          return target;
        }
      }
      auto symbol = symbolsByName.find(relocation.SymbolName);
      if (symbol != symbolsByName.end() && symbol->second.Value != 0) {
        if (auto target = combine(symbol->second.Value, relocation.Addend)) {
          return target;
        }
      }
      return std::nullopt;
    };

    auto classifyRelocation =
        [&](const NativeRelocationInfo &relocation) -> RelocationClassification {
      RelocationClassification result;
      const auto type =
          LIEF::ELF::Relocation::type_from(relocation.Type, arch);
      if (relocation.Status == "resolver" ||
          isIRelativeRelocation(arch, type)) {
        return result;
      }
      if (relocation.Status == "unsupported" ||
          relocation.Status == "copy" || relocation.Status == "tls") {
        return result;
      }
      if (relocation.Status != "applied" &&
          relocation.Status != "external") {
        return result;
      }
      if (arch == LIEF::ELF::ARCH::X86_64 ||
          arch == LIEF::ELF::ARCH::AARCH64) {
        if (ptrSize != 8) {
          return result;
        }
      } else if (arch == LIEF::ELF::ARCH::I386) {
        if (ptrSize != 4) {
          return result;
        }
      } else {
        return result;
      }
      if (isRelativeRelocation(arch, type)) {
        if (relocation.Status != "applied") {
          return result;
        }
        result.Kind = VTableRelocationKind::Relative;
        return result;
      }
      if (isAbsoluteExternalFunctionPointerRelocation(arch, type) ||
          isGlobDatRelocation(arch, type) ||
          isJumpSlotRelocation(arch, type)) {
        result.Kind = VTableRelocationKind::Symbol;
        return result;
      }
      return result;
    };

    auto validateTypeInfoStructure = [&](uint64_t tiAddr) -> bool {
      if (tiAddr == 0 || tiAddr % ptrSize != 0) {
        return false;
      }
      // Word 0 must point at the abi::__class_type_info vtable (or another
      // read-only/RELRO RTTI vtable) rather than being a plain zero/data word.
      const uint64_t vtableWordAddress = tiAddr;
      auto vtableReloc = relocsByAddress.find(vtableWordAddress);
      if (vtableReloc != relocsByAddress.end()) {
        const NativeRelocationInfo &relocation = *vtableReloc->second;
        const RelocationClassification classification =
            classifyRelocation(relocation);
        if (classification.Kind == VTableRelocationKind::Relative) {
          auto target = relativeTargetFor(vtableWordAddress, relocation);
          if (!target || *target == 0 || !isRttiTargetAddress(*target) ||
              isReadOnlyCStringTarget(*target)) {
            return false;
          }
        } else if (classification.Kind == VTableRelocationKind::Symbol) {
          const std::string &symbolName = relocation.SymbolName;
          if (symbolName.empty()) {
            return false;
          }
          const bool acceptable =
              startsWith(symbolName, "_ZTV") ||
              symbolName.find("__cxxabiv1") != std::string::npos ||
              symbolName.find("type_info") != std::string::npos;
          if (!acceptable) {
            return false;
          }
          auto target = symbolTargetFor(vtableWordAddress, relocation);
          if (target && *target != 0 && isReadOnlyCStringTarget(*target)) {
            return false;
          }
        } else {
          return false;
        }
      } else {
        auto raw = state.readRawPointer(vtableWordAddress);
        if (!raw || *raw == 0 || !isRttiTargetAddress(*raw) ||
            isReadOnlyCStringTarget(*raw)) {
          return false;
        }
      }
      if (tiAddr > std::numeric_limits<uint64_t>::max() - ptrSize) {
        return false;
      }
      const uint64_t nameWordAddress = tiAddr + ptrSize;
      auto nameReloc = relocsByAddress.find(nameWordAddress);
      if (nameReloc != relocsByAddress.end()) {
        const NativeRelocationInfo &relocation = *nameReloc->second;
        const RelocationClassification classification =
            classifyRelocation(relocation);
        if (classification.Kind == VTableRelocationKind::Relative) {
          auto target = relativeTargetFor(nameWordAddress, relocation);
          if (!target || *target == 0 ||
              !isReadOnlyCStringTarget(*target)) {
            return false;
          }
        } else if (classification.Kind == VTableRelocationKind::Symbol) {
          const std::string &symbolName = relocation.SymbolName;
          if (!startsWith(symbolName, "_ZTS") ||
              symbolName.size() <= 4) {
            return false;
          }
          auto target = symbolTargetFor(nameWordAddress, relocation);
          if (target && *target != 0) {
            if (!isReadOnlyCStringTarget(*target)) {
              return false;
            }
          } else {
            auto symbolIt = symbolsByName.find(symbolName);
            if (symbolIt != symbolsByName.end() &&
                symbolIt->second.Defined && symbolIt->second.Value != 0 &&
                !isReadOnlyCStringTarget(symbolIt->second.Value)) {
              return false;
            }
          }
        } else {
          return false;
        }
      } else {
        auto raw = state.readRawPointer(nameWordAddress);
        if (!raw || *raw == 0 || !isReadOnlyCStringTarget(*raw)) {
          return false;
        }
      }
      return true;
    };

    std::vector<std::string> sectionNames = {".data.rel.ro",
                                             ".data.rel.ro.local"};
    if (nonPie) {
      sectionNames.push_back(".rodata");
    }

    auto signedWord = [ptrSize](uint64_t raw) -> int64_t {
      if (ptrSize == 4) {
        return static_cast<int32_t>(raw);
      }
      return static_cast<int64_t>(raw);
    };

    std::vector<NativeCxxVTableInfo> accepted;
    for (const std::string &sectionName : sectionNames) {
      const std::optional<NativeSectionInfo> section =
          findSection(state, sectionName);
      if (!section || section->Address == 0 || section->Size == 0) {
        continue;
      }
      if (section->Size < static_cast<uint64_t>(ptrSize) * 3) {
        continue;
      }
      std::vector<uint8_t> bytes;
      if (!readBytes(state, section->Address, section->Size, bytes) ||
          bytes.size() != section->Size) {
        continue;
      }
      const uint64_t base = section->Address;
      if (section->Size > std::numeric_limits<uint64_t>::max() - base) {
        continue;
      }
      const uint64_t sectionEnd = base + section->Size;
      auto readWord = [&](uint64_t address, uint64_t &value) -> bool {
        if (address < base || address > sectionEnd ||
            sectionEnd - address < ptrSize) {
          return false;
        }
        const uint64_t offset = address - base;
        if (offset > bytes.size() || bytes.size() - offset < ptrSize) {
          return false;
        }
        value = 0;
        for (uint8_t index = 0; index < ptrSize; ++index) {
          value |= static_cast<uint64_t>(bytes[offset + index])
                   << (index * 8);
        }
        return true;
      };

      auto validateTypeInfo = [&](uint64_t header, uint64_t &typeInfoAddress,
                                  std::string &typeInfoSymbol,
                                  bool &hasRtti) -> bool {
        typeInfoAddress = 0;
        typeInfoSymbol.clear();
        hasRtti = false;
        const uint64_t typeInfoSlot = header + ptrSize;
        auto relocIt = relocsByAddress.find(typeInfoSlot);
        if (relocIt != relocsByAddress.end()) {
          const NativeRelocationInfo &relocation = *relocIt->second;
          const RelocationClassification classification =
              classifyRelocation(relocation);
          if (classification.Kind == VTableRelocationKind::Relative) {
            auto target = relativeTargetFor(typeInfoSlot, relocation);
            if (!target || *target == 0 ||
                !isRttiTargetAddress(*target)) {
              return false;
            }
            std::string symbolName =
                localDefinedRttiSymbolName(*target);
            if (symbolName.empty()) {
              if (!validateTypeInfoStructure(*target)) {
                return false;
              }
            } else {
              typeInfoSymbol = std::move(symbolName);
            }
            typeInfoAddress = *target;
            hasRtti = true;
            return true;
          }
          if (classification.Kind == VTableRelocationKind::Symbol) {
            const std::string &symbolName = relocation.SymbolName;
            if (!startsWith(symbolName, "_ZTI")) {
              return false;
            }
            auto symbolIt = symbolsByName.find(symbolName);
            if (symbolIt != symbolsByName.end() &&
                symbolIt->second.IsFunction) {
              return false;
            }
            if (symbolIt != symbolsByName.end() &&
                symbolIt->second.Defined &&
                symbolIt->second.Value != 0 &&
                !isRttiTargetAddress(symbolIt->second.Value)) {
              return false;
            }
            auto target = symbolTargetFor(typeInfoSlot, relocation);
            if (target && *target != 0 &&
                !isRttiTargetAddress(*target)) {
              return false;
            }
            typeInfoAddress = target.value_or(0);
            typeInfoSymbol = symbolName;
            hasRtti = true;
            return true;
          }
          return false;
        }
        uint64_t raw = 0;
        if (!readWord(typeInfoSlot, raw)) {
          return false;
        }
        if (raw == 0) {
          return true;
        }
        if (!nonPie || raw % ptrSize != 0 ||
            !isRttiTargetAddress(raw)) {
          return false;
        }
        std::string symbolName = localDefinedRttiSymbolName(raw);
        if (symbolName.empty()) {
          if (!validateTypeInfoStructure(raw)) {
            return false;
          }
        } else {
          typeInfoSymbol = std::move(symbolName);
        }
        typeInfoAddress = raw;
        hasRtti = true;
        return true;
      };

      auto classifySlot = [&](uint64_t slotAddress) -> SlotClassification {
        SlotClassification result;
        auto relocIt = relocsByAddress.find(slotAddress);
        if (relocIt != relocsByAddress.end()) {
          const NativeRelocationInfo &relocation = *relocIt->second;
          const RelocationClassification classification =
              classifyRelocation(relocation);
          if (classification.Kind == VTableRelocationKind::Relative) {
            auto target = relativeTargetFor(slotAddress, relocation);
            if (!target || *target == 0) {
              return result;
            }
            const bool inPlt = isPltAddress(*target);
            const bool inCode = isCodeSectionAddress(*target);
            if (!inPlt && !inCode) {
              return result;
            }
            if (!inPlt &&
                (isNativeRuntimeAddress(state, *target) ||
                 isInsideKnownFunctionRange(*target))) {
              return result;
            }
            result.Valid = true;
            result.TargetAddress = *target;
            result.IsExternal = inPlt;
            if (inCode) {
              result.TargetSymbol = localDefinedSymbolName(*target);
            }
            return result;
          }
          if (classification.Kind == VTableRelocationKind::Symbol) {
            const std::string &symbolName = relocation.SymbolName;
            if (symbolName.empty()) {
              return result;
            }
            if (symbolName == "__cxa_pure_virtual") {
              result.Valid = true;
              result.IsPureVirtual = true;
              result.IsExternal = true;
              result.TargetSymbol = symbolName;
              result.TargetAddress =
                  symbolTargetFor(slotAddress, relocation).value_or(0);
              return result;
            }
            if (startsWith(symbolName, "_ZTI") ||
                startsWith(symbolName, "_ZTS") ||
                startsWith(symbolName, "_ZTV")) {
              return result;
            }
            auto symbolIt = symbolsByName.find(symbolName);
            const bool isFunctionSymbol =
                symbolIt != symbolsByName.end() &&
                symbolIt->second.IsFunction;
            const std::optional<uint64_t> target =
                symbolTargetFor(slotAddress, relocation);
            const uint64_t targetAddress = target.value_or(0);
            const bool inPlt =
                (targetAddress != 0 && isPltAddress(targetAddress)) ||
                pltStubBySymbol.find(symbolName) != pltStubBySymbol.end();
            const bool inCode =
                targetAddress != 0 &&
                isCodeSectionAddress(targetAddress);
            if (!inCode && !inPlt && !isFunctionSymbol) {
              return result;
            }
            if (!inPlt && targetAddress != 0 &&
                (isNativeRuntimeAddress(state, targetAddress) ||
                 isInsideKnownFunctionRange(targetAddress))) {
              return result;
            }
            result.Valid = true;
            result.TargetAddress = targetAddress;
            result.TargetSymbol = symbolName;
            const bool defined =
                symbolIt != symbolsByName.end() &&
                symbolIt->second.Defined && symbolIt->second.Value != 0;
            if (inPlt) {
              result.IsExternal = true;
            } else if (inCode) {
              result.IsExternal = false;
            } else if (defined &&
                       isCodeSectionAddress(symbolIt->second.Value)) {
              result.IsExternal = false;
            } else {
              result.IsExternal = true;
            }
            return result;
          }
          return result;
        }

        if (!nonPie) {
          return result;
        }
        uint64_t raw = 0;
        if (!readWord(slotAddress, raw) || raw == 0) {
          return result;
        }
        const bool inPlt = isPltAddress(raw);
        const bool inCode = isCodeSectionAddress(raw);
        if (!inPlt && !inCode) {
          return result;
        }
        if (!inPlt && (isNativeRuntimeAddress(state, raw) ||
                       isInsideKnownFunctionRange(raw))) {
          return result;
        }
        result.Valid = true;
        result.TargetAddress = raw;
        result.IsExternal = inPlt;
        if (inCode) {
          result.TargetSymbol = localDefinedSymbolName(raw);
        }
        return result;
      };

      auto looksLikeSubTableHeader = [&](uint64_t candidateHeader) -> bool {
        if (candidateHeader < base || candidateHeader > sectionEnd ||
            sectionEnd - candidateHeader <
                static_cast<uint64_t>(ptrSize) * 3) {
          return false;
        }
        if (relocsByAddress.find(candidateHeader) !=
            relocsByAddress.end()) {
          return false;
        }
        uint64_t rawOffset = 0;
        if (!readWord(candidateHeader, rawOffset)) {
          return false;
        }
        const int64_t offset = signedWord(rawOffset);
        if (!(offset < 0 && offset >= -MaxOffsetToTopMagnitude &&
              offset % ptrSize == 0)) {
          return false;
        }
        uint64_t typeInfoAddress = 0;
        std::string typeInfoSymbol;
        bool hasRtti = false;
        if (!validateTypeInfo(candidateHeader, typeInfoAddress,
                              typeInfoSymbol, hasRtti)) {
          return false;
        }
        return classifySlot(candidateHeader + ptrSize * 2).Valid;
      };

      const uint64_t alignedStart =
          (base + ptrSize - 1) &
          ~(static_cast<uint64_t>(ptrSize) - 1);
      uint64_t header = alignedStart;
      while (header <= sectionEnd &&
             sectionEnd - header >=
                 static_cast<uint64_t>(ptrSize) * 3) {
        if (relocsByAddress.find(header) != relocsByAddress.end()) {
          header += ptrSize;
          continue;
        }
        uint64_t rawOffset = 0;
        if (!readWord(header, rawOffset)) {
          header += ptrSize;
          continue;
        }
        const int64_t offsetToTop = signedWord(rawOffset);
        if (!(offsetToTop <= 0 &&
              offsetToTop >= -MaxOffsetToTopMagnitude &&
              offsetToTop % ptrSize == 0)) {
          header += ptrSize;
          continue;
        }
        const uint64_t addressPoint = header + ptrSize * 2;

        std::vector<int64_t> leadingOffsetWords;
        if (offsetToTop == 0) {
          for (uint64_t count = 1; count <= MaxLeadingOffsetWords;
               ++count) {
            const uint64_t countBytes =
                count * static_cast<uint64_t>(ptrSize);
            if (countBytes > header - base) {
              break;
            }
            const uint64_t wordAddress = header - countBytes;
            if (wordAddress % ptrSize != 0 ||
                relocsByAddress.find(wordAddress) !=
                    relocsByAddress.end()) {
              break;
            }
            if (countZtvSymbolsAt(wordAddress) != 1) {
              continue;
            }
            bool overlapsExisting = false;
            for (const NativeCxxVTableInfo &existing : accepted) {
              const uint64_t existingLeadingBytes =
                  static_cast<uint64_t>(
                      existing.LeadingOffsetWords.size()) *
                  ptrSize;
              const uint64_t existingStart =
                  existing.HeaderAddress >= existingLeadingBytes
                      ? existing.HeaderAddress - existingLeadingBytes
                      : existing.HeaderAddress;
              const uint64_t existingEnd =
                  existing.AddressPoint +
                  static_cast<uint64_t>(existing.Slots.size()) * ptrSize;
              if (wordAddress < existingEnd && header > existingStart) {
                overlapsExisting = true;
                break;
              }
            }
            if (overlapsExisting) {
              break;
            }
            std::vector<int64_t> candidateWords;
            bool readSucceeded = true;
            for (uint64_t address = wordAddress; address < header;
                 address += ptrSize) {
              uint64_t raw = 0;
              if (!readWord(address, raw)) {
                readSucceeded = false;
                break;
              }
              candidateWords.push_back(signedWord(raw));
            }
            if (!readSucceeded ||
                candidateWords.size() != count) {
              break;
            }
            leadingOffsetWords = std::move(candidateWords);
            break;
          }
        }
        const uint64_t leadingBytes =
            static_cast<uint64_t>(leadingOffsetWords.size()) * ptrSize;
        const uint64_t groupStartAddress =
            header >= leadingBytes ? header - leadingBytes : header;
        const bool hasZtv =
            hasZtvSymbol(header, addressPoint, groupStartAddress);
        bool hasRtti = false;
        uint64_t typeInfoAddress = 0;
        std::string typeInfoSymbol;
        bool typeInfoValid = validateTypeInfo(
            header, typeInfoAddress, typeInfoSymbol, hasRtti);
        if (!typeInfoValid && hasZtv) {
          // A _ZTV symbol at the exact header/group start confirms the
          // vtable even when the typeinfo word has an unusual shape.  Stripped
          // ELFs still rely on the structural checks above.
          typeInfoValid = true;
          hasRtti = false;
          typeInfoAddress = 0;
          typeInfoSymbol.clear();
        }
        if (!typeInfoValid) {
          header += ptrSize;
          continue;
        }

        std::vector<NativeCxxVTableSlot> slots;
        uint64_t slotAddress = addressPoint;
        uint32_t slotIndex = 0;
        while (slotAddress <= sectionEnd &&
               sectionEnd - slotAddress >= ptrSize) {
          if (looksLikeSubTableHeader(slotAddress)) {
            break;
          }
          SlotClassification classification = classifySlot(slotAddress);
          if (!classification.Valid) {
            break;
          }
          NativeCxxVTableSlot slot;
          slot.Index = slotIndex++;
          slot.SlotAddress = slotAddress;
          slot.TargetAddress = classification.TargetAddress;
          slot.TargetSymbol = std::move(classification.TargetSymbol);
          slot.IsPureVirtual = classification.IsPureVirtual;
          slot.IsExternal = classification.IsExternal;
          slots.push_back(std::move(slot));
          slotAddress += ptrSize;
        }
        if (slots.empty()) {
          header += ptrSize;
          continue;
        }

        NativeCxxVTableInfo info;
        info.HeaderAddress = header;
        info.AddressPoint = addressPoint;
        info.GroupStartAddress = groupStartAddress;
        info.OffsetToTop = offsetToTop;
        info.TypeInfoAddress = typeInfoAddress;
        info.TypeInfoSymbol = std::move(typeInfoSymbol);
        info.HasRtti = hasRtti;
        info.SectionName = sectionName;
        info.LeadingOffsetWords = std::move(leadingOffsetWords);
        info.Slots = std::move(slots);

        // Every no-RTTI candidate (in all scanned sections) must carry an
        // independent anchor: a _ZTV* symbol, an explicit pure-virtual slot,
        // or a local slot target that already exists as a function entry seed
        // (FDE, symbol entry, or relocation-code seed).  Without one, zero
        // padding followed by an arbitrary code-pointer array would look like
        // a vtable.
        if (!info.HasRtti) {
          bool hasAnchor = hasZtv;
          bool slotHitsKnownEntry = false;
          for (const NativeCxxVTableSlot &slot : info.Slots) {
            if (slot.IsPureVirtual ||
                slot.TargetSymbol == "__cxa_pure_virtual") {
              hasAnchor = true;
            }
            if (state.functionSeeds().find(slot.TargetAddress) !=
                state.functionSeeds().end()) {
              slotHitsKnownEntry = true;
            }
          }
          if (!hasAnchor && !slotHitsKnownEntry) {
            header += ptrSize;
            continue;
          }
        }

        accepted.push_back(std::move(info));
        header = slotAddress;
      }
    }

    std::sort(accepted.begin(), accepted.end(),
              [](const NativeCxxVTableInfo &lhs,
                 const NativeCxxVTableInfo &rhs) {
                return lhs.HeaderAddress < rhs.HeaderAddress;
              });

    auto readSignedOffsetWordInSection =
        [&](const std::string &sectionName, uint64_t address,
            int64_t &value) -> bool {
      const std::optional<NativeSectionInfo> section =
          findSection(state, sectionName);
      if (!section ||
          !containsAddress(section->Address, section->Size, address) ||
          section->Size < ptrSize ||
          address - section->Address > section->Size - ptrSize) {
        return false;
      }
      auto raw = state.readRawPointer(address);
      if (!raw) {
        return false;
      }
      value = signedWord(*raw);
      return true;
    };

    uint32_t nextGroupId = 0;
    for (size_t index = 0; index < accepted.size(); ++index) {
      NativeCxxVTableInfo &current = accepted[index];
      bool sameGroup = false;
      if (current.OffsetToTop < 0 && index > 0) {
        const NativeCxxVTableInfo &previous = accepted[index - 1];
        const uint64_t previousSlotBytes =
            static_cast<uint64_t>(previous.Slots.size()) * ptrSize;
        if (previous.AddressPoint <=
            std::numeric_limits<uint64_t>::max() - previousSlotBytes) {
          const uint64_t previousEnd =
              previous.AddressPoint + previousSlotBytes;
          sameGroup =
              current.HeaderAddress >= previousEnd &&
              current.SectionName == previous.SectionName &&
              current.HasRtti == previous.HasRtti &&
              (!current.HasRtti ||
               (current.TypeInfoAddress == previous.TypeInfoAddress &&
                current.TypeInfoSymbol == previous.TypeInfoSymbol));
          if (sameGroup) {
            const uint64_t gap = current.HeaderAddress - previousEnd;
            if (gap % ptrSize != 0 || gap / ptrSize > MaxLeadingOffsetWords) {
              sameGroup = false;
            } else {
              std::vector<int64_t> gapWords;
              bool gapValid = true;
              for (uint64_t address = previousEnd;
                   address < current.HeaderAddress; address += ptrSize) {
                if (relocsByAddress.find(address) !=
                    relocsByAddress.end()) {
                  gapValid = false;
                  break;
                }
                int64_t value = 0;
                if (!readSignedOffsetWordInSection(
                        current.SectionName, address, value)) {
                  gapValid = false;
                  break;
                }
                gapWords.push_back(value);
              }
              if (gapValid) {
                current.LeadingOffsetWords = std::move(gapWords);
              } else {
                sameGroup = false;
              }
            }
          }
        }
      }
      const uint64_t leadingBytes =
          static_cast<uint64_t>(current.LeadingOffsetWords.size()) * ptrSize;
      current.GroupStartAddress =
          current.HeaderAddress >= leadingBytes
              ? current.HeaderAddress - leadingBytes
              : current.HeaderAddress;
      current.GroupId =
          sameGroup ? accepted[index - 1].GroupId : nextGroupId++;
    }

    // Vtable slot seeds are advisory, non-boundary seeds: Low confidence keeps
    // them out of isBoundarySeed successor trimming/range caps, and GTIRB's
    // range importer only consumes High-confidence seeds.  Runtime glue never
    // reaches this loop because classifySlot rejects isNativeRuntimeAddress
    // unconditionally during slot validation.
    uint64_t addedSeedCount = 0;
    for (NativeCxxVTableInfo &info : accepted) {
      if (!state.addCxxVTable(info)) {
        // Duplicate header: do not seed from a table that was not inserted.
        continue;
      }
      for (const NativeCxxVTableSlot &slot : info.Slots) {
        if (slot.IsExternal || slot.IsPureVirtual ||
            slot.TargetAddress == 0 ||
            !state.isExecutableAddress(slot.TargetAddress) ||
            isInsideKnownFunctionRange(slot.TargetAddress)) {
          continue;
        }
        if (state.functionSeeds().find(slot.TargetAddress) !=
            state.functionSeeds().end()) {
          continue;
        }
        if (state.addFunctionSeed(slot.TargetAddress, 0, "",
                                  "cxx-vtable-slot",
                                  NativeFunctionConfidence::Low)) {
          ++addedSeedCount;
        }
      }
    }
    state.setCxxVTableAddedSeedCount(
        state.cxxVTableStats().AddedSeedCount + addedSeedCount);
  }
};

std::unique_ptr<NativeAnalyzer> createCxxVTableAnalyzer() {
  return std::make_unique<CxxVTableAnalyzer>();
}

} // namespace notdec::bin2llvm
