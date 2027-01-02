#pragma once

#include "notdec-bin2llvm/link/NativeLinkedImage.h"

#include <cstddef>
#include <cstdint>
#include <iosfwd>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace LIEF::ELF {
class Binary;
} // namespace LIEF::ELF

namespace LIEF::PE {
class Binary;
} // namespace LIEF::PE

namespace notdec::bin2llvm {

enum class NativeFunctionConfidence {
  High,
  Medium,
  Low,
};

std::string toString(NativeFunctionConfidence confidence);

// The native frontend needs the Ghidra language, processor, and compiler spec
// files to agree with the ELF machine type.  Keep the filenames together so
// SLEIGH decode and ABI metadata cannot silently choose different arches.
struct NativeElfArchitectureSpec {
  std::string ProcessorDir;
  std::string SlaFileName;
  std::string PspecFileName;
  std::string CspecFileName;
};

std::optional<NativeElfArchitectureSpec>
nativeElfArchitectureSpec(const LIEF::ELF::Binary &binary);
bool isSupportedNativeElfArchitecture(const LIEF::ELF::Binary &binary);
std::string nativeElfArchitectureName(const LIEF::ELF::Binary &binary);
std::string unsupportedNativeElfArchitectureMessage(
    const LIEF::ELF::Binary &binary, const std::string &component);

std::optional<NativeElfArchitectureSpec>
nativePeArchitectureSpec(const LIEF::PE::Binary &binary);
bool isSupportedNativePeArchitecture(const LIEF::PE::Binary &binary);
std::string nativePeArchitectureName(const LIEF::PE::Binary &binary);
std::string unsupportedNativePeArchitectureMessage(
    const LIEF::PE::Binary &binary, const std::string &component);

struct NativeMemoryRange {
  uint64_t Start = 0;
  uint64_t Size = 0;
  bool Readable = false;
  bool Writable = false;
  bool Executable = false;
  std::vector<uint8_t> Bytes;

  uint64_t end() const { return Start + Size; }
};

struct NativeFunctionSeed {
  uint64_t Address = 0;
  uint64_t Size = 0;
  // Some metadata, notably .eh_frame FDEs, gives a useful decode range without
  // proving that the start address is a source-level function entry.  Keep that
  // distinction explicit so cold fragments can be decoded without being split
  // into standalone functions.
  bool IsEntry = true;
  // Function ranges are half-open: [RangeStart, RangeEnd).  This matches later
  // decode-boundary checks and avoids inclusive-end overflow cases.
  uint64_t RangeStart = 0;
  uint64_t RangeEnd = 0;
  std::string RangeSource;
  std::string PrimaryName;
  std::vector<std::string> Aliases;
  std::vector<std::string> Sources;
  // x86 PIC get_pc thunks (mov (%esp),%reg; ret) are compiler-generated
  // base-address helpers, not real external calls.  Keep the written register
  // so lifting can fold `call thunk; add $imm, %reg` into a constant.
  bool IsPcThunk = false;
  std::string PcThunkRegister;
  // ELF dynamic/exported symbols can be called from outside the lifted module.
  // Keep that fact on the seed so GTIRB and internal decode paths can copy it
  // into confirmed functions without depending on where the function came from.
  bool IsExternallyVisible = false;
  NativeFunctionConfidence Confidence = NativeFunctionConfidence::Low;
};

// NativeFunctionWorkItem is the handoff from entry discovery to recursive
// decode.  It records only the address and the source that first queued it;
// later decode can look up merged names/ranges in FunctionSeeds.
struct NativeFunctionWorkItem {
  uint64_t Address = 0;
  std::string Source;
};

struct NativeSectionInfo {
  std::string Name;
  uint64_t Address = 0;
  uint64_t Size = 0;
  bool Executable = false;
};

struct NativeEhFrameFdeInfo {
  uint64_t PcBegin = 0;
  uint64_t FdeAddress = 0;
};

struct NativeEhFrameHdrEntry {
  uint64_t InitialLocation = 0;
  uint64_t FdeAddress = 0;
};

// EhFrameStats keeps the first native .eh_frame reader observable without
// exposing DWARF internals to the rest of native discovery.
struct NativeEhFrameStats {
  bool HasEhFrameHdr = false;
  bool HasEhFrame = false;
  bool ParsedEhFrameHdr = false;
  uint64_t CieCount = 0;
  uint64_t FdeCount = 0;
  uint64_t ParsedFdeCount = 0;
  uint64_t AddedSeedCount = 0;
  uint64_t OverlappedSeedCount = 0;
  uint64_t HdrFdeCount = 0;
  uint64_t HdrTableEntries = 0;
  uint64_t HdrMatchedStarts = 0;
  uint64_t HdrMissingInFrame = 0;
  uint64_t HdrExtraFrameFdes = 0;
  uint64_t HdrFdeAddressMatches = 0;
  uint64_t HdrFdeAddressMismatches = 0;
  uint64_t HdrInvalidCount = 0;
  uint64_t HdrUnsupportedCount = 0;
  uint64_t InvalidCount = 0;
  uint64_t UnsupportedCount = 0;
  std::vector<NativeEhFrameFdeInfo> FrameFdes;
  std::vector<NativeEhFrameHdrEntry> HdrEntries;
  std::vector<std::string> HdrMismatchSamples;
  std::vector<std::string> UnsupportedSamples;
};

struct NativeCxxVTableSlot {
  uint32_t Index = 0;
  uint64_t SlotAddress = 0;
  uint64_t TargetAddress = 0;
  std::string TargetSymbol;
  bool IsPureVirtual = false;
  bool IsExternal = false;
};

struct NativeCxxVTableInfo {
  uint64_t HeaderAddress = 0;
  uint64_t AddressPoint = 0;
  // Start of this table's contiguous data, including any vbase/vcall offset
  // words immediately before HeaderAddress.  For a primary table this is the
  // start of the whole Itanium ABI vtable group.
  uint64_t GroupStartAddress = 0;
  int64_t OffsetToTop = 0;
  uint64_t TypeInfoAddress = 0;
  std::string TypeInfoSymbol;
  bool HasRtti = false;
  std::string SectionName;
  uint32_t GroupId = 0;
  // Non-relocated signed pointer-width offset words immediately preceding
  // HeaderAddress, in ascending address order (vbase offsets for primary
  // tables, vcall offsets for virtual-inheritance secondary tables).
  std::vector<int64_t> LeadingOffsetWords;
  std::vector<NativeCxxVTableSlot> Slots;
};

struct NativeCxxVTableStats {
  uint64_t VTableCount = 0;
  uint64_t PrimaryVTableCount = 0;
  uint64_t SecondaryVTableCount = 0;
  uint64_t GroupCount = 0;
  uint64_t SlotCount = 0;
  uint64_t WithRttiCount = 0;
  uint64_t WithoutRttiCount = 0;
  uint64_t AddedSeedCount = 0;
};

// NativeRelocationInfo records the subset of ELF relocation state that native
// discovery needs.  It does not try to model every relocation side effect; it
// keeps enough data to explain pointer reads and later classify PLT calls.
struct NativeRelocationInfo {
  uint64_t Address = 0;
  uint32_t Type = 0;
  std::string TypeName;
  std::string SymbolName;
  uint64_t SymbolValue = 0;
  int64_t Addend = 0;
  std::string TableKind;
  std::string Status;
  std::optional<uint64_t> ComputedValue;
};

// NativePltEntry links an executable PLT stub to the GOT slot and external
// symbol it dispatches to.  Function decoding can later use this to report an
// external call instead of treating the stub as an internal function.
struct NativePltEntry {
  uint64_t StubAddress = 0;
  uint64_t GotAddress = 0;
  std::string SymbolName;
};

enum class NativeXrefKind {
  Flow,
  Call,
  Data,
  String,
};

std::string toString(NativeXrefKind kind);

enum class NativeUnresolvedFlowKind {
  IndirectCall,
  IndirectBranch,
  IndirectTailBranch,
};

std::string toString(NativeUnresolvedFlowKind kind);

// NativeBasicBlock is the smallest CFG unit shared by native analyzers.  It is
// address based on purpose: recursive decode owns instruction details later,
// while lowering and CLI queries mostly need stable block ranges and edges.
struct NativeBasicBlock {
  uint64_t Start = 0;
  uint64_t End = 0;
  std::vector<uint64_t> Successors;
};

// NativeFunction is separate from NativeFunctionSeed.  A seed says "try here";
// a confirmed function says decode has accepted an entry and at least a
// conservative body/range can be queried by later analyzers.  The range may
// grow as direct branch targets add more decoded blocks.
struct NativeFunction {
  uint64_t Entry = 0;
  uint64_t RangeStart = 0;
  uint64_t RangeEnd = 0;
  std::string Name;
  std::vector<NativeBasicBlock> Blocks;
  std::string Source;
  bool IsExternallyVisible = false;
  // See NativeFunctionSeed.  A confirmed get_pc thunk still gets a block so it
  // can be skipped cleanly by module building.
  bool IsPcThunk = false;
  std::string PcThunkRegister;
};

// Runtime filtering keeps ELF/glibc startup, teardown, and PLT stubs out of
// application-module discovery.  It is opt-in because these functions are still
// useful when auditing the native lifter itself.
struct NativeRuntimeFilterOptions {
  bool SkipRuntimeFunctions = false;
};

// NativeXref keeps only the common reference shape used by CFG, callgraph, and
// CLI queries.  More detailed operand metadata can be added when decode starts
// producing it; the indexes below only depend on from/to/kind.
struct NativeXref {
  uint64_t From = 0;
  uint64_t To = 0;
  NativeXrefKind Kind = NativeXrefKind::Flow;
  std::string Source;
};

// NativeUnresolvedFlow records computed control-flow sites that native decode
// has seen but not resolved yet.  Keeping these sites explicit lets later
// jump-table and function-pointer analysis work from real samples.
struct NativeUnresolvedFlow {
  uint64_t Address = 0;
  NativeUnresolvedFlowKind Kind = NativeUnresolvedFlowKind::IndirectBranch;
  std::string Source;
};

enum class NativeInstructionFlowKind {
  None,
  ConditionalBranch,
  UnconditionalBranch,
  IndirectBranch,
  Trap,
  Return,
};

std::string toString(NativeInstructionFlowKind kind);

enum class NativeDecodeMode {
  Gtirb,
  Internal,
};

enum class NativeControlFlowAuthority {
  Unknown,
  Gtirb,
};

// GTIRB mode treats ddisasm as the owner of function boundaries and machine
// CFG.  Sleigh is still used later for instruction semantics, but it should not
// rediscover functions when this mode is active.
struct NativeGtirbDecodeOptions {
  std::string ElfPath;
  std::string GtirbPath;
  std::string DdisasmPath = "ddisasm";
  bool GenerateIfMissing = true;
  NativeRuntimeFilterOptions RuntimeFilter;
};

// NativeInstruction records decoded instruction facts accepted by native
// analyzers.  It deliberately keeps operands and raw P-Code out, but it does
// keep machine-level flow facts.  Later block construction and LLVM lowering
// should consume these facts instead of guessing fallthrough from P-Code order.
struct NativeInstruction {
  uint64_t Address = 0;
  uint64_t Size = 0;
  std::vector<uint8_t> Bytes;
  std::string Mnemonic;
  std::string Source;
  NativeInstructionFlowKind FlowKind = NativeInstructionFlowKind::None;
  std::vector<uint64_t> DirectFlowTargets;
  std::vector<uint64_t> DirectCallTargets;
  // Direct branch targets that are real machine targets but are not current
  // function CFG successors, for example init-array thunks jumping into another
  // function body.
  std::vector<uint64_t> TailFlowTargets;
  std::optional<uint64_t> Fallthrough;
  bool HasIndirectCall = false;

  uint64_t end() const { return Address + Size; }
};

// NativeProgramState is the shared state for the native lifter's first
// AutoAnalysis pass.  It is intentionally much smaller than Ghidra's Program:
// the current goal is to let analyzers exchange memory, relocation, PLT,
// section, symbol, and function-seed facts without turning discovery into one
// large function.
class NativeProgramState {
public:
  explicit NativeProgramState(const LIEF::ELF::Binary &binary);
  explicit NativeProgramState(const LIEF::PE::Binary &binary);

  bool isElf() const { return ElfBinary != nullptr; }
  bool isPe() const { return PeBinary != nullptr; }
  const LIEF::ELF::Binary *elfBinary() const { return ElfBinary; }
  const LIEF::PE::Binary *peBinary() const { return PeBinary; }
  LIEF::ELF::ARCH arch() const { return LinkedImage.arch(); }
  std::optional<NativeElfArchitectureSpec> architectureSpec() const;
  const NativeLinkedImage &linkedImage() const { return LinkedImage; }

  uint8_t pointerSize() const { return PointerSize; }
  const std::vector<NativeMemoryRange> &memoryRanges() const {
    return MemoryRanges;
  }
  const std::vector<NativeSectionInfo> &sections() const { return Sections; }
  const std::map<uint64_t, NativeFunctionSeed> &functionSeeds() const {
    return FunctionSeeds;
  }
  const std::vector<NativeFunctionWorkItem> &functionWorklist() const {
    return FunctionWorklist;
  }
  const std::map<std::string, uint64_t> &sourceCounts() const {
    return SourceCounts;
  }
  const std::vector<NativeRelocationInfo> &relocations() const {
    return Relocations;
  }
  const std::map<uint64_t, uint64_t> &relocatedPointers() const {
    return RelocatedPointers;
  }
  const std::vector<NativePltEntry> &pltEntries() const { return PltEntries; }
  const NativeEhFrameStats &ehFrameStats() const { return EhFrameStats; }
  NativeEhFrameStats &ehFrameStats() { return EhFrameStats; }
  const std::vector<NativeCxxVTableInfo> &cxxVTables() const {
    return CxxVTables;
  }
  const NativeCxxVTableStats &cxxVTableStats() const {
    return CxxVTableStats;
  }
  const std::map<uint64_t, NativeFunction> &functions() const {
    return Functions;
  }
  const std::vector<NativeXref> &xrefs() const { return Xrefs; }
  const std::vector<NativeUnresolvedFlow> &unresolvedFlows() const {
    return UnresolvedFlows;
  }
  const std::map<uint64_t, NativeInstruction> &instructions() const {
    return Instructions;
  }
  const std::vector<std::string> &notes() const { return Notes; }
  NativeControlFlowAuthority controlFlowAuthority() const {
    return ControlFlowAuthority;
  }
  bool hasGtirbControlFlowAuthority() const {
    return ControlFlowAuthority == NativeControlFlowAuthority::Gtirb;
  }

  bool isExecutableAddress(uint64_t address) const;
  std::optional<uint64_t> readPointer(uint64_t address) const;
  std::optional<uint64_t> readRawPointer(uint64_t address) const;
  std::optional<std::string> lookupPltExternal(uint64_t address) const;
  const NativeFunction *functionAt(uint64_t entry) const;
  const NativeFunction *functionContaining(uint64_t address) const;
  std::vector<const NativeXref *> xrefsFrom(uint64_t address) const;
  std::vector<const NativeXref *> xrefsTo(uint64_t address) const;
  const NativeInstruction *instructionAt(uint64_t address) const;
  std::vector<const NativeInstruction *>
  instructionsInRange(uint64_t start, uint64_t end) const;

  bool addFunctionSeed(uint64_t address, uint64_t size, std::string name,
                       std::string source, NativeFunctionConfidence confidence);
  bool markFunctionSeedExternallyVisible(uint64_t address);
  bool demoteFunctionSeedToRangeHint(uint64_t address);
  bool addFunction(NativeFunction function);
  bool removeFunction(uint64_t entry);
  bool addBasicBlock(uint64_t functionEntry, NativeBasicBlock block);
  bool addBasicBlockSuccessors(uint64_t functionEntry, uint64_t blockStart,
                               const std::vector<uint64_t> &successors);
  bool removeInvalidBasicBlockSuccessors(uint64_t functionEntry);
  bool addInstructionDirectFlowTargets(uint64_t address,
                                       const std::vector<uint64_t> &targets);
  bool markInstructionTailFlowTarget(uint64_t address, uint64_t target);
  bool restoreInstructionTailFlowTarget(uint64_t address, uint64_t target);
  void addXref(NativeXref xref);
  bool addUnresolvedFlow(NativeUnresolvedFlow flow);
  bool removeUnresolvedFlow(uint64_t address, NativeUnresolvedFlowKind kind);
  bool addInstruction(NativeInstruction instruction);
  void addFunctionRange(uint64_t address, uint64_t start, uint64_t end,
                        std::string source);
  void setControlFlowAuthority(NativeControlFlowAuthority authority);
  void addRelocation(NativeRelocationInfo relocation);
  void addRelocatedPointer(uint64_t address, uint64_t value);
  void addPltEntry(NativePltEntry entry);
  bool addCxxVTable(NativeCxxVTableInfo vtable);
  void setCxxVTableAddedSeedCount(uint64_t count);
  void addNote(std::string note);

private:
  struct FunctionBlockRange {
    uint64_t Start = 0;
    uint64_t End = 0;
    uint64_t FunctionEntry = 0;
    uint64_t MaxEndPrefix = 0;
  };

  void initializeFromLinkedImage();
  void invalidateBlockIndex() const;
  void ensureBlockIndex() const;
  void rebuildCxxVTableStats();

  const LIEF::ELF::Binary *ElfBinary = nullptr;
  const LIEF::PE::Binary *PeBinary = nullptr;
  uint8_t PointerSize = 8;
  NativeLinkedImage LinkedImage;
  std::vector<NativeMemoryRange> MemoryRanges;
  std::vector<NativeSectionInfo> Sections;
  std::map<uint64_t, NativeFunctionSeed> FunctionSeeds;
  std::vector<NativeFunctionWorkItem> FunctionWorklist;
  std::map<std::string, uint64_t> SourceCounts;
  std::vector<NativeRelocationInfo> Relocations;
  std::map<uint64_t, uint64_t> RelocatedPointers;
  std::vector<NativePltEntry> PltEntries;
  NativeEhFrameStats EhFrameStats;
  std::vector<NativeCxxVTableInfo> CxxVTables;
  NativeCxxVTableStats CxxVTableStats;
  std::map<uint64_t, NativeFunction> Functions;
  std::vector<NativeXref> Xrefs;
  std::vector<NativeUnresolvedFlow> UnresolvedFlows;
  std::map<uint64_t, std::vector<size_t>> XrefsByFrom;
  std::map<uint64_t, std::vector<size_t>> XrefsByTo;
  std::map<uint64_t, NativeInstruction> Instructions;
  std::vector<std::string> Notes;
  NativeControlFlowAuthority ControlFlowAuthority =
      NativeControlFlowAuthority::Unknown;
  mutable std::vector<FunctionBlockRange> BlockIndex;
  mutable bool BlockIndexValid = false;
  mutable bool BlockIndexHasOverlaps = false;
};

class NativeAnalysisManager;

class NativeAnalyzer {
public:
  virtual ~NativeAnalyzer() = default;

  virtual std::string name() const = 0;
  virtual int priority() const = 0;
  virtual void run(NativeProgramState &state,
                   NativeAnalysisManager &manager) = 0;
};

// The first manager keeps scheduling simple: analyzers are sorted once by
// priority and run in that order.  The interface leaves room for later
// worklists, but this first patch only needs the loader, entry, symbol, and
// report analyzers from the plan.
class NativeAnalysisManager {
public:
  void addAnalyzer(std::unique_ptr<NativeAnalyzer> analyzer);
  void run(NativeProgramState &state);

private:
  std::vector<std::unique_ptr<NativeAnalyzer>> Analyzers;
};

// Native Sleigh decode defaults to full coverage.  Tests and smoke scripts can
// pass explicit limits without changing the correctness-oriented default path.
struct NativeSleighDecodeOptions {
  std::optional<uint64_t> MaxDecodedSeeds;
  std::vector<uint64_t> InitialFunctionEntries;
  bool DecodeExistingBlocksOnly = false;
  NativeRuntimeFilterOptions RuntimeFilter;
};

std::unique_ptr<NativeAnalyzer> createElfLoadAnalyzer();
std::unique_ptr<NativeAnalyzer> createRelocationPltAnalyzer();
std::unique_ptr<NativeAnalyzer>
createElfEntryAnalyzer(NativeRuntimeFilterOptions options = {});
std::unique_ptr<NativeAnalyzer>
createElfSymbolAnalyzer(NativeRuntimeFilterOptions options = {});
std::unique_ptr<NativeAnalyzer> createEhFrameAnalyzer();
std::unique_ptr<NativeAnalyzer> createCxxVTableAnalyzer();
std::unique_ptr<NativeAnalyzer> createGtirbFunctionFactsAnalyzer(
    NativeGtirbDecodeOptions options = {});
std::unique_ptr<NativeAnalyzer> createSleighSeedInstructionAnalyzer(
    NativeSleighDecodeOptions options = {});
std::unique_ptr<NativeAnalyzer> createX86JumpTableAnalyzer();
std::unique_ptr<NativeAnalyzer> createX86PcThunkAnalyzer();
std::unique_ptr<NativeAnalyzer> createFlowFactNormalizer();
std::unique_ptr<NativeAnalyzer> createReportAnalyzer(std::ostream &output);

bool isNativeRuntimeFunctionName(const std::string &name);
bool isNativeRuntimeSectionName(const std::string &name);
bool isNativeRuntimeAddress(const NativeProgramState &state, uint64_t address);
bool isNativeRuntimeSeed(const NativeProgramState &state,
                         const NativeFunctionSeed &seed);
bool isNativeRuntimeFunction(const NativeProgramState &state,
                             const NativeFunction &function);

// Single entry point that turns finalized discovery facts (functions,
// PLT stubs and linked-image relocations) into the address tables the
// P-Code lowerer queries. Symbol names are allocated exactly once here.
NativeAddressResolver buildNativeAddressResolver(
    const NativeProgramState &state, bool skipRuntimeFunctions);

} // namespace notdec::bin2llvm
