#include "notdec-bin2llvm/discovery/NativeAnalysis.h"

#include "notdec-bin2llvm/elf/LiefElfLoadImage.h"
#include "notdec-bin2llvm/core/SleighLift.h"

#include <LIEF/ELF/Binary.hpp>
#include <LIEF/ELF/DynamicEntry.hpp>
#include <LIEF/ELF/EnumToString.hpp>
#include <LIEF/ELF/Relocation.hpp>
#include <LIEF/ELF/Section.hpp>
#include <LIEF/ELF/Segment.hpp>
#include <LIEF/ELF/Symbol.hpp>
#include <LIEF/PE/Binary.hpp>
#include <LIEF/PE/Header.hpp>

#if NOTDEC_BIN2LLVM_ENABLE_GTIRB
#include <gtirb_pprinter/PrettyPrinter.hpp>
#include <gtirb/gtirb.hpp>
#endif

#include <algorithm>
#include <cctype>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <initializer_list>
#include <limits>
#include <functional>
#include <ostream>
#include <set>
#include <sstream>
#include <tuple>
#include <utility>


#include "NativeAnalysisInternal.h"

namespace notdec::bin2llvm {

std::string toString(NativeFunctionConfidence confidence) {
  switch (confidence) {
  case NativeFunctionConfidence::High:
    return "high";
  case NativeFunctionConfidence::Medium:
    return "medium";
  case NativeFunctionConfidence::Low:
    return "low";
  }
  return "unknown";
}

std::string toString(NativeXrefKind kind) {
  switch (kind) {
  case NativeXrefKind::Flow:
    return "flow";
  case NativeXrefKind::Call:
    return "call";
  case NativeXrefKind::Data:
    return "data";
  case NativeXrefKind::String:
    return "string";
  }
  return "unknown";
}

std::string toString(NativeUnresolvedFlowKind kind) {
  switch (kind) {
  case NativeUnresolvedFlowKind::IndirectCall:
    return "indirect call";
  case NativeUnresolvedFlowKind::IndirectBranch:
    return "indirect branch";
  case NativeUnresolvedFlowKind::IndirectTailBranch:
    return "indirect tail branch";
  }
  return "unknown";
}

std::string toString(NativeInstructionFlowKind kind) {
  switch (kind) {
  case NativeInstructionFlowKind::None:
    return "none";
  case NativeInstructionFlowKind::ConditionalBranch:
    return "conditional branch";
  case NativeInstructionFlowKind::UnconditionalBranch:
    return "unconditional branch";
  case NativeInstructionFlowKind::IndirectBranch:
    return "indirect branch";
  case NativeInstructionFlowKind::Trap:
    return "trap";
  case NativeInstructionFlowKind::Return:
    return "return";
  }
  return "unknown";
}

std::optional<NativeElfArchitectureSpec>
nativeElfArchitectureSpec(const LIEF::ELF::Binary &binary) {
  switch (binary.header().machine_type()) {
  case LIEF::ELF::ARCH::X86_64:
    return NativeElfArchitectureSpec{"x86", "x86-64.sla", "x86-64.pspec",
                                     "x86-64-gcc.cspec"};
  case LIEF::ELF::ARCH::I386:
    return NativeElfArchitectureSpec{"x86", "x86.sla", "x86.pspec",
                                     "x86gcc.cspec"};
  case LIEF::ELF::ARCH::AARCH64:
    return NativeElfArchitectureSpec{"AARCH64", "AARCH64.sla",
                                     "AARCH64.pspec", "AARCH64.cspec"};
  default:
    return std::nullopt;
  }
}

bool isSupportedNativeElfArchitecture(const LIEF::ELF::Binary &binary) {
  return nativeElfArchitectureSpec(binary).has_value();
}

std::string nativeElfArchitectureName(const LIEF::ELF::Binary &binary) {
  const char *name = LIEF::ELF::to_string(binary.header().machine_type());
  if (name != nullptr) {
    return name;
  }
  return "unknown";
}

std::string unsupportedNativeElfArchitectureMessage(
    const LIEF::ELF::Binary &binary, const std::string &component) {
  return component +
         " currently supports x86-64, i386, and aarch64 ELF only; got " +
         nativeElfArchitectureName(binary);
}

std::optional<NativeElfArchitectureSpec>
nativePeArchitectureSpec(const LIEF::PE::Binary &binary) {
  switch (binary.header().machine()) {
  case LIEF::PE::Header::MACHINE_TYPES::AMD64:
    return NativeElfArchitectureSpec{"x86", "x86-64.sla", "x86-64.pspec",
                                     "x86-64-win.cspec"};
  default:
    return std::nullopt;
  }
}

bool isSupportedNativePeArchitecture(const LIEF::PE::Binary &binary) {
  return nativePeArchitectureSpec(binary).has_value();
}

std::string nativePeArchitectureName(const LIEF::PE::Binary &binary) {
  const char *name = LIEF::PE::to_string(binary.header().machine());
  if (name != nullptr) {
    return name;
  }
  return "unknown";
}

std::string unsupportedNativePeArchitectureMessage(
    const LIEF::PE::Binary &binary, const std::string &component) {
  return component + " currently supports AMD64 PE only; got " +
         nativePeArchitectureName(binary);
}

void NativeProgramState::initializeFromLinkedImage() {
  for (const NativeLinkedMemoryRange &segment : LinkedImage.memoryRanges()) {
    NativeMemoryRange range;
    range.Start = segment.Start;
    range.Size = segment.Size;
    range.Readable = segment.Readable;
    range.Writable = segment.Writable;
    range.Executable = segment.Executable;
    range.Bytes = segment.Bytes;
    MemoryRanges.push_back(std::move(range));
  }

  std::sort(MemoryRanges.begin(), MemoryRanges.end(),
            [](const NativeMemoryRange &lhs, const NativeMemoryRange &rhs) {
              return lhs.Start < rhs.Start;
            });

  for (const NativeLinkedSection &section : LinkedImage.sections()) {
    if (section.Address == 0 || section.Size == 0) {
      continue;
    }

    NativeSectionInfo info;
    info.Name = section.Name;
    info.Address = section.Address;
    info.Size = section.Size;
    info.Executable = section.Executable;
    Sections.push_back(std::move(info));
  }
}

NativeProgramState::NativeProgramState(const LIEF::ELF::Binary &binary)
    : ElfBinary(&binary), PointerSize(binary.ptr_size()),
      LinkedImage(NativeLinkedImage::build(binary)) {
  initializeFromLinkedImage();
}

NativeProgramState::NativeProgramState(const LIEF::PE::Binary &binary)
    : PeBinary(&binary), PointerSize(8),
      LinkedImage(NativeLinkedImage::build(binary)) {
  initializeFromLinkedImage();
}

std::optional<NativeElfArchitectureSpec>
NativeProgramState::architectureSpec() const {
  if (ElfBinary != nullptr) {
    return nativeElfArchitectureSpec(*ElfBinary);
  }
  if (PeBinary != nullptr) {
    return nativePeArchitectureSpec(*PeBinary);
  }
  return std::nullopt;
}

bool NativeProgramState::isExecutableAddress(uint64_t address) const {
  for (const NativeMemoryRange &range : MemoryRanges) {
    if (range.Start > address) {
      break;
    }
    if (range.Executable && containsAddress(range.Start, range.Size, address)) {
      return true;
    }
  }
  return false;
}

std::optional<uint64_t>
NativeProgramState::readPointer(uint64_t address) const {
  auto relocated = RelocatedPointers.find(address);
  if (relocated != RelocatedPointers.end()) {
    return relocated->second;
  }
  return readRawPointer(address);
}

std::optional<uint64_t>
NativeProgramState::readRawPointer(uint64_t address) const {
  for (const NativeMemoryRange &range : MemoryRanges) {
    if (range.Start > address) {
      break;
    }
    if (!range.Readable || !containsAddress(range.Start, range.Size, address)) {
      continue;
    }

    uint64_t offset = address - range.Start;
    if (offset + PointerSize > range.Bytes.size()) {
      return std::nullopt;
    }

    uint64_t value = 0;
    for (uint8_t index = 0; index < PointerSize; ++index) {
      value |= static_cast<uint64_t>(range.Bytes[offset + index])
               << (index * 8);
    }
    return value;
  }
  return std::nullopt;
}

std::optional<std::string>
NativeProgramState::lookupPltExternal(uint64_t address) const {
  for (const NativePltEntry &entry : PltEntries) {
    if (entry.StubAddress == address) {
      return entry.SymbolName;
    }
  }
  return std::nullopt;
}

const NativeFunction *
NativeProgramState::functionAt(uint64_t entry) const {
  auto iterator = Functions.find(entry);
  if (iterator == Functions.end()) {
    return nullptr;
  }
  return &iterator->second;
}

const NativeFunction *
NativeProgramState::functionContaining(uint64_t address) const {
  ensureBlockIndex();
  if (BlockIndex.empty()) {
    return nullptr;
  }

  auto iterator = std::upper_bound(
      BlockIndex.begin(), BlockIndex.end(), address,
      [](uint64_t key, const FunctionBlockRange &range) {
        return key < range.Start;
      });
  if (iterator == BlockIndex.begin()) {
    return nullptr;
  }
  size_t index = static_cast<size_t>(iterator - BlockIndex.begin() - 1);
  if (!BlockIndexHasOverlaps) {
    const FunctionBlockRange &range = BlockIndex[index];
    if (range.Start <= address && address < range.End) {
      return functionAt(range.FunctionEntry);
    }
    return nullptr;
  }

  // The original linear scan visited Functions in entry order and returned the
  // first function with any block covering address.  When intervals overlap,
  // walk backwards over every interval whose Start <= address and End > address
  // (pruned by the prefix maximum) and pick the smallest entry, matching that
  // order exactly.  MaxEndPrefix lets us stop as soon as no earlier interval
  // can cover address.
  bool found = false;
  uint64_t bestEntry = 0;
  for (;;) {
    const FunctionBlockRange &range = BlockIndex[index];
    if (range.MaxEndPrefix <= address) {
      break;
    }
    if (range.Start <= address && address < range.End &&
        (!found || range.FunctionEntry < bestEntry)) {
      found = true;
      bestEntry = range.FunctionEntry;
    }
    if (index == 0) {
      break;
    }
    --index;
  }
  if (!found) {
    return nullptr;
  }
  return functionAt(bestEntry);
}

void NativeProgramState::invalidateBlockIndex() const {
  BlockIndexValid = false;
  BlockIndexHasOverlaps = false;
  BlockIndex.clear();
}

void NativeProgramState::ensureBlockIndex() const {
  if (BlockIndexValid) {
    return;
  }

  BlockIndex.clear();
  size_t totalBlocks = 0;
  for (const auto &[entry, function] : Functions) {
    (void)entry;
    totalBlocks += function.Blocks.size();
  }
  BlockIndex.reserve(totalBlocks);
  for (const auto &[entry, function] : Functions) {
    for (const NativeBasicBlock &block : function.Blocks) {
      if (block.Start >= block.End) {
        continue;
      }
      FunctionBlockRange range;
      range.Start = block.Start;
      range.End = block.End;
      range.FunctionEntry = entry;
      BlockIndex.push_back(range);
    }
  }
  std::sort(BlockIndex.begin(), BlockIndex.end(),
            [](const FunctionBlockRange &lhs, const FunctionBlockRange &rhs) {
              if (lhs.Start != rhs.Start) {
                return lhs.Start < rhs.Start;
              }
              if (lhs.End != rhs.End) {
                return lhs.End < rhs.End;
              }
              return lhs.FunctionEntry < rhs.FunctionEntry;
            });

  uint64_t maxEnd = 0;
  bool hasRange = false;
  bool hasOverlaps = false;
  for (FunctionBlockRange &range : BlockIndex) {
    if (hasRange && range.Start < maxEnd) {
      hasOverlaps = true;
    }
    maxEnd = hasRange ? std::max(maxEnd, range.End) : range.End;
    range.MaxEndPrefix = maxEnd;
    hasRange = true;
  }
  BlockIndexHasOverlaps = hasOverlaps;
  BlockIndexValid = true;
}

std::vector<const NativeXref *>
NativeProgramState::xrefsFrom(uint64_t address) const {
  std::vector<const NativeXref *> result;
  auto iterator = XrefsByFrom.find(address);
  if (iterator == XrefsByFrom.end()) {
    return result;
  }
  result.reserve(iterator->second.size());
  for (size_t index : iterator->second) {
    result.push_back(&Xrefs[index]);
  }
  return result;
}

std::vector<const NativeXref *>
NativeProgramState::xrefsTo(uint64_t address) const {
  std::vector<const NativeXref *> result;
  auto iterator = XrefsByTo.find(address);
  if (iterator == XrefsByTo.end()) {
    return result;
  }
  result.reserve(iterator->second.size());
  for (size_t index : iterator->second) {
    result.push_back(&Xrefs[index]);
  }
  return result;
}

const NativeInstruction *
NativeProgramState::instructionAt(uint64_t address) const {
  auto iterator = Instructions.find(address);
  if (iterator == Instructions.end()) {
    return nullptr;
  }
  return &iterator->second;
}

std::vector<const NativeInstruction *>
NativeProgramState::instructionsInRange(uint64_t start, uint64_t end) const {
  std::vector<const NativeInstruction *> result;
  if (start >= end) {
    return result;
  }

  for (auto iterator = Instructions.lower_bound(start);
       iterator != Instructions.end() && iterator->first < end; ++iterator) {
    result.push_back(&iterator->second);
  }
  return result;
}

bool NativeProgramState::addFunctionSeed(uint64_t address, uint64_t size,
                                         std::string name, std::string source,
                                         NativeFunctionConfidence confidence) {
  if (address == 0) {
    return false;
  }

  ++SourceCounts[source];
  auto [iterator, inserted] = FunctionSeeds.try_emplace(address);
  NativeFunctionSeed &seed = iterator->second;
  if (inserted) {
    seed.Address = address;
    seed.Size = size;
    seed.PrimaryName = std::move(name);
    seed.Confidence = confidence;
    if (size != 0 && address <= std::numeric_limits<uint64_t>::max() - size) {
      seed.RangeStart = address;
      seed.RangeEnd = address + size;
      seed.RangeSource = source;
    }
  } else {
    bool promotedRangeHint = !seed.IsEntry;
    if (promotedRangeHint) {
      seed.IsEntry = true;
    }
    if (seed.Size == 0 && size != 0) {
      seed.Size = size;
    }
    if (size != 0 && address <= std::numeric_limits<uint64_t>::max() - size &&
        seed.RangeSource.empty()) {
      seed.RangeStart = address;
      seed.RangeEnd = address + size;
      seed.RangeSource = source;
    } else if (size != 0 &&
               address <= std::numeric_limits<uint64_t>::max() - size &&
               (seed.RangeStart != address || seed.RangeEnd != address + size)) {
      Notes.push_back("function seed range mismatch at " + hexAddress(address) +
                      ": existing " + seed.RangeSource + " [" +
                      hexAddress(seed.RangeStart) + ", " +
                      hexAddress(seed.RangeEnd) + "), new " + source + " [" +
                      hexAddress(address) + ", " + hexAddress(address + size) +
                      ")");
    }
    if (!name.empty() && seed.PrimaryName.empty()) {
      seed.PrimaryName = std::move(name);
    } else if (!name.empty() && name != seed.PrimaryName &&
               std::find(seed.Aliases.begin(), seed.Aliases.end(), name) ==
                   seed.Aliases.end()) {
      seed.Aliases.push_back(std::move(name));
    }
    seed.Confidence = mergeConfidence(seed.Confidence, confidence);
    if (promotedRangeHint) {
      FunctionWorklist.push_back({address, source});
    }
  }

  if (inserted) {
    FunctionWorklist.push_back({address, source});
  }
  if (std::find(seed.Sources.begin(), seed.Sources.end(), source) ==
      seed.Sources.end()) {
    seed.Sources.push_back(std::move(source));
  }
  return inserted;
}

bool NativeProgramState::addFunction(NativeFunction function) {
  if (function.Entry == 0 || function.RangeStart >= function.RangeEnd) {
    return false;
  }
  if (!isExecutableAddress(function.Entry)) {
    Notes.push_back("confirmed function entry outside executable memory: " +
                    hexAddress(function.Entry));
    return false;
  }
  if (Functions.find(function.Entry) != Functions.end()) {
    return false;
  }
  auto seedIterator = FunctionSeeds.find(function.Entry);
  if (seedIterator != FunctionSeeds.end()) {
    function.IsExternallyVisible =
        function.IsExternallyVisible || seedIterator->second.IsExternallyVisible;
  }

  for (const NativeBasicBlock &block : function.Blocks) {
    if (block.Start < function.RangeStart || block.End > function.RangeEnd ||
        block.Start >= block.End) {
      Notes.push_back("confirmed function has invalid block range at " +
                      hexAddress(function.Entry));
      return false;
    }
  }

  Functions.emplace(function.Entry, std::move(function));
  invalidateBlockIndex();
  return true;
}

bool NativeProgramState::markFunctionSeedExternallyVisible(uint64_t address) {
  auto iterator = FunctionSeeds.find(address);
  if (iterator == FunctionSeeds.end()) {
    return false;
  }
  iterator->second.IsExternallyVisible = true;
  return true;
}

bool NativeProgramState::removeFunction(uint64_t entry) {
  bool removed = Functions.erase(entry) != 0;
  if (removed) {
    invalidateBlockIndex();
  }
  return removed;
}

bool NativeProgramState::demoteFunctionSeedToRangeHint(uint64_t address) {
  auto iterator = FunctionSeeds.find(address);
  if (iterator == FunctionSeeds.end()) {
    return false;
  }
  iterator->second.IsEntry = false;
  return true;
}

bool isNativeRuntimeFunctionName(const std::string &name) {
  return NativeLinkedImage::isRuntimeGlueName(name);
}

bool isNativeRuntimeSectionName(const std::string &name) {
  return NativeLinkedImage::isRuntimeGlueSectionName(name);
}

bool isNativeRuntimeAddress(const NativeProgramState &state,
                            uint64_t address) {
  return state.linkedImage().isRuntimeGlueAddress(address);
}

bool isNativeRuntimeSeed(const NativeProgramState &state,
                         const NativeFunctionSeed &seed) {
  if (isNativeRuntimeFunctionName(seed.PrimaryName) ||
      isNativeRuntimeAddress(state, seed.Address) ||
      hasSource(seed, "elf-entry") || hasSource(seed, "dt-init") ||
      hasSource(seed, "dt-fini") || hasSource(seed, "dt-init-array") ||
      hasSource(seed, "dt-preinit-array") || hasSource(seed, "dt-fini-array")) {
    return true;
  }
  for (const std::string &alias : seed.Aliases) {
    if (isNativeRuntimeFunctionName(alias)) {
      return true;
    }
  }
  return false;
}

bool isNativeRuntimeFunction(const NativeProgramState &state,
                             const NativeFunction &function) {
  if (isNativeRuntimeFunctionName(function.Name) ||
      isNativeRuntimeAddress(state, function.Entry)) {
    return true;
  }
  auto seed = state.functionSeeds().find(function.Entry);
  return seed != state.functionSeeds().end() &&
         isNativeRuntimeSeed(state, seed->second);
}

namespace {

// LLVM symbol naming rules shared with tools/notdec-native-llvm.cpp:
// keep [A-Za-z0-9_.], map anything else to '_', prefix a leading digit.
std::string sanitizeNativeLlvmName(const std::string &name) {
  std::string result;
  result.reserve(name.size());
  for (char ch : name) {
    bool ok = (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') ||
              (ch >= '0' && ch <= '9') || ch == '_' || ch == '.';
    result.push_back(ok ? ch : '_');
  }
  if (!result.empty() && result.front() >= '0' && result.front() <= '9') {
    result.insert(result.begin(), '_');
  }
  return result;
}

std::string uniqueNativeLlvmName(const std::string &baseName,
                                 std::set<std::string> &usedNames) {
  std::string name = baseName.empty() ? "notdec_native_function" : baseName;
  std::string unique = name;
  unsigned index = 1;
  while (!usedNames.insert(unique).second) {
    unique = name + "_" + std::to_string(index++);
  }
  return unique;
}

std::string nativeEntryLlvmName(uint64_t entry) {
  std::ostringstream stream;
  stream << "notdec_native_" << std::hex << entry;
  return stream.str();
}

} // namespace

NativeAddressResolver
buildNativeAddressResolver(const NativeProgramState &state,
                           bool skipRuntimeFunctions) {
  NativeAddressResolver resolver;
  const NativeLinkedImage &image = state.linkedImage();
  resolver.setBinaryKind(image.binaryKind());
  resolver.setHasTextRelocations(image.hasTextRelocations());
  resolver.setPointerByteSize(image.pointerSize());

  // Immutable PT_LOAD bytes (notably .rodata) are foldable constants, except
  // for relocated slots whose file bytes are only link-time placeholders
  // (e.g. .got / .data.rel.ro slots). Register those exclusions separately
  // from the byte ranges so a partial overwrite or span read stays sound.
  for (const NativeLinkedMemoryRange &segment : image.memoryRanges()) {
    if (segment.Writable || segment.Size == 0) {
      continue;
    }
    resolver.addReadOnlyMemorySegment(segment.Start, segment.Bytes,
                                      segment.Executable);
  }
  // Materializable rodata is restricted to exact non-writable, non-executable
  // data sections (e.g. .rodata / .rdata) when section facts are available.
  // This keeps ELF headers, .dynstr and .eh_frame out of string recovery, and
  // still works when .rodata sits inside an RX PT_LOAD (e.g. i386 PIE).
  auto isImmutableDataSectionName = [](const std::string &name) {
    auto hasPrefix = [&name](const char *prefix) {
      const size_t length = std::char_traits<char>::length(prefix);
      return name.size() >= length && name.compare(0, length, prefix) == 0;
    };
    return hasPrefix(".rodata") || hasPrefix(".srodata") ||
           hasPrefix(".rdata");
  };
  for (const NativeLinkedSection &section : image.sections()) {
    if (!section.Alloc || section.Writable || section.Executable ||
        section.Size == 0 || !isImmutableDataSectionName(section.Name)) {
      continue;
    }
    resolver.addImmutableDataRange(section.Address, section.Size);
  }
  for (const NativeRelocatedSlot &slot : image.relocations()) {
    resolver.addRelocatedSlotRange(
        slot.SlotAddress,
        std::max<uint64_t>(image.pointerSize(), slot.Width));
  }
  for (const auto &[slotAddress, computedValue] : image.relocatedPointers()) {
    (void)computedValue;
    resolver.addRelocatedSlotRange(slotAddress, image.pointerSize());
  }
  for (const NativeLinkedPltEntry &entry : image.pltEntries()) {
    if (entry.GotAddress != 0) {
      resolver.addRelocatedSlotRange(entry.GotAddress, image.pointerSize());
    }
  }
  if (std::optional<uint64_t> plt0GotSlot = image.plt0GotSlot()) {
    resolver.addRelocatedSlotRange(*plt0GotSlot, image.pointerSize());
  }

  std::set<std::string> usedNames;
  auto uniqueName = [&usedNames](const std::string &baseName) {
    return uniqueNativeLlvmName(baseName, usedNames);
  };

  // Internal functions and PC thunks. PLT stub addresses are external
  // targets (registered below), never internal bodies.
  for (const auto &[entry, function] : state.functions()) {
    if (function.RangeEnd <= function.Entry) {
      continue;
    }
    if (function.IsPcThunk) {
      resolver.addPcThunk(entry, function.PcThunkRegister);
      continue;
    }
    if (image.pltEntryAtStub(entry) != nullptr) {
      continue;
    }
    bool runtime = isNativeRuntimeFunction(state, function);
    if (skipRuntimeFunctions && runtime) {
      resolver.markRuntimeGlueAddress(entry);
      continue;
    }
    std::string name =
        !function.Name.empty()
            ? uniqueName(sanitizeNativeLlvmName(function.Name))
            : uniqueName(nativeEntryLlvmName(entry));
    resolver.addInternalFunction(entry, std::move(name), runtime);
  }

  // One LLVM name per external symbol, shared by its PLT stub, GOT
  // slots and data slots.
  std::map<std::string, std::string> externalNamesBySymbol;
  auto externalNameFor = [&](const std::string &symbolName) -> std::string {
    auto it = externalNamesBySymbol.find(symbolName);
    if (it != externalNamesBySymbol.end()) {
      return it->second;
    }
    std::string base = sanitizeNativeLlvmName(symbolName);
    if (base.empty()) {
      base = "notdec_external_function";
    }
    std::string name = uniqueName(base);
    externalNamesBySymbol.emplace(symbolName, name);
    return name;
  };

  for (const NativeLinkedPltEntry &entry : image.pltEntries()) {
    if (entry.SymbolName.empty()) {
      continue;
    }
    std::string name = externalNameFor(entry.SymbolName);
    resolver.addExternalPltStub(entry.StubAddress, name);
    if (entry.GotAddress != 0) {
      const NativeRelocatedSlot *gotReloc =
          image.relocationAt(entry.GotAddress);
      resolver.addIndirectExternalFunctionSlot(
          entry.GotAddress, name,
          gotReloc != nullptr && gotReloc->IsRelroImmutable);
    }
  }

  if (image.plt0GotSlot()) {
    const uint64_t gotSlot = *image.plt0GotSlot();
    const NativeRelocatedSlot *gotReloc = image.relocationAt(gotSlot);
    resolver.addIndirectExternalFunctionSlot(
        gotSlot, externalNameFor("notdec_plt0_resolver"),
        gotReloc != nullptr && gotReloc->IsRelroImmutable);
  }

  for (const NativeRelocatedSlot &slot : image.relocations()) {
    const uint64_t slotAddress = slot.SlotAddress;
    if (slot.Kind == NativeRelocationKind::GlobDat &&
        slot.Status == "external" && !slot.SymbolName.empty()) {
      if (slot.SymbolIsObject && !slot.SymbolIsFunction) {
        resolver.addGotExternalDataSlot(slotAddress,
                                        externalNameFor(slot.SymbolName));
      } else {
        resolver.addIndirectExternalFunctionSlot(
            slotAddress, externalNameFor(slot.SymbolName),
            slot.IsRelroImmutable);
      }
    } else if (slot.Kind == NativeRelocationKind::Absolute &&
               slot.Status == "external" && slot.SymbolIsFunction &&
               !slot.SymbolName.empty()) {
      resolver.addIndirectExternalFunctionSlot(
          slotAddress, externalNameFor(slot.SymbolName),
          slot.IsRelroImmutable);
    } else if (slot.Kind == NativeRelocationKind::Copy &&
               !slot.SymbolName.empty()) {
      resolver.addCopyExternalDataSlot(slotAddress,
                                       externalNameFor(slot.SymbolName));
    } else if ((slot.Kind == NativeRelocationKind::Relative ||
                slot.Kind == NativeRelocationKind::GlobDat ||
                slot.Kind == NativeRelocationKind::Absolute) &&
               slot.Status == "applied" && slot.ComputedValue) {
      auto target = resolver.internalFunctions().find(*slot.ComputedValue);
      if (target != resolver.internalFunctions().end() &&
          !target->second.IsRuntimeGlue) {
        resolver.addRelocatedInternalFunctionSlot(slotAddress,
                                                  target->second.Name,
                                                  slot.IsRelroImmutable);
      }
    }
  }

  // Startup hooks and known .init/.fini addresses are runtime glue.
  // PLT stub addresses are LinkTrampoline, never glue.
  auto markGlue = [&resolver, &image](uint64_t address) {
    if (address != 0 && image.pltEntryAtStub(address) == nullptr) {
      resolver.markRuntimeGlueAddress(address);
    }
  };
  const NativeStartupHooks &hooks = image.startupHooks();
  markGlue(hooks.EntryPoint);
  markGlue(hooks.DtInit);
  markGlue(hooks.DtFini);
  for (uint64_t address : hooks.PreInitArray) {
    markGlue(address);
  }
  for (uint64_t address : hooks.InitArray) {
    markGlue(address);
  }
  for (uint64_t address : hooks.FiniArray) {
    markGlue(address);
  }
  for (const NativeLinkedSection &section : image.sections()) {
    if (section.Name != ".init" && section.Name != ".fini") {
      continue;
    }
    for (const auto &[entry, function] : state.functions()) {
      (void)function;
      if (containsAddress(section.Address, section.Size, entry)) {
        markGlue(entry);
      }
    }
    for (const NativeLinkedEntity &entity : image.entities()) {
      if (entity.Address && entity.Role == NativeEntityRole::RuntimeGlue &&
          containsAddress(section.Address, section.Size, *entity.Address)) {
        markGlue(*entity.Address);
      }
    }
  }

  // C++ Itanium ABI vtable groups discovered by CxxVTableAnalyzer.  Keep the
  // group shape (word indices + total words) so later materialization can emit
  // `@notdec.vtable.<hex>` globals without re-parsing the image.
  {
    const uint64_t ptrSize =
        resolver.pointerByteSize() != 0 ? resolver.pointerByteSize() : 8;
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
    std::map<uint32_t, std::vector<const NativeCxxVTableInfo *>> groupsById;
    for (const NativeCxxVTableInfo &info : state.cxxVTables()) {
      groupsById[info.GroupId].push_back(&info);
    }
    for (auto &[groupId, tables] : groupsById) {
      (void)groupId;
      std::sort(tables.begin(), tables.end(),
                [](const NativeCxxVTableInfo *lhs,
                   const NativeCxxVTableInfo *rhs) {
                  return lhs->HeaderAddress < rhs->HeaderAddress;
                });
      // Split tables sharing a GroupId into contiguous runs.  Callers that
      // insert tables manually with the default GroupId=0 must not have
      // unrelated, non-adjacent tables merged into one group that spans the
      // gap between them.
      std::vector<std::vector<const NativeCxxVTableInfo *>> runs;
      uint64_t previousEnd = 0;
      bool havePrevious = false;
      for (const NativeCxxVTableInfo *info : tables) {
        uint64_t leadingBytes = 0;
        uint64_t slotBytes = 0;
        uint64_t subTableEnd = 0;
        const bool shapeValid =
            checkedMul(
                static_cast<uint64_t>(info->LeadingOffsetWords.size()),
                ptrSize, leadingBytes) &&
            info->HeaderAddress >= leadingBytes &&
            checkedMul(static_cast<uint64_t>(info->Slots.size()), ptrSize,
                       slotBytes) &&
            checkedAdd(info->AddressPoint, slotBytes, subTableEnd);
        const bool contiguous =
            havePrevious && shapeValid &&
            info->HeaderAddress - leadingBytes == previousEnd;
        if (!contiguous) {
          runs.emplace_back();
        }
        runs.back().push_back(info);
        if (shapeValid) {
          previousEnd = subTableEnd;
          havePrevious = true;
        } else {
          havePrevious = false;
        }
      }
      for (const std::vector<const NativeCxxVTableInfo *> &run : runs) {
        if (run.empty()) {
          continue;
        }
        const NativeCxxVTableInfo *firstTable = run.front();
        uint64_t firstLeadingBytes = 0;
        if (!checkedMul(
                static_cast<uint64_t>(firstTable->LeadingOffsetWords.size()),
                ptrSize, firstLeadingBytes) ||
            firstTable->HeaderAddress < firstLeadingBytes) {
          continue;
        }
        CxxVTableGroupEntry group;
        group.HeaderAddress = firstTable->HeaderAddress - firstLeadingBytes;
        if (group.HeaderAddress == 0) {
          continue;
        }
        const uint64_t groupStart = group.HeaderAddress;
        uint64_t maxEnd = groupStart;
        struct SubTableShape {
          const NativeCxxVTableInfo *Info = nullptr;
          uint64_t HeaderWordIndex = 0;
          uint64_t AddressPointWordIndex = 0;
          uint64_t StartAddress = 0;
        };
        std::vector<SubTableShape> shapes;
        bool validGroup = true;
        uint64_t previousSubTableEnd = 0;
        bool firstSubTable = true;
        for (const NativeCxxVTableInfo *info : run) {
          uint64_t leadingBytes = 0;
          if (!checkedMul(
                  static_cast<uint64_t>(info->LeadingOffsetWords.size()),
                  ptrSize, leadingBytes) ||
              info->HeaderAddress < leadingBytes) {
            validGroup = false;
            break;
          }
          const uint64_t startAddress = info->HeaderAddress - leadingBytes;
          if (startAddress < groupStart || info->HeaderAddress < groupStart ||
              info->AddressPoint < groupStart) {
            validGroup = false;
            break;
          }
          if (firstSubTable) {
            if (startAddress != groupStart) {
              validGroup = false;
              break;
            }
          } else if (startAddress != previousSubTableEnd) {
            validGroup = false;
            break;
          }
          uint64_t expectedAddressPoint = 0;
          uint64_t headerWordsBytes = 0;
          if (!checkedMul(2, ptrSize, headerWordsBytes) ||
              !checkedAdd(info->HeaderAddress, headerWordsBytes,
                          expectedAddressPoint) ||
              info->AddressPoint != expectedAddressPoint) {
            validGroup = false;
            break;
          }
          const uint64_t headerDiff = info->HeaderAddress - groupStart;
          const uint64_t addressPointDiff = info->AddressPoint - groupStart;
          if (headerDiff % ptrSize != 0 || addressPointDiff % ptrSize != 0) {
            validGroup = false;
            break;
          }
          uint64_t slotBytes = 0;
          uint64_t subTableEnd = 0;
          if (!checkedMul(static_cast<uint64_t>(info->Slots.size()), ptrSize,
                          slotBytes) ||
              !checkedAdd(info->AddressPoint, slotBytes, subTableEnd)) {
            validGroup = false;
            break;
          }
          if (subTableEnd > maxEnd) {
            maxEnd = subTableEnd;
          }
          SubTableShape shape;
          shape.Info = info;
          shape.HeaderWordIndex = headerDiff / ptrSize;
          shape.AddressPointWordIndex = addressPointDiff / ptrSize;
          shape.StartAddress = startAddress;
          shapes.push_back(shape);
          previousSubTableEnd = subTableEnd;
          firstSubTable = false;
        }
        if (!validGroup || maxEnd <= groupStart ||
            (maxEnd - groupStart) % ptrSize != 0) {
          continue;
        }
        group.TotalWordCount = (maxEnd - groupStart) / ptrSize;
        for (const SubTableShape &shape : shapes) {
          const NativeCxxVTableInfo &info = *shape.Info;
          CxxVTableSubTableEntry subTable;
          subTable.HeaderAddress = info.HeaderAddress;
          subTable.AddressPoint = info.AddressPoint;
          subTable.GroupStartAddress = shape.StartAddress;
          subTable.HeaderWordIndex = shape.HeaderWordIndex;
          subTable.AddressPointWordIndex = shape.AddressPointWordIndex;
          subTable.OffsetToTop = info.OffsetToTop;
          subTable.TypeInfoAddress = info.TypeInfoAddress;
          subTable.TypeInfoSymbol = info.TypeInfoSymbol;
          subTable.HasRtti = info.HasRtti;
          subTable.LeadingOffsetWords = info.LeadingOffsetWords;
          for (const NativeCxxVTableSlot &slot : info.Slots) {
            CxxVTableSlotEntry entry;
            entry.Index = slot.Index;
            entry.TargetAddress = slot.TargetAddress;
            entry.IsPureVirtual = slot.IsPureVirtual;
            entry.IsExternal = slot.IsExternal;
            if (slot.IsPureVirtual) {
              entry.TargetKind = CxxVTableSlotTargetKind::PureVirtual;
              entry.TargetName = externalNameFor("__cxa_pure_virtual");
            } else if (slot.IsExternal) {
              auto plt = resolver.externalPltStubs().find(slot.TargetAddress);
              if (plt != resolver.externalPltStubs().end()) {
                entry.TargetKind = CxxVTableSlotTargetKind::PltStub;
                entry.TargetName = plt->second;
              } else if (!slot.TargetSymbol.empty()) {
                entry.TargetKind = CxxVTableSlotTargetKind::ExternalFunction;
                entry.TargetName = externalNameFor(slot.TargetSymbol);
              } else {
                entry.TargetKind = CxxVTableSlotTargetKind::Unresolved;
              }
            } else {
              auto internal =
                  resolver.internalFunctions().find(slot.TargetAddress);
              if (internal != resolver.internalFunctions().end()) {
                entry.TargetKind = CxxVTableSlotTargetKind::InternalFunction;
                entry.TargetName = internal->second.Name;
              } else {
                entry.TargetKind = CxxVTableSlotTargetKind::Unresolved;
              }
            }
            subTable.Slots.push_back(std::move(entry));
          }
          group.SubTables.push_back(std::move(subTable));
        }
        resolver.addCxxVTableGroup(std::move(group));
      }
    }
  }

  return resolver;
}

bool NativeProgramState::addBasicBlock(uint64_t functionEntry,
                                       NativeBasicBlock block) {
  auto iterator = Functions.find(functionEntry);
  if (iterator == Functions.end() || block.Start >= block.End) {
    return false;
  }
  // Every path below may change a block Start/End or append a block, so
  // invalidate before any mutation to keep the range index from going stale.
  invalidateBlockIndex();

  // Splitting an already discovered range is only a fallthrough edge when the
  // decoded instruction facts say so.  Empty successor lists also represent
  // returns and indirect tail exits, so do not invent a successor just because
  // another block starts inside the old byte range.
  auto hasInstructionFallthroughTo = [&](uint64_t start,
                                         uint64_t target) -> bool {
    for (auto instruction = Instructions.lower_bound(start);
         instruction != Instructions.end() && instruction->first < target;
         ++instruction) {
      if (isInstructionFallthroughTo(instruction->second, target)) {
        return true;
      }
    }
    return false;
  };

  NativeFunction &function = iterator->second;
  for (NativeBasicBlock &existing : function.Blocks) {
    if (existing.Start != block.Start) {
      continue;
    }
    if (existing.End == block.End) {
      bool changed = false;
      for (uint64_t successor : block.Successors) {
        if (std::find(existing.Successors.begin(), existing.Successors.end(),
                      successor) == existing.Successors.end()) {
          existing.Successors.push_back(successor);
          changed = true;
        }
      }
      return changed;
    }
    if (block.End < existing.End) {
      existing.End = block.End;
      existing.Successors = std::move(block.Successors);
      return true;
    }
    return false;
  }

  for (NativeBasicBlock &existing : function.Blocks) {
    if (existing.Start < block.Start && block.Start < existing.End) {
      bool hadSuccessorToSplit =
          std::find(existing.Successors.begin(), existing.Successors.end(),
                    block.Start) != existing.Successors.end();
      existing.End = block.Start;
      existing.Successors.clear();
      if (hadSuccessorToSplit ||
          hasInstructionFallthroughTo(existing.Start, block.Start)) {
        existing.Successors.push_back(block.Start);
      }
    }
    if (block.Start < existing.Start && existing.Start < block.End) {
      bool hadSuccessorToSplit =
          std::find(block.Successors.begin(), block.Successors.end(),
                    existing.Start) != block.Successors.end();
      block.End = existing.Start;
      block.Successors.clear();
      if (hadSuccessorToSplit ||
          hasInstructionFallthroughTo(block.Start, existing.Start)) {
        block.Successors.push_back(existing.Start);
      }
    }
  }
  if (block.Start >= block.End) {
    return false;
  }
  function.RangeStart = std::min(function.RangeStart, block.Start);
  function.RangeEnd = std::max(function.RangeEnd, block.End);
  function.Blocks.push_back(std::move(block));
  return true;
}

bool NativeProgramState::addBasicBlockSuccessors(
    uint64_t functionEntry, uint64_t blockStart,
    const std::vector<uint64_t> &successors) {
  auto iterator = Functions.find(functionEntry);
  if (iterator == Functions.end()) {
    return false;
  }

  const NativeFunction &function = iterator->second;
  auto hasBlockStart = [&](uint64_t address) {
    for (const NativeBasicBlock &block : function.Blocks) {
      if (block.Start == address) {
        return true;
      }
    }
    return false;
  };
  if (!successors.empty()) {
    for (uint64_t successor : successors) {
      if (!hasBlockStart(successor)) {
        return false;
      }
    }
  }

  for (NativeBasicBlock &block : iterator->second.Blocks) {
    if (block.Start != blockStart) {
      continue;
    }
    bool changed = false;
    for (uint64_t successor : successors) {
      if (std::find(block.Successors.begin(), block.Successors.end(),
                    successor) == block.Successors.end()) {
        block.Successors.push_back(successor);
        changed = true;
      }
    }
    return changed;
  }
  return false;
}

bool NativeProgramState::removeInvalidBasicBlockSuccessors(
    uint64_t functionEntry) {
  auto iterator = Functions.find(functionEntry);
  if (iterator == Functions.end()) {
    return false;
  }

  NativeFunction &function = iterator->second;
  std::set<uint64_t> blockStarts;
  for (const NativeBasicBlock &block : function.Blocks) {
    blockStarts.insert(block.Start);
  }

  bool changed = false;
  for (NativeBasicBlock &block : function.Blocks) {
    size_t oldSize = block.Successors.size();
    block.Successors.erase(
        std::remove_if(block.Successors.begin(), block.Successors.end(),
                       [&](uint64_t successor) {
                         return blockStarts.count(successor) == 0;
                       }),
        block.Successors.end());
    changed |= block.Successors.size() != oldSize;
  }
  return changed;
}

bool NativeProgramState::addInstructionDirectFlowTargets(
    uint64_t address, const std::vector<uint64_t> &targets) {
  auto iterator = Instructions.find(address);
  if (iterator == Instructions.end()) {
    return false;
  }

  bool changed = false;
  NativeInstruction &instruction = iterator->second;
  for (uint64_t target : targets) {
    if (std::find(instruction.DirectFlowTargets.begin(),
                  instruction.DirectFlowTargets.end(),
                  target) == instruction.DirectFlowTargets.end()) {
      instruction.DirectFlowTargets.push_back(target);
      changed = true;
    }
  }
  return changed;
}

bool NativeProgramState::markInstructionTailFlowTarget(uint64_t address,
                                                       uint64_t target) {
  auto iterator = Instructions.find(address);
  if (iterator == Instructions.end()) {
    return false;
  }

  NativeInstruction &instruction = iterator->second;
  auto directTarget = std::find(instruction.DirectFlowTargets.begin(),
                                instruction.DirectFlowTargets.end(), target);
  if (directTarget == instruction.DirectFlowTargets.end()) {
    return false;
  }
  instruction.DirectFlowTargets.erase(directTarget);
  if (std::find(instruction.TailFlowTargets.begin(),
                instruction.TailFlowTargets.end(),
                target) == instruction.TailFlowTargets.end()) {
    instruction.TailFlowTargets.push_back(target);
  }
  return true;
}

bool NativeProgramState::restoreInstructionTailFlowTarget(uint64_t address,
                                                          uint64_t target) {
  auto iterator = Instructions.find(address);
  if (iterator == Instructions.end()) {
    return false;
  }

  NativeInstruction &instruction = iterator->second;
  auto tailTarget = std::find(instruction.TailFlowTargets.begin(),
                              instruction.TailFlowTargets.end(), target);
  if (tailTarget == instruction.TailFlowTargets.end()) {
    return false;
  }

  instruction.TailFlowTargets.erase(tailTarget);
  if (std::find(instruction.DirectFlowTargets.begin(),
                instruction.DirectFlowTargets.end(),
                target) == instruction.DirectFlowTargets.end()) {
    instruction.DirectFlowTargets.push_back(target);
  }
  return true;
}

void NativeProgramState::addXref(NativeXref xref) {
  if (xref.From == 0 || xref.To == 0) {
    return;
  }

  auto fromIterator = XrefsByFrom.find(xref.From);
  if (fromIterator != XrefsByFrom.end()) {
    for (size_t index : fromIterator->second) {
      const NativeXref &existing = Xrefs[index];
      if (existing.To == xref.To && existing.Kind == xref.Kind &&
          existing.Source == xref.Source) {
        return;
      }
    }
  }

  size_t index = Xrefs.size();
  Xrefs.push_back(std::move(xref));
  XrefsByFrom[Xrefs[index].From].push_back(index);
  XrefsByTo[Xrefs[index].To].push_back(index);
}

bool NativeProgramState::addUnresolvedFlow(NativeUnresolvedFlow flow) {
  if (flow.Address == 0) {
    return false;
  }
  for (const NativeUnresolvedFlow &existing : UnresolvedFlows) {
    if (existing.Address == flow.Address && existing.Kind == flow.Kind) {
      return false;
    }
  }
  UnresolvedFlows.push_back(std::move(flow));
  return true;
}

bool NativeProgramState::removeUnresolvedFlow(uint64_t address,
                                              NativeUnresolvedFlowKind kind) {
  size_t oldSize = UnresolvedFlows.size();
  UnresolvedFlows.erase(
      std::remove_if(UnresolvedFlows.begin(), UnresolvedFlows.end(),
                     [&](const NativeUnresolvedFlow &flow) {
                       return flow.Address == address && flow.Kind == kind;
                     }),
      UnresolvedFlows.end());
  return UnresolvedFlows.size() != oldSize;
}

bool NativeProgramState::addInstruction(NativeInstruction instruction) {
  if (instruction.Address == 0 || instruction.Size == 0) {
    return false;
  }
  if (instruction.Address >
      std::numeric_limits<uint64_t>::max() - instruction.Size) {
    return false;
  }
  if (!executableRangeContains(*this, instruction.Address, instruction.end())) {
    Notes.push_back("instruction outside executable range at " +
                    hexAddress(instruction.Address));
    return false;
  }
  if (!instruction.Bytes.empty() && instruction.Bytes.size() != instruction.Size) {
    Notes.push_back("instruction byte length mismatch at " +
                    hexAddress(instruction.Address));
    return false;
  }
  return Instructions.emplace(instruction.Address, std::move(instruction)).second;
}

void NativeProgramState::addFunctionRange(uint64_t address, uint64_t start,
                                          uint64_t end, std::string source) {
  auto iterator = FunctionSeeds.find(address);
  if (iterator == FunctionSeeds.end() || start >= end) {
    return;
  }

  NativeFunctionSeed &seed = iterator->second;
  if (seed.RangeSource.empty()) {
    seed.RangeStart = start;
    seed.RangeEnd = end;
    seed.RangeSource = std::move(source);
    return;
  }
  if (seed.RangeStart == start && seed.RangeEnd == end) {
    if (source == "eh-frame") {
      seed.RangeSource = std::move(source);
    }
    return;
  }

  Notes.push_back("function seed range mismatch at " + hexAddress(address) +
                  ": existing " + seed.RangeSource + " [" +
                  hexAddress(seed.RangeStart) + ", " +
                  hexAddress(seed.RangeEnd) + "), new " + source + " [" +
                  hexAddress(start) + ", " + hexAddress(end) + ")");
}

void NativeProgramState::setControlFlowAuthority(
    NativeControlFlowAuthority authority) {
  if (authority == NativeControlFlowAuthority::Unknown ||
      ControlFlowAuthority == authority) {
    return;
  }
  if (ControlFlowAuthority != NativeControlFlowAuthority::Unknown) {
    Notes.push_back("native control-flow authority already set");
    return;
  }
  ControlFlowAuthority = authority;
}

void NativeProgramState::addRelocation(NativeRelocationInfo relocation) {
  Relocations.push_back(std::move(relocation));
}

void NativeProgramState::addRelocatedPointer(uint64_t address, uint64_t value) {
  RelocatedPointers[address] = value;
}

void NativeProgramState::addPltEntry(NativePltEntry entry) {
  PltEntries.push_back(std::move(entry));
}

bool NativeProgramState::addCxxVTable(NativeCxxVTableInfo vtable) {
  if (vtable.HeaderAddress == 0 || vtable.Slots.empty()) {
    return false;
  }
  const uint64_t headerWordsBytes =
      static_cast<uint64_t>(PointerSize) * 2;
  if (PointerSize != 4 && PointerSize != 8) {
    return false;
  }
  if (vtable.HeaderAddress >
          std::numeric_limits<uint64_t>::max() - headerWordsBytes ||
      vtable.AddressPoint != vtable.HeaderAddress + headerWordsBytes) {
    return false;
  }
  auto position = std::lower_bound(
      CxxVTables.begin(), CxxVTables.end(), vtable.HeaderAddress,
      [](const NativeCxxVTableInfo &existing, uint64_t header) {
        return existing.HeaderAddress < header;
      });
  if (position != CxxVTables.end() &&
      position->HeaderAddress == vtable.HeaderAddress) {
    return false;
  }
  CxxVTables.insert(position, std::move(vtable));
  rebuildCxxVTableStats();
  return true;
}

void NativeProgramState::setCxxVTableAddedSeedCount(uint64_t count) {
  CxxVTableStats.AddedSeedCount = count;
}

void NativeProgramState::rebuildCxxVTableStats() {
  NativeCxxVTableStats stats;
  stats.AddedSeedCount = CxxVTableStats.AddedSeedCount;
  std::set<uint32_t> groupIds;
  for (const NativeCxxVTableInfo &info : CxxVTables) {
    ++stats.VTableCount;
    if (info.OffsetToTop == 0) {
      ++stats.PrimaryVTableCount;
    } else {
      ++stats.SecondaryVTableCount;
    }
    stats.SlotCount += info.Slots.size();
    if (info.HasRtti) {
      ++stats.WithRttiCount;
    } else {
      ++stats.WithoutRttiCount;
    }
    groupIds.insert(info.GroupId);
  }
  stats.GroupCount = groupIds.size();
  CxxVTableStats = stats;
}

void NativeProgramState::addNote(std::string note) {
  Notes.push_back(std::move(note));
}

void NativeAnalysisManager::addAnalyzer(
    std::unique_ptr<NativeAnalyzer> analyzer) {
  Analyzers.push_back(std::move(analyzer));
}

void NativeAnalysisManager::run(NativeProgramState &state) {
  std::stable_sort(Analyzers.begin(), Analyzers.end(),
                   [](const std::unique_ptr<NativeAnalyzer> &lhs,
                      const std::unique_ptr<NativeAnalyzer> &rhs) {
                     return lhs->priority() < rhs->priority();
                   });
  for (std::unique_ptr<NativeAnalyzer> &analyzer : Analyzers) {
    analyzer->run(state, *this);
  }
}

} // namespace notdec::bin2llvm
