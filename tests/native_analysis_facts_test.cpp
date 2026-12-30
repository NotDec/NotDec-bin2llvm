#include "notdec-bin2llvm/discovery/NativeAnalysis.h"

#include <LIEF/ELF/Binary.hpp>
#include <LIEF/ELF/Parser.hpp>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace notdec::bin2llvm {
// Defined in lib/discovery/NativeGtirbFacts.cpp.  Declared here instead of in
// NativeAnalysis.h because this ticket is restricted to discovery .cpp files
// and this test; the factory follows the existing create*Analyzer pattern.
std::unique_ptr<NativeAnalyzer> createEhFrameFdeTailSplitAnalyzer();
} // namespace notdec::bin2llvm

namespace {

bool expectEqual(const std::string &actual, const std::string &expected,
                 const char *label) {
  if (actual == expected) {
    return true;
  }
  std::cerr << label << ": expected " << expected << ", got " << actual
            << '\n';
  return false;
}

bool expectTrue(bool condition, const char *label) {
  if (condition) {
    return true;
  }
  std::cerr << label << '\n';
  return false;
}

std::unique_ptr<LIEF::ELF::Binary> parseSelfBinary(const char *argv0) {
  try {
    return LIEF::ELF::Parser::parse(argv0);
  } catch (const std::exception &error) {
    std::cerr << "failed to parse test binary: " << error.what() << '\n';
    return nullptr;
  }
}

std::vector<uint8_t> makeMinimalElf64(uint16_t machine) {
  std::vector<uint8_t> bytes(64, 0);
  bytes[0] = 0x7f;
  bytes[1] = 'E';
  bytes[2] = 'L';
  bytes[3] = 'F';
  bytes[4] = 2; // ELFCLASS64
  bytes[5] = 1; // ELFDATA2LSB
  bytes[6] = 1; // EV_CURRENT
  bytes[16] = 2; // ET_EXEC
  bytes[18] = static_cast<uint8_t>(machine & 0xff);
  bytes[19] = static_cast<uint8_t>((machine >> 8) & 0xff);
  bytes[20] = 1; // EV_CURRENT
  bytes[52] = 64; // e_ehsize
  return bytes;
}

std::optional<uint64_t>
firstExecutableAddress(const notdec::bin2llvm::NativeProgramState &state) {
  for (const notdec::bin2llvm::NativeMemoryRange &range :
       state.memoryRanges()) {
    if (range.Executable && range.Size >= 0x100) {
      return range.Start;
    }
  }
  return std::nullopt;
}

// firstExecutableAddress is the start of the executable LOAD segment, which
// also contains .init/.plt/.plt.sec before .text.  A fixed offset from it
// can therefore land in .plt/runtime glue in larger
// binaries -- notably GTIRB-enabled builds with a bigger PLT -- and the
// runtime-guarded tail-split/normalizer logic then (correctly) refuses to
// treat the synthetic target as a real function.  Derive test addresses
// from the linked image's .text section instead, scanning forward until
// both the target at the candidate and the owner at candidate +
// ownerOffset are executable and not runtime glue.  The whole
// [candidate, candidate + span) window must fit inside .text.
std::optional<uint64_t>
firstNonRuntimeTextAddress(const notdec::bin2llvm::NativeProgramState &state,
                           uint64_t span, uint64_t ownerOffset) {
  if (span == 0 || ownerOffset >= span) {
    return std::nullopt;
  }
  const notdec::bin2llvm::NativeLinkedSection *text =
      state.linkedImage().findSection(".text");
  if (text == nullptr || text->Address == 0 || text->Size < span) {
    return std::nullopt;
  }
  const uint64_t lastOffset = text->Size - span;
  for (uint64_t offset = 0; offset <= lastOffset;) {
    const uint64_t candidate = text->Address + offset;
    if (state.isExecutableAddress(candidate) &&
        state.isExecutableAddress(candidate + ownerOffset) &&
        !notdec::bin2llvm::isNativeRuntimeAddress(state, candidate) &&
        !notdec::bin2llvm::isNativeRuntimeAddress(state,
                                                  candidate + ownerOffset)) {
      return candidate;
    }
    if (lastOffset - offset < 0x10) {
      break;
    }
    offset += 0x10;
  }
  return std::nullopt;
}

notdec::bin2llvm::NativeInstruction
makeInstruction(uint64_t address, uint64_t size,
                notdec::bin2llvm::NativeInstructionFlowKind flowKind) {
  notdec::bin2llvm::NativeInstruction instruction;
  instruction.Address = address;
  instruction.Size = size;
  instruction.FlowKind = flowKind;
  instruction.Source = "native-analysis-facts-test";
  return instruction;
}

std::optional<uint64_t>
firstExecutableRangeStart(const notdec::bin2llvm::NativeProgramState &state,
                          uint64_t minSize) {
  for (const notdec::bin2llvm::NativeMemoryRange &range :
       state.memoryRanges()) {
    if (range.Executable && range.Size >= minSize) {
      return range.Start;
    }
  }
  return std::nullopt;
}

const notdec::bin2llvm::NativeFunction *
linearFunctionContaining(const notdec::bin2llvm::NativeProgramState &state,
                         uint64_t address) {
  for (const auto &[entry, function] : state.functions()) {
    (void)entry;
    for (const notdec::bin2llvm::NativeBasicBlock &block : function.Blocks) {
      if (block.Start <= address && address < block.End) {
        return &function;
      }
    }
  }
  return nullptr;
}

bool expectContainingMatches(const notdec::bin2llvm::NativeProgramState &state,
                             uint64_t address,
                             const notdec::bin2llvm::NativeFunction *expected,
                             const std::string &label) {
  const notdec::bin2llvm::NativeFunction *actual =
      state.functionContaining(address);
  const notdec::bin2llvm::NativeFunction *reference =
      linearFunctionContaining(state, address);
  if (actual == expected && reference == expected) {
    return true;
  }
  auto entryText = [](const notdec::bin2llvm::NativeFunction *function) {
    return function == nullptr ? std::string("null")
                               : std::to_string(function->Entry);
  };
  std::cerr << label << " at " << address << ": expected "
            << entryText(expected) << ", indexed " << entryText(actual)
            << ", linear " << entryText(reference) << '\n';
  return false;
}

bool testFunctionContainingBlockBounds(const char *argv0) {
  using namespace notdec::bin2llvm;
  auto binary = parseSelfBinary(argv0);
  if (!binary) {
    return false;
  }
  NativeProgramState state(*binary);
  std::optional<uint64_t> baseOpt =
      firstExecutableRangeStart(state, 0x400);
  if (!baseOpt) {
    std::cerr << "test binary has no executable range of 0x400 bytes\n";
    return false;
  }
  const uint64_t base = *baseOpt;
  const uint64_t f1Entry = base + 0x100;
  const uint64_t f2Entry = base + 0x200;
  const uint64_t emptyEntry = base + 0x300;
  const uint64_t zeroEntry = base + 0x350;

  NativeFunction f1;
  f1.Entry = f1Entry;
  f1.RangeStart = base + 0x100;
  f1.RangeEnd = base + 0x140;
  f1.Source = "native-analysis-facts-test";
  f1.Blocks.push_back({base + 0x100, base + 0x110, {}});
  f1.Blocks.push_back({base + 0x120, base + 0x130, {}});

  NativeFunction f2;
  f2.Entry = f2Entry;
  f2.RangeStart = base + 0x200;
  f2.RangeEnd = base + 0x210;
  f2.Source = "native-analysis-facts-test";
  f2.Blocks.push_back({base + 0x200, base + 0x210, {}});

  NativeFunction emptyFunction;
  emptyFunction.Entry = emptyEntry;
  emptyFunction.RangeStart = base + 0x300;
  emptyFunction.RangeEnd = base + 0x310;
  emptyFunction.Source = "native-analysis-facts-test";

  NativeFunction zeroLengthBlock;
  zeroLengthBlock.Entry = zeroEntry;
  zeroLengthBlock.RangeStart = base + 0x350;
  zeroLengthBlock.RangeEnd = base + 0x360;
  zeroLengthBlock.Source = "native-analysis-facts-test";
  zeroLengthBlock.Blocks.push_back({base + 0x350, base + 0x350, {}});

  bool ok = true;
  ok &= expectTrue(state.addFunction(std::move(f1)), "add f1");
  ok &= expectTrue(state.addFunction(std::move(f2)), "add f2");
  ok &= expectTrue(state.addFunction(std::move(emptyFunction)),
                   "add empty function");
  ok &= expectTrue(!state.addFunction(std::move(zeroLengthBlock)),
                   "zero-length block must be rejected");
  ok &= expectTrue(static_cast<bool>(state.addBasicBlock(
                       f1Entry, {base + 0x150, base + 0x150, {}})) == false,
                   "addBasicBlock must reject zero-length block");
  ok &= expectTrue(state.functionAt(zeroEntry) == nullptr,
                   "rejected zero-length function was inserted");

  const NativeFunction *f1Ptr = state.functionAt(f1Entry);
  const NativeFunction *f2Ptr = state.functionAt(f2Entry);
  ok &= expectTrue(f1Ptr != nullptr && f2Ptr != nullptr,
                   "test functions missing");
  if (!f1Ptr || !f2Ptr) {
    return false;
  }

  ok &= expectContainingMatches(state, base + 0x0ff, nullptr, "before f1");
  ok &= expectContainingMatches(state, base + 0x100, f1Ptr, "f1 Start");
  ok &= expectContainingMatches(state, base + 0x10f, f1Ptr, "f1 End-1");
  ok &= expectContainingMatches(state, base + 0x110, nullptr, "f1 End");
  ok &= expectContainingMatches(state, base + 0x11f, nullptr, "f1 gap");
  ok &= expectContainingMatches(state, base + 0x120, f1Ptr,
                                "f1 second block Start");
  ok &= expectContainingMatches(state, base + 0x12f, f1Ptr,
                                "f1 second block End-1");
  ok &= expectContainingMatches(state, base + 0x130, nullptr,
                                "f1 second block End");
  ok &= expectContainingMatches(state, base + 0x1ff, nullptr, "before f2");
  ok &= expectContainingMatches(state, base + 0x200, f2Ptr, "f2 Start");
  ok &= expectContainingMatches(state, base + 0x20f, f2Ptr, "f2 End-1");
  ok &= expectContainingMatches(state, base + 0x210, nullptr, "f2 End");
  ok &= expectContainingMatches(state, base + 0x2ff, nullptr,
                                "before empty function");
  ok &= expectContainingMatches(state, base + 0x300, nullptr,
                                "empty function Entry");
  ok &= expectContainingMatches(state, base + 0x30f, nullptr,
                                "empty function End-1");
  ok &= expectContainingMatches(state, base + 0x350, nullptr,
                                "rejected zero-length block Entry");
  ok &= expectContainingMatches(state, 0, nullptr, "address zero");
  return ok;
}

bool testFunctionContainingOverlappingBlocks(const char *argv0) {
  using namespace notdec::bin2llvm;
  auto binary = parseSelfBinary(argv0);
  if (!binary) {
    return false;
  }
  NativeProgramState state(*binary);
  std::optional<uint64_t> baseOpt =
      firstExecutableRangeStart(state, 0x400);
  if (!baseOpt) {
    std::cerr << "test binary has no executable range of 0x400 bytes\n";
    return false;
  }
  const uint64_t base = *baseOpt;
  const uint64_t f1Entry = base + 0x100;
  const uint64_t f2Entry = base + 0x180;

  // Add the higher entry first so the test also checks sorted entry order
  // rather than insertion order.  f1 has the smaller entry but its block
  // starts later than f2's block: the overlapping region must still return f1.
  NativeFunction f2;
  f2.Entry = f2Entry;
  f2.RangeStart = base + 0x180;
  f2.RangeEnd = base + 0x220;
  f2.Source = "native-analysis-facts-test";
  f2.Blocks.push_back({base + 0x180, base + 0x220, {}});

  NativeFunction f1;
  f1.Entry = f1Entry;
  f1.RangeStart = base + 0x100;
  f1.RangeEnd = base + 0x240;
  f1.Source = "native-analysis-facts-test";
  f1.Blocks.push_back({base + 0x200, base + 0x240, {}});

  bool ok = true;
  ok &= expectTrue(state.addFunction(std::move(f2)), "add f2");
  ok &= expectTrue(state.addFunction(std::move(f1)), "add f1");
  const NativeFunction *f1Ptr = state.functionAt(f1Entry);
  const NativeFunction *f2Ptr = state.functionAt(f2Entry);
  ok &= expectTrue(f1Ptr != nullptr && f2Ptr != nullptr,
                   "overlap test functions missing");
  if (!f1Ptr || !f2Ptr) {
    return false;
  }

  for (uint64_t offset = 0x170; offset <= 0x250; ++offset) {
    const uint64_t address = base + offset;
    const NativeFunction *expected = nullptr;
    if (offset >= 0x200 && offset < 0x240) {
      expected = f1Ptr;
    } else if (offset >= 0x180 && offset < 0x220) {
      expected = f2Ptr;
    }
    ok &= expectContainingMatches(
        state, address, expected,
        "overlap offset " + std::to_string(offset));
  }
  return ok;
}

bool testFunctionContainingIndexInvalidation(const char *argv0) {
  using namespace notdec::bin2llvm;
  auto binary = parseSelfBinary(argv0);
  if (!binary) {
    return false;
  }
  NativeProgramState state(*binary);
  std::optional<uint64_t> baseOpt =
      firstExecutableRangeStart(state, 0x400);
  if (!baseOpt) {
    std::cerr << "test binary has no executable range of 0x400 bytes\n";
    return false;
  }
  const uint64_t base = *baseOpt;
  const uint64_t f1Entry = base + 0x100;
  const uint64_t f2Entry = base + 0x180;
  const uint64_t f3Entry = base + 0x200;

  NativeFunction f1;
  f1.Entry = f1Entry;
  f1.RangeStart = base + 0x100;
  f1.RangeEnd = base + 0x110;
  f1.Source = "native-analysis-facts-test";
  f1.Blocks.push_back({base + 0x100, base + 0x110, {}});

  bool ok = true;
  ok &= expectTrue(state.addFunction(std::move(f1)), "add f1");
  const NativeFunction *f1Ptr = state.functionAt(f1Entry);
  ok &= expectTrue(f1Ptr != nullptr, "f1 missing");
  if (!f1Ptr) {
    return false;
  }
  // Build the index before mutating anything.
  ok &= expectContainingMatches(state, base + 0x100, f1Ptr,
                                "initial f1 query");
  ok &= expectContainingMatches(state, base + 0x180, nullptr,
                                "initial miss query");

  NativeFunction f2;
  f2.Entry = f2Entry;
  f2.RangeStart = base + 0x180;
  f2.RangeEnd = base + 0x1a0;
  f2.Source = "native-analysis-facts-test";
  f2.Blocks.push_back({base + 0x180, base + 0x1a0, {}});
  ok &= expectTrue(state.addFunction(std::move(f2)), "add f2");
  const NativeFunction *f2Ptr = state.functionAt(f2Entry);
  ok &= expectTrue(f2Ptr != nullptr, "f2 missing");
  if (!f2Ptr) {
    return false;
  }
  ok &= expectContainingMatches(state, base + 0x180, f2Ptr,
                                "new function query");
  ok &= expectContainingMatches(state, base + 0x19f, f2Ptr,
                                "new function End-1 query");

  ok &= expectTrue(
      state.addBasicBlock(f1Entry, {base + 0x120, base + 0x130, {}}),
      "append block to existing f1");
  ok &= expectContainingMatches(state, base + 0x120, f1Ptr,
                                "appended block Start query");
  ok &= expectContainingMatches(state, base + 0x12f, f1Ptr,
                                "appended block End-1 query");
  ok &= expectContainingMatches(state, base + 0x130, nullptr,
                                "appended block End query");

  NativeFunction f3;
  f3.Entry = f3Entry;
  f3.RangeStart = base + 0x200;
  f3.RangeEnd = base + 0x230;
  f3.Source = "native-analysis-facts-test";
  f3.Blocks.push_back({base + 0x200, base + 0x230, {}});
  ok &= expectTrue(state.addFunction(std::move(f3)), "add f3");
  const NativeFunction *f3Ptr = state.functionAt(f3Entry);
  ok &= expectTrue(f3Ptr != nullptr, "f3 missing");
  if (!f3Ptr) {
    return false;
  }
  ok &= expectContainingMatches(state, base + 0x220, f3Ptr,
                                "before truncating f3 block");
  ok &= expectTrue(
      state.addBasicBlock(f3Entry, {base + 0x200, base + 0x210, {}}),
      "truncate existing f3 block");
  ok &= expectContainingMatches(state, base + 0x20f, f3Ptr,
                                "truncated f3 block End-1 query");
  ok &= expectContainingMatches(state, base + 0x210, nullptr,
                                "truncated f3 block End query");
  ok &= expectContainingMatches(state, base + 0x220, nullptr,
                                "truncated f3 block old tail query");

  ok &= expectTrue(state.removeFunction(f2Entry), "remove f2");
  ok &= expectContainingMatches(state, base + 0x180, nullptr,
                                "removed f2 query");
  return ok;
}

bool testInstructionFlowKindStrings() {
  using notdec::bin2llvm::NativeInstructionFlowKind;
  using notdec::bin2llvm::toString;

  bool ok = true;
  ok &= expectEqual(toString(NativeInstructionFlowKind::None), "none",
                    "none flow kind");
  ok &= expectEqual(toString(NativeInstructionFlowKind::ConditionalBranch),
                    "conditional branch", "conditional flow kind");
  ok &= expectEqual(toString(NativeInstructionFlowKind::UnconditionalBranch),
                    "unconditional branch", "unconditional flow kind");
  ok &= expectEqual(toString(NativeInstructionFlowKind::IndirectBranch),
                    "indirect branch", "indirect flow kind");
  ok &= expectEqual(toString(NativeInstructionFlowKind::Trap), "trap",
                    "trap flow kind");
  ok &= expectEqual(toString(NativeInstructionFlowKind::Return), "return",
                    "return flow kind");
  return ok;
}

bool testUnresolvedFlowKindStrings() {
  using notdec::bin2llvm::NativeUnresolvedFlowKind;
  using notdec::bin2llvm::toString;

  bool ok = true;
  ok &= expectEqual(toString(NativeUnresolvedFlowKind::IndirectCall),
                    "indirect call", "indirect call unresolved kind");
  ok &= expectEqual(toString(NativeUnresolvedFlowKind::IndirectBranch),
                    "indirect branch", "indirect branch unresolved kind");
  ok &= expectEqual(toString(NativeUnresolvedFlowKind::IndirectTailBranch),
                    "indirect tail branch",
                    "indirect tail branch unresolved kind");
  return ok;
}

bool testElfArchitectureSpecFields(const char *argv0) {
  bool ok = true;
  auto binary = parseSelfBinary(argv0);
  if (!binary) {
    return false;
  }
  std::optional<notdec::bin2llvm::NativeElfArchitectureSpec> selfSpec =
      notdec::bin2llvm::nativeElfArchitectureSpec(*binary);
  ok &= expectTrue(selfSpec.has_value(), "self binary architecture spec missing");
  if (selfSpec) {
    ok &= expectEqual(selfSpec->ProcessorDir, "x86", "x86-64 processor dir");
    ok &= expectEqual(selfSpec->SlaFileName, "x86-64.sla", "x86-64 sla");
    ok &= expectEqual(selfSpec->PspecFileName, "x86-64.pspec",
                      "x86-64 pspec");
    ok &= expectEqual(selfSpec->CspecFileName, "x86-64-gcc.cspec",
                      "x86-64 cspec");
  }

  std::unique_ptr<LIEF::ELF::Binary> aarch64Binary;
  try {
    aarch64Binary =
        LIEF::ELF::Parser::parse(makeMinimalElf64(183 /* EM_AARCH64 */));
  } catch (const std::exception &error) {
    std::cerr << "failed to parse minimal AArch64 ELF: " << error.what()
              << '\n';
    return false;
  }
  if (!aarch64Binary) {
    std::cerr << "failed to parse minimal AArch64 ELF\n";
    return false;
  }
  std::optional<notdec::bin2llvm::NativeElfArchitectureSpec> armSpec =
      notdec::bin2llvm::nativeElfArchitectureSpec(*aarch64Binary);
  ok &= expectTrue(armSpec.has_value(), "AArch64 architecture spec missing");
  if (armSpec) {
    ok &= expectEqual(armSpec->ProcessorDir, "AARCH64",
                      "AArch64 processor dir");
    ok &= expectEqual(armSpec->SlaFileName, "AARCH64.sla", "AArch64 sla");
    ok &= expectEqual(armSpec->PspecFileName, "AARCH64.pspec",
                      "AArch64 pspec");
    ok &= expectEqual(armSpec->CspecFileName, "AARCH64.cspec",
                      "AArch64 cspec");
  }
  return ok;
}

bool testRuntimeFilterPredicates(const char *argv0) {
  auto binary = parseSelfBinary(argv0);
  if (!binary) {
    return false;
  }

  notdec::bin2llvm::NativeProgramState state(*binary);

  notdec::bin2llvm::NativeFunctionSeed nameSeed;
  nameSeed.PrimaryName = "_start";

  notdec::bin2llvm::NativeFunctionSeed entrySeed;
  entrySeed.Sources.push_back("elf-entry");

  notdec::bin2llvm::NativeFunction runtimeFunction;
  runtimeFunction.Name = "_init";

  notdec::bin2llvm::NativeFunction normalFunction;
  normalFunction.Name = "main";

  bool ok = true;
  ok &= expectTrue(notdec::bin2llvm::isNativeRuntimeFunctionName("_start"),
                   "_start was not recognized as runtime");
  ok &= expectTrue(!notdec::bin2llvm::isNativeRuntimeFunctionName("main"),
                   "main was incorrectly recognized as runtime");
  ok &= expectTrue(notdec::bin2llvm::isNativeRuntimeSectionName(".plt"),
                   ".plt was not recognized as runtime");
  ok &= expectTrue(!notdec::bin2llvm::isNativeRuntimeSectionName(".text"),
                   ".text was incorrectly recognized as runtime");
  ok &= expectTrue(notdec::bin2llvm::isNativeRuntimeSeed(state, nameSeed),
                   "runtime-name seed was not recognized");
  ok &= expectTrue(notdec::bin2llvm::isNativeRuntimeSeed(state, entrySeed),
                   "elf-entry seed was not recognized");
  ok &= expectTrue(
      notdec::bin2llvm::isNativeRuntimeFunction(state, runtimeFunction),
      "runtime-name function was not recognized");
  ok &= expectTrue(
      !notdec::bin2llvm::isNativeRuntimeFunction(state, normalFunction),
      "normal function was incorrectly recognized as runtime");
  return ok;
}

bool testFlowNormalizerFoldsEhFrameOnlyBranchTarget(const char *argv0) {
  auto binary = parseSelfBinary(argv0);
  if (!binary) {
    return false;
  }

  notdec::bin2llvm::NativeProgramState state(*binary);
  std::optional<uint64_t> base = firstExecutableAddress(state);
  if (!base) {
    std::cerr << "test binary has no executable range\n";
    return false;
  }

  uint64_t entry = *base + 0x180;
  uint64_t fallthrough = entry + 0x02;
  uint64_t cold = entry + 0x40;

  notdec::bin2llvm::NativeFunction owner;
  owner.Entry = entry;
  owner.RangeStart = entry;
  owner.RangeEnd = fallthrough + 0x02;
  owner.Source = "native-analysis-facts-test";
  owner.Blocks.push_back({entry, fallthrough, {}});
  owner.Blocks.push_back({fallthrough, fallthrough + 0x02, {}});
  if (!state.addFunction(std::move(owner))) {
    std::cerr << "failed to add owner function\n";
    return false;
  }

  state.addFunctionSeed(cold, 0, "", "eh-frame",
                        notdec::bin2llvm::NativeFunctionConfidence::High);
  state.addFunctionRange(cold, cold, cold + 0x02, "eh-frame");

  notdec::bin2llvm::NativeFunction coldFunction;
  coldFunction.Entry = cold;
  coldFunction.RangeStart = cold;
  coldFunction.RangeEnd = cold + 0x02;
  coldFunction.Source = "gtirb-seed-range-fallback";
  coldFunction.Blocks.push_back({cold, cold + 0x02, {}});
  if (!state.addFunction(std::move(coldFunction))) {
    std::cerr << "failed to add cold function\n";
    return false;
  }

  notdec::bin2llvm::NativeInstruction branch = makeInstruction(
      entry, 0x02,
      notdec::bin2llvm::NativeInstructionFlowKind::ConditionalBranch);
  branch.TailFlowTargets.push_back(cold);
  branch.Fallthrough = fallthrough;
  state.addInstruction(std::move(branch));
  state.addInstruction(makeInstruction(
      fallthrough, 0x02, notdec::bin2llvm::NativeInstructionFlowKind::Return));
  state.addInstruction(makeInstruction(
      cold, 0x02, notdec::bin2llvm::NativeInstructionFlowKind::Trap));

  notdec::bin2llvm::NativeAnalysisManager manager;
  manager.addAnalyzer(notdec::bin2llvm::createFlowFactNormalizer());
  manager.run(state);

  const notdec::bin2llvm::NativeFunction *folded = state.functionAt(entry);
  bool sawColdBlock = false;
  bool sourceBranchesToCold = false;
  if (folded != nullptr) {
    for (const notdec::bin2llvm::NativeBasicBlock &block : folded->Blocks) {
      if (block.Start == cold && block.End == cold + 0x02) {
        sawColdBlock = true;
      }
      if (block.Start == entry) {
        sourceBranchesToCold =
            std::find(block.Successors.begin(), block.Successors.end(), cold) !=
            block.Successors.end();
      }
    }
  }

  auto seed = state.functionSeeds().find(cold);
  const notdec::bin2llvm::NativeInstruction *normalizedBranch =
      state.instructionAt(entry);
  bool ok = true;
  ok &= expectTrue(state.functionAt(cold) == nullptr,
                   "eh-frame-only branch target stayed a function");
  ok &= expectTrue(seed != state.functionSeeds().end() && !seed->second.IsEntry,
                   "folded eh-frame seed stayed an entry");
  ok &= expectTrue(sawColdBlock, "cold block was not folded into owner");
  ok &= expectTrue(sourceBranchesToCold,
                   "owner branch did not gain cold successor");
  ok &= expectTrue(normalizedBranch != nullptr &&
                       normalizedBranch->DirectFlowTargets.size() == 1 &&
                       normalizedBranch->DirectFlowTargets.front() == cold &&
                       normalizedBranch->TailFlowTargets.empty(),
                   "folded branch still carries tail-flow metadata");
  return ok;
}

bool testFlowNormalizerFoldsEhFrameTailBackIntoOwner(const char *argv0) {
  auto binary = parseSelfBinary(argv0);
  if (!binary) {
    return false;
  }

  notdec::bin2llvm::NativeProgramState state(*binary);
  std::optional<uint64_t> base = firstExecutableAddress(state);
  if (!base) {
    std::cerr << "test binary has no executable range\n";
    return false;
  }

  uint64_t ownerEntry = *base + 0x1c0;
  uint64_t ownerJoin = ownerEntry + 0x08;
  uint64_t coldEntry = ownerEntry - 0x40;

  notdec::bin2llvm::NativeFunction owner;
  owner.Entry = ownerEntry;
  owner.RangeStart = ownerEntry;
  owner.RangeEnd = ownerJoin + 0x02;
  owner.Source = "native-analysis-facts-test";
  owner.Blocks.push_back({ownerEntry, ownerEntry + 0x02, {ownerJoin}});
  owner.Blocks.push_back({ownerJoin, ownerJoin + 0x02, {}});
  if (!state.addFunction(std::move(owner))) {
    std::cerr << "failed to add owner function\n";
    return false;
  }

  state.addFunctionSeed(coldEntry, 0, "", "eh-frame",
                        notdec::bin2llvm::NativeFunctionConfidence::High);
  state.addFunctionRange(coldEntry, coldEntry, coldEntry + 0x04, "eh-frame");

  notdec::bin2llvm::NativeFunction coldFunction;
  coldFunction.Entry = coldEntry;
  coldFunction.RangeStart = coldEntry;
  coldFunction.RangeEnd = coldEntry + 0x04;
  coldFunction.Source = "gtirb-seed-range-fallback";
  coldFunction.Blocks.push_back({coldEntry, coldEntry + 0x04, {}});
  if (!state.addFunction(std::move(coldFunction))) {
    std::cerr << "failed to add cold function\n";
    return false;
  }

  state.addInstruction(makeInstruction(
      ownerEntry, 0x02,
      notdec::bin2llvm::NativeInstructionFlowKind::UnconditionalBranch));

  auto coldTail = makeInstruction(
      coldEntry, 0x04,
      notdec::bin2llvm::NativeInstructionFlowKind::UnconditionalBranch);
  coldTail.TailFlowTargets.push_back(ownerJoin);
  state.addInstruction(std::move(coldTail));

  state.addInstruction(makeInstruction(
      ownerJoin, 0x02, notdec::bin2llvm::NativeInstructionFlowKind::Return));

  notdec::bin2llvm::NativeAnalysisManager manager;
  manager.addAnalyzer(notdec::bin2llvm::createFlowFactNormalizer());
  manager.run(state);

  const notdec::bin2llvm::NativeFunction *folded = state.functionAt(ownerEntry);
  bool sawColdBlock = false;
  bool coldBranchesToOwnerJoin = false;
  if (folded != nullptr) {
    for (const notdec::bin2llvm::NativeBasicBlock &block : folded->Blocks) {
      if (block.Start == coldEntry && block.End == coldEntry + 0x04) {
        sawColdBlock = true;
        coldBranchesToOwnerJoin =
            block.Successors.size() == 1 &&
            block.Successors.front() == ownerJoin;
      }
    }
  }

  auto seed = state.functionSeeds().find(coldEntry);
  const notdec::bin2llvm::NativeInstruction *normalizedTail =
      state.instructionAt(coldEntry);

  bool ok = true;
  ok &= expectTrue(state.functionAt(coldEntry) == nullptr,
                   "eh-frame tail-back block stayed a function");
  ok &= expectTrue(seed != state.functionSeeds().end() && !seed->second.IsEntry,
                   "tail-back eh-frame seed stayed an entry");
  ok &= expectTrue(sawColdBlock, "tail-back cold block was not folded");
  ok &= expectTrue(coldBranchesToOwnerJoin,
                   "tail-back cold block did not branch to owner join");
  ok &= expectTrue(normalizedTail != nullptr &&
                       normalizedTail->DirectFlowTargets.size() == 1 &&
                       normalizedTail->DirectFlowTargets.front() == ownerJoin &&
                       normalizedTail->TailFlowTargets.empty(),
                   "tail-back branch still carries tail-flow metadata");
  return ok;
}

bool testFlowNormalizerMovesNonCfgTargetToTail(const char *argv0) {
  auto binary = parseSelfBinary(argv0);
  if (!binary) {
    return false;
  }

  notdec::bin2llvm::NativeProgramState state(*binary);
  std::optional<uint64_t> base = firstExecutableAddress(state);
  if (!base) {
    std::cerr << "test binary has no executable range\n";
    return false;
  }

  uint64_t entry = *base;
  uint64_t localFallthrough = entry + 0x10;
  uint64_t externalTarget = entry + 0x80;

  notdec::bin2llvm::NativeFunction function;
  function.Entry = entry;
  function.RangeStart = entry;
  function.RangeEnd = entry + 0x20;
  function.Source = "native-analysis-facts-test";
  function.Blocks.push_back({entry, entry + 0x06, {localFallthrough}});
  function.Blocks.push_back({localFallthrough, localFallthrough + 0x02, {}});
  if (!state.addFunction(std::move(function))) {
    std::cerr << "failed to add test function\n";
    return false;
  }

  auto branch = makeInstruction(
      entry, 0x06,
      notdec::bin2llvm::NativeInstructionFlowKind::ConditionalBranch);
  branch.DirectFlowTargets.push_back(externalTarget);
  branch.Fallthrough = localFallthrough;
  state.addInstruction(std::move(branch));
  state.addInstruction(makeInstruction(
      localFallthrough, 0x02,
      notdec::bin2llvm::NativeInstructionFlowKind::Return));

  notdec::bin2llvm::NativeAnalysisManager manager;
  manager.addAnalyzer(notdec::bin2llvm::createFlowFactNormalizer());
  manager.run(state);

  const notdec::bin2llvm::NativeInstruction *normalized =
      state.instructionAt(entry);
  bool ok = true;
  ok &= expectTrue(normalized != nullptr, "normalized branch missing");
  if (normalized != nullptr) {
    ok &= expectTrue(normalized->DirectFlowTargets.empty(),
                     "non-CFG branch target stayed direct");
    ok &= expectTrue(normalized->TailFlowTargets.size() == 1 &&
                         normalized->TailFlowTargets.front() == externalTarget,
                     "non-CFG branch target was not marked tail");
  }
  return ok;
}

bool testFlowNormalizerClassifiesFinalIndirectBranchTailExit(
    const char *argv0) {
  auto binary = parseSelfBinary(argv0);
  if (!binary) {
    return false;
  }

  notdec::bin2llvm::NativeProgramState state(*binary);
  std::optional<uint64_t> base = firstExecutableAddress(state);
  if (!base) {
    std::cerr << "test binary has no executable range\n";
    return false;
  }

  uint64_t entry = *base + 0x40;
  uint64_t branchAddress = entry + 0x08;

  notdec::bin2llvm::NativeFunction function;
  function.Entry = entry;
  function.RangeStart = entry;
  function.RangeEnd = branchAddress + 0x02;
  function.Source = "native-analysis-facts-test";
  function.Blocks.push_back({entry, function.RangeEnd, {}});
  if (!state.addFunction(std::move(function))) {
    std::cerr << "failed to add final indirect branch function\n";
    return false;
  }

  state.addInstruction(makeInstruction(
      entry, 0x08, notdec::bin2llvm::NativeInstructionFlowKind::None));
  state.addInstruction(makeInstruction(
      branchAddress, 0x02,
      notdec::bin2llvm::NativeInstructionFlowKind::IndirectBranch));

  notdec::bin2llvm::NativeUnresolvedFlow flow;
  flow.Address = branchAddress;
  flow.Kind = notdec::bin2llvm::NativeUnresolvedFlowKind::IndirectBranch;
  flow.Source = "native-analysis-facts-test";
  state.addUnresolvedFlow(std::move(flow));

  notdec::bin2llvm::NativeAnalysisManager manager;
  manager.addAnalyzer(notdec::bin2llvm::createFlowFactNormalizer());
  manager.run(state);

  bool sawTailExit = false;
  bool sawPlainIndirectBranch = false;
  for (const notdec::bin2llvm::NativeUnresolvedFlow &candidate :
       state.unresolvedFlows()) {
    if (candidate.Address != branchAddress) {
      continue;
    }
    sawTailExit |=
        candidate.Kind ==
        notdec::bin2llvm::NativeUnresolvedFlowKind::IndirectTailBranch;
    sawPlainIndirectBranch |=
        candidate.Kind ==
        notdec::bin2llvm::NativeUnresolvedFlowKind::IndirectBranch;
  }

  bool ok = true;
  ok &= expectTrue(sawTailExit,
                   "final indirect branch was not classified as tail exit");
  ok &= expectTrue(!sawPlainIndirectBranch,
                   "final indirect branch kept plain unresolved kind");
  return ok;
}

bool testFlowNormalizerKeepsMiddleIndirectBranchUnresolved(const char *argv0) {
  auto binary = parseSelfBinary(argv0);
  if (!binary) {
    return false;
  }

  notdec::bin2llvm::NativeProgramState state(*binary);
  std::optional<uint64_t> base = firstExecutableAddress(state);
  if (!base) {
    std::cerr << "test binary has no executable range\n";
    return false;
  }

  uint64_t entry = *base + 0x60;
  uint64_t branchAddress = entry + 0x08;
  uint64_t afterBranch = entry + 0x20;

  notdec::bin2llvm::NativeFunction function;
  function.Entry = entry;
  function.RangeStart = entry;
  function.RangeEnd = afterBranch + 0x02;
  function.Source = "native-analysis-facts-test";
  function.Blocks.push_back({entry, branchAddress + 0x02, {}});
  function.Blocks.push_back({afterBranch, afterBranch + 0x02, {}});
  if (!state.addFunction(std::move(function))) {
    std::cerr << "failed to add middle indirect branch function\n";
    return false;
  }

  state.addInstruction(makeInstruction(
      entry, 0x08, notdec::bin2llvm::NativeInstructionFlowKind::None));
  state.addInstruction(makeInstruction(
      branchAddress, 0x02,
      notdec::bin2llvm::NativeInstructionFlowKind::IndirectBranch));
  state.addInstruction(makeInstruction(
      afterBranch, 0x02,
      notdec::bin2llvm::NativeInstructionFlowKind::Return));

  notdec::bin2llvm::NativeUnresolvedFlow flow;
  flow.Address = branchAddress;
  flow.Kind = notdec::bin2llvm::NativeUnresolvedFlowKind::IndirectBranch;
  flow.Source = "native-analysis-facts-test";
  state.addUnresolvedFlow(std::move(flow));

  notdec::bin2llvm::NativeAnalysisManager manager;
  manager.addAnalyzer(notdec::bin2llvm::createFlowFactNormalizer());
  manager.run(state);

  bool sawPlainIndirectBranch = false;
  bool sawTailExit = false;
  for (const notdec::bin2llvm::NativeUnresolvedFlow &candidate :
       state.unresolvedFlows()) {
    if (candidate.Address != branchAddress) {
      continue;
    }
    sawPlainIndirectBranch |=
        candidate.Kind ==
        notdec::bin2llvm::NativeUnresolvedFlowKind::IndirectBranch;
    sawTailExit |=
        candidate.Kind ==
        notdec::bin2llvm::NativeUnresolvedFlowKind::IndirectTailBranch;
  }

  bool ok = true;
  ok &= expectTrue(sawPlainIndirectBranch,
                   "middle indirect branch lost unresolved kind");
  ok &= expectTrue(!sawTailExit,
                   "middle indirect branch was classified as tail exit");
  return ok;
}

bool testFlowNormalizerFillsDecodedBlockHole(const char *argv0) {
  auto binary = parseSelfBinary(argv0);
  if (!binary) {
    return false;
  }

  notdec::bin2llvm::NativeProgramState state(*binary);
  std::optional<uint64_t> base = firstExecutableAddress(state);
  if (!base) {
    std::cerr << "test binary has no executable range\n";
    return false;
  }

  uint64_t entry = *base + 0x30;
  uint64_t hole = entry + 0x02;
  uint64_t existingTarget = entry + 0x07;

  notdec::bin2llvm::NativeFunction function;
  function.Entry = entry;
  function.RangeStart = entry;
  function.RangeEnd = entry + 0x20;
  function.Source = "native-analysis-facts-test";
  function.Blocks.push_back({entry, hole, {}});
  function.Blocks.push_back({existingTarget, existingTarget + 0x02, {}});
  if (!state.addFunction(std::move(function))) {
    std::cerr << "failed to add test function with hole\n";
    return false;
  }

  auto first = makeInstruction(
      entry, 0x02, notdec::bin2llvm::NativeInstructionFlowKind::None);
  first.Fallthrough = hole;
  state.addInstruction(std::move(first));

  auto holeBody = makeInstruction(
      hole, 0x03, notdec::bin2llvm::NativeInstructionFlowKind::None);
  holeBody.Fallthrough = hole + 0x03;
  state.addInstruction(std::move(holeBody));

  auto holeTerminator = makeInstruction(
      hole + 0x03, 0x02,
      notdec::bin2llvm::NativeInstructionFlowKind::UnconditionalBranch);
  holeTerminator.DirectFlowTargets.push_back(existingTarget);
  state.addInstruction(std::move(holeTerminator));

  state.addInstruction(makeInstruction(
      existingTarget, 0x02,
      notdec::bin2llvm::NativeInstructionFlowKind::Return));

  notdec::bin2llvm::NativeAnalysisManager manager;
  manager.addAnalyzer(notdec::bin2llvm::createFlowFactNormalizer());
  manager.run(state);

  const notdec::bin2llvm::NativeFunction *normalized = state.functionAt(entry);
  bool sawHoleBlock = false;
  if (normalized != nullptr) {
    for (const notdec::bin2llvm::NativeBasicBlock &block :
         normalized->Blocks) {
      if (block.Start == hole && block.End == existingTarget &&
          block.Successors.size() == 1 &&
          block.Successors.front() == existingTarget) {
        sawHoleBlock = true;
      }
    }
  }
  return expectTrue(sawHoleBlock, "decoded instruction hole was not blocked");
}

bool testFlowNormalizerDoesNotJoinMissingBlocksWithoutFallthrough(
    const char *argv0) {
  auto binary = parseSelfBinary(argv0);
  if (!binary) {
    return false;
  }

  notdec::bin2llvm::NativeProgramState state(*binary);
  std::optional<uint64_t> base = firstExecutableAddress(state);
  if (!base) {
    std::cerr << "test binary has no executable range\n";
    return false;
  }

  uint64_t entry = *base + 0x60;
  uint64_t hole = entry + 0x02;
  uint64_t target = entry + 0x10;

  notdec::bin2llvm::NativeFunction function;
  function.Entry = entry;
  function.RangeStart = entry;
  function.RangeEnd = entry + 0x20;
  function.Source = "native-analysis-facts-test";
  function.Blocks.push_back({entry, hole, {}});
  function.Blocks.push_back({target, target + 0x02, {}});
  if (!state.addFunction(std::move(function))) {
    std::cerr << "failed to add test function with disconnected hole\n";
    return false;
  }

  auto first = makeInstruction(
      entry, 0x02, notdec::bin2llvm::NativeInstructionFlowKind::None);
  first.Fallthrough = hole;
  state.addInstruction(std::move(first));

  auto disconnected = makeInstruction(
      hole, 0x02, notdec::bin2llvm::NativeInstructionFlowKind::None);
  disconnected.Fallthrough = target;
  state.addInstruction(std::move(disconnected));
  state.addInstruction(makeInstruction(
      hole + 0x02, 0x02,
      notdec::bin2llvm::NativeInstructionFlowKind::Return));
  state.addInstruction(makeInstruction(
      target, 0x02, notdec::bin2llvm::NativeInstructionFlowKind::Return));

  notdec::bin2llvm::NativeAnalysisManager manager;
  manager.addAnalyzer(notdec::bin2llvm::createFlowFactNormalizer());
  manager.run(state);

  const notdec::bin2llvm::NativeFunction *normalized = state.functionAt(entry);
  bool sawShortHoleBlock = false;
  bool sawJoinedHoleBlock = false;
  if (normalized != nullptr) {
    for (const notdec::bin2llvm::NativeBasicBlock &block :
         normalized->Blocks) {
      if (block.Start == hole && block.End == hole + 0x02) {
        sawShortHoleBlock = true;
      }
      if (block.Start == hole && block.End > hole + 0x02) {
        sawJoinedHoleBlock = true;
      }
    }
  }

  bool ok = true;
  ok &= expectTrue(sawShortHoleBlock,
                   "missing block without fallthrough was not split");
  ok &= expectTrue(!sawJoinedHoleBlock,
                   "missing block was joined by address adjacency");
  return ok;
}

bool testBasicBlockSuccessorsRequireBlockStarts(const char *argv0) {
  auto binary = parseSelfBinary(argv0);
  if (!binary) {
    return false;
  }

  notdec::bin2llvm::NativeProgramState state(*binary);
  std::optional<uint64_t> base = firstExecutableAddress(state);
  if (!base) {
    std::cerr << "test binary has no executable range\n";
    return false;
  }

  uint64_t entry = *base + 0x90;
  uint64_t successor = entry + 0x10;
  uint64_t middleOfSuccessor = successor + 0x01;

  notdec::bin2llvm::NativeFunction function;
  function.Entry = entry;
  function.RangeStart = entry;
  function.RangeEnd = entry + 0x30;
  function.Source = "native-analysis-facts-test";
  function.Blocks.push_back({entry, entry + 0x02, {}});
  function.Blocks.push_back({successor, successor + 0x04, {}});
  if (!state.addFunction(std::move(function))) {
    std::cerr << "failed to add test function for successor validation\n";
    return false;
  }

  bool accepted =
      state.addBasicBlockSuccessors(entry, entry, {middleOfSuccessor});
  const notdec::bin2llvm::NativeFunction *normalized = state.functionAt(entry);
  bool successorWasAdded = false;
  if (normalized != nullptr) {
    for (const notdec::bin2llvm::NativeBasicBlock &block :
         normalized->Blocks) {
      if (block.Start == entry) {
        successorWasAdded = !block.Successors.empty();
      }
    }
  }

  bool ok = true;
  ok &= expectTrue(!accepted,
                   "non-block-start successor was accepted");
  ok &= expectTrue(!successorWasAdded,
                   "non-block-start successor was added");
  return ok;
}

bool testFlowNormalizerRemovesInvalidBlockSuccessors(const char *argv0) {
  auto binary = parseSelfBinary(argv0);
  if (!binary) {
    return false;
  }

  notdec::bin2llvm::NativeProgramState state(*binary);
  std::optional<uint64_t> base = firstExecutableAddress(state);
  if (!base) {
    std::cerr << "test binary has no executable range\n";
    return false;
  }

  uint64_t entry = *base + 0xc0;
  uint64_t invalidTarget = entry + 0x08;

  notdec::bin2llvm::NativeFunction function;
  function.Entry = entry;
  function.RangeStart = entry;
  function.RangeEnd = entry + 0x20;
  function.Source = "native-analysis-facts-test";
  function.Blocks.push_back({entry, entry + 0x02, {invalidTarget}});
  if (!state.addFunction(std::move(function))) {
    std::cerr << "failed to add test function with invalid successor\n";
    return false;
  }

  auto branch = makeInstruction(
      entry, 0x02,
      notdec::bin2llvm::NativeInstructionFlowKind::UnconditionalBranch);
  branch.DirectFlowTargets.push_back(invalidTarget);
  state.addInstruction(std::move(branch));

  notdec::bin2llvm::NativeAnalysisManager manager;
  manager.addAnalyzer(notdec::bin2llvm::createFlowFactNormalizer());
  manager.run(state);

  const notdec::bin2llvm::NativeFunction *normalized = state.functionAt(entry);
  bool successorWasRemoved = false;
  if (normalized != nullptr) {
    for (const notdec::bin2llvm::NativeBasicBlock &block :
         normalized->Blocks) {
      if (block.Start == entry) {
        successorWasRemoved = block.Successors.empty();
      }
    }
  }

  const notdec::bin2llvm::NativeInstruction *normalizedBranch =
      state.instructionAt(entry);
  bool targetWasMovedToTail = normalizedBranch != nullptr &&
                              normalizedBranch->DirectFlowTargets.empty() &&
                              normalizedBranch->TailFlowTargets.size() == 1 &&
                              normalizedBranch->TailFlowTargets.front() ==
                                  invalidTarget;

  bool ok = true;
  ok &= expectTrue(successorWasRemoved,
                   "invalid block successor was not removed");
  ok &= expectTrue(targetWasMovedToTail,
                   "invalid direct target was not marked as tail");
  return ok;
}

bool testFlowNormalizerSplitsDirectTargetInsideBlock(const char *argv0) {
  auto binary = parseSelfBinary(argv0);
  if (!binary) {
    return false;
  }

  notdec::bin2llvm::NativeProgramState state(*binary);
  std::optional<uint64_t> base = firstExecutableAddress(state);
  if (!base) {
    std::cerr << "test binary has no executable range\n";
    return false;
  }

  uint64_t entry = *base + 0xf0;
  uint64_t target = entry + 0x02;

  notdec::bin2llvm::NativeFunction function;
  function.Entry = entry;
  function.RangeStart = entry;
  function.RangeEnd = entry + 0x20;
  function.Source = "native-analysis-facts-test";
  function.Blocks.push_back({entry, target + 0x02, {target}});
  if (!state.addFunction(std::move(function))) {
    std::cerr << "failed to add test function with mid-block target\n";
    return false;
  }

  auto branch = makeInstruction(
      entry, 0x02,
      notdec::bin2llvm::NativeInstructionFlowKind::UnconditionalBranch);
  branch.DirectFlowTargets.push_back(target);
  state.addInstruction(std::move(branch));
  state.addInstruction(makeInstruction(
      target, 0x02, notdec::bin2llvm::NativeInstructionFlowKind::Return));

  notdec::bin2llvm::NativeAnalysisManager manager;
  manager.addAnalyzer(notdec::bin2llvm::createFlowFactNormalizer());
  manager.run(state);

  const notdec::bin2llvm::NativeFunction *normalized = state.functionAt(entry);
  bool sawSourceBlock = false;
  bool sawTargetBlock = false;
  if (normalized != nullptr) {
    for (const notdec::bin2llvm::NativeBasicBlock &block :
         normalized->Blocks) {
      if (block.Start == entry && block.End == target &&
          block.Successors.size() == 1 && block.Successors.front() == target) {
        sawSourceBlock = true;
      }
      if (block.Start == target && block.End == target + 0x02) {
        sawTargetBlock = true;
      }
    }
  }

  const notdec::bin2llvm::NativeInstruction *normalizedBranch =
      state.instructionAt(entry);
  bool directTargetStayedCfg =
      normalizedBranch != nullptr &&
      normalizedBranch->DirectFlowTargets.size() == 1 &&
      normalizedBranch->DirectFlowTargets.front() == target &&
      normalizedBranch->TailFlowTargets.empty();

  bool ok = true;
  ok &= expectTrue(sawSourceBlock,
                   "source block was not split at direct target");
  ok &= expectTrue(sawTargetBlock, "direct target block was not created");
  ok &= expectTrue(directTargetStayedCfg,
                   "direct target was incorrectly marked as tail");
  return ok;
}

bool testFlowNormalizerSplitsFallthroughInsideBlock(const char *argv0) {
  auto binary = parseSelfBinary(argv0);
  if (!binary) {
    return false;
  }

  notdec::bin2llvm::NativeProgramState state(*binary);
  std::optional<uint64_t> base = firstExecutableAddress(state);
  if (!base) {
    std::cerr << "test binary has no executable range\n";
    return false;
  }

  uint64_t entry = *base + 0x130;
  uint64_t fallthrough = entry + 0x02;
  uint64_t taken = entry + 0x10;

  notdec::bin2llvm::NativeFunction function;
  function.Entry = entry;
  function.RangeStart = entry;
  function.RangeEnd = entry + 0x30;
  function.Source = "native-analysis-facts-test";
  function.Blocks.push_back({entry, fallthrough + 0x02, {taken}});
  function.Blocks.push_back({taken, taken + 0x02, {}});
  if (!state.addFunction(std::move(function))) {
    std::cerr << "failed to add test function with mid-block fallthrough\n";
    return false;
  }

  auto branch = makeInstruction(
      entry, 0x02,
      notdec::bin2llvm::NativeInstructionFlowKind::ConditionalBranch);
  branch.DirectFlowTargets.push_back(taken);
  branch.Fallthrough = fallthrough;
  state.addInstruction(std::move(branch));
  state.addInstruction(makeInstruction(
      fallthrough, 0x02, notdec::bin2llvm::NativeInstructionFlowKind::Return));
  state.addInstruction(makeInstruction(
      taken, 0x02, notdec::bin2llvm::NativeInstructionFlowKind::Return));

  notdec::bin2llvm::NativeAnalysisManager manager;
  manager.addAnalyzer(notdec::bin2llvm::createFlowFactNormalizer());
  manager.run(state);

  const notdec::bin2llvm::NativeFunction *normalized = state.functionAt(entry);
  bool sawSourceBlock = false;
  bool sawFallthroughBlock = false;
  if (normalized != nullptr) {
    for (const notdec::bin2llvm::NativeBasicBlock &block :
         normalized->Blocks) {
      if (block.Start == entry && block.End == fallthrough &&
          block.Successors.size() == 2) {
        bool hasTaken =
            std::find(block.Successors.begin(), block.Successors.end(),
                      taken) != block.Successors.end();
        bool hasFallthrough =
            std::find(block.Successors.begin(), block.Successors.end(),
                      fallthrough) != block.Successors.end();
        sawSourceBlock = hasTaken && hasFallthrough;
      }
      if (block.Start == fallthrough &&
          block.End == fallthrough + 0x02) {
        sawFallthroughBlock = true;
      }
    }
  }

  bool ok = true;
  ok &= expectTrue(sawSourceBlock,
                   "source block did not keep taken and fallthrough edges");
  ok &= expectTrue(sawFallthroughBlock,
                   "fallthrough target block was not created");
  return ok;
}

bool testFlowNormalizerImportsDecodedColdDirectTarget(const char *argv0) {
  auto binary = parseSelfBinary(argv0);
  if (!binary) {
    return false;
  }

  notdec::bin2llvm::NativeProgramState state(*binary);
  std::optional<uint64_t> base = firstExecutableAddress(state);
  if (!base) {
    std::cerr << "test binary has no executable range\n";
    return false;
  }

  uint64_t coldTarget = *base + 0x170;
  uint64_t entry = coldTarget + 0x40;
  uint64_t coldJoin = entry + 0x08;

  notdec::bin2llvm::NativeFunction function;
  function.Entry = entry;
  function.RangeStart = entry;
  function.RangeEnd = entry + 0x20;
  function.Source = "native-analysis-facts-test";
  function.Blocks.push_back({entry, entry + 0x02, {coldTarget}});
  function.Blocks.push_back({coldJoin, coldJoin + 0x02, {}});
  if (!state.addFunction(std::move(function))) {
    std::cerr << "failed to add test function with decoded cold target\n";
    return false;
  }

  auto branch = makeInstruction(
      entry, 0x02,
      notdec::bin2llvm::NativeInstructionFlowKind::UnconditionalBranch);
  branch.DirectFlowTargets.push_back(coldTarget);
  state.addInstruction(std::move(branch));

  auto coldBody = makeInstruction(
      coldTarget, 0x02, notdec::bin2llvm::NativeInstructionFlowKind::None);
  coldBody.Fallthrough = coldTarget + 0x02;
  state.addInstruction(std::move(coldBody));

  auto coldTerminator = makeInstruction(
      coldTarget + 0x02, 0x02,
      notdec::bin2llvm::NativeInstructionFlowKind::UnconditionalBranch);
  coldTerminator.DirectFlowTargets.push_back(coldJoin);
  state.addInstruction(std::move(coldTerminator));

  state.addInstruction(makeInstruction(
      coldJoin, 0x02, notdec::bin2llvm::NativeInstructionFlowKind::Return));

  notdec::bin2llvm::NativeAnalysisManager manager;
  manager.addAnalyzer(notdec::bin2llvm::createFlowFactNormalizer());
  manager.run(state);

  const notdec::bin2llvm::NativeFunction *normalized = state.functionAt(entry);
  bool sawColdBlock = false;
  bool sawEntrySuccessor = false;
  bool sawColdSuccessor = false;
  if (normalized != nullptr) {
    for (const notdec::bin2llvm::NativeBasicBlock &block :
         normalized->Blocks) {
      if (block.Start == entry && block.Successors.size() == 1 &&
          block.Successors.front() == coldTarget) {
        sawEntrySuccessor = true;
      }
      if (block.Start == coldTarget && block.End == coldTarget + 0x04) {
        sawColdBlock = true;
        sawColdSuccessor = block.Successors.size() == 1 &&
                           block.Successors.front() == coldJoin;
      }
    }
  }

  bool ok = true;
  ok &= expectTrue(sawColdBlock, "decoded cold direct target was not imported");
  ok &= expectTrue(sawEntrySuccessor,
                   "entry did not keep imported cold target successor");
  ok &= expectTrue(sawColdSuccessor,
                   "imported cold target did not keep local successor");
  return ok;
}

bool testFlowNormalizerKeepsTrapTerminal(const char *argv0) {
  auto binary = parseSelfBinary(argv0);
  if (!binary) {
    return false;
  }

  notdec::bin2llvm::NativeProgramState state(*binary);
  std::optional<uint64_t> base = firstExecutableAddress(state);
  if (!base) {
    std::cerr << "test binary has no executable range\n";
    return false;
  }

  uint64_t entry = *base + 0x180;
  uint64_t afterTrap = entry + 0x02;

  notdec::bin2llvm::NativeFunction function;
  function.Entry = entry;
  function.RangeStart = entry;
  function.RangeEnd = entry + 0x20;
  function.Source = "native-analysis-facts-test";
  function.Blocks.push_back({entry, afterTrap, {}});
  function.Blocks.push_back({afterTrap, afterTrap + 0x02, {}});
  if (!state.addFunction(std::move(function))) {
    std::cerr << "failed to add test function with trap block\n";
    return false;
  }

  state.addInstruction(makeInstruction(
      entry, 0x02, notdec::bin2llvm::NativeInstructionFlowKind::Trap));
  state.addInstruction(makeInstruction(
      afterTrap, 0x02, notdec::bin2llvm::NativeInstructionFlowKind::Return));

  notdec::bin2llvm::NativeAnalysisManager manager;
  manager.addAnalyzer(notdec::bin2llvm::createFlowFactNormalizer());
  manager.run(state);

  const notdec::bin2llvm::NativeFunction *normalized = state.functionAt(entry);
  bool trapHasNoSuccessor = false;
  if (normalized != nullptr) {
    for (const notdec::bin2llvm::NativeBasicBlock &block :
         normalized->Blocks) {
      if (block.Start == entry && block.End == afterTrap &&
          block.Successors.empty()) {
        trapHasNoSuccessor = true;
      }
    }
  }

  return expectTrue(trapHasNoSuccessor,
                    "trap block incorrectly gained a successor");
}

// Mirrors EhFrameReader::parseFde: an eh-frame seed whose recorded range is
// the FDE interval [start, end).
void addEhFrameFdeSeed(notdec::bin2llvm::NativeProgramState &state,
                       uint64_t start, uint64_t end) {
  state.addFunctionSeed(start, 0, "", "eh-frame",
                        notdec::bin2llvm::NativeFunctionConfidence::High);
  state.addFunctionRange(start, start, end, "eh-frame");
}

bool addGtirbMergedFunction(notdec::bin2llvm::NativeProgramState &state,
                            uint64_t entry,
                            std::vector<notdec::bin2llvm::NativeBasicBlock>
                                blocks) {
  uint64_t rangeStart = std::numeric_limits<uint64_t>::max();
  uint64_t rangeEnd = 0;
  for (const notdec::bin2llvm::NativeBasicBlock &block : blocks) {
    rangeStart = std::min(rangeStart, block.Start);
    rangeEnd = std::max(rangeEnd, block.End);
  }
  state.addFunctionSeed(entry, rangeEnd - rangeStart, "merged",
                        "gtirb-ddisasm",
                        notdec::bin2llvm::NativeFunctionConfidence::High);
  notdec::bin2llvm::NativeFunction function;
  function.Entry = entry;
  function.RangeStart = rangeStart;
  function.RangeEnd = rangeEnd;
  function.Name = "merged";
  function.Blocks = std::move(blocks);
  function.Source = "gtirb-ddisasm";
  return state.addFunction(std::move(function));
}

bool testEhFrameTailSplitSplitsMergedGtirbFunction(const char *argv0) {
  auto binary = parseSelfBinary(argv0);
  if (!binary) {
    return false;
  }

  notdec::bin2llvm::NativeProgramState state(*binary);
  std::optional<uint64_t> base = firstExecutableAddress(state);
  if (!base) {
    std::cerr << "test binary has no executable range\n";
    return false;
  }

  // Mirror O2/dir filemodestring: GTIRB merged the FDE [0xf600, 0xf773)
  // into the tail-jumping owner at 0xf780 (FDE [0xf780, 0xf788)), whose
  // block at 0xf600 is reached by `jmp`.  Offsets are relative to the test
  // binary's executable range instead of absolute addresses.
  const uint64_t target = *base + 0x600;
  const uint64_t targetFdeEnd = *base + 0x773;
  const uint64_t entry = *base + 0x780;
  const uint64_t entryFdeEnd = entry + 0x08;

  addEhFrameFdeSeed(state, target, targetFdeEnd);
  addEhFrameFdeSeed(state, entry, entryFdeEnd);

  // Blocks deliberately unordered; the split pieces must be address-sorted.
  std::vector<notdec::bin2llvm::NativeBasicBlock> blocks;
  blocks.push_back({target + 0xf0, targetFdeEnd, {}});
  blocks.push_back({entry, entry + 0x04, {target}});
  blocks.push_back({target, target + 0xf0, {target + 0xf0}});
  blocks.push_back({entry + 0x04, entryFdeEnd, {}});
  if (!addGtirbMergedFunction(state, entry, std::move(blocks))) {
    std::cerr << "failed to add merged gtirb function\n";
    return false;
  }

  notdec::bin2llvm::NativeAnalysisManager manager;
  manager.addAnalyzer(notdec::bin2llvm::createEhFrameFdeTailSplitAnalyzer());
  manager.run(state);

  const notdec::bin2llvm::NativeFunction *owner = state.functionAt(entry);
  const notdec::bin2llvm::NativeFunction *split = state.functionAt(target);

  bool ownerOk = owner != nullptr && owner->Blocks.size() == 2 &&
                 owner->RangeStart == entry &&
                 owner->RangeEnd == entryFdeEnd &&
                 owner->Blocks[0].Start == entry &&
                 owner->Blocks[1].Start == entry + 0x04;
  // The tail-jump successor into the split-off FDE is no longer local.
  bool ownerSuccessorPruned =
      ownerOk &&
      std::find(owner->Blocks[0].Successors.begin(),
                owner->Blocks[0].Successors.end(),
                target) == owner->Blocks[0].Successors.end();

  bool splitOk = split != nullptr && split->Entry == target &&
                 split->RangeStart == target &&
                 split->RangeEnd == targetFdeEnd &&
                 split->Blocks.size() == 2 &&
                 split->Blocks[0].Start == target &&
                 split->Blocks[1].Start == target + 0xf0 &&
                 split->Blocks[0].Successors.size() == 1 &&
                 split->Blocks[0].Successors.front() == target + 0xf0 &&
                 split->Source == "gtirb-ehframe-tail-split";

  auto splitSeed = state.functionSeeds().find(target);
  bool seedOk = splitSeed != state.functionSeeds().end() &&
                std::find(splitSeed->second.Sources.begin(),
                          splitSeed->second.Sources.end(),
                          "gtirb-ehframe-tail-split") !=
                    splitSeed->second.Sources.end();

  size_t totalBlocks = 0;
  for (const auto &[candidateEntry, function] : state.functions()) {
    (void)candidateEntry;
    totalBlocks += function.Blocks.size();
  }

  bool ok = true;
  ok &= expectTrue(ownerOk, "merged owner was not reduced to its own FDE");
  ok &= expectTrue(ownerSuccessorPruned,
                   "owner kept a successor into the split-off FDE");
  ok &= expectTrue(splitOk, "split-off FDE was not created as a function");
  ok &= expectTrue(seedOk, "split-off entry lacks the tail-split seed source");
  ok &= expectTrue(totalBlocks == 4, "split did not preserve all blocks");

  // The split must survive FlowFactNormalizer: a tail jmp is recorded as a
  // gtirb flow xref (as importCfgEdges emits for cross-function branches),
  // which the normalizer would otherwise fold back for a plain
  // gtirb-ddisasm cold fragment.
  notdec::bin2llvm::NativeXref xref;
  xref.From = entry;
  xref.To = target;
  xref.Kind = notdec::bin2llvm::NativeXrefKind::Flow;
  xref.Source = "gtirb-ddisasm-flow";
  state.addXref(std::move(xref));
  auto tailJump = makeInstruction(
      entry, 0x04,
      notdec::bin2llvm::NativeInstructionFlowKind::UnconditionalBranch);
  tailJump.DirectFlowTargets.push_back(target);
  state.addInstruction(std::move(tailJump));

  notdec::bin2llvm::NativeAnalysisManager normalizer;
  normalizer.addAnalyzer(notdec::bin2llvm::createFlowFactNormalizer());
  normalizer.run(state);

  ok &= expectTrue(state.functionAt(target) != nullptr,
                   "split-off FDE was folded back by the flow normalizer");
  const notdec::bin2llvm::NativeFunction *ownerAfter = state.functionAt(entry);
  ok &= expectTrue(ownerAfter != nullptr && ownerAfter->Blocks.size() == 2,
                   "owner changed after flow normalization");
  return ok;
}

bool testEhFrameTailSplitKeepsSingleFdeFunctionWhole(const char *argv0) {
  auto binary = parseSelfBinary(argv0);
  if (!binary) {
    return false;
  }

  notdec::bin2llvm::NativeProgramState state(*binary);
  std::optional<uint64_t> base = firstExecutableAddress(state);
  if (!base) {
    std::cerr << "test binary has no executable range\n";
    return false;
  }

  const uint64_t entry = *base + 0x200;
  addEhFrameFdeSeed(state, entry, entry + 0x20);

  std::vector<notdec::bin2llvm::NativeBasicBlock> blocks;
  blocks.push_back({entry, entry + 0x08, {entry + 0x08}});
  blocks.push_back({entry + 0x08, entry + 0x10, {}});
  blocks.push_back({entry + 0x10, entry + 0x20, {}});
  if (!addGtirbMergedFunction(state, entry, std::move(blocks))) {
    std::cerr << "failed to add single-FDE gtirb function\n";
    return false;
  }

  notdec::bin2llvm::NativeAnalysisManager manager;
  manager.addAnalyzer(notdec::bin2llvm::createEhFrameFdeTailSplitAnalyzer());
  manager.run(state);

  const notdec::bin2llvm::NativeFunction *function = state.functionAt(entry);
  bool ok = true;
  ok &= expectTrue(state.functions().size() == 1,
                   "single-FDE function was split apart");
  ok &= expectTrue(function != nullptr && function->Blocks.size() == 3 &&
                       function->RangeStart == entry &&
                       function->RangeEnd == entry + 0x20,
                   "single-FDE function blocks changed");
  return ok;
}

bool testEhFrameTailSplitSkipsFdeStartInsideBlock(const char *argv0) {
  auto binary = parseSelfBinary(argv0);
  if (!binary) {
    return false;
  }

  notdec::bin2llvm::NativeProgramState state(*binary);
  std::optional<uint64_t> base = firstExecutableAddress(state);
  if (!base) {
    std::cerr << "test binary has no executable range\n";
    return false;
  }

  const uint64_t entry = *base + 0x780;
  const uint64_t wideBlock = *base + 0x600;
  const uint64_t fdeStart = *base + 0x650;
  const uint64_t fdeEnd = *base + 0x700;
  addEhFrameFdeSeed(state, entry, entry + 0x08);
  addEhFrameFdeSeed(state, fdeStart, fdeEnd);

  // fdeStart falls strictly inside the wide block, so it is not a block
  // boundary and must not split the block or the function.
  std::vector<notdec::bin2llvm::NativeBasicBlock> blocks;
  blocks.push_back({entry, entry + 0x08, {wideBlock}});
  blocks.push_back({wideBlock, fdeEnd, {}});
  if (!addGtirbMergedFunction(state, entry, std::move(blocks))) {
    std::cerr << "failed to add gtirb function with spanning block\n";
    return false;
  }

  notdec::bin2llvm::NativeAnalysisManager manager;
  manager.addAnalyzer(notdec::bin2llvm::createEhFrameFdeTailSplitAnalyzer());
  manager.run(state);

  const notdec::bin2llvm::NativeFunction *function = state.functionAt(entry);
  bool ok = true;
  ok &= expectTrue(state.functions().size() == 1,
                   "function with mid-block FDE start was split");
  ok &= expectTrue(state.functionAt(fdeStart) == nullptr,
                   "mid-block FDE start became a function");
  ok &= expectTrue(function != nullptr && function->Blocks.size() == 2 &&
                       function->Blocks[0].Start == entry &&
                       function->Blocks[0].Successors.size() == 1 &&
                       function->Blocks[0].Successors.front() == wideBlock &&
                       function->Blocks[1].Start == wideBlock &&
                       function->Blocks[1].End == fdeEnd,
                   "spanning-block function changed");
  return ok;
}

// Real ddisasm layout for O2/dir (0xf780 -> jmp 0xf600) and Os/cat
// (0x499f -> jmp 0x491e): ddisasm emits the wrapper and the tail-jump target
// as separate GTIRB functions, each owning only blocks inside its own FDE
// (plus trailing padding blocks past the FDE end).  After importCfgEdges the
// state is: two gtirb-ddisasm functions, eh-frame seed ranges exactly the
// FDE intervals, and a single gtirb-ddisasm-flow xref from the wrapper's
// entry block (which has no local successors) to the target entry.  The
// merged-function peel cannot fire here (target start is not a block of the
// wrapper and already is a function), so the split must confirm the target
// as a tail-split function without moving any block, and it must then
// survive FlowFactNormalizer instead of being folded back into the wrapper.
bool testEhFrameTailSplitConfirmsIndependentGtirbFdeFunction(const char *argv0) {
  auto binary = parseSelfBinary(argv0);
  if (!binary) {
    return false;
  }

  notdec::bin2llvm::NativeProgramState state(*binary);
  // The window spans target .. owner + 0x10 (0x180 owner offset plus its
  // trailing padding block), and must sit inside .text rather than at a
  // fixed offset from the executable LOAD start, which may still be
  // .plt/runtime glue in GTIRB-enabled builds.
  std::optional<uint64_t> textBase =
      firstNonRuntimeTextAddress(state, 0x190, 0x180);
  if (!textBase) {
    std::cerr << "test binary has no non-runtime .text range\n";
    return false;
  }

  // Keep the 0xf600->0xf780 spacing, anchored at the .text-derived
  // address above so the runtime-glue guard does not classify the target
  // as a runtime function in either GTIRB-on or GTIRB-off builds.
  const uint64_t target = *textBase;
  const uint64_t targetFdeEnd = target + 0x173;
  const uint64_t owner = target + 0x180;
  const uint64_t ownerFdeEnd = owner + 0x08;

  // EhFrameAnalyzer (priority 50) runs before the GTIRB import (55).
  addEhFrameFdeSeed(state, target, targetFdeEnd);
  addEhFrameFdeSeed(state, owner, ownerFdeEnd);

  std::vector<notdec::bin2llvm::NativeBasicBlock> targetBlocks;
  targetBlocks.push_back({target, target + 0x18, {target + 0x18}});
  targetBlocks.push_back({target + 0x18, targetFdeEnd, {}});
  // Trailing padding block past the FDE end, up to the next FDE start,
  // exactly as ddisasm assigns 0xf773..0xf780 to the 0xf600 function.
  targetBlocks.push_back({targetFdeEnd, owner, {}});
  if (!addGtirbMergedFunction(state, target, std::move(targetBlocks))) {
    std::cerr << "failed to add independent gtirb target function\n";
    return false;
  }

  std::vector<notdec::bin2llvm::NativeBasicBlock> ownerBlocks;
  // Unconditional jmp to the non-local target: importCfgEdges leaves no
  // local successor on this block and records a flow xref instead.
  ownerBlocks.push_back({owner, ownerFdeEnd, {}});
  ownerBlocks.push_back({ownerFdeEnd, owner + 0x10, {}});
  if (!addGtirbMergedFunction(state, owner, std::move(ownerBlocks))) {
    std::cerr << "failed to add gtirb wrapper function\n";
    return false;
  }

  notdec::bin2llvm::NativeXref xref;
  xref.From = owner;
  xref.To = target;
  xref.Kind = notdec::bin2llvm::NativeXrefKind::Flow;
  xref.Source = "gtirb-ddisasm-flow";
  state.addXref(std::move(xref));

  notdec::bin2llvm::NativeAnalysisManager manager;
  manager.addAnalyzer(notdec::bin2llvm::createEhFrameFdeTailSplitAnalyzer());
  manager.run(state);

  const notdec::bin2llvm::NativeFunction *split = state.functionAt(target);
  const notdec::bin2llvm::NativeFunction *wrapper = state.functionAt(owner);
  bool splitOk = split != nullptr && split->Entry == target &&
                 split->RangeStart == target && split->RangeEnd == owner &&
                 split->Blocks.size() == 3 &&
                 split->Blocks[0].Start == target &&
                 split->Blocks[1].Start == target + 0x18 &&
                 split->Blocks[2].Start == targetFdeEnd &&
                 split->Blocks[2].End == owner &&
                 split->Source == "gtirb-ehframe-tail-split";
  bool wrapperOk = wrapper != nullptr &&
                   wrapper->Source == "gtirb-ddisasm" &&
                   wrapper->Blocks.size() == 2 &&
                   wrapper->Blocks[0].Start == owner &&
                   wrapper->Blocks[1].Start == ownerFdeEnd;

  auto splitSeed = state.functionSeeds().find(target);
  bool seedOk = splitSeed != state.functionSeeds().end() &&
                splitSeed->second.RangeStart == target &&
                splitSeed->second.RangeEnd == targetFdeEnd &&
                splitSeed->second.RangeSource == "eh-frame" &&
                std::find(splitSeed->second.Sources.begin(),
                          splitSeed->second.Sources.end(),
                          "eh-frame") != splitSeed->second.Sources.end() &&
                std::find(splitSeed->second.Sources.begin(),
                          splitSeed->second.Sources.end(),
                          "gtirb-ehframe-tail-split") !=
                    splitSeed->second.Sources.end();

  size_t totalBlocks = 0;
  for (const auto &[candidateEntry, function] : state.functions()) {
    (void)function;
    totalBlocks += function.Blocks.size();
  }

  bool ok = true;
  ok &= expectTrue(state.functions().size() == 2,
                   "independent FDE functions were not both kept");
  ok &= expectTrue(splitOk,
                   "independent tail-jump target was not confirmed as split");
  ok &= expectTrue(wrapperOk, "tail-jumping wrapper function changed");
  ok &= expectTrue(seedOk, "confirmed target seed lost its eh-frame range");
  ok &= expectTrue(totalBlocks == 5,
                   "confirmation did not preserve all blocks");

  // The confirmed target must survive FlowFactNormalizer: with source
  // gtirb-ddisasm it would be folded back into the wrapper.
  auto tailJump = makeInstruction(
      owner, 0x05,
      notdec::bin2llvm::NativeInstructionFlowKind::UnconditionalBranch);
  tailJump.DirectFlowTargets.push_back(target);
  state.addInstruction(std::move(tailJump));

  notdec::bin2llvm::NativeAnalysisManager normalizer;
  normalizer.addAnalyzer(notdec::bin2llvm::createFlowFactNormalizer());
  normalizer.run(state);

  ok &= expectTrue(state.functionAt(target) != nullptr,
                   "confirmed target was folded back by the flow normalizer");
  const notdec::bin2llvm::NativeFunction *targetAfter =
      state.functionAt(target);
  const notdec::bin2llvm::NativeFunction *wrapperAfter =
      state.functionAt(owner);
  ok &= expectTrue(targetAfter != nullptr && targetAfter->Blocks.size() == 3,
                   "confirmed target changed after flow normalization");
  ok &= expectTrue(wrapperAfter != nullptr && wrapperAfter->Blocks.size() == 2,
                   "wrapper changed after flow normalization");
  return ok;
}

// Guard counterpart: a separate-FDE GTIRB target reached by a conditional
// branch (its source block keeps the local fallthrough successor) is a cold
// fragment, not a tail-jump target.  It must not be confirmed as a split,
// and FlowFactNormalizer must still fold it into its owner.
bool testEhFrameTailSplitDoesNotConfirmConditionalColdTarget(const char *argv0) {
  auto binary = parseSelfBinary(argv0);
  if (!binary) {
    return false;
  }

  notdec::bin2llvm::NativeProgramState state(*binary);
  // Same .text anchoring as the confirmation test above: the window
  // spans target .. owner + 0x08 and must not land in .plt/runtime glue.
  std::optional<uint64_t> textBase =
      firstNonRuntimeTextAddress(state, 0x188, 0x180);
  if (!textBase) {
    std::cerr << "test binary has no non-runtime .text range\n";
    return false;
  }

  const uint64_t target = *textBase;
  const uint64_t targetFdeEnd = target + 0x50;
  const uint64_t owner = target + 0x180;
  const uint64_t ownerFdeEnd = owner + 0x08;

  addEhFrameFdeSeed(state, target, targetFdeEnd);
  addEhFrameFdeSeed(state, owner, ownerFdeEnd);

  std::vector<notdec::bin2llvm::NativeBasicBlock> targetBlocks;
  targetBlocks.push_back({target, targetFdeEnd, {}});
  if (!addGtirbMergedFunction(state, target, std::move(targetBlocks))) {
    std::cerr << "failed to add gtirb cold target function\n";
    return false;
  }

  std::vector<notdec::bin2llvm::NativeBasicBlock> ownerBlocks;
  // Conditional branch block: local fallthrough successor present, cold
  // target recorded only as a flow xref (importCfgEdges shape).
  ownerBlocks.push_back({owner, owner + 0x04, {owner + 0x04}});
  ownerBlocks.push_back({owner + 0x04, ownerFdeEnd, {}});
  if (!addGtirbMergedFunction(state, owner, std::move(ownerBlocks))) {
    std::cerr << "failed to add gtirb cold owner function\n";
    return false;
  }

  notdec::bin2llvm::NativeXref xref;
  xref.From = owner;
  xref.To = target;
  xref.Kind = notdec::bin2llvm::NativeXrefKind::Flow;
  xref.Source = "gtirb-ddisasm-flow";
  state.addXref(std::move(xref));

  notdec::bin2llvm::NativeAnalysisManager manager;
  manager.addAnalyzer(notdec::bin2llvm::createEhFrameFdeTailSplitAnalyzer());
  manager.run(state);

  bool ok = true;
  const notdec::bin2llvm::NativeFunction *cold = state.functionAt(target);
  ok &= expectTrue(cold != nullptr && cold->Source == "gtirb-ddisasm",
                   "conditional cold target was confirmed as a tail split");
  ok &= expectTrue(state.functions().size() == 2,
                   "conditional cold split changed function count");

  notdec::bin2llvm::NativeAnalysisManager normalizer;
  normalizer.addAnalyzer(notdec::bin2llvm::createFlowFactNormalizer());
  normalizer.run(state);

  const notdec::bin2llvm::NativeFunction *folded = state.functionAt(owner);
  ok &= expectTrue(state.functionAt(target) == nullptr,
                   "conditional cold target was not folded by the normalizer");
  ok &= expectTrue(folded != nullptr && folded->Blocks.size() == 3,
                   "conditional cold blocks were not folded into the owner");
  return ok;
}

bool testFlowNormalizerFoldsColdFdeWithInternalBidirectionalFlow(
    const char *argv0) {
  using namespace notdec::bin2llvm;
  auto binary = parseSelfBinary(argv0);
  if (!binary) {
    return false;
  }

  NativeProgramState state(*binary);
  std::optional<uint64_t> textBase =
      firstNonRuntimeTextAddress(state, 0x190, 0x180);
  if (!textBase) {
    std::cerr << "test binary has no non-runtime .text range\n";
    return false;
  }

  const uint64_t target = *textBase;
  const uint64_t targetFdeEnd = target + 0x40;
  const uint64_t owner = target + 0x180;
  const uint64_t ownerFdeEnd = owner + 0x08;
  addEhFrameFdeSeed(state, target, targetFdeEnd);
  addEhFrameFdeSeed(state, owner, ownerFdeEnd);

  std::vector<NativeBasicBlock> targetBlocks;
  targetBlocks.push_back({target, target + 0x02, {target + 0x20}});
  targetBlocks.push_back({target + 0x20, target + 0x22, {}});
  if (!addGtirbMergedFunction(state, target, std::move(targetBlocks))) {
    std::cerr << "failed to add cold FDE function\n";
    return false;
  }

  std::vector<NativeBasicBlock> ownerBlocks;
  ownerBlocks.push_back({owner, owner + 0x02, {owner + 0x02}});
  ownerBlocks.push_back({owner + 0x02, owner + 0x04, {}});
  ownerBlocks.push_back({owner + 0x04, owner + 0x08, {}});
  if (!addGtirbMergedFunction(state, owner, std::move(ownerBlocks))) {
    std::cerr << "failed to add cold FDE owner function\n";
    return false;
  }

  auto ownerBranch = makeInstruction(
      owner, 0x02, NativeInstructionFlowKind::ConditionalBranch);
  ownerBranch.DirectFlowTargets.push_back(target + 0x20);
  ownerBranch.Fallthrough = owner + 0x02;
  state.addInstruction(std::move(ownerBranch));
  auto ownerTail = makeInstruction(
      owner + 0x02, 0x02, NativeInstructionFlowKind::UnconditionalBranch);
  ownerTail.TailFlowTargets.push_back(target);
  state.addInstruction(std::move(ownerTail));
  state.addInstruction(makeInstruction(
      owner + 0x04, 0x02, NativeInstructionFlowKind::Return));

  auto coldEntryFlow = makeInstruction(
      target, 0x02, NativeInstructionFlowKind::UnconditionalBranch);
  coldEntryFlow.DirectFlowTargets.push_back(target + 0x20);
  state.addInstruction(std::move(coldEntryFlow));
  auto coldReturnFlow = makeInstruction(
      target + 0x20, 0x02, NativeInstructionFlowKind::UnconditionalBranch);
  coldReturnFlow.DirectFlowTargets.push_back(owner + 0x06);
  state.addInstruction(std::move(coldReturnFlow));

  auto addFlowXref = [&](uint64_t from, uint64_t to) {
    NativeXref xref;
    xref.From = from;
    xref.To = to;
    xref.Kind = NativeXrefKind::Flow;
    xref.Source = "gtirb-ddisasm-flow";
    state.addXref(std::move(xref));
  };
  addFlowXref(owner + 0x02, target);
  addFlowXref(owner, target + 0x20);
  addFlowXref(target + 0x20, owner + 0x06);

  NativeAnalysisManager splitManager;
  splitManager.addAnalyzer(createEhFrameFdeTailSplitAnalyzer());
  splitManager.run(state);

  const NativeFunction *coldAfterSplit = state.functionAt(target);
  bool ok = true;
  ok &= expectTrue(coldAfterSplit != nullptr &&
                       coldAfterSplit->Source == "gtirb-ddisasm",
                   "bidirectional cold FDE was wrongly confirmed as split");
  ok &= expectTrue(state.functions().size() == 2,
                   "bidirectional cold FDE changed function count");

  state.setControlFlowAuthority(NativeControlFlowAuthority::Gtirb);
  NativeAnalysisManager normalizer;
  normalizer.addAnalyzer(createFlowFactNormalizer());
  normalizer.run(state);

  const NativeFunction *folded = state.functionAt(owner);
  auto blockAt = [&](uint64_t start) -> const NativeBasicBlock * {
    if (folded == nullptr) {
      return nullptr;
    }
    for (const NativeBasicBlock &block : folded->Blocks) {
      if (block.Start == start) {
        return &block;
      }
    }
    return nullptr;
  };
  auto hasSuccessor = [](const NativeBasicBlock *block, uint64_t address) {
    return block != nullptr &&
           std::find(block->Successors.begin(), block->Successors.end(),
                     address) != block->Successors.end();
  };
  const NativeBasicBlock *ownerEntryBlock = blockAt(owner);
  const NativeBasicBlock *ownerTailBlock = blockAt(owner + 0x02);
  const NativeBasicBlock *coldEntryBlock = blockAt(target);
  const NativeBasicBlock *coldInternalBlock = blockAt(target + 0x20);
  const NativeInstruction *normalizedTail =
      state.instructionAt(owner + 0x02);
  ok &= expectTrue(state.functionAt(target) == nullptr,
                   "bidirectional cold FDE was not folded into owner");
  ok &= expectTrue(folded != nullptr &&
                       hasSuccessor(ownerEntryBlock, owner + 0x02) &&
                       hasSuccessor(ownerEntryBlock, target + 0x20),
                   "owner conditional block missing cold internal successor");
  ok &= expectTrue(hasSuccessor(ownerTailBlock, target),
                   "owner tail block did not restore cold entry successor");
  ok &= expectTrue(hasSuccessor(coldEntryBlock, target + 0x20),
                   "folded cold entry block lost internal successor");
  ok &= expectTrue(hasSuccessor(coldInternalBlock, owner + 0x06),
                   "folded cold block did not restore owner interior successor");
  ok &= expectTrue(blockAt(owner + 0x06) != nullptr,
                   "owner interior target was not split into a block");
  ok &= expectTrue(
      normalizedTail != nullptr &&
          std::find(normalizedTail->DirectFlowTargets.begin(),
                    normalizedTail->DirectFlowTargets.end(),
                    target) != normalizedTail->DirectFlowTargets.end() &&
          std::find(normalizedTail->TailFlowTargets.begin(),
                    normalizedTail->TailFlowTargets.end(),
                    target) == normalizedTail->TailFlowTargets.end(),
      "folded tail flow target was not restored to direct");
  return ok;
}

bool testFlowNormalizerFoldsColdFdeReturningToOwnerInterior(
    const char *argv0) {
  using namespace notdec::bin2llvm;
  auto binary = parseSelfBinary(argv0);
  if (!binary) {
    return false;
  }

  NativeProgramState state(*binary);
  std::optional<uint64_t> textBase =
      firstNonRuntimeTextAddress(state, 0x190, 0x180);
  if (!textBase) {
    std::cerr << "test binary has no non-runtime .text range\n";
    return false;
  }

  const uint64_t target = *textBase;
  const uint64_t targetFdeEnd = target + 0x20;
  const uint64_t owner = target + 0x180;
  const uint64_t ownerFdeEnd = owner + 0x04;
  addEhFrameFdeSeed(state, target, targetFdeEnd);
  addEhFrameFdeSeed(state, owner, ownerFdeEnd);

  std::vector<NativeBasicBlock> targetBlocks;
  targetBlocks.push_back({target, targetFdeEnd, {}});
  if (!addGtirbMergedFunction(state, target, std::move(targetBlocks))) {
    std::cerr << "failed to add returning cold FDE function\n";
    return false;
  }

  std::vector<NativeBasicBlock> ownerBlocks;
  ownerBlocks.push_back({owner, owner + 0x02, {}});
  ownerBlocks.push_back({owner + 0x02, owner + 0x04, {}});
  if (!addGtirbMergedFunction(state, owner, std::move(ownerBlocks))) {
    std::cerr << "failed to add returning cold FDE owner function\n";
    return false;
  }

  auto ownerTail = makeInstruction(
      owner, 0x02, NativeInstructionFlowKind::UnconditionalBranch);
  ownerTail.TailFlowTargets.push_back(target);
  state.addInstruction(std::move(ownerTail));
  state.addInstruction(makeInstruction(
      owner + 0x02, 0x02, NativeInstructionFlowKind::Return));
  auto coldReturn = makeInstruction(
      target, 0x02, NativeInstructionFlowKind::UnconditionalBranch);
  coldReturn.DirectFlowTargets.push_back(owner + 0x02);
  state.addInstruction(std::move(coldReturn));

  auto addFlowXref = [&](uint64_t from, uint64_t to) {
    NativeXref xref;
    xref.From = from;
    xref.To = to;
    xref.Kind = NativeXrefKind::Flow;
    xref.Source = "gtirb-ddisasm-flow";
    state.addXref(std::move(xref));
  };
  addFlowXref(owner, target);
  addFlowXref(target, owner + 0x02);

  NativeAnalysisManager splitManager;
  splitManager.addAnalyzer(createEhFrameFdeTailSplitAnalyzer());
  splitManager.run(state);

  const NativeFunction *coldAfterSplit = state.functionAt(target);
  bool ok = true;
  ok &= expectTrue(coldAfterSplit != nullptr &&
                       coldAfterSplit->Source == "gtirb-ddisasm",
                   "returning cold FDE was wrongly confirmed as split");
  ok &= expectTrue(state.functions().size() == 2,
                   "returning cold FDE changed function count");

  state.setControlFlowAuthority(NativeControlFlowAuthority::Gtirb);
  NativeAnalysisManager normalizer;
  normalizer.addAnalyzer(createFlowFactNormalizer());
  normalizer.run(state);

  const NativeFunction *folded = state.functionAt(owner);
  auto blockAt = [&](uint64_t start) -> const NativeBasicBlock * {
    if (folded == nullptr) {
      return nullptr;
    }
    for (const NativeBasicBlock &block : folded->Blocks) {
      if (block.Start == start) {
        return &block;
      }
    }
    return nullptr;
  };
  auto hasSuccessor = [](const NativeBasicBlock *block, uint64_t address) {
    return block != nullptr &&
           std::find(block->Successors.begin(), block->Successors.end(),
                     address) != block->Successors.end();
  };
  const NativeBasicBlock *ownerEntryBlock = blockAt(owner);
  const NativeBasicBlock *coldBlock = blockAt(target);
  const NativeInstruction *normalizedTail = state.instructionAt(owner);
  ok &= expectTrue(state.functionAt(target) == nullptr,
                   "returning cold FDE was not folded into owner");
  ok &= expectTrue(folded != nullptr && folded->Blocks.size() == 3,
                   "returning cold FDE blocks were not folded");
  ok &= expectTrue(hasSuccessor(ownerEntryBlock, target),
                   "owner tail block did not gain cold successor");
  ok &= expectTrue(hasSuccessor(coldBlock, owner + 0x02),
                   "cold block did not restore owner interior successor");
  ok &= expectTrue(
      normalizedTail != nullptr &&
          std::find(normalizedTail->DirectFlowTargets.begin(),
                    normalizedTail->DirectFlowTargets.end(),
                    target) != normalizedTail->DirectFlowTargets.end() &&
          std::find(normalizedTail->TailFlowTargets.begin(),
                    normalizedTail->TailFlowTargets.end(),
                    target) == normalizedTail->TailFlowTargets.end(),
      "returning cold fold left tail flow metadata");
  return ok;
}

bool testEhFrameTailSplitKeepsColdFragmentWithInternalFlowInMergedFunction(
    const char *argv0) {
  using namespace notdec::bin2llvm;
  auto binary = parseSelfBinary(argv0);
  if (!binary) {
    return false;
  }

  NativeProgramState state(*binary);
  std::optional<uint64_t> textBase =
      firstNonRuntimeTextAddress(state, 0x190, 0x180);
  if (!textBase) {
    std::cerr << "test binary has no non-runtime .text range\n";
    return false;
  }

  const uint64_t coldStart = *textBase;
  const uint64_t coldEnd = coldStart + 0x20;
  const uint64_t owner = coldStart + 0x180;
  const uint64_t ownerEnd = owner + 0x04;
  addEhFrameFdeSeed(state, coldStart, coldEnd);
  addEhFrameFdeSeed(state, owner, ownerEnd);

  std::vector<NativeBasicBlock> blocks;
  blocks.push_back({owner, owner + 0x02, {coldStart + 0x04}});
  blocks.push_back({owner + 0x02, owner + 0x04, {}});
  blocks.push_back({coldStart, coldStart + 0x04, {}});
  blocks.push_back({coldStart + 0x04, coldStart + 0x08, {}});
  if (!addGtirbMergedFunction(state, owner, std::move(blocks))) {
    std::cerr << "failed to add merged function with cold fragment\n";
    return false;
  }

  NativeXref xref;
  xref.From = coldStart + 0x04;
  xref.To = owner + 0x02;
  xref.Kind = NativeXrefKind::Flow;
  xref.Source = "gtirb-ddisasm-flow";
  state.addXref(std::move(xref));

  NativeAnalysisManager manager;
  manager.addAnalyzer(createEhFrameFdeTailSplitAnalyzer());
  manager.run(state);

  const NativeFunction *merged = state.functionAt(owner);
  bool ok = true;
  ok &= expectTrue(state.functions().size() == 1,
                   "merged cold fragment was peeled despite internal flow");
  ok &= expectTrue(state.functionAt(coldStart) == nullptr,
                   "merged cold fragment became a separate function");
  ok &= expectTrue(merged != nullptr && merged->Blocks.size() == 4 &&
                       merged->Source == "gtirb-ddisasm",
                   "merged cold fragment changed the owner function");
  bool keptInternalSuccessor = false;
  if (merged != nullptr) {
    for (const NativeBasicBlock &block : merged->Blocks) {
      if (block.Start == owner) {
        keptInternalSuccessor =
            std::find(block.Successors.begin(), block.Successors.end(),
                      coldStart + 0x04) != block.Successors.end();
      }
    }
  }
  ok &= expectTrue(keptInternalSuccessor,
                   "merged cold fragment lost its internal successor");
  return ok;
}

bool testEhFrameTailSplitConfirmsUnidirectionalTailTargetWithInternalBlocks(
    const char *argv0) {
  using namespace notdec::bin2llvm;
  auto binary = parseSelfBinary(argv0);
  if (!binary) {
    return false;
  }

  NativeProgramState state(*binary);
  std::optional<uint64_t> textBase =
      firstNonRuntimeTextAddress(state, 0x190, 0x180);
  if (!textBase) {
    std::cerr << "test binary has no non-runtime .text range\n";
    return false;
  }

  const uint64_t target = *textBase;
  const uint64_t targetFdeEnd = target + 0x30;
  const uint64_t owner = target + 0x180;
  const uint64_t ownerFdeEnd = owner + 0x02;
  addEhFrameFdeSeed(state, target, targetFdeEnd);
  addEhFrameFdeSeed(state, owner, ownerFdeEnd);

  std::vector<NativeBasicBlock> targetBlocks;
  targetBlocks.push_back({target, target + 0x10, {target + 0x10}});
  targetBlocks.push_back({target + 0x10, targetFdeEnd, {}});
  if (!addGtirbMergedFunction(state, target, std::move(targetBlocks))) {
    std::cerr << "failed to add unidirectional tail target\n";
    return false;
  }
  std::vector<NativeBasicBlock> ownerBlocks;
  ownerBlocks.push_back({owner, ownerFdeEnd, {}});
  if (!addGtirbMergedFunction(state, owner, std::move(ownerBlocks))) {
    std::cerr << "failed to add unidirectional tail owner\n";
    return false;
  }

  auto ownerTail = makeInstruction(
      owner, 0x02, NativeInstructionFlowKind::UnconditionalBranch);
  ownerTail.TailFlowTargets.push_back(target);
  state.addInstruction(std::move(ownerTail));
  auto targetBranch = makeInstruction(
      target, 0x02, NativeInstructionFlowKind::UnconditionalBranch);
  targetBranch.DirectFlowTargets.push_back(target + 0x10);
  state.addInstruction(std::move(targetBranch));
  state.addInstruction(makeInstruction(
      target + 0x10, 0x02, NativeInstructionFlowKind::Return));

  NativeXref xref;
  xref.From = owner;
  xref.To = target;
  xref.Kind = NativeXrefKind::Flow;
  xref.Source = "gtirb-ddisasm-flow";
  state.addXref(std::move(xref));

  NativeAnalysisManager splitManager;
  splitManager.addAnalyzer(createEhFrameFdeTailSplitAnalyzer());
  splitManager.run(state);

  const NativeFunction *split = state.functionAt(target);
  bool ok = true;
  ok &= expectTrue(state.functions().size() == 2,
                   "unidirectional tail target changed function count");
  ok &= expectTrue(split != nullptr &&
                       split->Source == "gtirb-ehframe-tail-split" &&
                       split->Blocks.size() == 2,
                   "unidirectional tail target was not confirmed");

  state.setControlFlowAuthority(NativeControlFlowAuthority::Gtirb);
  NativeAnalysisManager normalizer;
  normalizer.addAnalyzer(createFlowFactNormalizer());
  normalizer.run(state);

  const NativeFunction *splitAfter = state.functionAt(target);
  const NativeFunction *ownerAfter = state.functionAt(owner);
  ok &= expectTrue(splitAfter != nullptr &&
                       splitAfter->Source == "gtirb-ehframe-tail-split" &&
                       splitAfter->Blocks.size() == 2,
                   "unidirectional tail target was folded by normalizer");
  ok &= expectTrue(ownerAfter != nullptr && ownerAfter->Blocks.size() == 1,
                   "unidirectional tail owner changed by normalizer");
  ok &= expectTrue(state.functions().size() == 2,
                   "unidirectional tail functions changed by normalizer");
  return ok;
}

// Phase 1 merged peel must keep a candidate FDE as part of the owner when a
// conditional branch from the remainder jumps into the candidate entry: the
// source block has a local fallthrough successor, so it is a cold fragment,
// not an unconditional cross-FDE tail call.
bool testEhFrameTailSplitKeepsMergedColdBlockReachedByConditionalBranch(
    const char *argv0) {
  using namespace notdec::bin2llvm;
  auto binary = parseSelfBinary(argv0);
  if (!binary) {
    return false;
  }

  NativeProgramState state(*binary);
  std::optional<uint64_t> textBase =
      firstNonRuntimeTextAddress(state, 0x190, 0x180);
  if (!textBase) {
    std::cerr << "test binary has no non-runtime .text range\n";
    return false;
  }

  const uint64_t cold = *textBase;
  const uint64_t coldEnd = cold + 0x20;
  const uint64_t owner = cold + 0x180;
  const uint64_t ownerEnd = owner + 0x08;
  addEhFrameFdeSeed(state, cold, coldEnd);
  addEhFrameFdeSeed(state, owner, ownerEnd);

  std::vector<NativeBasicBlock> blocks;
  blocks.push_back({owner, owner + 0x02, {owner + 0x02, cold}});
  blocks.push_back({owner + 0x02, owner + 0x04, {}});
  blocks.push_back({cold, coldEnd, {}});
  if (!addGtirbMergedFunction(state, owner, std::move(blocks))) {
    std::cerr << "failed to add merged function with conditional cold entry\n";
    return false;
  }

  auto ownerBranch = makeInstruction(
      owner, 0x02, NativeInstructionFlowKind::ConditionalBranch);
  ownerBranch.DirectFlowTargets.push_back(cold);
  ownerBranch.Fallthrough = owner + 0x02;
  state.addInstruction(std::move(ownerBranch));
  state.addInstruction(makeInstruction(
      owner + 0x02, 0x02, NativeInstructionFlowKind::Return));
  state.addInstruction(makeInstruction(
      cold, 0x02, NativeInstructionFlowKind::Return));

  NativeAnalysisManager manager;
  manager.addAnalyzer(createEhFrameFdeTailSplitAnalyzer());
  manager.run(state);

  const NativeFunction *merged = state.functionAt(owner);
  bool hasColdSuccessor = false;
  if (merged != nullptr) {
    for (const NativeBasicBlock &block : merged->Blocks) {
      if (block.Start == owner) {
        hasColdSuccessor =
            std::find(block.Successors.begin(), block.Successors.end(),
                      cold) != block.Successors.end();
      }
    }
  }
  bool ok = true;
  ok &= expectTrue(state.functions().size() == 1,
                   "conditional cold entry caused merged peel");
  ok &= expectTrue(state.functionAt(cold) == nullptr,
                   "conditional cold entry became a separate function");
  ok &= expectTrue(merged != nullptr && merged->Blocks.size() == 3,
                   "conditional cold entry changed merged function blocks");
  ok &= expectTrue(hasColdSuccessor,
                   "conditional cold entry lost its local successor");
  return ok;
}

// Phase 1 merged peel must keep a candidate FDE as part of the owner when the
// candidate jumps back into the remainder, even when the target is the
// owner's entry (cold block loop-back).
bool testEhFrameTailSplitKeepsMergedColdBlockReturningToOwnerEntry(
    const char *argv0) {
  using namespace notdec::bin2llvm;
  auto binary = parseSelfBinary(argv0);
  if (!binary) {
    return false;
  }

  NativeProgramState state(*binary);
  std::optional<uint64_t> textBase =
      firstNonRuntimeTextAddress(state, 0x190, 0x180);
  if (!textBase) {
    std::cerr << "test binary has no non-runtime .text range\n";
    return false;
  }

  const uint64_t cold = *textBase;
  const uint64_t coldEnd = cold + 0x20;
  const uint64_t owner = cold + 0x180;
  const uint64_t ownerEnd = owner + 0x08;
  addEhFrameFdeSeed(state, cold, coldEnd);
  addEhFrameFdeSeed(state, owner, ownerEnd);

  std::vector<NativeBasicBlock> blocks;
  blocks.push_back({owner, owner + 0x04, {cold}});
  blocks.push_back({owner + 0x04, ownerEnd, {}});
  blocks.push_back({cold, cold + 0x04, {owner}});
  if (!addGtirbMergedFunction(state, owner, std::move(blocks))) {
    std::cerr << "failed to add merged function with cold back edge\n";
    return false;
  }

  auto ownerJump = makeInstruction(
      owner, 0x04, NativeInstructionFlowKind::UnconditionalBranch);
  ownerJump.DirectFlowTargets.push_back(cold);
  state.addInstruction(std::move(ownerJump));
  state.addInstruction(makeInstruction(
      owner + 0x04, 0x04, NativeInstructionFlowKind::Return));
  auto coldJump = makeInstruction(
      cold, 0x04, NativeInstructionFlowKind::UnconditionalBranch);
  coldJump.DirectFlowTargets.push_back(owner);
  state.addInstruction(std::move(coldJump));

  NativeAnalysisManager manager;
  manager.addAnalyzer(createEhFrameFdeTailSplitAnalyzer());
  manager.run(state);

  const NativeFunction *merged = state.functionAt(owner);
  bool ok = true;
  ok &= expectTrue(state.functions().size() == 1,
                   "cold back edge to owner entry caused merged peel");
  ok &= expectTrue(state.functionAt(cold) == nullptr,
                   "cold back edge to owner entry became a separate function");
  ok &= expectTrue(merged != nullptr && merged->Blocks.size() == 3,
                   "cold back edge to owner entry changed merged blocks");
  return ok;
}

// A valid unconditional cross-FDE tail jump still peels the candidate, and
// the pruned local successor is preserved as a gtirb-ddisasm-flow xref.
bool testEhFrameTailSplitMergedUnconditionalTailPreservesFlowXref(
    const char *argv0) {
  using namespace notdec::bin2llvm;
  auto binary = parseSelfBinary(argv0);
  if (!binary) {
    return false;
  }

  NativeProgramState state(*binary);
  std::optional<uint64_t> textBase =
      firstNonRuntimeTextAddress(state, 0x190, 0x180);
  if (!textBase) {
    std::cerr << "test binary has no non-runtime .text range\n";
    return false;
  }

  const uint64_t target = *textBase;
  const uint64_t targetEnd = target + 0x20;
  const uint64_t owner = target + 0x180;
  const uint64_t ownerEnd = owner + 0x08;
  addEhFrameFdeSeed(state, target, targetEnd);
  addEhFrameFdeSeed(state, owner, ownerEnd);

  std::vector<NativeBasicBlock> blocks;
  blocks.push_back({owner, owner + 0x04, {target}});
  blocks.push_back({owner + 0x04, ownerEnd, {}});
  blocks.push_back({target, target + 0x04, {}});
  if (!addGtirbMergedFunction(state, owner, std::move(blocks))) {
    std::cerr << "failed to add merged function with unconditional tail\n";
    return false;
  }

  auto ownerTail = makeInstruction(
      owner, 0x04, NativeInstructionFlowKind::UnconditionalBranch);
  ownerTail.DirectFlowTargets.push_back(target);
  state.addInstruction(std::move(ownerTail));
  state.addInstruction(makeInstruction(
      owner + 0x04, 0x04, NativeInstructionFlowKind::Return));
  state.addInstruction(makeInstruction(
      target, 0x04, NativeInstructionFlowKind::Return));

  NativeAnalysisManager manager;
  manager.addAnalyzer(createEhFrameFdeTailSplitAnalyzer());
  manager.run(state);

  bool preservedFlowXref = false;
  for (const NativeXref &xref : state.xrefs()) {
    if (xref.Kind == NativeXrefKind::Flow && xref.From == owner &&
        xref.To == target && xref.Source == "gtirb-ddisasm-flow") {
      preservedFlowXref = true;
    }
  }
  const NativeFunction *ownerAfter = state.functionAt(owner);
  bool ownerLostSuccessor = true;
  if (ownerAfter != nullptr) {
    for (const NativeBasicBlock &block : ownerAfter->Blocks) {
      if (block.Start == owner &&
          std::find(block.Successors.begin(), block.Successors.end(),
                    target) != block.Successors.end()) {
        ownerLostSuccessor = false;
      }
    }
  }
  const NativeFunction *split = state.functionAt(target);
  bool ok = true;
  ok &= expectTrue(state.functions().size() == 2,
                   "unconditional merged tail did not peel candidate");
  ok &= expectTrue(split != nullptr &&
                       split->Source == "gtirb-ehframe-tail-split",
                   "unconditional merged tail candidate was not peeled");
  ok &= expectTrue(ownerLostSuccessor,
                   "peeled candidate successor remained local in owner");
  ok &= expectTrue(preservedFlowXref,
                   "pruned owner tail successor was not preserved as flow xref");
  return ok;
}

// Phase 1 merged peel must also reject a candidate FDE that receives a Flow
// xref from another function into a non-entry block, even when the owner's
// remainder tail jump is otherwise peelable.
bool testEhFrameTailSplitKeepsMergedColdBlockWithExternalInteriorFlow(
    const char *argv0) {
  using namespace notdec::bin2llvm;
  auto binary = parseSelfBinary(argv0);
  if (!binary) {
    return false;
  }

  NativeProgramState state(*binary);
  std::optional<uint64_t> textBase =
      firstNonRuntimeTextAddress(state, 0x400, 0x300);
  if (!textBase) {
    std::cerr << "test binary has no non-runtime .text range\n";
    return false;
  }

  const uint64_t cold = *textBase;
  const uint64_t coldEnd = cold + 0x20;
  const uint64_t owner = cold + 0x180;
  const uint64_t ownerEnd = owner + 0x08;
  const uint64_t external = cold + 0x300;
  addEhFrameFdeSeed(state, cold, coldEnd);
  addEhFrameFdeSeed(state, owner, ownerEnd);

  std::vector<NativeBasicBlock> blocks;
  blocks.push_back({owner, owner + 0x04, {cold}});
  blocks.push_back({cold, cold + 0x04, {cold + 0x10}});
  blocks.push_back({cold + 0x10, coldEnd, {}});
  if (!addGtirbMergedFunction(state, owner, std::move(blocks))) {
    std::cerr << "failed to add merged function with external interior flow\n";
    return false;
  }
  NativeFunction externalFunction;
  externalFunction.Entry = external;
  externalFunction.RangeStart = external;
  externalFunction.RangeEnd = external + 0x04;
  externalFunction.Source = "native-analysis-facts-test";
  externalFunction.Blocks.push_back({external, external + 0x04, {}});
  if (!state.addFunction(std::move(externalFunction))) {
    std::cerr << "failed to add external flow source function\n";
    return false;
  }

  auto ownerJump = makeInstruction(
      owner, 0x04, NativeInstructionFlowKind::UnconditionalBranch);
  ownerJump.DirectFlowTargets.push_back(cold);
  state.addInstruction(std::move(ownerJump));
  state.addInstruction(makeInstruction(
      cold, 0x04, NativeInstructionFlowKind::ConditionalBranch));
  state.addInstruction(makeInstruction(
      cold + 0x10, 0x04, NativeInstructionFlowKind::Return));

  NativeXref externalFlow;
  externalFlow.From = external;
  externalFlow.To = cold + 0x10;
  externalFlow.Kind = NativeXrefKind::Flow;
  externalFlow.Source = "gtirb-ddisasm-flow";
  state.addXref(std::move(externalFlow));

  NativeAnalysisManager manager;
  manager.addAnalyzer(createEhFrameFdeTailSplitAnalyzer());
  manager.run(state);

  const NativeFunction *merged = state.functionAt(owner);
  bool ok = true;
  ok &= expectTrue(state.functions().size() == 2,
                   "external interior inflow caused merged peel");
  ok &= expectTrue(state.functionAt(cold) == nullptr,
                   "external interior inflow candidate became separate function");
  ok &= expectTrue(merged != nullptr && merged->Blocks.size() == 3,
                   "external interior inflow changed merged function blocks");
  return ok;
}

// Overlapping block spans must not hide a cross-region edge conflict: the
// covering search walks back through the prefix max end, catching the long
// remainder block even when a later-starting candidate block does not cover
// the target.
bool testEhFrameTailSplitOverlapDoesNotMissCrossRegionConflict(
    const char *argv0) {
  using namespace notdec::bin2llvm;
  auto binary = parseSelfBinary(argv0);
  if (!binary) {
    return false;
  }

  NativeProgramState state(*binary);
  std::optional<uint64_t> textBase =
      firstNonRuntimeTextAddress(state, 0x190, 0x180);
  if (!textBase) {
    std::cerr << "test binary has no non-runtime .text range\n";
    return false;
  }

  const uint64_t owner = *textBase;
  const uint64_t candidateStart = owner + 0x100;
  const uint64_t candidateEnd = owner + 0x140;
  addEhFrameFdeSeed(state, owner, owner + 0x08);
  addEhFrameFdeSeed(state, candidateStart, candidateEnd);

  std::vector<NativeBasicBlock> blocks;
  blocks.push_back({owner, owner + 0x120, {candidateStart}});
  blocks.push_back({candidateStart, candidateStart + 0x04, {owner + 0x110}});
  if (!addGtirbMergedFunction(state, owner, std::move(blocks))) {
    std::cerr << "failed to add overlapping merged blocks\n";
    return false;
  }

  NativeAnalysisManager manager;
  manager.addAnalyzer(createEhFrameFdeTailSplitAnalyzer());
  manager.run(state);

  const NativeFunction *merged = state.functionAt(owner);
  bool ok = true;
  ok &= expectTrue(state.functions().size() == 1,
                   "overlapping candidate conflict caused merged peel");
  ok &= expectTrue(state.functionAt(candidateStart) == nullptr,
                   "overlapping candidate conflict became separate function");
  ok &= expectTrue(merged != nullptr && merged->Blocks.size() == 2,
                   "overlapping conflict changed merged function blocks");
  return ok;
}

// Phase 2 must not confirm a candidate that jumps back to the owner's entry,
// and FlowFactNormalizer must still fold such a cold fragment into the owner.
bool testFlowNormalizerFoldsColdFdeReturningToOwnerEntry(
    const char *argv0) {
  using namespace notdec::bin2llvm;
  auto binary = parseSelfBinary(argv0);
  if (!binary) {
    return false;
  }

  NativeProgramState state(*binary);
  std::optional<uint64_t> textBase =
      firstNonRuntimeTextAddress(state, 0x190, 0x180);
  if (!textBase) {
    std::cerr << "test binary has no non-runtime .text range\n";
    return false;
  }

  const uint64_t target = *textBase;
  const uint64_t targetEnd = target + 0x20;
  const uint64_t owner = target + 0x180;
  const uint64_t ownerEnd = owner + 0x04;
  addEhFrameFdeSeed(state, target, targetEnd);
  addEhFrameFdeSeed(state, owner, ownerEnd);

  std::vector<NativeBasicBlock> targetBlocks;
  targetBlocks.push_back({target, targetEnd, {}});
  if (!addGtirbMergedFunction(state, target, std::move(targetBlocks))) {
    std::cerr << "failed to add cold FDE returning to owner entry\n";
    return false;
  }
  std::vector<NativeBasicBlock> ownerBlocks;
  ownerBlocks.push_back({owner, ownerEnd, {}});
  if (!addGtirbMergedFunction(state, owner, std::move(ownerBlocks))) {
    std::cerr << "failed to add owner for returning cold FDE\n";
    return false;
  }

  auto ownerTail = makeInstruction(
      owner, 0x02, NativeInstructionFlowKind::UnconditionalBranch);
  ownerTail.TailFlowTargets.push_back(target);
  state.addInstruction(std::move(ownerTail));
  auto coldJump = makeInstruction(
      target, 0x02, NativeInstructionFlowKind::UnconditionalBranch);
  coldJump.DirectFlowTargets.push_back(owner);
  state.addInstruction(std::move(coldJump));

  auto addFlowXref = [&](uint64_t from, uint64_t to) {
    NativeXref xref;
    xref.From = from;
    xref.To = to;
    xref.Kind = NativeXrefKind::Flow;
    xref.Source = "gtirb-ddisasm-flow";
    state.addXref(std::move(xref));
  };
  addFlowXref(owner, target);
  addFlowXref(target, owner);
  // An unrelated external flow into the owner keeps the reverse fold
  // ineligible, so the normalizer deterministically folds target into owner.
  NativeXref externalFlow;
  externalFlow.From = owner + 0x100;
  externalFlow.To = owner;
  externalFlow.Kind = NativeXrefKind::Flow;
  externalFlow.Source = "gtirb-ddisasm-flow";
  state.addXref(std::move(externalFlow));

  NativeAnalysisManager splitManager;
  splitManager.addAnalyzer(createEhFrameFdeTailSplitAnalyzer());
  splitManager.run(state);

  const NativeFunction *coldAfterSplit = state.functionAt(target);
  bool ok = true;
  ok &= expectTrue(coldAfterSplit != nullptr &&
                       coldAfterSplit->Source == "gtirb-ddisasm",
                   "returning-to-owner-entry cold FDE was confirmed");
  ok &= expectTrue(state.functions().size() == 2,
                   "returning-to-owner-entry cold FDE changed count");

  state.setControlFlowAuthority(NativeControlFlowAuthority::Gtirb);
  NativeAnalysisManager normalizer;
  normalizer.addAnalyzer(createFlowFactNormalizer());
  normalizer.run(state);

  const NativeFunction *folded = state.functionAt(owner);
  auto blockAt = [&](uint64_t start) -> const NativeBasicBlock * {
    if (folded == nullptr) {
      return nullptr;
    }
    for (const NativeBasicBlock &block : folded->Blocks) {
      if (block.Start == start) {
        return &block;
      }
    }
    return nullptr;
  };
  auto hasSuccessor = [](const NativeBasicBlock *block, uint64_t address) {
    return block != nullptr &&
           std::find(block->Successors.begin(), block->Successors.end(),
                     address) != block->Successors.end();
  };
  const NativeInstruction *normalizedTail = state.instructionAt(owner);
  ok &= expectTrue(state.functionAt(target) == nullptr,
                   "returning-to-owner-entry cold FDE was not folded");
  ok &= expectTrue(folded != nullptr && folded->Blocks.size() == 2,
                   "returning-to-owner-entry blocks were not folded");
  ok &= expectTrue(hasSuccessor(blockAt(owner), target),
                   "owner entry did not gain cold successor");
  ok &= expectTrue(hasSuccessor(blockAt(target), owner),
                   "cold block did not restore owner entry successor");
  ok &= expectTrue(
      normalizedTail != nullptr &&
          std::find(normalizedTail->DirectFlowTargets.begin(),
                    normalizedTail->DirectFlowTargets.end(),
                    target) != normalizedTail->DirectFlowTargets.end() &&
          std::find(normalizedTail->TailFlowTargets.begin(),
                    normalizedTail->TailFlowTargets.end(),
                    target) == normalizedTail->TailFlowTargets.end(),
      "returning-to-owner-entry fold left tail flow metadata");
  return ok;
}

// Normalizer chained folding: with A < B < C and flow edges A -> B -> C,
// folding B into A first must redirect the later (B, C) fold to A so C and
// its CFG edges are folded into A as well.
bool testFlowNormalizerFoldsTransitiveChainIntoRoot(
    const char *argv0) {
  using namespace notdec::bin2llvm;
  auto binary = parseSelfBinary(argv0);
  if (!binary) {
    return false;
  }

  NativeProgramState state(*binary);
  std::optional<uint64_t> textBase =
      firstNonRuntimeTextAddress(state, 0x400, 0x300);
  if (!textBase) {
    std::cerr << "test binary has no non-runtime .text range\n";
    return false;
  }

  const uint64_t a = *textBase;
  const uint64_t b = a + 0x100;
  const uint64_t c = a + 0x200;
  addEhFrameFdeSeed(state, b, b + 0x20);
  addEhFrameFdeSeed(state, c, c + 0x20);

  NativeFunction owner;
  owner.Entry = a;
  owner.RangeStart = a;
  owner.RangeEnd = a + 0x04;
  owner.Name = "chain_owner";
  owner.Source = "native-analysis-facts-test";
  owner.Blocks.push_back({a, a + 0x04, {}});
  if (!state.addFunction(std::move(owner))) {
    std::cerr << "failed to add chain owner\n";
    return false;
  }
  std::vector<NativeBasicBlock> bBlocks;
  bBlocks.push_back({b, b + 0x04, {}});
  if (!addGtirbMergedFunction(state, b, std::move(bBlocks))) {
    std::cerr << "failed to add chain middle\n";
    return false;
  }
  std::vector<NativeBasicBlock> cBlocks;
  cBlocks.push_back({c, c + 0x04, {}});
  if (!addGtirbMergedFunction(state, c, std::move(cBlocks))) {
    std::cerr << "failed to add chain tail\n";
    return false;
  }

  auto aJump = makeInstruction(
      a, 0x04, NativeInstructionFlowKind::UnconditionalBranch);
  aJump.DirectFlowTargets.push_back(b);
  state.addInstruction(std::move(aJump));
  auto bJump = makeInstruction(
      b, 0x04, NativeInstructionFlowKind::UnconditionalBranch);
  bJump.DirectFlowTargets.push_back(c);
  state.addInstruction(std::move(bJump));
  state.addInstruction(makeInstruction(
      c, 0x04, NativeInstructionFlowKind::Return));

  auto addFlowXref = [&](uint64_t from, uint64_t to) {
    NativeXref xref;
    xref.From = from;
    xref.To = to;
    xref.Kind = NativeXrefKind::Flow;
    xref.Source = "gtirb-ddisasm-flow";
    state.addXref(std::move(xref));
  };
  addFlowXref(a, b);
  addFlowXref(b, c);

  state.setControlFlowAuthority(NativeControlFlowAuthority::Gtirb);
  NativeAnalysisManager normalizer;
  normalizer.addAnalyzer(createFlowFactNormalizer());
  normalizer.run(state);

  const NativeFunction *folded = state.functionAt(a);
  auto hasBlock = [&](uint64_t start) {
    if (folded == nullptr) {
      return false;
    }
    for (const NativeBasicBlock &block : folded->Blocks) {
      if (block.Start == start) {
        return true;
      }
    }
    return false;
  };
  auto hasSuccessor = [&](uint64_t start, uint64_t target) {
    if (folded == nullptr) {
      return false;
    }
    for (const NativeBasicBlock &block : folded->Blocks) {
      if (block.Start == start &&
          std::find(block.Successors.begin(), block.Successors.end(),
                    target) != block.Successors.end()) {
        return true;
      }
    }
    return false;
  };
  bool ok = true;
  ok &= expectTrue(state.functions().size() == 1,
                   "chained fold left extra functions behind");
  ok &= expectTrue(state.functionAt(b) == nullptr &&
                       state.functionAt(c) == nullptr,
                   "chained fold did not remove B and C");
  ok &= expectTrue(folded != nullptr && folded->Blocks.size() == 3 &&
                       hasBlock(a) && hasBlock(b) && hasBlock(c),
                   "chained fold did not move B and C blocks into A");
  ok &= expectTrue(hasSuccessor(a, b),
                   "chained fold lost A -> B successor");
  ok &= expectTrue(hasSuccessor(b, c),
                   "chained fold lost B -> C successor");
  return ok;
}

// The gtirb-seed-range-fallback TailFlowTargets loop must run the same
// foldability guard as the xref path: a real Call xref to the fallback target
// prevents folding it into the owner.
bool testFlowNormalizerFallbackTailFlowRejectsCallTarget(
    const char *argv0) {
  using namespace notdec::bin2llvm;
  auto binary = parseSelfBinary(argv0);
  if (!binary) {
    return false;
  }

  NativeProgramState state(*binary);
  std::optional<uint64_t> base = firstExecutableAddress(state);
  if (!base) {
    std::cerr << "test binary has no executable range\n";
    return false;
  }

  const uint64_t ownerEntry = *base + 0x1c0;
  const uint64_t ownerJoin = ownerEntry + 0x08;
  const uint64_t coldEntry = ownerEntry - 0x40;

  NativeFunction owner;
  owner.Entry = ownerEntry;
  owner.RangeStart = ownerEntry;
  owner.RangeEnd = ownerJoin + 0x02;
  owner.Source = "native-analysis-facts-test";
  owner.Blocks.push_back({ownerEntry, ownerEntry + 0x02, {ownerJoin}});
  owner.Blocks.push_back({ownerJoin, ownerJoin + 0x02, {}});
  if (!state.addFunction(std::move(owner))) {
    std::cerr << "failed to add fallback-call owner\n";
    return false;
  }

  state.addFunctionSeed(coldEntry, 0, "", "eh-frame",
                        NativeFunctionConfidence::High);
  state.addFunctionRange(coldEntry, coldEntry, coldEntry + 0x04, "eh-frame");
  NativeFunction coldFunction;
  coldFunction.Entry = coldEntry;
  coldFunction.RangeStart = coldEntry;
  coldFunction.RangeEnd = coldEntry + 0x04;
  coldFunction.Source = "gtirb-seed-range-fallback";
  coldFunction.Blocks.push_back({coldEntry, coldEntry + 0x04, {}});
  if (!state.addFunction(std::move(coldFunction))) {
    std::cerr << "failed to add fallback-call cold function\n";
    return false;
  }

  state.addInstruction(makeInstruction(
      ownerEntry, 0x02, NativeInstructionFlowKind::UnconditionalBranch));
  auto coldTail = makeInstruction(
      coldEntry, 0x04, NativeInstructionFlowKind::UnconditionalBranch);
  coldTail.TailFlowTargets.push_back(ownerJoin);
  state.addInstruction(std::move(coldTail));
  state.addInstruction(makeInstruction(
      ownerJoin, 0x02, NativeInstructionFlowKind::Return));

  NativeXref callXref;
  callXref.From = ownerEntry;
  callXref.To = coldEntry;
  callXref.Kind = NativeXrefKind::Call;
  callXref.Source = "gtirb-ddisasm-call";
  state.addXref(std::move(callXref));

  NativeAnalysisManager manager;
  manager.addAnalyzer(createFlowFactNormalizer());
  manager.run(state);

  const NativeFunction *ownerAfter = state.functionAt(ownerEntry);
  const NativeFunction *coldAfter = state.functionAt(coldEntry);
  bool ok = true;
  ok &= expectTrue(state.functions().size() == 2,
                   "fallback target with call xref changed function count");
  ok &= expectTrue(coldAfter != nullptr &&
                       coldAfter->Source == "gtirb-seed-range-fallback",
                   "fallback target with call xref was folded");
  ok &= expectTrue(ownerAfter != nullptr && ownerAfter->Blocks.size() == 2,
                   "fallback owner changed despite call xref guard");
  return ok;
}

} // namespace

int main(int argc, char **argv) {
  if (argc < 1) {
    return EXIT_FAILURE;
  }
  bool ok = true;
  ok &= testInstructionFlowKindStrings();
  ok &= testUnresolvedFlowKindStrings();
  ok &= testFunctionContainingBlockBounds(argv[0]);
  ok &= testFunctionContainingOverlappingBlocks(argv[0]);
  ok &= testFunctionContainingIndexInvalidation(argv[0]);
  ok &= testElfArchitectureSpecFields(argv[0]);
  ok &= testRuntimeFilterPredicates(argv[0]);
  ok &= testFlowNormalizerFoldsEhFrameOnlyBranchTarget(argv[0]);
  ok &= testFlowNormalizerFoldsEhFrameTailBackIntoOwner(argv[0]);
  ok &= testFlowNormalizerMovesNonCfgTargetToTail(argv[0]);
  ok &= testFlowNormalizerClassifiesFinalIndirectBranchTailExit(argv[0]);
  ok &= testFlowNormalizerKeepsMiddleIndirectBranchUnresolved(argv[0]);
  ok &= testFlowNormalizerFillsDecodedBlockHole(argv[0]);
  ok &= testFlowNormalizerDoesNotJoinMissingBlocksWithoutFallthrough(argv[0]);
  ok &= testBasicBlockSuccessorsRequireBlockStarts(argv[0]);
  ok &= testFlowNormalizerRemovesInvalidBlockSuccessors(argv[0]);
  ok &= testFlowNormalizerSplitsDirectTargetInsideBlock(argv[0]);
  ok &= testFlowNormalizerSplitsFallthroughInsideBlock(argv[0]);
  ok &= testFlowNormalizerImportsDecodedColdDirectTarget(argv[0]);
  ok &= testFlowNormalizerKeepsTrapTerminal(argv[0]);
  ok &= testEhFrameTailSplitSplitsMergedGtirbFunction(argv[0]);
  ok &= testEhFrameTailSplitKeepsSingleFdeFunctionWhole(argv[0]);
  ok &= testEhFrameTailSplitSkipsFdeStartInsideBlock(argv[0]);
  ok &= testEhFrameTailSplitConfirmsIndependentGtirbFdeFunction(argv[0]);
  ok &= testEhFrameTailSplitDoesNotConfirmConditionalColdTarget(argv[0]);
  ok &= testFlowNormalizerFoldsColdFdeWithInternalBidirectionalFlow(argv[0]);
  ok &= testFlowNormalizerFoldsColdFdeReturningToOwnerInterior(argv[0]);
  ok &= testEhFrameTailSplitKeepsColdFragmentWithInternalFlowInMergedFunction(
      argv[0]);
  ok &= testEhFrameTailSplitConfirmsUnidirectionalTailTargetWithInternalBlocks(
      argv[0]);
  ok &= testEhFrameTailSplitKeepsMergedColdBlockReachedByConditionalBranch(
      argv[0]);
  ok &= testEhFrameTailSplitKeepsMergedColdBlockReturningToOwnerEntry(argv[0]);
  ok &= testEhFrameTailSplitMergedUnconditionalTailPreservesFlowXref(argv[0]);
  ok &= testEhFrameTailSplitKeepsMergedColdBlockWithExternalInteriorFlow(
      argv[0]);
  ok &= testEhFrameTailSplitOverlapDoesNotMissCrossRegionConflict(argv[0]);
  ok &= testFlowNormalizerFoldsColdFdeReturningToOwnerEntry(argv[0]);
  ok &= testFlowNormalizerFoldsTransitiveChainIntoRoot(argv[0]);
  ok &= testFlowNormalizerFallbackTailFlowRejectsCallTarget(argv[0]);
  return ok ? EXIT_SUCCESS : EXIT_FAILURE;
}
