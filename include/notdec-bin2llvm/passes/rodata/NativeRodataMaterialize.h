#pragma once

#include <cstdint>
#include <set>
#include <string>

namespace llvm {
class Module;
class raw_ostream;
} // namespace llvm

namespace notdec::bin2llvm {

class NativeAddressResolver;

// Materializes referenced immutable read-only data (notably .rodata C strings
// and constant tables) into LLVM constant GlobalVariables so the emitted .ll is
// self-contained and downstream decompilers recover literals directly.
// Runs late (after register interface rewrite / interface pruning) and before
// final cleanup.
struct NativeRodataMaterializeOptions {
  const NativeAddressResolver *Resolver = nullptr;
  const std::set<std::string> *SkipFunctions = nullptr;
  bool MaterializeStrings = true;
  bool MaterializeDirectData = true;
  bool MaterializeVTables = true;
  // Upper bounds (bytes) for materialized string literals and direct data
  // globals.  Strings include the terminating NUL byte.
  uint64_t MaxStringBytes = 4096;
  uint64_t MaxDataBytes = 4096;
};

struct NativeRodataMaterializeSummary {
  uint64_t IntToPtrRewritten = 0;
  uint64_t ConstantExprIntToPtrRewritten = 0;
  uint64_t CallArgumentStringsRewritten = 0;
  uint64_t OtherOperandStringsRewritten = 0;
  uint64_t StringGlobalsCreated = 0;
  uint64_t DataGlobalsCreated = 0;
  uint64_t DataGlobalsUpgraded = 0;
  uint64_t IntToPtrDataRewritten = 0;
  uint64_t SkippedAmbiguousData = 0;
  uint64_t VTableGlobalsCreated = 0;
  uint64_t VTableAddressPointsRewritten = 0;
};

NativeRodataMaterializeSummary
runNativeRodataMaterialize(llvm::Module &module,
                           const NativeRodataMaterializeOptions &options);

void printNativeRodataMaterializeSummary(
    const NativeRodataMaterializeSummary &summary, llvm::raw_ostream &os);

} // namespace notdec::bin2llvm
