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

// Rewrites jump-table switches whose condition is a table load
// (`switch (*(i32/i64 *)(table + idx * stride))`) into a direct switch on the
// original index (or the pre-offset base value) using the constant table bytes
// from `.rodata` and a proven dominating unsigned bound on the index.
struct NativeJumpTableSwitchIndexOptions {
  const NativeAddressResolver *Resolver = nullptr;
  const std::set<std::string> *SkipFunctions = nullptr;
  // Upper cap on table entries read from read-only memory.
  uint64_t MaxTableEntries = 4096;
};

struct NativeJumpTableSwitchIndexSummary {
  uint64_t SwitchesRewritten = 0;
  uint64_t CasesEmitted = 0;
  uint64_t TableEntriesRead = 0;
};

NativeJumpTableSwitchIndexSummary
runNativeJumpTableSwitchIndex(
    llvm::Module &module,
    const NativeJumpTableSwitchIndexOptions &options);

void printNativeJumpTableSwitchIndexSummary(
    const NativeJumpTableSwitchIndexSummary &summary, llvm::raw_ostream &os);

} // namespace notdec::bin2llvm
