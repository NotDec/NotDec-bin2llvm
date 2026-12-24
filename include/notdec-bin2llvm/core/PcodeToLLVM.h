#pragma once

#include "notdec-bin2llvm/core/Pcode.h"
#include "notdec-bin2llvm/link/NativeAddressResolver.h"

#include "llvm/IR/GlobalValue.h"

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace llvm {
class LLVMContext;
class Module;
} // namespace llvm

namespace notdec::bin2llvm {

enum class PcodeMemoryModel {
  GlobalArray,
  IntToPtr,
};

struct PcodeLoweringConfig {
  std::string ModuleName = "notdec.bin2llvm.pcode";
  std::string EntryFunctionName = "notdec_pcode";
  std::optional<uint64_t> EntryAddress;
  llvm::GlobalValue::LinkageTypes EntryFunctionLinkage =
      llvm::GlobalValue::ExternalLinkage;

  // GlobalArray keeps the old synthetic @notdec_ram object.  IntToPtr maps
  // P-Code RAM addresses to real LLVM pointers, which is better for native ELF
  // modules whose addresses should line up with debug info and relocations.
  PcodeMemoryModel MemoryModel = PcodeMemoryModel::GlobalArray;

  // Address-to-symbol table for already-confirmed functions in the same
  // generated module.  Raw Sleigh P-Code only gives CALL a target address, so
  // the module builder has to provide the symbol name when it knows one.
  //
  // All address tables (direct/internal calls, PLT stubs, indirect GOT
  // slots, PC thunks, code-address constants and external data slots)
  // live in this single resolver, built by buildNativeAddressResolver()
  // in discovery. The lowerer only queries it.
  NativeAddressResolver AddressResolver;
  // Borrowed resolver used by callers that already own the resolver (e.g.
  // buildConfirmedModule's per-function loop).  When set, the lowerer reads
  // from here instead of copying AddressResolver into every config.
  const NativeAddressResolver *AddressResolverPtr = nullptr;

  // Optional native block facts keyed by block start.  Native sparse functions
  // can have cold blocks far away from the entry, so contiguous P-Code order is
  // not always a valid fallthrough relation.  Ranges name the accepted block
  // body; successors name the accepted CFG edges.
  std::unordered_map<uint64_t, uint64_t> BlockRanges;
  std::unordered_map<uint64_t, std::vector<uint64_t>> BlockSuccessors;
};

inline const NativeAddressResolver &
pcodeAddressResolver(const PcodeLoweringConfig &config) {
  return config.AddressResolverPtr != nullptr ? *config.AddressResolverPtr
                                              : config.AddressResolver;
}

std::unique_ptr<llvm::Module>
buildPcodeModule(llvm::LLVMContext &context, const PcodeProgram &program,
                 const PcodeLoweringConfig &config, std::string &errorMessage);

bool appendPcodeFunction(llvm::LLVMContext &context, llvm::Module &module,
                         const PcodeProgram &program,
                         const PcodeLoweringConfig &config,
                         std::string &errorMessage);

} // namespace notdec::bin2llvm
