#pragma once

#include "notdec-bin2llvm/core/Pcode.h"

#include <cstdint>
#include <filesystem>
#include <iosfwd>
#include <memory>
#include <optional>
#include <utility>
#include <string>
#include <vector>

namespace ghidra {
class LoadImage;
} // namespace ghidra

namespace notdec::bin2llvm {

// SleighSpecOptions names the architecture files needed by libsla.  Native
// binary loading and instruction selection stay outside this struct, so the
// same Sleigh setup can be reused by byte-level tests and real ELF lifting.
struct SleighSpecOptions {
  std::string SlaFileName;
  std::optional<std::string> RootSlaDir;
  std::optional<std::string> PspecFileName;
};

// SleighInstructionSummary is the smallest decode result used by native
// recursive analysis.  It intentionally keeps operands as display text for now:
// CFG and xref recovery need stricter target handling before operands become
// shared state.
struct SleighInstructionSummary {
  uint64_t Address = 0;
  uint64_t Size = 0;
  std::string Mnemonic;
  std::string Body;
};

// SleighInstructionDecode keeps the instruction display facts and matching
// raw P-Code from one bounded decode pass.  Native CFG recovery uses this to
// avoid initializing Sleigh twice for the same seed.
struct SleighInstructionDecode {
  std::vector<SleighInstructionSummary> Instructions;
  PcodeProgram Pcode;
};

// SleighInstructionDecoder owns one initialized Sleigh engine and reuses it for
// many bounded native decode requests.  Native discovery decodes thousands of
// tiny seed ranges, so reparsing the .sla/.pspec for every seed is much more
// expensive than the actual instruction work.
class SleighInstructionDecoder {
public:
  SleighInstructionDecoder(ghidra::LoadImage &loadImage,
                           const SleighSpecOptions &options,
                           std::ostream &errorStream);
  ~SleighInstructionDecoder();

  SleighInstructionDecoder(const SleighInstructionDecoder &) = delete;
  SleighInstructionDecoder &
  operator=(const SleighInstructionDecoder &) = delete;

  bool isValid() const;
  SleighInstructionDecode decode(uint64_t address, uint64_t maxInstructions,
                                 uint64_t maxBytes, std::ostream &errorStream,
                                 bool includeMetadata = true);

  // Collect p-code for one range set with the decoder's already initialized
  // engine.  Native function lifting walks hundreds of functions; reparsing
  // the .sla for each of them costs more than the actual lifting.
  PcodeProgram collectPcode(const std::vector<std::pair<uint64_t, uint64_t>>
                                &ranges,
                            bool preserveRangeOrder,
                            std::ostream &errorStream);

private:
  struct Impl;
  std::unique_ptr<Impl> Pimpl;
};

std::optional<std::filesystem::path>
findSleighSpecPath(const std::string &fileName,
                   const std::optional<std::string> &rootDir);

PcodeProgram collectSleighPcode(ghidra::LoadImage &loadImage,
                                const SleighSpecOptions &options,
                                uint64_t address, uint64_t length,
                                std::ostream &errorStream);

PcodeProgram
collectSleighPcodeRanges(ghidra::LoadImage &loadImage,
                         const SleighSpecOptions &options,
                         const std::vector<std::pair<uint64_t, uint64_t>>
                             &ranges,
                         std::ostream &errorStream,
                         bool preserveRangeOrder = false);

std::vector<SleighInstructionSummary>
collectSleighInstructionSummaries(ghidra::LoadImage &loadImage,
                                  const SleighSpecOptions &options,
                                  uint64_t address, uint64_t maxInstructions,
                                  uint64_t maxBytes,
                                  std::ostream &errorStream);

SleighInstructionDecode
collectSleighInstructionDecode(ghidra::LoadImage &loadImage,
                               const SleighSpecOptions &options,
                               uint64_t address, uint64_t maxInstructions,
                               uint64_t maxBytes, std::ostream &errorStream);

} // namespace notdec::bin2llvm
