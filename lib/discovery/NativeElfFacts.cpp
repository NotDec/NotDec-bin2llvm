#include "NativeAnalysisInternal.h"

namespace notdec::bin2llvm {

class ElfLoadAnalyzer final : public NativeAnalyzer {
public:
  std::string name() const override { return "ElfLoadAnalyzer"; }
  int priority() const override { return 10; }

  void run(NativeProgramState &state, NativeAnalysisManager &) override {
    uint64_t executableRanges = 0;
    for (const NativeMemoryRange &range : state.memoryRanges()) {
      if (range.Executable) {
        ++executableRanges;
      }
    }
    if (executableRanges == 0) {
      state.addNote("ELF has no executable PT_LOAD segment");
    }
  }
};

class RelocationPltAnalyzer final : public NativeAnalyzer {
public:
  std::string name() const override { return "RelocationPltAnalyzer"; }
  int priority() const override { return 20; }

  void run(NativeProgramState &state, NativeAnalysisManager &) override {
    LIEF::ELF::ARCH arch = state.binary().header().machine_type();
    if (!supportsRelocationPltAnalysis(arch)) {
      state.addNote("relocation/PLT analysis currently supports x86-64, "
                    "i386, and aarch64 ELF only; got " +
                    nativeElfArchitectureName(state.binary()));
      return;
    }

    const NativeLinkedImage &image = state.linkedImage();
    for (const NativeRelocatedSlot &slot : image.relocations()) {
      NativeRelocationInfo info;
      info.Address = slot.SlotAddress;
      info.Type = slot.RawType;
      info.TypeName = slot.RawTypeName;
      info.SymbolName = slot.SymbolName;
      info.SymbolValue = slot.SymbolValue;
      info.Addend = slot.Addend;
      info.TableKind = slot.TableKind;
      info.Status = slot.Status;
      info.ComputedValue = slot.ComputedValue;
      state.addRelocation(std::move(info));
    }

    for (const auto &[address, value] : image.relocatedPointers()) {
      state.addRelocatedPointer(address, value);
    }

    for (const NativeLinkedPltEntry &entry : image.pltEntries()) {
      NativePltEntry pltEntry;
      pltEntry.StubAddress = entry.StubAddress;
      pltEntry.GotAddress = entry.GotAddress;
      pltEntry.SymbolName = entry.SymbolName;
      state.addPltEntry(std::move(pltEntry));
    }

    addRelocationPointerXrefs(state);
  }

private:
  void addRelocationPointerXrefs(NativeProgramState &state) {
    std::set<std::tuple<uint64_t, uint64_t, NativeXrefKind>> seenXrefs;
    for (const auto &[address, target] : state.relocatedPointers()) {
      if (!isMappedAddress(state, target)) {
        continue;
      }
      NativeXrefKind kind = NativeXrefKind::Data;
      const char *source = "elf-relocation-pointer";
      if (state.isExecutableAddress(target)) {
        kind = NativeXrefKind::Flow;
        source = "elf-relocation-code";
      } else if (looksLikeReadOnlyCString(state, target)) {
        kind = NativeXrefKind::String;
        source = "elf-relocation-string";
      }
      NativeXref xref;
      xref.From = address;
      xref.To = target;
      xref.Kind = kind;
      xref.Source = source;
      if (!seenXrefs.insert({xref.From, xref.To, xref.Kind}).second) {
        continue;
      }
      state.addXref(std::move(xref));
    }
  }

};

class ElfEntryAnalyzer final : public NativeAnalyzer {
public:
  explicit ElfEntryAnalyzer(NativeRuntimeFilterOptions options)
      : Options(options) {}

  std::string name() const override { return "ElfEntryAnalyzer"; }
  int priority() const override { return 30; }

  void run(NativeProgramState &state, NativeAnalysisManager &) override {
    if (Options.SkipRuntimeFunctions) {
      state.addNote("runtime filter skipped ELF entry/init/fini seeds");
      return;
    }

    const NativeStartupHooks &hooks = state.linkedImage().startupHooks();
    addDynamicScalarEntry(state, hooks.EntryPoint, "elf-entry");
    addDynamicScalarEntry(state, hooks.DtInit, "dt-init");
    addDynamicScalarEntry(state, hooks.DtFini, "dt-fini");
    for (uint64_t address : hooks.PreInitArray) {
      addDynamicScalarEntry(state, address, "dt-preinit-array");
    }
    for (uint64_t address : hooks.InitArray) {
      addDynamicScalarEntry(state, address, "dt-init-array");
    }
    for (uint64_t address : hooks.FiniArray) {
      addDynamicScalarEntry(state, address, "dt-fini-array");
    }
  }

private:
  NativeRuntimeFilterOptions Options;
};

class ElfSymbolAnalyzer final : public NativeAnalyzer {
public:
  explicit ElfSymbolAnalyzer(NativeRuntimeFilterOptions options)
      : Options(options) {}

  std::string name() const override { return "ElfSymbolAnalyzer"; }
  int priority() const override { return 40; }

  void run(NativeProgramState &state, NativeAnalysisManager &) override {
    std::set<std::pair<uint64_t, std::string>> seenSymbols;
    for (const LIEF::ELF::Symbol &symbol : state.binary().symbols()) {
      addSymbolSeed(state, symbol, "elf-symbol", Options, seenSymbols);
    }

    for (const LIEF::ELF::Symbol &symbol : state.binary().dynamic_symbols()) {
      addSymbolSeed(state, symbol, "elf-dynamic-symbol", Options, seenSymbols);
    }
  }

private:
  static void
  addSymbolSeed(NativeProgramState &state, const LIEF::ELF::Symbol &symbol,
                const std::string &source,
                const NativeRuntimeFilterOptions &options,
                std::set<std::pair<uint64_t, std::string>> &seenSymbols) {
    if (symbol.type() != LIEF::ELF::Symbol::TYPE::FUNC ||
        symbol.shndx() == LIEF::ELF::Symbol::SECTION_INDEX::UNDEF ||
        symbol.value() == 0) {
      return;
    }
    uint64_t address = symbol.value();
    if (!state.isExecutableAddress(address)) {
      return;
    }
    std::string name = symbol.name();
    if (options.SkipRuntimeFunctions &&
        (isNativeRuntimeFunctionName(name) ||
         isNativeRuntimeAddress(state, address))) {
      return;
    }
    if (!seenSymbols.insert({address, source + "\n" + name}).second) {
      return;
    }
    state.addFunctionSeed(address, symbol.size(), std::move(name), source,
                          NativeFunctionConfidence::High);
    if (symbol.is_exported()) {
      state.markFunctionSeedExternallyVisible(address);
    }
  }

  NativeRuntimeFilterOptions Options;
};

std::unique_ptr<NativeAnalyzer> createElfLoadAnalyzer() {
  return std::make_unique<ElfLoadAnalyzer>();
}

std::unique_ptr<NativeAnalyzer> createRelocationPltAnalyzer() {
  return std::make_unique<RelocationPltAnalyzer>();
}

std::unique_ptr<NativeAnalyzer>
createElfEntryAnalyzer(NativeRuntimeFilterOptions options) {
  return std::make_unique<ElfEntryAnalyzer>(options);
}

std::unique_ptr<NativeAnalyzer>
createElfSymbolAnalyzer(NativeRuntimeFilterOptions options) {
  return std::make_unique<ElfSymbolAnalyzer>(options);
}

} // namespace notdec::bin2llvm
