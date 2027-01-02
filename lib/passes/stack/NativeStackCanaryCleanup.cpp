#include "notdec-bin2llvm/passes/stack/NativeStackCanaryCleanup.h"

#include "core/NotDecMetadata.h"

#include "notdec-bin2llvm/abi/NativeAbi.h"
#include "notdec-bin2llvm/abi/NativeExternalPrototype.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialRead.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialWrite.h"
#include "notdec-bin2llvm/passes/stack/NativeFrameUtils.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalAlias.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"

#include <cstdlib>
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/IR/ValueHandle.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Utils/Local.h"

#include <algorithm>
#include <iterator>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <vector>

namespace notdec::bin2llvm {
namespace {

// Compiler stack canaries are loaded from ABI-specific TLS slots.  Keep the
// base register and offset together so the cleanup stays narrow: these loads
// are only removed after the surrounding __stack_chk_fail edge also matches.
struct TlsCanarySpec {
  const char *BaseRegister = "";
  int64_t Offset = 0;
};

constexpr TlsCanarySpec TlsCanarySpecs[] = {
    {"FS_OFFSET", 40}, // x86-64 glibc
    {"GS_OFFSET", 20}, // i386 glibc
};

struct TlsCanaryAddress {
  llvm::LoadInst *BaseLoad = nullptr;
  std::set<llvm::Instruction *> AddressChain;
};

struct CanaryConditionMatch {
  bool TrueMeansEqual = false;
  llvm::ICmpInst *EqualCmp = nullptr;
  llvm::SmallVector<llvm::StoreInst *, 2> FlagStores;
};

bool accessMatchesRegister(const llvm::MDNode *access,
                           llvm::StringRef registerName) {
  if (access == nullptr) {
    return false;
  }
  if (auto name = mdField(access, "name")) {
    if (*name == registerName) {
      return true;
    }
  }
  if (auto base = mdField(access, "base")) {
    return *base == registerName;
  }
  return false;
}

std::string registerName(const llvm::GlobalVariable &global) {
  if (auto name = mdField(global.getMetadata("notdec.register"), "name")) {
    if (!name->empty()) {
      return *name;
    }
  }
  return global.getName().str();
}

bool loadReadsRegister(const llvm::LoadInst &load,
                       llvm::StringRef wantedRegister) {
  if (accessMatchesRegister(load.getMetadata("notdec.register.access"),
                            wantedRegister)) {
    return true;
  }
  if (accessMatchesRegister(
          load.getMetadata("notdec.register.summary_ssa.entry"),
          wantedRegister)) {
    return true;
  }
  auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
      load.getPointerOperand()->stripPointerCasts());
  return global != nullptr &&
         global->getMetadata("notdec.register") != nullptr &&
         registerName(*global) == wantedRegister;
}

bool storeWritesRegister(const llvm::StoreInst &store,
                         llvm::StringRef wantedRegister) {
  if (accessMatchesRegister(store.getMetadata("notdec.register.access"),
                            wantedRegister)) {
    return true;
  }
  auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
      store.getPointerOperand()->stripPointerCasts());
  return global != nullptr &&
         global->getMetadata("notdec.register") != nullptr &&
         registerName(*global) == wantedRegister;
}

bool isZeroFlagRegisterName(llvm::StringRef name) {
  return name == "ZF" || name == "ZR" || name == "tmpZR";
}

bool storeWritesZeroFlag(const llvm::StoreInst &store) {
  if (store.isVolatile() || store.isAtomic()) {
    return false;
  }
  if (auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
          store.getPointerOperand()->stripPointerCasts());
      global != nullptr && global->getMetadata("notdec.register") != nullptr &&
      isZeroFlagRegisterName(registerName(*global))) {
    return true;
  }
  return storeWritesRegister(store, "ZF") ||
         storeWritesRegister(store, "ZR") ||
         storeWritesRegister(store, "tmpZR");
}

bool loadReadsZeroFlag(const llvm::LoadInst &load) {
  return loadReadsRegister(load, "ZF") || loadReadsRegister(load, "ZR") ||
         loadReadsRegister(load, "tmpZR");
}

bool phiNamesRegister(const llvm::PHINode &phi, llvm::StringRef registerName) {
  return accessMatchesRegister(phi.getMetadata("notdec.register.summary_ssa.phi"),
                               registerName);
}

std::optional<int64_t> signedConstantValue(llvm::Value *value) {
  auto *constant = llvm::dyn_cast<llvm::ConstantInt>(value);
  if (constant == nullptr || constant->getBitWidth() > 64) {
    return std::nullopt;
  }
  return constant->getSExtValue();
}

llvm::Value *stripSameAddressSpacePointerCasts(llvm::Value *value) {
  llvm::SmallPtrSet<llvm::Value *, 8> seen;
  while (value != nullptr && seen.insert(value).second) {
    if (llvm::isa<llvm::AddrSpaceCastOperator>(value)) {
      break;
    }
    if (auto *cast = llvm::dyn_cast<llvm::BitCastOperator>(value)) {
      value = cast->getOperand(0);
      continue;
    }
    if (auto *gep = llvm::dyn_cast<llvm::GEPOperator>(value)) {
      if (gep->hasAllZeroIndices()) {
        value = gep->getPointerOperand();
        continue;
      }
    }
    break;
  }
  return value;
}

bool fitsPointerSignedOffset(int64_t offset, unsigned width) {
  if (width == 32) {
    return offset >= std::numeric_limits<int32_t>::min() &&
           offset <= std::numeric_limits<int32_t>::max();
  }
  return width == 64;
}

bool fitsSignedBitWidth(int64_t value, unsigned width) {
  if (width == 0) {
    return false;
  }
  if (width >= 64) {
    return true;
  }
  int64_t max = (int64_t{1} << (width - 1)) - 1;
  int64_t min = -max - 1;
  return value >= min && value <= max;
}

bool combinePointerOffset(int64_t lhs, int64_t rhs, bool subtract,
                          unsigned pointerWidth, int64_t &result) {
  bool overflow = subtract ? __builtin_sub_overflow(lhs, rhs, &result)
                           : __builtin_add_overflow(lhs, rhs, &result);
  if (overflow) {
    return false;
  }
  if (pointerWidth == 32 && !fitsPointerSignedOffset(result, 32)) {
    return false;
  }
  return true;
}

bool unknownValue(llvm::Value *value) {
  value = value->stripPointerCasts();
  if (llvm::isa<llvm::UndefValue>(value) ||
      llvm::isa<llvm::PoisonValue>(value)) {
    return true;
  }
  auto *freeze = llvm::dyn_cast<llvm::FreezeInst>(value);
  return freeze != nullptr &&
         (llvm::isa<llvm::UndefValue>(freeze->getOperand(0)) ||
          llvm::isa<llvm::PoisonValue>(freeze->getOperand(0)));
}

std::optional<int64_t>
integerOffsetFromBase(llvm::Value *value, llvm::Value *base,
                      std::set<llvm::Value *> &seen,
                      std::set<llvm::Instruction *> &chain) {
  value = value->stripPointerCasts();
  if (value == base) {
    return 0;
  }
  if (!seen.insert(value).second) {
    return std::nullopt;
  }

  auto *op = llvm::dyn_cast<llvm::Operator>(value);
  if (op == nullptr) {
    return std::nullopt;
  }

  std::optional<int64_t> result;
  if (op->getOpcode() == llvm::Instruction::Add) {
    if (auto lhs =
            integerOffsetFromBase(op->getOperand(0), base, seen, chain)) {
      if (auto rhs = signedConstantValue(op->getOperand(1))) {
        result = *lhs + *rhs;
      }
    }
    if (!result) {
      if (auto rhs =
              integerOffsetFromBase(op->getOperand(1), base, seen, chain)) {
        if (auto lhs = signedConstantValue(op->getOperand(0))) {
          result = *lhs + *rhs;
        }
      }
    }
  } else if (op->getOpcode() == llvm::Instruction::Sub) {
    if (auto lhs =
            integerOffsetFromBase(op->getOperand(0), base, seen, chain)) {
      if (auto rhs = signedConstantValue(op->getOperand(1))) {
        result = *lhs - *rhs;
      }
    }
  } else if (op->getOpcode() == llvm::Instruction::ZExt) {
    result = integerOffsetFromBase(op->getOperand(0), base, seen, chain);
  }

  if (result) {
    if (auto *instruction = llvm::dyn_cast<llvm::Instruction>(value)) {
      chain.insert(instruction);
    }
  }
  return result;
}

bool valueIsTlsBase(llvm::Value *value, const TlsCanarySpec &spec,
                    llvm::SmallPtrSetImpl<llvm::Value *> &visiting,
                    llvm::DenseMap<const llvm::Value *, bool> &cache,
                    std::set<llvm::Instruction *> &chain,
                    llvm::LoadInst **baseLoad) {
  value = value->stripPointerCasts();
  auto cached = cache.find(value);
  if (cached != cache.end()) {
    return cached->second;
  }
  if (!visiting.insert(value).second) {
    return false;
  }
  auto finish = [&](bool result) {
    visiting.erase(value);
    cache[value] = result;
    return result;
  };

  auto *load = llvm::dyn_cast<llvm::LoadInst>(value);
  if (load != nullptr && loadReadsRegister(*load, spec.BaseRegister)) {
    if (baseLoad != nullptr && *baseLoad == nullptr) {
      *baseLoad = load;
    }
    chain.insert(load);
    return finish(true);
  }

  auto *phi = llvm::dyn_cast<llvm::PHINode>(value);
  if (phi == nullptr) {
    return finish(false);
  }

  // Unknown TLS inputs are allowed, but concrete constants are not: treating
  // zero as a TLS base would invent a real canary address such as inttoptr(40).
  bool sawTlsInput = false;
  for (llvm::Value *incoming : phi->incoming_values()) {
    if (unknownValue(incoming)) {
      continue;
    }
    if (visiting.count(incoming->stripPointerCasts()) != 0) {
      continue;
    }
    if (!valueIsTlsBase(incoming, spec, visiting, cache, chain, baseLoad)) {
      return finish(false);
    }
    sawTlsInput = true;
  }
  if (!sawTlsInput) {
    return finish(false);
  }
  chain.insert(phi);
  return finish(true);
}

std::optional<int64_t> integerOffsetFromTlsBase(
    llvm::Value *value, const TlsCanarySpec &spec,
    llvm::SmallPtrSetImpl<llvm::Value *> &visiting,
    llvm::DenseMap<const llvm::Value *, std::optional<int64_t>> &cache,
    llvm::SmallPtrSetImpl<llvm::Value *> &baseVisiting,
    llvm::DenseMap<const llvm::Value *, bool> &baseCache,
    std::set<llvm::Instruction *> &chain, llvm::LoadInst **baseLoad) {
  value = value->stripPointerCasts();
  auto cached = cache.find(value);
  if (cached != cache.end()) {
    return cached->second;
  }
  if (!visiting.insert(value).second) {
    return std::nullopt;
  }
  auto finish = [&](std::optional<int64_t> result) {
    visiting.erase(value);
    cache[value] = result;
    return result;
  };

  if (valueIsTlsBase(value, spec, baseVisiting, baseCache, chain, baseLoad)) {
    return finish(0);
  }

  if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
    bool sawInput = false;
    for (llvm::Value *incoming : phi->incoming_values()) {
      if (unknownValue(incoming)) {
        continue;
      }
      if (visiting.count(incoming->stripPointerCasts()) != 0) {
        continue;
      }
      std::optional<int64_t> incomingOffset =
          integerOffsetFromTlsBase(incoming, spec, visiting, cache, baseVisiting,
                                   baseCache, chain, baseLoad);
      if (!incomingOffset) {
        return finish(std::nullopt);
      }
      if (*incomingOffset != spec.Offset) {
        return finish(std::nullopt);
      }
      sawInput = true;
    }
    if (!sawInput) {
      return finish(std::nullopt);
    }
    chain.insert(phi);
    return finish(spec.Offset);
  }

  auto *op = llvm::dyn_cast<llvm::Operator>(value);
  if (op == nullptr) {
    return finish(std::nullopt);
  }

  std::optional<int64_t> result;
  if (op->getOpcode() == llvm::Instruction::Add) {
    if (auto lhs = integerOffsetFromTlsBase(
            op->getOperand(0), spec, visiting, cache, baseVisiting, baseCache,
            chain, baseLoad)) {
      if (auto rhs = signedConstantValue(op->getOperand(1))) {
        result = *lhs + *rhs;
      }
    }
    if (!result) {
      if (auto rhs = integerOffsetFromTlsBase(
              op->getOperand(1), spec, visiting, cache, baseVisiting, baseCache,
              chain, baseLoad)) {
        if (auto lhs = signedConstantValue(op->getOperand(0))) {
          result = *lhs + *rhs;
        }
      }
    }
  } else if (op->getOpcode() == llvm::Instruction::Sub) {
    if (auto lhs = integerOffsetFromTlsBase(
            op->getOperand(0), spec, visiting, cache, baseVisiting, baseCache,
            chain, baseLoad)) {
      if (auto rhs = signedConstantValue(op->getOperand(1))) {
        result = *lhs - *rhs;
      }
    }
  } else if (op->getOpcode() == llvm::Instruction::ZExt) {
    result = integerOffsetFromTlsBase(op->getOperand(0), spec, visiting, cache,
                                      baseVisiting, baseCache, chain, baseLoad);
  }

  if (result) {
    if (auto *instruction = llvm::dyn_cast<llvm::Instruction>(value)) {
      chain.insert(instruction);
    }
  }
  return finish(result);
}

llvm::Value *intToPtrIntegerOperand(llvm::Value *pointer) {
  if (auto *inst = llvm::dyn_cast<llvm::IntToPtrInst>(pointer)) {
    return inst->getOperand(0);
  }
  if (auto *constant = llvm::dyn_cast<llvm::ConstantExpr>(pointer)) {
    if (constant->getOpcode() == llvm::Instruction::IntToPtr) {
      return constant->getOperand(0);
    }
  }
  pointer = pointer->stripPointerCasts();
  if (auto *inst = llvm::dyn_cast<llvm::IntToPtrInst>(pointer)) {
    return inst->getOperand(0);
  }
  if (auto *constant = llvm::dyn_cast<llvm::ConstantExpr>(pointer)) {
    if (constant->getOpcode() == llvm::Instruction::IntToPtr) {
      return constant->getOperand(0);
    }
  }
  return nullptr;
}

std::optional<int64_t>
pointerOffsetFromIntegerBase(llvm::Value *pointer, llvm::Value *base,
                             std::set<llvm::Instruction *> &addressChain) {
  if (auto *inst = llvm::dyn_cast<llvm::Instruction>(pointer)) {
    addressChain.insert(inst);
  }
  llvm::Value *integer = intToPtrIntegerOperand(pointer);
  if (integer == nullptr) {
    return std::nullopt;
  }
  std::set<llvm::Value *> seen;
  return integerOffsetFromBase(integer, base, seen, addressChain);
}

std::optional<TlsCanaryAddress>
findTlsCanaryIntegerAddress(llvm::LoadInst &load,
                            const TlsCanarySpec &spec) {
  std::set<llvm::Instruction *> addressChain;
  if (auto *inst =
          llvm::dyn_cast<llvm::Instruction>(load.getPointerOperand())) {
    addressChain.insert(inst);
  }

  llvm::Value *integer = intToPtrIntegerOperand(load.getPointerOperand());
  if (integer == nullptr) {
    return std::nullopt;
  }

  llvm::SmallPtrSet<llvm::Value *, 16> visiting;
  llvm::SmallPtrSet<llvm::Value *, 16> baseVisiting;
  llvm::DenseMap<const llvm::Value *, std::optional<int64_t>> cache;
  llvm::DenseMap<const llvm::Value *, bool> baseCache;
  TlsCanaryAddress address;
  address.AddressChain = std::move(addressChain);
  std::optional<int64_t> offset = integerOffsetFromTlsBase(
      integer, spec, visiting, cache, baseVisiting, baseCache,
      address.AddressChain, &address.BaseLoad);
  if (offset && *offset == spec.Offset) {
    return address;
  }
  return std::nullopt;
}

bool stackAllocaPointer(llvm::Value *value, std::set<llvm::Value *> &seen,
                        const llvm::DataLayout *layout) {
  value = value->stripPointerCasts();
  if (!seen.insert(value).second) {
    return false;
  }

  auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(value);
  if (alloca != nullptr) {
    return isNativeStackAlloca(*alloca, /*includeAligned=*/true,
                               /*includeShadow=*/false);
  }
  if (auto *gep = llvm::dyn_cast<llvm::GEPOperator>(value)) {
    return stackAllocaPointer(gep->getPointerOperand(), seen, layout);
  }

  auto *op = llvm::dyn_cast<llvm::Operator>(value);
  if (op == nullptr) {
    return false;
  }
  if (layout == nullptr) {
    if (auto *inst = llvm::dyn_cast<llvm::Instruction>(value)) {
      if (llvm::Module *module = inst->getModule()) {
        layout = &module->getDataLayout();
      }
    }
  }
  unsigned opcode = op->getOpcode();
  if (opcode == llvm::Instruction::IntToPtr) {
    if (layout == nullptr) {
      return false;
    }
    auto *pointerType = llvm::dyn_cast<llvm::PointerType>(op->getType());
    auto *integerType =
        llvm::dyn_cast<llvm::IntegerType>(op->getOperand(0)->getType());
    if (pointerType == nullptr || integerType == nullptr ||
        integerType->getBitWidth() <
            layout->getPointerSizeInBits(pointerType->getAddressSpace())) {
      return false;
    }
  } else if (opcode == llvm::Instruction::PtrToInt) {
    if (layout == nullptr) {
      return false;
    }
    auto *integerType = llvm::dyn_cast<llvm::IntegerType>(op->getType());
    auto *pointerType =
        llvm::dyn_cast<llvm::PointerType>(op->getOperand(0)->getType());
    if (integerType == nullptr || pointerType == nullptr ||
        integerType->getBitWidth() <
            layout->getPointerSizeInBits(pointerType->getAddressSpace())) {
      return false;
    }
  } else if (opcode == llvm::Instruction::ZExt) {
    if (layout == nullptr) {
      return false;
    }
    auto *sourceType =
        llvm::dyn_cast<llvm::IntegerType>(op->getOperand(0)->getType());
    auto *destinationType = llvm::dyn_cast<llvm::IntegerType>(op->getType());
    if (sourceType == nullptr || destinationType == nullptr ||
        destinationType->getBitWidth() <= sourceType->getBitWidth() ||
        sourceType->getBitWidth() < layout->getPointerSizeInBits(0)) {
      return false;
    }
  } else if (opcode != llvm::Instruction::And) {
    return false;
  }
  return llvm::any_of(op->operands(), [&](llvm::Use &operand) {
    return stackAllocaPointer(operand.get(), seen, layout);
  });
}

bool stackAllocaPointer(llvm::Value *value) {
  std::set<llvm::Value *> seen;
  return stackAllocaPointer(value, seen, nullptr);
}

unsigned pointerWidthForPointerValue(llvm::Value *pointer) {
  if (pointer == nullptr) {
    return 0;
  }
  auto *pointerType = llvm::dyn_cast<llvm::PointerType>(pointer->getType());
  if (pointerType == nullptr) {
    return 0;
  }
  if (auto *inst = llvm::dyn_cast<llvm::Instruction>(pointer)) {
    llvm::Function *function = inst->getFunction();
    if (function != nullptr && function->getParent() != nullptr) {
      return function->getParent()->getDataLayout().getPointerSizeInBits(
          pointerType->getAddressSpace());
    }
  }
  return 0;
}

std::optional<int64_t> offsetFromFramePointer(llvm::Value *value,
                                              std::set<llvm::Value *> &seen,
                                              unsigned pointerWidth) {
  value = value->stripPointerCasts();
  if (!seen.insert(value).second) {
    return std::nullopt;
  }

  auto *load = llvm::dyn_cast<llvm::LoadInst>(value);
  if (load != nullptr &&
      (loadReadsRegister(*load, "RBP") || loadReadsRegister(*load, "EBP") ||
       loadReadsRegister(*load, "BP") || loadReadsRegister(*load, "x29"))) {
    return 0;
  }

  auto *op = llvm::dyn_cast<llvm::Operator>(value);
  if (op == nullptr) {
    return std::nullopt;
  }
  if (op->getOpcode() == llvm::Instruction::Add) {
    if (auto lhs = offsetFromFramePointer(op->getOperand(0), seen,
                                          pointerWidth)) {
      if (auto rhs = signedConstantValue(op->getOperand(1))) {
        int64_t result = 0;
        if (combinePointerOffset(*lhs, *rhs, /*subtract=*/false, pointerWidth,
                                 result)) {
          return result;
        }
        return std::nullopt;
      }
    }
    if (auto rhs = offsetFromFramePointer(op->getOperand(1), seen,
                                          pointerWidth)) {
      if (auto lhs = signedConstantValue(op->getOperand(0))) {
        int64_t result = 0;
        if (combinePointerOffset(*lhs, *rhs, /*subtract=*/false, pointerWidth,
                                 result)) {
          return result;
        }
        return std::nullopt;
      }
    }
  }
  if (op->getOpcode() == llvm::Instruction::Sub) {
    if (auto lhs = offsetFromFramePointer(op->getOperand(0), seen,
                                          pointerWidth)) {
      if (auto rhs = signedConstantValue(op->getOperand(1))) {
        int64_t result = 0;
        if (combinePointerOffset(*lhs, *rhs, /*subtract=*/true, pointerWidth,
                                 result)) {
          return result;
        }
        return std::nullopt;
      }
    }
  }
  return std::nullopt;
}

bool framePointerSavedCanaryPointer(llvm::Value *pointer) {
  llvm::Value *integer = intToPtrIntegerOperand(pointer);
  if (integer == nullptr) {
    return false;
  }
  unsigned pointerWidth = pointerWidthForPointerValue(pointer);
  if (pointerWidth == 0 && integer->getType()->isIntegerTy()) {
    pointerWidth = integer->getType()->getIntegerBitWidth();
  }
  std::set<llvm::Value *> seen;
  std::optional<int64_t> offset =
      offsetFromFramePointer(integer, seen, pointerWidth);
  if (pointerWidth == 32 && offset &&
      !fitsPointerSignedOffset(*offset, 32)) {
    return false;
  }
  return offset && *offset < 0;
}

bool isFramePointerRegister(const llvm::GlobalVariable &global,
                            llvm::StringRef stackPointerRegister) {
  if (global.getMetadata("notdec.register") == nullptr) {
    return false;
  }
  llvm::StringRef name = registerName(global);
  return name == "RBP" || name == "EBP" || name == "BP" ||
         name == "x29" ||
         (!stackPointerRegister.empty() && name == stackPointerRegister);
}

std::optional<std::pair<llvm::GlobalVariable *, int64_t>>
framePointerRegisterOffsetFromInteger(llvm::Value *value,
                                      llvm::StringRef stackPointerRegister,
                                      std::set<llvm::Value *> &seen,
                                      unsigned pointerWidth) {
  value = value->stripPointerCasts();
  if (!seen.insert(value).second) {
    return std::nullopt;
  }

  if (auto *load = llvm::dyn_cast<llvm::LoadInst>(value)) {
    auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
        load->getPointerOperand()->stripPointerCasts());
    if (global != nullptr &&
        isFramePointerRegister(*global, stackPointerRegister)) {
      return std::make_pair(global, int64_t{0});
    }
    return std::nullopt;
  }

  auto *op = llvm::dyn_cast<llvm::Operator>(value);
  if (op == nullptr) {
    return std::nullopt;
  }
  if (op->getOpcode() == llvm::Instruction::Add) {
    if (auto base = framePointerRegisterOffsetFromInteger(
            op->getOperand(0), stackPointerRegister, seen, pointerWidth)) {
      if (auto offset = signedConstantValue(op->getOperand(1))) {
        int64_t result = 0;
        if (!combinePointerOffset(base->second, *offset, /*subtract=*/false,
                                  pointerWidth, result)) {
          return std::nullopt;
        }
        base->second = result;
        return base;
      }
    }
    if (auto base = framePointerRegisterOffsetFromInteger(
            op->getOperand(1), stackPointerRegister, seen, pointerWidth)) {
      if (auto offset = signedConstantValue(op->getOperand(0))) {
        int64_t result = 0;
        if (!combinePointerOffset(base->second, *offset, /*subtract=*/false,
                                  pointerWidth, result)) {
          return std::nullopt;
        }
        base->second = result;
        return base;
      }
    }
  }
  if (op->getOpcode() == llvm::Instruction::Sub) {
    if (auto base = framePointerRegisterOffsetFromInteger(
            op->getOperand(0), stackPointerRegister, seen, pointerWidth)) {
      if (auto offset = signedConstantValue(op->getOperand(1))) {
        int64_t result = 0;
        if (!combinePointerOffset(base->second, *offset, /*subtract=*/true,
                                  pointerWidth, result)) {
          return std::nullopt;
        }
        base->second = result;
        return base;
      }
    }
  }
  return std::nullopt;
}

std::optional<std::pair<llvm::GlobalVariable *, int64_t>>
framePointerRegisterOffset(llvm::Value *pointer,
                           llvm::StringRef stackPointerRegister) {
  llvm::Value *integer = intToPtrIntegerOperand(pointer);
  if (integer == nullptr) {
    return std::nullopt;
  }
  unsigned pointerWidth = pointerWidthForPointerValue(pointer);
  if (pointerWidth == 0 && integer->getType()->isIntegerTy()) {
    pointerWidth = integer->getType()->getIntegerBitWidth();
  }
  std::set<llvm::Value *> seen;
  return framePointerRegisterOffsetFromInteger(integer, stackPointerRegister,
                                               seen, pointerWidth);
}

std::optional<int64_t> offsetFromRegister(llvm::Value *value,
                                          llvm::StringRef registerName,
                                          std::set<llvm::Value *> &seen,
                                          unsigned pointerWidth) {
  value = value->stripPointerCasts();
  if (!seen.insert(value).second) {
    return std::nullopt;
  }

  auto *load = llvm::dyn_cast<llvm::LoadInst>(value);
  if (load != nullptr && loadReadsRegister(*load, registerName)) {
    return 0;
  }
  auto *phi = llvm::dyn_cast<llvm::PHINode>(value);
  if (phi != nullptr && phiNamesRegister(*phi, registerName)) {
    return 0;
  }

  auto *op = llvm::dyn_cast<llvm::Operator>(value);
  if (op == nullptr) {
    return std::nullopt;
  }
  if (op->getOpcode() == llvm::Instruction::Add) {
    if (auto lhs = offsetFromRegister(op->getOperand(0), registerName, seen,
                                      pointerWidth)) {
      if (auto rhs = signedConstantValue(op->getOperand(1))) {
        int64_t result = 0;
        if (combinePointerOffset(*lhs, *rhs, /*subtract=*/false, pointerWidth,
                                 result)) {
          return result;
        }
        return std::nullopt;
      }
    }
    if (auto rhs = offsetFromRegister(op->getOperand(1), registerName, seen,
                                      pointerWidth)) {
      if (auto lhs = signedConstantValue(op->getOperand(0))) {
        int64_t result = 0;
        if (combinePointerOffset(*lhs, *rhs, /*subtract=*/false, pointerWidth,
                                 result)) {
          return result;
        }
        return std::nullopt;
      }
    }
  }
  if (op->getOpcode() == llvm::Instruction::Sub) {
    if (auto lhs = offsetFromRegister(op->getOperand(0), registerName, seen,
                                      pointerWidth)) {
      if (auto rhs = signedConstantValue(op->getOperand(1))) {
        int64_t result = 0;
        if (combinePointerOffset(*lhs, *rhs, /*subtract=*/true, pointerWidth,
                                 result)) {
          return result;
        }
        return std::nullopt;
      }
    }
  }
  return std::nullopt;
}

bool stackPointerSavedCanaryPointer(llvm::Value *pointer,
                                    llvm::StringRef stackPointerRegister) {
  if (stackPointerRegister.empty()) {
    return false;
  }
  llvm::Value *integer = intToPtrIntegerOperand(pointer);
  if (integer == nullptr) {
    return false;
  }
  unsigned pointerWidth = pointerWidthForPointerValue(pointer);
  if (pointerWidth == 0 && integer->getType()->isIntegerTy()) {
    pointerWidth = integer->getType()->getIntegerBitWidth();
  }
  std::set<llvm::Value *> seen;
  std::optional<int64_t> offset =
      offsetFromRegister(integer, stackPointerRegister, seen, pointerWidth);
  if (pointerWidth == 32 && offset &&
      !fitsPointerSignedOffset(*offset, 32)) {
    return false;
  }
  // Raw lifted x64 can still address the saved canary from the current RSP
  // before stack-frame localization, so the offset may be positive or negative.
  return offset && *offset != 0;
}

// Function-level `!notdec.canary.check_removed` payload schema.  The node is
// a temporary Phase 1 -> Phase 3 handoff that records which stack-canary check
// was actually removed by this pass:
//   !{ <entry>, ... }
// where an entry is either an exact native-frame slot identity
//   !{ !"slot", !"<frame-alloca-name>", i64 <slot-offset> }
// or, when the removed check's saved-load address could not be resolved to a
// native frame alloca (e.g. raw `%RSP + const` before stack-clash probing was
// rewritten), a raw stack-pointer phase marker
//   !{ !"raw_sp" }
// An empty `!{}` carries no slot identity proof and must not enable the
// orphan-prologue fast path.
constexpr const char *CanaryCheckRemovedMetadataName =
    "notdec.canary.check_removed";

bool isRawSpCanaryCheckRemovedEntry(const llvm::MDNode *entry) {
  if (entry == nullptr || entry->getNumOperands() != 1) {
    return false;
  }
  auto *tag =
      llvm::dyn_cast_or_null<llvm::MDString>(entry->getOperand(0).get());
  return tag != nullptr && tag->getString() == "raw_sp";
}

bool isExactCanarySlotEntry(const llvm::MDNode *entry,
                            llvm::StringRef frameName, int64_t slotOffset) {
  if (entry == nullptr || entry->getNumOperands() != 3) {
    return false;
  }
  auto *tag =
      llvm::dyn_cast_or_null<llvm::MDString>(entry->getOperand(0).get());
  auto *frame =
      llvm::dyn_cast_or_null<llvm::MDString>(entry->getOperand(1).get());
  auto *offsetMetadata = llvm::dyn_cast_or_null<llvm::ConstantAsMetadata>(
      entry->getOperand(2).get());
  if (tag == nullptr || frame == nullptr || offsetMetadata == nullptr ||
      tag->getString() != "slot" || frame->getString() != frameName) {
    return false;
  }
  auto *offset =
      llvm::dyn_cast_or_null<llvm::ConstantInt>(offsetMetadata->getValue());
  return offset != nullptr && offset->getType()->isIntegerTy(64) &&
         offset->getSExtValue() == slotOffset;
}

bool canaryCheckRemovedMetadataHasRawSp(const llvm::MDNode *metadata) {
  if (metadata == nullptr) {
    return false;
  }
  for (unsigned index = 0; index < metadata->getNumOperands(); ++index) {
    auto *entry = llvm::dyn_cast_or_null<llvm::MDNode>(
        metadata->getOperand(index).get());
    if (entry != nullptr && isRawSpCanaryCheckRemovedEntry(entry)) {
      return true;
    }
  }
  return false;
}

bool canaryCheckRemovedMetadataHasExactSlot(const llvm::MDNode *metadata,
                                            llvm::StringRef frameName,
                                            int64_t slotOffset) {
  if (metadata == nullptr) {
    return false;
  }
  for (unsigned index = 0; index < metadata->getNumOperands(); ++index) {
    auto *entry = llvm::dyn_cast_or_null<llvm::MDNode>(
        metadata->getOperand(index).get());
    if (entry != nullptr &&
        isExactCanarySlotEntry(entry, frameName, slotOffset)) {
      return true;
    }
  }
  return false;
}

void recordCanaryCheckRemovedProof(llvm::Function &function,
                                   llvm::StringRef frameName,
                                   std::optional<int64_t> slotOffset) {
  llvm::LLVMContext &context = function.getContext();
  llvm::MDNode *existing =
      function.getMetadata(CanaryCheckRemovedMetadataName);
  llvm::SmallVector<llvm::Metadata *, 4> entries;
  if (existing != nullptr) {
    entries.reserve(existing->getNumOperands() + 1);
    for (unsigned index = 0; index < existing->getNumOperands(); ++index) {
      entries.push_back(existing->getOperand(index).get());
    }
  }
  if (slotOffset) {
    if (!canaryCheckRemovedMetadataHasExactSlot(existing, frameName,
                                                *slotOffset)) {
      llvm::Metadata *operands[] = {
          llvm::MDString::get(context, "slot"),
          llvm::MDString::get(context, frameName),
          llvm::ConstantAsMetadata::get(llvm::ConstantInt::getSigned(
              llvm::Type::getInt64Ty(context), *slotOffset))};
      entries.push_back(llvm::MDNode::get(context, operands));
    }
  } else if (!canaryCheckRemovedMetadataHasRawSp(existing)) {
    llvm::Metadata *operands[] = {llvm::MDString::get(context, "raw_sp")};
    entries.push_back(llvm::MDNode::get(context, operands));
  }
  function.setMetadata(CanaryCheckRemovedMetadataName,
                       llvm::MDNode::get(context, entries));
}

bool functionCallsStackCheckFail(const llvm::Function &function);

std::optional<std::pair<llvm::AllocaInst *, int64_t>>
resolveFrameConstantOffset(llvm::Value *value,
                           const llvm::Instruction *contextInst,
                           const llvm::DataLayout &layout,
                           const llvm::DominatorTree &domTree,
                           bool onlyFrameAddressSpace = false);

std::optional<std::pair<llvm::AllocaInst *, int64_t>>
resolveStackClashLoopExitFrameOffset(llvm::Value *ptr,
                                     const llvm::Instruction *contextInst,
                                     const llvm::DataLayout &layout,
                                     const llvm::DominatorTree &domTree,
                                     bool *wrapped32 = nullptr,
                                     bool onlyFrameAddressSpace = false);

bool pointerDerivesFromAlloca(llvm::Value *value,
                              const llvm::AllocaInst *alloca,
                              llvm::SmallPtrSetImpl<llvm::Value *> &seen);

bool pointerNativeFrameOffsetWraps32(llvm::Value *value,
                                     const llvm::AllocaInst &frame,
                                     const llvm::DataLayout &layout,
                                     const llvm::Instruction *contextInst,
                                     const llvm::DominatorTree &domTree,
                                     bool onlyFrameAddressSpace = false);

bool canSafelyEraseSavedCanaryStore(llvm::StoreInst &store,
                                    const llvm::LoadInst *ignoredSavedLoad,
                                    llvm::StringRef stackPointerRegister);

bool loadIsSavedCanarySlot(llvm::LoadInst &load,
                           llvm::StringRef stackPointerRegister) {
  if (load.isVolatile() || load.isAtomic()) {
    return false;
  }
  llvm::Value *pointer = load.getPointerOperand();
  llvm::Function *function =
      load.getParent() != nullptr ? load.getFunction() : nullptr;
  const bool onlyFunctionAddressSpace =
      function != nullptr && function->getParent() != nullptr &&
      functionUsesOnlyAddressSpace(*function, load.getPointerAddressSpace());
  if (onlyFunctionAddressSpace ||
      valueExpressionStaysInAddressSpace(pointer,
                                         load.getPointerAddressSpace())) {
    bool stackAlloca = stackAllocaPointer(pointer);
    if (stackAlloca) {
      const llvm::DataLayout *layout =
          function != nullptr && function->getParent() != nullptr
              ? &function->getParent()->getDataLayout()
              : nullptr;
      if (layout != nullptr &&
          layout->getPointerSizeInBits(load.getPointerAddressSpace()) == 32) {
        // 32-bit addressing wraps modulo 2^32, so a stack-alloca pointer can
        // reach a wrapped address (e.g. And/ZExt/inttoptr wrappers) that the
        // fast path cannot prove is the saved canary slot.  Only accept the
        // fast path when the exact offset resolves without wraparound.
        bool resolved32 = false;
        if (auto slot = resolveNativeFrameConstantOffset(pointer, *layout)) {
          resolved32 = slot->first != nullptr &&
                       slot->first->getAddressSpace() ==
                           load.getPointerAddressSpace() &&
                       layout->getPointerSizeInBits(
                           slot->first->getAddressSpace()) == 32 &&
                       fitsPointerSignedOffset(slot->second, 32);
        }
        if (!resolved32) {
          stackAlloca = false;
        }
      }
    }
    if (stackAlloca || framePointerSavedCanaryPointer(pointer) ||
        stackPointerSavedCanaryPointer(pointer, stackPointerRegister)) {
      return true;
    }
  }
  if (load.getParent() == nullptr) {
    return false;
  }
  function = load.getFunction();
  if (function == nullptr || function->getParent() == nullptr) {
    return false;
  }
  const llvm::DataLayout &layout = function->getParent()->getDataLayout();
  llvm::DominatorTree dominators(*function);
  return resolveFrameConstantOffset(pointer, &load, layout, dominators,
                                    onlyFunctionAddressSpace)
      .has_value();
}

llvm::LoadInst *savedCanaryLoadFromCompareOperand(llvm::Value *value) {
  if (auto *load = llvm::dyn_cast_or_null<llvm::LoadInst>(value)) {
    return load;
  }

  auto *andOp = llvm::dyn_cast_or_null<llvm::BinaryOperator>(value);
  if (andOp == nullptr || andOp->getOpcode() != llvm::Instruction::And) {
    return nullptr;
  }

  llvm::LoadInst *load = llvm::dyn_cast<llvm::LoadInst>(andOp->getOperand(0));
  auto *mask = llvm::dyn_cast<llvm::ConstantInt>(andOp->getOperand(1));
  if (load == nullptr || mask == nullptr) {
    load = llvm::dyn_cast<llvm::LoadInst>(andOp->getOperand(1));
    mask = llvm::dyn_cast<llvm::ConstantInt>(andOp->getOperand(0));
  }
  if (load == nullptr || mask == nullptr) {
    return nullptr;
  }

  auto *type = llvm::dyn_cast<llvm::IntegerType>(load->getType());
  if (type == nullptr || type->getBitWidth() <= 32) {
    return nullptr;
  }
  llvm::APInt low32Mask = llvm::APInt::getLowBitsSet(type->getBitWidth(), 32);
  return mask->getValue() == low32Mask ? load : nullptr;
}

bool isGlobalStackCanaryLoad(const llvm::LoadInst &load) {
  if (load.isVolatile() || load.isAtomic()) {
    return false;
  }
  auto *global = llvm::dyn_cast_or_null<llvm::GlobalVariable>(
      load.getPointerOperand()->stripPointerCasts());
  return global != nullptr && global->getName() == "__stack_chk_guard";
}

std::optional<TlsCanaryAddress> findTlsCanaryAddress(llvm::LoadInst &load) {
  if (isGlobalStackCanaryLoad(load)) {
    return TlsCanaryAddress{};
  }
  if (load.isVolatile() || load.isAtomic()) {
    return std::nullopt;
  }
  llvm::Function *function = load.getFunction();
  if (function == nullptr) {
    return std::nullopt;
  }
  for (const TlsCanarySpec &spec : TlsCanarySpecs) {
    for (llvm::BasicBlock &block : *function) {
      for (llvm::Instruction &inst : block) {
        auto *baseLoad = llvm::dyn_cast<llvm::LoadInst>(&inst);
        if (baseLoad == nullptr ||
            !loadReadsRegister(*baseLoad, spec.BaseRegister)) {
          continue;
        }
        TlsCanaryAddress address;
        address.BaseLoad = baseLoad;
        std::optional<int64_t> offset = pointerOffsetFromIntegerBase(
            load.getPointerOperand(), baseLoad, address.AddressChain);
        if (offset && *offset == spec.Offset) {
          return address;
        }
      }
    }
    for (llvm::BasicBlock &block : *function) {
      for (llvm::Instruction &inst : block) {
        llvm::SmallPtrSet<llvm::Value *, 16> visiting;
        llvm::DenseMap<const llvm::Value *, bool> cache;
        TlsCanaryAddress address;
        if (!valueIsTlsBase(&inst, spec, visiting, cache,
                            address.AddressChain, &address.BaseLoad)) {
          continue;
        }
        std::optional<int64_t> offset = pointerOffsetFromIntegerBase(
            load.getPointerOperand(), &inst, address.AddressChain);
        if (offset && *offset == spec.Offset) {
          return address;
        }
      }
    }
    if (std::optional<TlsCanaryAddress> address =
            findTlsCanaryIntegerAddress(load, spec)) {
      return address;
    }
  }
  return std::nullopt;
}

bool hasOnlyUser(llvm::Instruction &inst, llvm::User &expectedUser) {
  return llvm::all_of(inst.users(),
                      [&](llvm::User *user) { return user == &expectedUser; });
}

std::optional<bool> conditionTrueMeansCanaryEqual(llvm::Value *condition,
                                                  llvm::ICmpInst **equalCmp) {
  auto *cmp = llvm::dyn_cast_or_null<llvm::ICmpInst>(condition);
  if (cmp == nullptr) {
    return std::nullopt;
  }
  if (cmp->getPredicate() != llvm::ICmpInst::ICMP_EQ &&
      cmp->getPredicate() != llvm::ICmpInst::ICMP_NE) {
    return std::nullopt;
  }

  llvm::Value *maybeZero = nullptr;
  llvm::Value *maybeZext = nullptr;
  if (llvm::isa<llvm::ConstantInt>(cmp->getOperand(0))) {
    maybeZero = cmp->getOperand(0);
    maybeZext = cmp->getOperand(1);
  } else if (llvm::isa<llvm::ConstantInt>(cmp->getOperand(1))) {
    maybeZero = cmp->getOperand(1);
    maybeZext = cmp->getOperand(0);
  }
  auto *zero = llvm::dyn_cast_or_null<llvm::ConstantInt>(maybeZero);
  auto *zext = llvm::dyn_cast_or_null<llvm::ZExtInst>(maybeZext);
  if (zero != nullptr && zero->isZero() && zext != nullptr) {
    auto *inner = llvm::dyn_cast<llvm::ICmpInst>(zext->getOperand(0));
    if (inner == nullptr ||
        (inner->getPredicate() != llvm::ICmpInst::ICMP_EQ &&
         inner->getPredicate() != llvm::ICmpInst::ICMP_NE)) {
      return std::nullopt;
    }
    bool outerTrueMeansInnerTrue =
        cmp->getPredicate() == llvm::ICmpInst::ICMP_NE;
    bool innerTrueMeansEqual = inner->getPredicate() == llvm::ICmpInst::ICMP_EQ;
    *equalCmp = inner;
    return outerTrueMeansInnerTrue ? innerTrueMeansEqual : !innerTrueMeansEqual;
  }

  *equalCmp = cmp;
  return cmp->getPredicate() == llvm::ICmpInst::ICMP_EQ;
}

std::optional<bool>
zfConditionTrueMeansCanaryEqual(llvm::Value *condition,
                                llvm::ICmpInst **equalCmp,
                                llvm::StoreInst **flagStore) {
  auto *cmp = llvm::dyn_cast_or_null<llvm::ICmpInst>(condition);
  if (cmp == nullptr || (cmp->getPredicate() != llvm::ICmpInst::ICMP_EQ &&
                         cmp->getPredicate() != llvm::ICmpInst::ICMP_NE)) {
    return std::nullopt;
  }

  llvm::Value *maybeZero = nullptr;
  llvm::Value *maybeFlag = nullptr;
  if (llvm::isa<llvm::ConstantInt>(cmp->getOperand(0))) {
    maybeZero = cmp->getOperand(0);
    maybeFlag = cmp->getOperand(1);
  } else if (llvm::isa<llvm::ConstantInt>(cmp->getOperand(1))) {
    maybeZero = cmp->getOperand(1);
    maybeFlag = cmp->getOperand(0);
  }
  auto *zero = llvm::dyn_cast_or_null<llvm::ConstantInt>(maybeZero);
  auto *flagLoad = llvm::dyn_cast_or_null<llvm::LoadInst>(maybeFlag);
  if (zero == nullptr || !zero->isZero() || flagLoad == nullptr ||
      !loadReadsZeroFlag(*flagLoad)) {
    return std::nullopt;
  }

  llvm::BasicBlock *block = flagLoad->getParent();
  if (block == nullptr) {
    return std::nullopt;
  }
  for (auto it = flagLoad->getIterator(); it != block->begin();) {
    --it;
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&*it);
    if (store == nullptr || !storeWritesZeroFlag(*store)) {
      continue;
    }
    auto *zext = llvm::dyn_cast<llvm::ZExtInst>(store->getValueOperand());
    auto *inner = zext == nullptr
                      ? llvm::dyn_cast<llvm::ICmpInst>(store->getValueOperand())
                      : llvm::dyn_cast<llvm::ICmpInst>(zext->getOperand(0));
    if (inner == nullptr ||
        (inner->getPredicate() != llvm::ICmpInst::ICMP_EQ &&
         inner->getPredicate() != llvm::ICmpInst::ICMP_NE)) {
      return std::nullopt;
    }
    bool trueMeansFlagOne = cmp->getPredicate() == llvm::ICmpInst::ICMP_NE;
    bool innerTrueMeansEqual = inner->getPredicate() == llvm::ICmpInst::ICMP_EQ;
    *equalCmp = inner;
    *flagStore = store;
    return trueMeansFlagOne ? innerTrueMeansEqual : !innerTrueMeansEqual;
  }
  return std::nullopt;
}

// Collect every zero-flag projection of `equalCmp`: direct stores of the icmp
// result or stores of a zext result, all targeting non-volatile/atomic stores
// to ZF/ZR/tmpZR.  Any other user (other than `allowedOtherUser`) makes the
// condition chain non-private.
bool collectPrivateZeroFlagStores(
    llvm::ICmpInst &equalCmp,
    llvm::SmallVectorImpl<llvm::StoreInst *> &flagStores,
    llvm::User *allowedOtherUser = nullptr) {
  for (llvm::User *user : equalCmp.users()) {
    if (user == allowedOtherUser) {
      continue;
    }
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(user)) {
      if (store->getValueOperand() != &equalCmp ||
          !storeWritesZeroFlag(*store)) {
        return false;
      }
      flagStores.push_back(store);
      continue;
    }
    auto *zext = llvm::dyn_cast<llvm::ZExtInst>(user);
    if (zext == nullptr || zext->getOperand(0) != &equalCmp ||
        zext->use_empty()) {
      return false;
    }
    for (llvm::User *zextUser : zext->users()) {
      auto *store = llvm::dyn_cast<llvm::StoreInst>(zextUser);
      if (store == nullptr || store->getValueOperand() != zext ||
          !storeWritesZeroFlag(*store)) {
        return false;
      }
      flagStores.push_back(store);
    }
  }
  return !flagStores.empty();
}

bool conditionUseChainIsPrivate(
    llvm::BranchInst &branch, llvm::ICmpInst &equalCmp,
    llvm::SmallVectorImpl<llvm::StoreInst *> &flagStores) {
  llvm::Value *condition = branch.getCondition();
  if (condition == &equalCmp) {
    if (hasOnlyUser(equalCmp, branch)) {
      return true;
    }
    // lifter 常把比较结果同时 zext 存进 @ZF/@ZR/@tmpZR：分支直接吃 icmp，
    // 标志寄存器 store 只是副作用投影。允许"分支 + 私有零标志 store"用户，
    // 清理时把这些 flag store 一起删。
    return collectPrivateZeroFlagStores(equalCmp, flagStores, &branch);
  }

  auto *outer = llvm::dyn_cast<llvm::ICmpInst>(condition);
  if (outer == nullptr || !hasOnlyUser(*outer, branch)) {
    return false;
  }
  llvm::Value *maybeZext = llvm::isa<llvm::ConstantInt>(outer->getOperand(0))
                               ? outer->getOperand(1)
                               : outer->getOperand(0);
  auto *zext = llvm::dyn_cast<llvm::ZExtInst>(maybeZext);
  return zext != nullptr && zext->getOperand(0) == &equalCmp &&
         hasOnlyUser(*zext, *outer) && hasOnlyUser(equalCmp, *zext);
}

bool zfConditionUseChainIsPrivate(llvm::BranchInst &branch,
                                  llvm::ICmpInst &equalCmp,
                                  llvm::StoreInst &flagStore,
                                  llvm::SmallVectorImpl<llvm::StoreInst *>
                                      &flagStores) {
  auto *outer = llvm::dyn_cast<llvm::ICmpInst>(branch.getCondition());
  if (outer == nullptr || !hasOnlyUser(*outer, branch)) {
    return false;
  }
  llvm::Value *maybeFlag = llvm::isa<llvm::ConstantInt>(outer->getOperand(0))
                               ? outer->getOperand(1)
                               : outer->getOperand(0);
  auto *flagLoad = llvm::dyn_cast<llvm::LoadInst>(maybeFlag);
  if (flagLoad == nullptr || !hasOnlyUser(*flagLoad, *outer)) {
    return false;
  }
  if (!collectPrivateZeroFlagStores(equalCmp, flagStores)) {
    return false;
  }
  return std::find(flagStores.begin(), flagStores.end(), &flagStore) !=
         flagStores.end();
}

std::optional<CanaryConditionMatch>
matchCanaryCondition(llvm::BranchInst &branch) {
  CanaryConditionMatch zfMatch;
  llvm::StoreInst *representativeFlagStore = nullptr;
  // Lifted x64 checks often materialize the canary comparison into ZF and then
  // branch on ZF == 0.  Match that first so the outer flag compare is not
  // mistaken for the canary equality itself.
  if (std::optional<bool> trueMeansEqual = zfConditionTrueMeansCanaryEqual(
          branch.getCondition(), &zfMatch.EqualCmp,
          &representativeFlagStore)) {
    if (zfMatch.EqualCmp != nullptr && representativeFlagStore != nullptr &&
        zfConditionUseChainIsPrivate(branch, *zfMatch.EqualCmp,
                                     *representativeFlagStore,
                                     zfMatch.FlagStores)) {
      zfMatch.TrueMeansEqual = *trueMeansEqual;
      return zfMatch;
    }
  }

  CanaryConditionMatch match;
  if (std::optional<bool> trueMeansEqual = conditionTrueMeansCanaryEqual(
          branch.getCondition(), &match.EqualCmp)) {
    if (match.EqualCmp != nullptr &&
        conditionUseChainIsPrivate(branch, *match.EqualCmp,
                                   match.FlagStores)) {
      match.TrueMeansEqual = *trueMeansEqual;
      return match;
    }
  }
  return std::nullopt;
}

bool pointerIsFailCallSetupValue(llvm::Value *value, llvm::BasicBlock &block) {
  for (llvm::Value *candidate : {value, value->stripPointerCasts()}) {
    if (llvm::isa<llvm::GlobalVariable>(candidate)) {
      continue;
    }
    auto *inst = llvm::dyn_cast<llvm::Instruction>(candidate);
    if (inst == nullptr || inst->getParent() != &block) {
      continue;
    }
    if (llvm::isa<llvm::IntToPtrInst>(inst) ||
        llvm::isa<llvm::GetElementPtrInst>(inst) ||
        llvm::isa<llvm::CastInst>(inst)) {
      return true;
    }
  }
  return false;
}

bool valueDependsOnLocalAlloca(llvm::Value *value, llvm::BasicBlock &block,
                               std::set<llvm::Value *> &seen) {
  value = value->stripPointerCasts();
  if (!seen.insert(value).second) {
    return false;
  }

  auto *inst = llvm::dyn_cast<llvm::Instruction>(value);
  if (inst == nullptr || inst->getFunction() != block.getParent()) {
    return false;
  }
  if (llvm::isa<llvm::AllocaInst>(inst)) {
    return true;
  }
  if (!llvm::isa<llvm::BinaryOperator>(inst) && !llvm::isa<llvm::CastInst>(inst) &&
      !llvm::isa<llvm::GetElementPtrInst>(inst)) {
    return false;
  }
  return llvm::any_of(inst->operands(), [&](llvm::Use &operand) {
    return valueDependsOnLocalAlloca(operand.get(), block, seen);
  });
}

bool pointerDependsOnLocalAlloca(llvm::Value *pointer,
                                 llvm::BasicBlock &block) {
  std::set<llvm::Value *> seen;
  return valueDependsOnLocalAlloca(pointer, block, seen);
}

bool pointerDependsOnNonRegisterGlobal(llvm::Value *pointer) {
  llvm::SmallPtrSet<llvm::Value *, 8> seen;
  llvm::SmallVector<llvm::Value *, 8> worklist;
  worklist.push_back(pointer);
  while (!worklist.empty()) {
    llvm::Value *current = worklist.pop_back_val();
    if (current == nullptr || !seen.insert(current).second) {
      continue;
    }
    if (auto *global = llvm::dyn_cast<llvm::GlobalVariable>(current)) {
      if (global->getMetadata("notdec.register") == nullptr) {
        return true;
      }
      continue;
    }
    if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(current)) {
      worklist.push_back(gep->getPointerOperand());
      continue;
    }
    if (auto *cast = llvm::dyn_cast<llvm::CastInst>(current)) {
      worklist.push_back(cast->getOperand(0));
      continue;
    }
    if (auto *constantExpr = llvm::dyn_cast<llvm::ConstantExpr>(current)) {
      if (constantExpr->getOpcode() == llvm::Instruction::GetElementPtr ||
          constantExpr->isCast()) {
        for (llvm::Use &operand : constantExpr->operands()) {
          worklist.push_back(operand.get());
        }
      }
    }
  }
  return false;
}

bool pureInstructionOnlyFeedsBlock(llvm::Instruction &inst,
                                   llvm::BasicBlock &block) {
  if (llvm::isa<llvm::AllocaInst>(inst)) {
    return llvm::all_of(inst.users(), [&](llvm::User *user) {
      auto *userInst = llvm::dyn_cast<llvm::Instruction>(user);
      return userInst != nullptr && userInst->getParent() == &block;
    });
  }
  if (inst.mayHaveSideEffects()) {
    return false;
  }
  if (!llvm::isa<llvm::BinaryOperator>(inst) &&
      !llvm::isa<llvm::CastInst>(inst) &&
      !llvm::isa<llvm::GetElementPtrInst>(inst) &&
      !llvm::isa<llvm::LoadInst>(inst) &&
      !llvm::isa<llvm::PHINode>(inst)) {
    return false;
  }
  return llvm::all_of(inst.users(), [&](llvm::User *user) {
    auto *userInst = llvm::dyn_cast<llvm::Instruction>(user);
    return userInst != nullptr && userInst->getParent() == &block;
  });
}

bool storeIsFailCallSetup(llvm::StoreInst &store, llvm::BasicBlock &block) {
  if (store.isVolatile() || store.isAtomic()) {
    return false;
  }
  if (storeWritesRegister(store, "ST0") ||
      storeWritesRegister(store, "ST1")) {
    return true;
  }
  // The fail block is followed by a noreturn __stack_chk_fail call, so writing
  // a lifted register global before it has no observable memory side effect.
  if (auto *registerGlobal = llvm::dyn_cast<llvm::GlobalVariable>(
          store.getPointerOperand()->stripPointerCasts());
      registerGlobal != nullptr &&
      registerGlobal->getMetadata("notdec.register") != nullptr) {
    return true;
  }
  // Never allow a store through a pointer that reaches a non-register global:
  // that would be an externally observable side effect on the fail path.
  if (pointerDependsOnNonRegisterGlobal(store.getPointerOperand())) {
    return false;
  }
  if (llvm::isa<llvm::ConstantInt>(store.getValueOperand())) {
    return pointerIsFailCallSetupValue(store.getPointerOperand(), block);
  }
  return pointerDependsOnLocalAlloca(store.getPointerOperand(), block);
}

const llvm::Function *resolveDirectCallTarget(const llvm::CallBase &call) {
  const llvm::Value *called = call.getCalledOperand();
  for (unsigned depth = 0; depth < 8 && called != nullptr; ++depth) {
    called = called->stripPointerCasts();
    if (auto *function = llvm::dyn_cast<llvm::Function>(called)) {
      return function;
    }
    auto *alias = llvm::dyn_cast<llvm::GlobalAlias>(called);
    if (alias == nullptr) {
      return nullptr;
    }
    called = alias->getAliaseeObject();
  }
  return nullptr;
}

bool isDirectStackCheckFailCallee(const llvm::Function *callee) {
  return callee != nullptr && (callee->getName() == "__stack_chk_fail" ||
                               callee->getName() == "__stack_chk_fail_local" ||
                               callee->getName() == "__stack_smash_handler");
}

bool functionOnlyCallsStackCheckFail(
    llvm::Function &function, std::set<llvm::Function *> &visiting,
    std::map<llvm::Function *, bool> &cache,
    std::set<llvm::Function *> *failOnlyFunctions = nullptr);

bool isStackCheckFailCallee(const llvm::Function *callee,
                            std::set<llvm::Function *> &visiting,
                            std::map<llvm::Function *, bool> &cache,
                            std::set<llvm::Function *> *failOnlyFunctions) {
  if (isDirectStackCheckFailCallee(callee)) {
    return true;
  }
  if (callee == nullptr || callee->isDeclaration()) {
    return false;
  }
  return functionOnlyCallsStackCheckFail(
      *const_cast<llvm::Function *>(callee), visiting, cache,
      failOnlyFunctions);
}

bool isSkippedNativeSetupCall(llvm::CallInst &call) {
  llvm::Function *callee = call.getCalledFunction();
  return callee != nullptr && callee->isDeclaration() && call.use_empty() &&
         callee->getName().starts_with("notdec_native_");
}

bool isDiscardedSummarySetupCall(llvm::CallInst &call) {
  llvm::Function *callee = call.getCalledFunction();
  return callee != nullptr && callee->isDeclaration() && call.use_empty() &&
         callee->getName().starts_with("notdec.register.summary_");
}

// GCC emits `fstp %st(0)` before calling __stack_chk_fail when the protected
// function returns long double: the fail path must discard the x87 value that
// is still live in ST0. The lifter represents the pop as a side-effecting
// declaration, so it is setup rather than an arbitrary fail-side effect as
// long as every (optional) user stays in the same fail block.
bool isX87DiscardSetupCall(llvm::CallInst &call, llvm::BasicBlock &block) {
  llvm::Function *callee = call.getCalledFunction();
  if (callee == nullptr || !callee->isDeclaration() ||
      callee->getName() != "notdec.x87.pop" || call.arg_size() != 0) {
    return false;
  }
  return llvm::all_of(call.users(), [&](llvm::User *user) {
    auto *userInst = llvm::dyn_cast<llvm::Instruction>(user);
    return userInst != nullptr && userInst->getParent() == &block;
  });
}

bool blockOnlyCallsStackCheckFail(llvm::BasicBlock &block,
                                  std::set<llvm::Function *> &visiting,
                                  std::map<llvm::Function *, bool> &cache,
                                  std::set<llvm::Function *>
                                      *failOnlyFunctions) {
  llvm::CallInst *failCall = nullptr;
  bool sawFailCall = false;
  for (llvm::Instruction &inst : block) {
    if (!sawFailCall) {
      if (auto *call = llvm::dyn_cast<llvm::CallInst>(&inst)) {
        if (isStackCheckFailCallee(resolveDirectCallTarget(*call), visiting,
                                   cache,
                                   failOnlyFunctions)) {
          failCall = call;
          sawFailCall = true;
          continue;
        }
        if (isSkippedNativeSetupCall(*call)) {
          continue;
        }
        if (isDiscardedSummarySetupCall(*call)) {
          continue;
        }
        if (isX87DiscardSetupCall(*call, block)) {
          continue;
        }
        return false;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        if (!storeIsFailCallSetup(*store, block)) {
          return false;
        }
        continue;
      }
      if (!pureInstructionOnlyFeedsBlock(inst, block)) {
        return false;
      }
      continue;
    }

    if (llvm::isa<llvm::UnreachableInst>(inst) ||
        llvm::isa<llvm::ReturnInst>(inst)) {
      continue;
    }
    // fail 调用是 noreturn，后面的无条件跳转一定不可达（lifter 把 ret 统一到
    // common.ret 时常见）。
    if (auto *branch = llvm::dyn_cast<llvm::BranchInst>(&inst);
        branch != nullptr && branch->isUnconditional()) {
      continue;
    }
    return false;
  }
  return failCall != nullptr;
}

bool functionOnlyCallsStackCheckFail(
    llvm::Function &function, std::set<llvm::Function *> &visiting,
    std::map<llvm::Function *, bool> &cache,
    std::set<llvm::Function *> *failOnlyFunctions) {
  auto cached = cache.find(&function);
  if (cached != cache.end()) {
    if (cached->second && failOnlyFunctions != nullptr) {
      failOnlyFunctions->insert(&function);
    }
    return cached->second;
  }
  if (!visiting.insert(&function).second) {
    return false;
  }

  bool result = false;
  if (!function.empty()) {
    result = true;
    for (llvm::BasicBlock &block : function) {
      if (!blockOnlyCallsStackCheckFail(block, visiting, cache,
                                        failOnlyFunctions)) {
        result = false;
        break;
      }
    }
  }
  if (!result && !function.empty()) {
    // 放宽：函数体里有直呼 __stack_chk_fail 的调用，且所有 ret 都在这次
    // 调用之后（fail 之前的 ret 不可达），则整个函数只可能以 fail 结束。
    // i386 glibc 会把 canary fail 内联成 __stack_chk_fail_local：保存/恢复
    // EBX（一次普通 setup 调用）后再 fail，这种 helper 不属于逐块的
    // "只含 fail setup" 形态，但语义上仍是 fail-only。
    llvm::CallInst *directFail = nullptr;
    for (llvm::BasicBlock &block : function) {
      for (llvm::Instruction &inst : block) {
        auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
        if (call != nullptr &&
            isDirectStackCheckFailCallee(resolveDirectCallTarget(*call))) {
          directFail = call;
        }
      }
    }
    bool ok = directFail != nullptr;
    if (ok) {
      for (llvm::BasicBlock &block : function) {
        auto *ret = llvm::dyn_cast<llvm::ReturnInst>(block.getTerminator());
        if (ret == nullptr) {
          continue;
        }
        if (ret->getParent() != directFail->getParent()) {
          ok = false;
          break;
        }
        bool sawFail = false;
        for (llvm::Instruction &inst : block) {
          if (&inst == directFail) {
            sawFail = true;
          }
          if (&inst == ret) {
            ok = sawFail;
            break;
          }
        }
        if (!ok) {
          break;
        }
      }
    }
    result = ok;
  }

  visiting.erase(&function);
  cache[&function] = result;
  if (result && failOnlyFunctions != nullptr) {
    failOnlyFunctions->insert(&function);
  }
  return result;
}

void eraseDeadLoadAndPointer(llvm::LoadInst &load) {
  if (load.getParent() == nullptr || !load.use_empty()) {
    return;
  }
  llvm::Value *pointer = load.getPointerOperand();
  load.eraseFromParent();
  llvm::RecursivelyDeleteTriviallyDeadInstructions(pointer);
}

bool sameAddressExpression(llvm::Value *lhs, llvm::Value *rhs,
                           std::set<std::pair<llvm::Value *, llvm::Value *>>
                               &seen) {
  lhs = lhs->stripPointerCasts();
  rhs = rhs->stripPointerCasts();
  if (lhs == rhs) {
    return true;
  }
  if (!seen.insert({lhs, rhs}).second) {
    return true;
  }

  auto *lhsConst = llvm::dyn_cast<llvm::ConstantInt>(lhs);
  auto *rhsConst = llvm::dyn_cast<llvm::ConstantInt>(rhs);
  if (lhsConst != nullptr || rhsConst != nullptr) {
    return lhsConst != nullptr && rhsConst != nullptr &&
           lhsConst->getValue() == rhsConst->getValue();
  }

  auto *lhsOp = llvm::dyn_cast<llvm::Operator>(lhs);
  auto *rhsOp = llvm::dyn_cast<llvm::Operator>(rhs);
  if (lhsOp == nullptr || rhsOp == nullptr ||
      lhsOp->getOpcode() != rhsOp->getOpcode() ||
      lhsOp->getNumOperands() != rhsOp->getNumOperands()) {
    return false;
  }

  unsigned opcode = lhsOp->getOpcode();
  if (opcode != llvm::Instruction::IntToPtr &&
      opcode != llvm::Instruction::PtrToInt &&
      opcode != llvm::Instruction::ZExt &&
      opcode != llvm::Instruction::GetElementPtr &&
      opcode != llvm::Instruction::And && opcode != llvm::Instruction::Add &&
      opcode != llvm::Instruction::Sub) {
    return false;
  }

  auto sameOperandsInOrder = [&]() {
    for (unsigned index = 0; index < lhsOp->getNumOperands(); ++index) {
      if (!sameAddressExpression(lhsOp->getOperand(index),
                                 rhsOp->getOperand(index), seen)) {
        return false;
      }
    }
    return true;
  };
  if (sameOperandsInOrder()) {
    return true;
  }

  if ((opcode == llvm::Instruction::And || opcode == llvm::Instruction::Add) &&
      lhsOp->getNumOperands() == 2) {
    return sameAddressExpression(lhsOp->getOperand(0), rhsOp->getOperand(1),
                                 seen) &&
           sameAddressExpression(lhsOp->getOperand(1), rhsOp->getOperand(0),
                                 seen);
  }
  return false;
}

bool samePointerValue(llvm::Value *lhs, llvm::Value *rhs) {
  if (lhs == nullptr || rhs == nullptr) {
    return false;
  }
  std::set<std::pair<llvm::Value *, llvm::Value *>> seen;
  return sameAddressExpression(lhs, rhs, seen);
}

bool instructionWritesRegisterGlobal(
    const llvm::Instruction &inst, const llvm::GlobalVariable &regGlobal) {
  if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
    return store->getPointerOperand()->stripPointerCasts() == &regGlobal;
  }
  if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
    if (std::optional<NativeRegisterPartialWriteInfo> write =
            parseNativeRegisterPartialWrite(*call)) {
      return write->Global == &regGlobal;
    }
  }
  return false;
}

bool blockWritesRegisterGlobal(const llvm::BasicBlock &block,
                               const llvm::GlobalVariable &regGlobal) {
  for (const llvm::Instruction &inst : block) {
    if (instructionWritesRegisterGlobal(inst, regGlobal)) {
      return true;
    }
  }
  return false;
}

// A register value may be addressed through two independent loads. Pairing
// them is only sound when the register is not rewritten on any path between
// the two accesses. Callee-saved registers survive ordinary calls, so calls
// are not blockers by themselves.
bool registerUnmodifiedBetween(llvm::Instruction &begin,
                               llvm::Instruction &end,
                               const llvm::GlobalVariable &regGlobal) {
  llvm::BasicBlock *beginBlock = begin.getParent();
  llvm::BasicBlock *endBlock = end.getParent();
  if (beginBlock == nullptr || endBlock == nullptr ||
      begin.getFunction() != end.getFunction()) {
    return false;
  }

  auto rangeWritesRegister = [&](llvm::BasicBlock::iterator begin,
                                 llvm::BasicBlock::iterator end) {
    for (auto it = begin; it != end; ++it) {
      if (instructionWritesRegisterGlobal(*it, regGlobal)) {
        return true;
      }
    }
    return false;
  };

  if (beginBlock == endBlock) {
    if (!begin.comesBefore(&end)) {
      return false;
    }
    return !rangeWritesRegister(std::next(begin.getIterator()),
                                end.getIterator());
  }

  llvm::DominatorTree dominators(*begin.getFunction());
  if (!dominators.dominates(&begin, &end)) {
    return false;
  }

  if (rangeWritesRegister(endBlock->begin(), end.getIterator())) {
    return false;
  }
  if (rangeWritesRegister(std::next(begin.getIterator()), beginBlock->end())) {
    return false;
  }

  constexpr std::size_t MaxBlocks = 512;
  std::vector<llvm::BasicBlock *> worklist;
  std::set<llvm::BasicBlock *> visited;
  for (llvm::BasicBlock *predecessor : llvm::predecessors(endBlock)) {
    worklist.push_back(predecessor);
  }
  while (!worklist.empty()) {
    llvm::BasicBlock *block = worklist.back();
    worklist.pop_back();
    if (block == nullptr || !visited.insert(block).second) {
      continue;
    }
    if (visited.size() > MaxBlocks) {
      return false;
    }
    // Everything before begin executes before the region of interest, so the
    // reverse scan stops at begin's block.
    if (block == beginBlock) {
      continue;
    }
    if (llvm::pred_empty(block)) {
      return false;
    }
    // A revisited block only happens through a back edge; its whole body then
    // lies between begin and end on that path.
    if (blockWritesRegisterGlobal(*block, regGlobal)) {
      return false;
    }
    for (llvm::BasicBlock *predecessor : llvm::predecessors(block)) {
      worklist.push_back(predecessor);
    }
  }
  return true;
}

bool storeWritesTlsCanary(llvm::StoreInst &store) {
  auto *load = llvm::dyn_cast<llvm::LoadInst>(store.getValueOperand());
  return load != nullptr && findTlsCanaryAddress(*load).has_value();
}

bool hasOverlappingExplicitLocalStore(
    llvm::Function &function, llvm::StoreInst &prologueStore,
    llvm::AllocaInst &frame, int64_t slotOffset, uint64_t slotSize,
    const llvm::DataLayout &layout, const llvm::DominatorTree &dominators,
    bool onlyFrameAddressSpace) {
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr || store == &prologueStore) {
      continue;
    }
    std::optional<std::pair<llvm::AllocaInst *, int64_t>> storeSlot =
        resolveFrameConstantOffset(store->getPointerOperand(), store, layout,
                                   dominators, onlyFrameAddressSpace);
    bool overlaps = false;
    if (storeSlot) {
      if (storeSlot->first != &frame) {
        continue;
      }
      uint64_t otherSize =
          layout.getTypeStoreSize(store->getValueOperand()->getType())
              .getFixedValue();
      overlaps = nativeByteRangesOverlap(slotOffset, slotSize,
                                         storeSlot->second, otherSize);
    } else {
      // Wrapped 32-bit or cross-address-space aliases cannot be resolved to an
      // exact offset; treat them conservatively as overlapping the slot.
      if (pointerNativeFrameOffsetWraps32(store->getPointerOperand(), frame,
                                          layout, store, dominators,
                                          onlyFrameAddressSpace)) {
        overlaps = true;
      } else if (!onlyFrameAddressSpace &&
                 !valueExpressionStaysInAddressSpace(
                     store->getPointerOperand(), frame.getAddressSpace())) {
        llvm::SmallPtrSet<llvm::Value *, 16> seen;
        overlaps = pointerDerivesFromAlloca(store->getPointerOperand(), &frame,
                                            seen);
      }
    }
    if (!overlaps) {
      continue;
    }
    if (storeWritesTlsCanary(*store)) {
      continue;
    }
    return true;
  }
  return false;
}

llvm::StoreInst *findSavedCanaryStore(llvm::LoadInst &savedLoad,
                                      llvm::StringRef stackPointerRegister) {
  if (savedLoad.getParent() == nullptr) {
    return nullptr;
  }
  llvm::Function *function = savedLoad.getFunction();
  if (function == nullptr || function->getParent() == nullptr) {
    return nullptr;
  }

  const llvm::DataLayout &layout = function->getParent()->getDataLayout();
  llvm::DominatorTree dominators(*function);
  const bool onlyFunctionAddressSpace = functionUsesOnlyAddressSpace(
      *function, savedLoad.getPointerAddressSpace());
  std::optional<std::pair<llvm::GlobalVariable *, int64_t>> savedFrame =
      framePointerRegisterOffset(savedLoad.getPointerOperand(),
                                 stackPointerRegister);
  std::optional<std::pair<llvm::AllocaInst *, int64_t>> savedNativeSlot =
      resolveFrameConstantOffset(savedLoad.getPointerOperand(), &savedLoad,
                                 layout, dominators, onlyFunctionAddressSpace);

  auto hasExplicitLocalOverwrite = [&](llvm::StoreInst &candidateStore) {
    if (savedNativeSlot) {
      uint64_t slotSize =
          layout
              .getTypeStoreSize(candidateStore.getValueOperand()->getType())
              .getFixedValue();
      return hasOverlappingExplicitLocalStore(
          *function, candidateStore, *savedNativeSlot->first,
          savedNativeSlot->second, slotSize, layout, dominators,
          onlyFunctionAddressSpace);
    }
    for (llvm::Instruction &inst : llvm::instructions(*function)) {
      auto *otherStore = llvm::dyn_cast<llvm::StoreInst>(&inst);
      if (otherStore == nullptr || otherStore == &candidateStore ||
          otherStore->getParent() == nullptr) {
        continue;
      }
      if (!dominators.isReachableFromEntry(otherStore->getParent())) {
        continue;
      }
      bool samePointer =
          samePointerValue(otherStore->getPointerOperand(),
                           savedLoad.getPointerOperand());
      bool sameFrame = false;
      if (!samePointer && savedFrame) {
        std::optional<std::pair<llvm::GlobalVariable *, int64_t>> otherFrame =
            framePointerRegisterOffset(otherStore->getPointerOperand(),
                                       stackPointerRegister);
        sameFrame = otherFrame && *otherFrame == *savedFrame;
      }
      if (!samePointer && !sameFrame) {
        continue;
      }
      if (dominators.dominates(&savedLoad, otherStore)) {
        continue;
      }
      return true;
    }
    return false;
  };

  llvm::StoreInst *match = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr || store->isVolatile() || store->isAtomic() ||
        store->getParent() == nullptr) {
      continue;
    }
    if (store->getValueOperand()->getType() != savedLoad.getType()) {
      continue;
    }
    if (!dominators.isReachableFromEntry(store->getParent()) ||
        !dominators.isReachableFromEntry(savedLoad.getParent())) {
      continue;
    }
    bool matched = false;
    if (samePointerValue(store->getPointerOperand(),
                         savedLoad.getPointerOperand())) {
      if (!dominators.dominates(store, &savedLoad)) {
        continue;
      }
      matched = true;
    } else if (savedNativeSlot) {
      if (std::optional<std::pair<llvm::AllocaInst *, int64_t>> storeSlot =
              resolveFrameConstantOffset(store->getPointerOperand(), store,
                                         layout, dominators,
                                         onlyFunctionAddressSpace)) {
        if (*storeSlot == *savedNativeSlot) {
          if (!dominators.dominates(store, &savedLoad)) {
            continue;
          }
          matched = true;
        }
      }
      if (!matched && savedFrame) {
        std::optional<std::pair<llvm::GlobalVariable *, int64_t>> storeFrame =
            framePointerRegisterOffset(store->getPointerOperand(),
                                       stackPointerRegister);
        if (storeFrame && *storeFrame == *savedFrame &&
            dominators.dominates(store, &savedLoad) &&
            registerUnmodifiedBetween(*store, savedLoad,
                                      *savedFrame->first)) {
          matched = true;
        }
      }
    } else {
      if (!savedFrame) {
        continue;
      }
      std::optional<std::pair<llvm::GlobalVariable *, int64_t>> storeFrame =
          framePointerRegisterOffset(store->getPointerOperand(),
                                     stackPointerRegister);
      if (!storeFrame || *storeFrame != *savedFrame) {
        continue;
      }
      if (!dominators.dominates(store, &savedLoad)) {
        continue;
      }
      if (!registerUnmodifiedBetween(*store, savedLoad,
                                     *savedFrame->first)) {
        continue;
      }
      matched = true;
    }
    if (!matched) {
      continue;
    }
    if (hasExplicitLocalOverwrite(*store)) {
      continue;
    }
    auto *storedLoad = llvm::dyn_cast<llvm::LoadInst>(store->getValueOperand());
    if (storedLoad == nullptr || !findTlsCanaryAddress(*storedLoad)) {
      continue;
    }
    if (match != nullptr) {
      return nullptr;
    }
    match = store;
  }
  return match;
}

void eraseSavedCanaryStore(llvm::LoadInst &savedLoad,
                           llvm::StringRef stackPointerRegister) {
  if (savedLoad.getParent() == nullptr) {
    return;
  }
  llvm::Function *function = savedLoad.getFunction();
  if (function == nullptr || function->getParent() == nullptr) {
    return;
  }
  llvm::StoreInst *store =
      findSavedCanaryStore(savedLoad, stackPointerRegister);
  if (store == nullptr || store->getParent() == nullptr) {
    return;
  }
  if (!canSafelyEraseSavedCanaryStore(*store, &savedLoad,
                                      stackPointerRegister)) {
    return;
  }
  auto *storedLoad = llvm::dyn_cast<llvm::LoadInst>(store->getValueOperand());
  store->eraseFromParent();
  if (storedLoad != nullptr) {
    eraseDeadLoadAndPointer(*storedLoad);
  }
}

void eraseDeadFlagStoreAndValue(llvm::StoreInst &store) {
  if (store.getParent() == nullptr) {
    return;
  }
  llvm::Value *value = store.getValueOperand();
  store.eraseFromParent();
  llvm::RecursivelyDeleteTriviallyDeadInstructions(value);
}

llvm::GlobalVariable *registerGlobalFromPointer(llvm::Value *pointer) {
  auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
      pointer->stripPointerCasts());
  if (global == nullptr || global->getMetadata("notdec.register") == nullptr) {
    return nullptr;
  }
  return global;
}

bool storeOverwritesRegisterGlobal(const llvm::StoreInst &store,
                                   const llvm::GlobalVariable &global) {
  return store.getPointerOperand()->stripPointerCasts() == &global &&
         store.getValueOperand()->getType() == global.getValueType();
}

bool instructionReadsRegisterGlobal(const llvm::Instruction &inst,
                                    const llvm::GlobalVariable &global) {
  if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
    if (load->getPointerOperand()->stripPointerCasts() == &global) {
      return true;
    }
    return accessMatchesRegister(load->getMetadata("notdec.register.access"),
                                 registerName(global));
  }
  if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
    if (std::optional<NativeRegisterPartialReadInfo> read =
            parseNativeRegisterPartialRead(*call)) {
      return read->Global == &global;
    }
  }
  return false;
}

bool isIgnorableHelperCall(const llvm::CallBase &call) {
  if (call.getIntrinsicID() != llvm::Intrinsic::not_intrinsic) {
    return true;
  }
  llvm::Function *callee = call.getCalledFunction();
  if (callee == nullptr) {
    return false;
  }
  llvm::StringRef name = callee->getName();
  return name.starts_with("notdec.") || name.starts_with("llvm.") ||
         name.starts_with("notdec_native_");
}

bool isFlagRegisterName(llvm::StringRef name) {
  return name == "SF" || name == "PF" || name == "CF" || name == "OF" ||
         name == "ZF" || name == "AF";
}

// A direct call to an external declaration following the module ABI neither
// reads nor preserves some registers: flag registers are killed by any such
// call, and a known non-vararg default-ABI prototype kills a register that is
// not an ABI input but is marked KilledByCall.  Everything else (indirect
// calls, defined callees, unknown prototypes, varargs such as printf reading
// AL/RAX, and ABI inputs such as RDI) stays conservative.
bool externalCallKillsRegisterWithoutReading(const llvm::CallBase &call,
                                             const llvm::GlobalVariable &regGlobal,
                                             const NativeAbiSpec *abi) {
  llvm::Function *callee = call.getCalledFunction();
  if (callee == nullptr || !callee->isDeclaration()) {
    return false;
  }
  llvm::StringRef calleeName = callee->getName();
  if (calleeName == "__stack_chk_fail" ||
      calleeName == "__stack_chk_fail_local") {
    return false;
  }
  std::string regNameStorage = registerName(regGlobal);
  llvm::StringRef regName(regNameStorage);
  if (regName.empty()) {
    return false;
  }
  if (isFlagRegisterName(regName)) {
    return true;
  }
  if (abi == nullptr) {
    return false;
  }
  const NativeExternalPrototype *proto = lookupNativeExternalPrototype(
      defaultNativeExternalPrototypes(), callee->getName());
  if (proto == nullptr || proto->VarArg || !proto->ParamSlots.empty() ||
      !proto->CallingConvention.empty()) {
    return false;
  }
  for (const NativeAbiParamEntry &input : abi->Inputs) {
    if (input.Storage.Kind == NativeAbiStorageKind::Register &&
        input.Storage.Name == regName) {
      return false;
    }
  }
  for (const NativeAbiEffect &effect : abi->Effects) {
    if (effect.Kind == NativeAbiEffectKind::KilledByCall &&
        effect.Storage.Kind == NativeAbiStorageKind::Register &&
        effect.Storage.Name == regName) {
      return true;
    }
  }
  return false;
}

// The canary diff is written back to a scratch register (usually RAX) purely as
// a side effect of setting flags.  It is only safe to erase that write when the
// register is neither read nor passed to an analyzable call on any path that
// leaves the check block.  Bounded BFS keeps this conservative on unusual CFGs.
bool registerStoreIsDeadAfterCheck(llvm::StoreInst &store,
                                   llvm::GlobalVariable &regGlobal,
                                   llvm::BasicBlock &successBlock,
                                   const NativeAbiSpec *abi) {
  llvm::BasicBlock *checkBlock = store.getParent();
  if (checkBlock == nullptr) {
    return false;
  }

  for (auto it = std::next(store.getIterator()); it != checkBlock->end();
       ++it) {
    llvm::Instruction &inst = *it;
    if (instructionReadsRegisterGlobal(inst, regGlobal)) {
      return false;
    }
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
      if (!isIgnorableHelperCall(*call)) {
        if (externalCallKillsRegisterWithoutReading(*call, regGlobal, abi)) {
          return true;
        }
        return false;
      }
    }
    if (auto *laterStore = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      if (storeOverwritesRegisterGlobal(*laterStore, regGlobal)) {
        return true;
      }
    }
  }

  constexpr std::size_t MaxBlocks = 32;
  std::vector<llvm::BasicBlock *> worklist;
  std::set<llvm::BasicBlock *> visited;
  worklist.push_back(&successBlock);
  while (!worklist.empty()) {
    llvm::BasicBlock *block = worklist.back();
    worklist.pop_back();
    if (block == nullptr || !visited.insert(block).second) {
      continue;
    }
    if (visited.size() > MaxBlocks) {
      return false;
    }

    bool overwritten = false;
    for (llvm::Instruction &inst : *block) {
      if (instructionReadsRegisterGlobal(inst, regGlobal)) {
        return false;
      }
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
        if (!isIgnorableHelperCall(*call)) {
          if (externalCallKillsRegisterWithoutReading(*call, regGlobal,
                                                     abi)) {
            overwritten = true;
            break;
          }
          return false;
        }
      }
      if (auto *laterStore = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        if (storeOverwritesRegisterGlobal(*laterStore, regGlobal)) {
          overwritten = true;
          break;
        }
      }
    }
    if (overwritten) {
      continue;
    }

    llvm::Instruction *terminator = block->getTerminator();
    if (terminator == nullptr || llvm::isa<llvm::ReturnInst>(terminator)) {
      continue;
    }
    if (auto *branch = llvm::dyn_cast<llvm::BranchInst>(terminator)) {
      for (llvm::BasicBlock *successor : branch->successors()) {
        worklist.push_back(successor);
      }
      continue;
    }
    for (llvm::BasicBlock *successor : llvm::successors(block)) {
      worklist.push_back(successor);
    }
  }
  return true;
}

bool isDebugOrPseudoInstruction(const llvm::Instruction &inst) {
  return inst.isDebugOrPseudoInst();
}

llvm::StringRef canonicalGprName(llvm::StringRef name) {
  if (name == "EAX" || name == "AX" || name == "AL" || name == "AH") {
    return "RAX";
  }
  if (name == "EBX" || name == "BX" || name == "BL" || name == "BH") {
    return "RBX";
  }
  if (name == "ECX" || name == "CX" || name == "CL" || name == "CH") {
    return "RCX";
  }
  if (name == "EDX" || name == "DX" || name == "DL" || name == "DH") {
    return "RDX";
  }
  if (name == "ESI" || name == "SI" || name == "SIL") {
    return "RSI";
  }
  if (name == "EDI" || name == "DI" || name == "DIL") {
    return "RDI";
  }
  if (name == "EBP" || name == "BP" || name == "BPL") {
    return "RBP";
  }
  if (name == "ESP" || name == "SP" || name == "SPL") {
    return "RSP";
  }
  static const char *const ExtendedNames[] = {
      "R8", "R9", "R10", "R11", "R12", "R13", "R14", "R15"};
  for (const char *extendedLiteral : ExtendedNames) {
    llvm::StringRef extended(extendedLiteral);
    if (name == extended) {
      return extended;
    }
    if (name.size() == extended.size() + 1 &&
        name.starts_with(extended) &&
        (name.back() == 'D' || name.back() == 'W' || name.back() == 'B')) {
      return extended;
    }
  }
  return name;
}

bool isAuxiliaryCanaryEpilogueCall(const llvm::CallBase &call) {
  if (call.isDebugOrPseudoInst()) {
    return true;
  }
  return parseNativeRegisterPartialRead(call).has_value() ||
         parseNativeRegisterPartialWrite(call).has_value();
}

bool isAbiUnaffectedRegister(const NativeAbiSpec &abi,
                             llvm::StringRef name) {
  llvm::StringRef canonical = canonicalGprName(name);
  if (canonical.empty()) {
    return false;
  }
  for (const NativeAbiEffect &effect : abi.Effects) {
    if (effect.Kind == NativeAbiEffectKind::Unaffected &&
        effect.Storage.Kind == NativeAbiStorageKind::Register &&
        canonicalGprName(effect.Storage.Name) == canonical) {
      return true;
    }
  }
  return false;
}

bool isAbiKilledByCallRegister(const NativeAbiSpec &abi,
                               llvm::StringRef name) {
  llvm::StringRef canonical = canonicalGprName(name);
  if (canonical.empty()) {
    return false;
  }
  for (const NativeAbiEffect &effect : abi.Effects) {
    if (effect.Kind == NativeAbiEffectKind::KilledByCall &&
        effect.Storage.Kind == NativeAbiStorageKind::Register &&
        canonicalGprName(effect.Storage.Name) == canonical) {
      return true;
    }
  }
  return false;
}

bool isAbiOutputRegister(const NativeAbiSpec &abi, llvm::StringRef name) {
  llvm::StringRef canonical = canonicalGprName(name);
  if (canonical.empty()) {
    return false;
  }
  for (const NativeAbiParamEntry &output : abi.Outputs) {
    if (output.Storage.Kind == NativeAbiStorageKind::Register &&
        !output.Storage.Name.empty() &&
        canonicalGprName(output.Storage.Name) == canonical) {
      return true;
    }
  }
  return false;
}

bool abiHasNonRegisterOutput(const NativeAbiSpec &abi) {
  for (const NativeAbiParamEntry &output : abi.Outputs) {
    if (output.Storage.Kind != NativeAbiStorageKind::Register) {
      return true;
    }
  }
  return false;
}

bool isAbiCalleeSavedRegister(const NativeAbiSpec &abi, llvm::StringRef name,
                              llvm::StringRef stackPointerRegister) {
  if (isAbiKilledByCallRegister(abi, name)) {
    return false;
  }
  llvm::StringRef canonical = canonicalGprName(name);
  if (canonical.empty()) {
    return false;
  }
  if (stackPointerRegister == "ESP") {
    return canonical == "RBX" || canonical == "RBP" || canonical == "RSI" ||
           canonical == "RDI";
  }
  if (stackPointerRegister == "RSP") {
    return canonical == "RBX" || canonical == "RBP" || canonical == "R12" ||
           canonical == "R13" || canonical == "R14" || canonical == "R15";
  }
  return false;
}

bool resolveStackPointerDeltaFromLoad(llvm::Value *value,
                                      llvm::GlobalVariable *spGlobal,
                                      int64_t &netDelta, unsigned depth) {
  if (value == nullptr || spGlobal == nullptr || depth > 8) {
    return false;
  }
  value = value->stripPointerCasts();
  if (auto *load = llvm::dyn_cast<llvm::LoadInst>(value)) {
    if (load->isVolatile() || load->isAtomic()) {
      return false;
    }
    if (load->getPointerOperand()->stripPointerCasts() != spGlobal) {
      return false;
    }
    if (load->getType() != spGlobal->getValueType()) {
      return false;
    }
    netDelta = 0;
    return true;
  }
  auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value);
  if (binary == nullptr) {
    return false;
  }
  auto *integerType = llvm::dyn_cast<llvm::IntegerType>(value->getType());
  if (integerType == nullptr || integerType->getBitWidth() > 64) {
    return false;
  }
  unsigned bitWidth = integerType->getBitWidth();
  unsigned opcode = binary->getOpcode();
  if (opcode != llvm::Instruction::Add && opcode != llvm::Instruction::Sub) {
    return false;
  }
  llvm::Value *base = nullptr;
  llvm::ConstantInt *constant = nullptr;
  if (opcode == llvm::Instruction::Add) {
    if ((constant =
             llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1)))) {
      base = binary->getOperand(0);
    } else if ((constant = llvm::dyn_cast<llvm::ConstantInt>(
                    binary->getOperand(0)))) {
      base = binary->getOperand(1);
    }
  } else if ((constant =
                  llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1)))) {
    base = binary->getOperand(0);
  }
  if (base == nullptr || constant == nullptr ||
      constant->getBitWidth() > 64) {
    return false;
  }
  int64_t subDelta = 0;
  if (!resolveStackPointerDeltaFromLoad(base, spGlobal, subDelta,
                                        depth + 1)) {
    return false;
  }
  int64_t constantValue = constant->getSExtValue();
  int64_t result = 0;
  bool overflow =
      opcode == llvm::Instruction::Add
          ? __builtin_add_overflow(subDelta, constantValue, &result)
          : __builtin_sub_overflow(subDelta, constantValue, &result);
  if (overflow || !fitsSignedBitWidth(result, bitWidth)) {
    return false;
  }
  netDelta = result;
  return true;
}

bool isPositiveStackPointerReclamationValue(llvm::Value *value,
                                            llvm::GlobalVariable *spGlobal) {
  int64_t delta = 0;
  return resolveStackPointerDeltaFromLoad(value, spGlobal, delta, 0) &&
         delta > 0;
}

bool valueReferencesGlobal(llvm::Value *value,
                           const llvm::GlobalVariable &global) {
  if (value == nullptr) {
    return false;
  }
  constexpr std::size_t NodeBudget = 256;
  llvm::SmallPtrSet<const llvm::Value *, 16> visited;
  llvm::SmallVector<const llvm::Value *, 16> worklist{value};
  while (!worklist.empty()) {
    llvm::Value *current =
        const_cast<llvm::Value *>(worklist.pop_back_val());
    if (current == nullptr) {
      continue;
    }
    if (current == &global) {
      return true;
    }
    if (!visited.insert(current).second) {
      continue;
    }
    if (visited.size() > NodeBudget) {
      return true;
    }
    // Never walk a GlobalValue's operands: GlobalVariable initializers (and
    // aliases/functions) are not runtime uses and can be huge constant trees.
    if (llvm::isa<llvm::GlobalValue>(current)) {
      continue;
    }
    if (auto *inst = llvm::dyn_cast<llvm::Instruction>(current)) {
      if (instructionReadsRegisterGlobal(*inst, global) ||
          instructionWritesRegisterGlobal(*inst, global)) {
        return true;
      }
    }
    auto *user = llvm::dyn_cast<llvm::User>(current);
    if (user == nullptr) {
      continue;
    }
    for (const llvm::Use &operand : user->operands()) {
      worklist.push_back(operand.get());
    }
    if (worklist.size() > NodeBudget) {
      return true;
    }
  }
  return false;
}

bool instructionOperandReferencesGlobal(const llvm::Instruction &inst,
                                        const llvm::GlobalVariable &global) {
  for (const llvm::Use &operand : inst.operands()) {
    if (valueReferencesGlobal(operand.get(), global)) {
      return true;
    }
  }
  return false;
}

bool checkBlockSlotIsCleanAfterSavedLoad(llvm::BasicBlock &checkBlock,
                                         llvm::LoadInst &savedLoad,
                                         llvm::BranchInst &branch) {
  if (savedLoad.getParent() != &checkBlock ||
      branch.getParent() != &checkBlock) {
    return false;
  }
  for (auto it = std::next(savedLoad.getIterator()); it != checkBlock.end();
       ++it) {
    llvm::Instruction &inst = *it;
    if (&inst == &branch) {
      break;
    }
    if (inst.isDebugOrPseudoInst()) {
      continue;
    }
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      if (registerGlobalFromPointer(store->getPointerOperand()) == nullptr) {
        return false;
      }
      continue;
    }
    if (llvm::isa<llvm::AtomicRMWInst>(&inst) ||
        llvm::isa<llvm::AtomicCmpXchgInst>(&inst) ||
        llvm::isa<llvm::FenceInst>(&inst) ||
        llvm::isa<llvm::VAArgInst>(&inst)) {
      return false;
    }
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
      if (parseNativeRegisterPartialRead(*call).has_value() ||
          parseNativeRegisterPartialWrite(*call).has_value()) {
        continue;
      }
      auto *intrinsic = llvm::dyn_cast<llvm::IntrinsicInst>(call);
      if (intrinsic != nullptr && !call->mayWriteToMemory() &&
          !call->mayReadFromMemory() && !call->mayHaveSideEffects()) {
        continue;
      }
      return false;
    }
    if (llvm::isa<llvm::LoadInst>(&inst)) {
      continue;
    }
    if (inst.mayWriteToMemory()) {
      return false;
    }
  }
  return true;
}

// GCC -Os cold epilogue tail uses `pop <caller-saved scratch>` as a 1-byte
// `add rsp, 8`.  Its load reads the canary slot that the just-removed check
// proved equals `%fs:0x28`; the unique-predecessor funnel makes the canary
// ciphertext the only possible value, so the store into the scratch register
// is a dead stack adjustment.  Match the whole epilogue shape strictly and
// remove only that load/store pair; the SP reclamation instructions stay.
bool eraseEpilogueDummyCanaryPops(
    llvm::Function &function, llvm::BasicBlock *success,
    llvm::BasicBlock *checkBlock,
    const std::optional<std::pair<llvm::AllocaInst *, int64_t>>
        &removedCheckSlot,
    std::optional<uint64_t> savedLoadStoreSize, bool fullWidthUnmaskedCompare,
    llvm::StringRef stackPointerRegister, const NativeAbiSpec *abi,
    const llvm::DataLayout &layout, bool onlyFrameAddressSpace,
    bool checkBlockSlotCleanAfterSavedLoad,
    NativeStackCanaryCleanupSummary &summary) {
  if (!checkBlockSlotCleanAfterSavedLoad || !fullWidthUnmaskedCompare) {
    return false;
  }
  if (!removedCheckSlot || removedCheckSlot->second < 0) {
    return false;
  }
  llvm::AllocaInst *frame = removedCheckSlot->first;
  if (frame == nullptr || frame->getFunction() != &function ||
      !isNativeStackAlloca(*frame, /*includeAligned=*/true,
                           /*includeShadow=*/false)) {
    return false;
  }
  int64_t slotOffset = removedCheckSlot->second;
  std::optional<llvm::TypeSize> frameSize = frame->getAllocationSize(layout);
  if (!frameSize || !frameSize->isFixed()) {
    return false;
  }
  uint64_t frameBytes = frameSize->getFixedValue();
  if (!savedLoadStoreSize) {
    return false;
  }
  uint64_t slotSize = *savedLoadStoreSize;
  if (slotSize != 4 && slotSize != 8) {
    return false;
  }
  uint64_t slotEnd = 0;
  if (__builtin_add_overflow(static_cast<uint64_t>(slotOffset), slotSize,
                             &slotEnd)) {
    return false;
  }
  if (slotEnd > frameBytes) {
    return false;
  }
  if (abi == nullptr || stackPointerRegister.empty()) {
    return false;
  }
  if (success == nullptr || checkBlock == nullptr ||
      success == checkBlock || success->getParent() != &function ||
      checkBlock->getParent() != &function ||
      success->getSinglePredecessor() != checkBlock) {
    return false;
  }

  // success must terminate directly in `ret`, or reach a PHI/debug+ret
  // block through at most two unconditional branches with pure PHI/debug
  // intermediate blocks and no cycle.
  llvm::Instruction *successTerminator = success->getTerminator();
  if (successTerminator == nullptr) {
    return false;
  }
  {
    llvm::BasicBlock *cursor = success;
    unsigned hops = 0;
    llvm::SmallPtrSet<llvm::BasicBlock *, 4> seenBlocks;
    while (true) {
      if (!seenBlocks.insert(cursor).second) {
        return false;
      }
      llvm::Instruction *terminator = cursor->getTerminator();
      if (terminator == nullptr) {
        return false;
      }
      if (llvm::isa<llvm::ReturnInst>(terminator)) {
        if (cursor != success) {
          for (llvm::Instruction &inst : *cursor) {
            if (llvm::isa<llvm::PHINode>(inst) ||
                isDebugOrPseudoInstruction(inst) || &inst == terminator) {
              continue;
            }
            return false;
          }
        }
        break;
      }
      auto *branch = llvm::dyn_cast<llvm::BranchInst>(terminator);
      if (branch == nullptr || branch->isConditional()) {
        return false;
      }
      if (cursor != success) {
        for (llvm::Instruction &inst : *cursor) {
          if (llvm::isa<llvm::PHINode>(inst) ||
              isDebugOrPseudoInstruction(inst) || &inst == terminator) {
            continue;
          }
          return false;
        }
      }
      if (hops >= 2) {
        return false;
      }
      ++hops;
      cursor = branch->getSuccessor(0);
      if (cursor == nullptr || cursor->getParent() != &function) {
        return false;
      }
    }
  }

  // At most one non-helper call, and it must be a tail call with no ordinary
  // memory access or other call after it before the terminator.
  llvm::CallInst *tailCall = nullptr;
  for (llvm::Instruction &inst : *success) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call == nullptr || isAuxiliaryCanaryEpilogueCall(*call)) {
      continue;
    }
    auto *callInst = llvm::dyn_cast<llvm::CallInst>(call);
    if (callInst == nullptr || !callInst->isTailCall() ||
        tailCall != nullptr) {
      return false;
    }
    tailCall = callInst;
  }
  if (tailCall != nullptr) {
    for (auto it = std::next(tailCall->getIterator()); it != success->end();
         ++it) {
      llvm::Instruction &inst = *it;
      if (&inst == successTerminator) {
        break;
      }
      if (!inst.isDebugOrPseudoInst()) {
        return false;
      }
    }
  }

  std::vector<llvm::StoreInst *> positiveSpStores;
  for (llvm::Instruction &inst : *success) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr || store->isVolatile() || store->isAtomic()) {
      continue;
    }
    llvm::GlobalVariable *spGlobal =
        registerGlobalFromPointer(store->getPointerOperand());
    if (spGlobal == nullptr) {
      continue;
    }
    std::string spName = registerName(*spGlobal);
    if (llvm::StringRef(spName) != stackPointerRegister) {
      continue;
    }
    if (isPositiveStackPointerReclamationValue(store->getValueOperand(),
                                               spGlobal)) {
      positiveSpStores.push_back(store);
    }
  }
  if (positiveSpStores.empty()) {
    return false;
  }

  std::optional<llvm::DominatorTree> dominators;
  llvm::Instruction *scanEnd =
      tailCall != nullptr ? static_cast<llvm::Instruction *>(tailCall)
                          : successTerminator;
  std::vector<std::pair<llvm::LoadInst *, llvm::StoreInst *>> candidates;
  bool forbiddenSeen = false;
  auto pointerMayReferenceFrame = [&](llvm::Value *pointer) {
    if (pointer == nullptr) {
      return false;
    }
    if (std::optional<std::pair<llvm::AllocaInst *, int64_t>> nativeSlot =
            resolveNativeFrameConstantOffset(pointer, layout)) {
      return nativeSlot->first == frame;
    }
    llvm::SmallPtrSet<llvm::Value *, 16> seen;
    return pointerDerivesFromAlloca(pointer, frame, seen);
  };
  for (auto it = success->begin();
       it != success->end() && &*it != scanEnd; ++it) {
    llvm::Instruction &inst = *it;
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      if (registerGlobalFromPointer(store->getPointerOperand()) == nullptr) {
        forbiddenSeen = true;
      }
      continue;
    }
    if (llvm::isa<llvm::AtomicRMWInst>(inst) ||
        llvm::isa<llvm::AtomicCmpXchgInst>(inst) ||
        llvm::isa<llvm::FenceInst>(inst) ||
        llvm::isa<llvm::VAArgInst>(inst)) {
      forbiddenSeen = true;
      continue;
    }
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
      if (!isAuxiliaryCanaryEpilogueCall(*call)) {
        forbiddenSeen = true;
      }
      continue;
    }
    if (!inst.isDebugOrPseudoInst() && inst.mayWriteToMemory()) {
      forbiddenSeen = true;
      continue;
    }
    auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
    if (load == nullptr) {
      continue;
    }
    if (load->getPointerAddressSpace() != frame->getAddressSpace()) {
      continue;
    }
    llvm::TypeSize loadStoreSize =
        layout.getTypeStoreSize(load->getType());
    if (!loadStoreSize.isFixed() ||
        loadStoreSize.getFixedValue() != slotSize) {
      continue;
    }
    if (!onlyFrameAddressSpace &&
        !valueExpressionStaysInAddressSpace(load->getPointerOperand(),
                                            frame->getAddressSpace())) {
      return false;
    }
    if (!pointerMayReferenceFrame(load->getPointerOperand())) {
      continue;
    }
    if (!dominators) {
      dominators.emplace(function);
    }
    std::optional<std::pair<llvm::AllocaInst *, int64_t>> resolved =
        resolveFrameConstantOffset(load->getPointerOperand(), load, layout,
                                   *dominators, onlyFrameAddressSpace);
    if (!resolved || resolved->first != frame ||
        resolved->second != slotOffset) {
      continue;
    }
    if (forbiddenSeen || load->isVolatile() || load->isAtomic()) {
      return false;
    }
    if (!load->hasOneUse()) {
      return false;
    }
    auto *popRegStore =
        llvm::dyn_cast<llvm::StoreInst>(*load->user_begin());
    if (popRegStore == nullptr || popRegStore->getParent() != success ||
        !load->comesBefore(popRegStore) || popRegStore->isVolatile() ||
        popRegStore->isAtomic() ||
        popRegStore->getValueOperand() != load ||
        !popRegStore->comesBefore(scanEnd)) {
      return false;
    }
    bool hasLaterReclamation = false;
    for (llvm::StoreInst *positiveStore : positiveSpStores) {
      if (load->comesBefore(positiveStore)) {
        hasLaterReclamation = true;
        break;
      }
    }
    if (!hasLaterReclamation) {
      return false;
    }
    llvm::GlobalVariable *regGlobal =
        registerGlobalFromPointer(popRegStore->getPointerOperand());
    if (regGlobal == nullptr ||
        !storeOverwritesRegisterGlobal(*popRegStore, *regGlobal)) {
      return false;
    }
    std::string regNameStorage = registerName(*regGlobal);
    llvm::StringRef regName(regNameStorage);
    if (regName.empty() || regName == stackPointerRegister ||
        canonicalGprName(regName) ==
            canonicalGprName(stackPointerRegister) ||
        isFlagRegisterName(regName) ||
        isAbiUnaffectedRegister(*abi, regName) ||
        isAbiCalleeSavedRegister(*abi, regName, stackPointerRegister)) {
      return false;
    }
    bool overwritten = false;
    for (auto next = std::next(popRegStore->getIterator());
         next != success->end(); ++next) {
      llvm::Instruction &nextInst = *next;
      if (&nextInst == scanEnd) {
        break;
      }
      if (auto *nextStore = llvm::dyn_cast<llvm::StoreInst>(&nextInst)) {
        if (!nextStore->isVolatile() && !nextStore->isAtomic() &&
            storeOverwritesRegisterGlobal(*nextStore, *regGlobal)) {
          overwritten = true;
          break;
        }
      }
      if (instructionReadsRegisterGlobal(nextInst, *regGlobal) ||
          instructionOperandReferencesGlobal(nextInst, *regGlobal)) {
        return false;
      }
      if (auto *nextCall = llvm::dyn_cast<llvm::CallBase>(&nextInst)) {
        if (std::optional<NativeRegisterPartialWriteInfo> write =
                parseNativeRegisterPartialWrite(*nextCall);
            write && write->Global == regGlobal) {
          return false;
        }
        if (!isAuxiliaryCanaryEpilogueCall(*nextCall)) {
          return false;
        }
      }
    }
    if (!overwritten) {
      if (tailCall != nullptr) {
        if (instructionReadsRegisterGlobal(*tailCall, *regGlobal) ||
            instructionOperandReferencesGlobal(*tailCall, *regGlobal)) {
          return false;
        }
        llvm::StringRef canonical = canonicalGprName(regName);
        if (canonical == "RAX") {
          return false;
        }
      } else {
        if (isAbiOutputRegister(*abi, regName)) {
          return false;
        }
        if (abiHasNonRegisterOutput(*abi)) {
          llvm::StringRef canonical = canonicalGprName(regName);
          if (canonical == "RAX" || canonical == "RDX") {
            return false;
          }
        }
      }
      if (instructionReadsRegisterGlobal(*successTerminator, *regGlobal) ||
          instructionOperandReferencesGlobal(*successTerminator,
                                             *regGlobal)) {
        return false;
      }
    }
    candidates.emplace_back(load, popRegStore);
  }
  if (candidates.empty()) {
    return false;
  }

  for (std::pair<llvm::LoadInst *, llvm::StoreInst *> &candidate :
       candidates) {
    llvm::LoadInst *popLoad = candidate.first;
    llvm::StoreInst *popRegStore = candidate.second;
    if (popRegStore->getParent() != nullptr) {
      popRegStore->eraseFromParent();
    }
    if (popLoad->getParent() != nullptr) {
      eraseDeadLoadAndPointer(*popLoad);
    }
    ++summary.DummyCanaryPopsRemoved;
  }
  return true;
}

// GCC emits `mov rax, [saved]; xor rax, fs:0x28; store rax, @RAX`.  The first
// write is dead once the second one is removed, provided nothing reads the
// register in between.
llvm::StoreInst *findPrecedingSavedRegisterStore(
    llvm::StoreInst &target, llvm::GlobalVariable &regGlobal,
    llvm::LoadInst &savedLoad) {
  llvm::BasicBlock *block = target.getParent();
  if (block == nullptr) {
    return nullptr;
  }

  llvm::StoreInst *lastRegisterStore = nullptr;
  for (llvm::Instruction &inst : *block) {
    if (&inst == &target) {
      break;
    }
    if (instructionReadsRegisterGlobal(inst, regGlobal)) {
      lastRegisterStore = nullptr;
      continue;
    }
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
      if (!isIgnorableHelperCall(*call)) {
        lastRegisterStore = nullptr;
        continue;
      }
      if (std::optional<NativeRegisterPartialWriteInfo> write =
              parseNativeRegisterPartialWrite(*call)) {
        if (write->Global == &regGlobal) {
          lastRegisterStore = nullptr;
        }
      }
      continue;
    }
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      if (store->getPointerOperand()->stripPointerCasts() == &regGlobal) {
        lastRegisterStore = store;
      }
    }
  }

  if (lastRegisterStore == nullptr ||
      !storeOverwritesRegisterGlobal(*lastRegisterStore, regGlobal) ||
      lastRegisterStore->getValueOperand() != &savedLoad) {
    return nullptr;
  }
  return lastRegisterStore;
}

bool valueDerivesOnlyFromDiff(
    llvm::Value *value, llvm::SmallPtrSetImpl<llvm::Value *> &roots,
    llvm::BasicBlock &block, std::set<llvm::Value *> &visiting) {
  if (roots.contains(value) || llvm::isa<llvm::Constant>(value)) {
    return true;
  }
  auto *inst = llvm::dyn_cast<llvm::Instruction>(value);
  if (inst == nullptr || inst->getParent() != &block ||
      !visiting.insert(inst).second) {
    return false;
  }
  if (auto *extract = llvm::dyn_cast<llvm::ExtractValueInst>(inst)) {
    // Flag-producing overflow intrinsics return `{ iN, i1 }`; the i1 element
    // is the only flag projection this cleanup understands.
    auto *aggregateType = llvm::dyn_cast<llvm::StructType>(
        extract->getAggregateOperand()->getType());
    if (aggregateType == nullptr || aggregateType->getNumElements() != 2 ||
        !aggregateType->getElementType(0)->isIntegerTy(64) ||
        !aggregateType->getElementType(1)->isIntegerTy(1) ||
        extract->getNumIndices() != 1 || extract->getIndices()[0] != 1) {
      return false;
    }
    return valueDerivesOnlyFromDiff(extract->getAggregateOperand(), roots,
                                    block, visiting);
  }
  if (auto *intrinsic = llvm::dyn_cast<llvm::IntrinsicInst>(inst)) {
    return intrinsic->getIntrinsicID() == llvm::Intrinsic::ctpop &&
           valueDerivesOnlyFromDiff(intrinsic->getArgOperand(0), roots, block,
                                    visiting);
  }

  switch (inst->getOpcode()) {
  case llvm::Instruction::Add:
  case llvm::Instruction::Sub:
  case llvm::Instruction::Mul:
  case llvm::Instruction::And:
  case llvm::Instruction::Or:
  case llvm::Instruction::Xor:
  case llvm::Instruction::Shl:
  case llvm::Instruction::LShr:
  case llvm::Instruction::AShr:
  case llvm::Instruction::ICmp:
  case llvm::Instruction::Trunc:
  case llvm::Instruction::ZExt:
  case llvm::Instruction::SExt:
  case llvm::Instruction::BitCast:
    break;
  default:
    return false;
  }
  for (llvm::Use &operand : inst->operands()) {
    if (!valueDerivesOnlyFromDiff(operand.get(), roots, block, visiting)) {
      return false;
    }
  }
  return true;
}

bool eraseStackCanaryPredecessor(llvm::BranchInst &branch,
                                 llvm::BasicBlock &fail,
                                 llvm::StringRef stackPointerRegister,
                                 const NativeAbiSpec *abi,
                                 NativeStackCanaryCleanupSummary &summary) {
  if (!branch.isConditional()) {
    return false;
  }

  std::optional<CanaryConditionMatch> condition = matchCanaryCondition(branch);
  if (!condition || condition->EqualCmp == nullptr) {
    return false;
  }
  llvm::ICmpInst *equalCmp = condition->EqualCmp;

  llvm::BasicBlock *success = condition->TrueMeansEqual
                                  ? branch.getSuccessor(0)
                                  : branch.getSuccessor(1);
  llvm::BasicBlock *matchedFail = condition->TrueMeansEqual
                                      ? branch.getSuccessor(1)
                                      : branch.getSuccessor(0);
  if (success == matchedFail || matchedFail != &fail) {
    return false;
  }

  llvm::LoadInst *firstSaved =
      savedCanaryLoadFromCompareOperand(equalCmp->getOperand(0));
  llvm::LoadInst *secondSaved =
      savedCanaryLoadFromCompareOperand(equalCmp->getOperand(1));
  auto *firstRawLoad = llvm::dyn_cast<llvm::LoadInst>(equalCmp->getOperand(0));
  auto *secondRawLoad = llvm::dyn_cast<llvm::LoadInst>(equalCmp->getOperand(1));
  if ((firstSaved == nullptr && firstRawLoad == nullptr) ||
      (secondSaved == nullptr && secondRawLoad == nullptr)) {
    return false;
  }

  llvm::LoadInst *savedLoad = nullptr;
  llvm::LoadInst *tlsCanaryLoad = nullptr;
  std::optional<TlsCanaryAddress> tlsAddress;
  if (firstSaved != nullptr &&
      loadIsSavedCanarySlot(*firstSaved, stackPointerRegister) &&
      secondRawLoad != nullptr) {
    tlsAddress = findTlsCanaryAddress(*secondRawLoad);
    if (tlsAddress) {
      savedLoad = firstSaved;
      tlsCanaryLoad = secondRawLoad;
    }
  }
  if (savedLoad == nullptr && secondSaved != nullptr &&
      loadIsSavedCanarySlot(*secondSaved, stackPointerRegister) &&
      firstRawLoad != nullptr) {
    tlsAddress = findTlsCanaryAddress(*firstRawLoad);
    if (tlsAddress) {
      savedLoad = secondSaved;
      tlsCanaryLoad = firstRawLoad;
    }
  }
  llvm::Function *function = branch.getFunction();
  if (function == nullptr || function->getParent() == nullptr) {
    return false;
  }
  if (savedLoad == nullptr || tlsCanaryLoad == nullptr || !tlsAddress) {
    return false;
  }

  const llvm::DataLayout &layout = function->getParent()->getDataLayout();
  bool fullWidthUnmaskedCompare = false;
  {
    llvm::TypeSize savedLoadSize =
        layout.getTypeStoreSize(savedLoad->getType());
    llvm::TypeSize tlsCanarySize =
        layout.getTypeStoreSize(tlsCanaryLoad->getType());
    if (!savedLoadSize.isFixed() || !tlsCanarySize.isFixed()) {
      return false;
    }
    uint64_t savedBytes = savedLoadSize.getFixedValue();
    uint64_t tlsBytes = tlsCanarySize.getFixedValue();
    if (savedBytes != tlsBytes || (savedBytes != 4 && savedBytes != 8)) {
      return false;
    }
    fullWidthUnmaskedCompare =
        ((equalCmp->getOperand(0) == savedLoad &&
          equalCmp->getOperand(1) == tlsCanaryLoad) ||
         (equalCmp->getOperand(1) == savedLoad &&
          equalCmp->getOperand(0) == tlsCanaryLoad)) &&
        tlsCanaryLoad->getType() == savedLoad->getType() &&
        savedBytes == tlsBytes && (savedBytes == 4 || savedBytes == 8);
  }

  // Capture the saved-load slot identity before any IR is erased.  When the
  // address resolves to a fixed native frame slot record that exact slot;
  // otherwise record the raw-SP phase marker so a later orphan-store cleanup
  // can only use its fast path under the narrow unique-slot handoff rules.
  llvm::DominatorTree dominators(*function);
  const bool onlyFrameAddressSpace =
      functionUsesOnlyAddressSpace(*function,
                                   savedLoad->getPointerAddressSpace());
  std::optional<std::pair<llvm::AllocaInst *, int64_t>> removedCheckSlot =
      resolveFrameConstantOffset(savedLoad->getPointerOperand(), savedLoad,
                                 layout, dominators, onlyFrameAddressSpace);
  llvm::WeakTrackingVH removedCheckFrameHandle;
  int64_t removedCheckSlotOffset = 0;
  if (removedCheckSlot) {
    removedCheckFrameHandle = removedCheckSlot->first;
    removedCheckSlotOffset = removedCheckSlot->second;
  }
  std::optional<uint64_t> removedCheckSlotSize;
  {
    llvm::TypeSize savedSize =
        layout.getTypeStoreSize(savedLoad->getType());
    if (savedSize.isFixed()) {
      removedCheckSlotSize = savedSize.getFixedValue();
    }
  }
  std::optional<std::pair<std::string, int64_t>> removedCheckSlotIdentity;
  if (removedCheckSlot) {
    removedCheckSlotIdentity.emplace(removedCheckSlot->first->getName().str(),
                                     removedCheckSlot->second);
  }

  llvm::BasicBlock *checkBlock = branch.getParent();
  bool checkBlockSlotCleanAfterSavedLoad =
      checkBlockSlotIsCleanAfterSavedLoad(*checkBlock, *savedLoad, branch);
  llvm::Value *oldCondition = branch.getCondition();
  llvm::WeakTrackingVH savedLoadHandle(savedLoad);
  llvm::WeakTrackingVH savedCanaryStoreHandle(
      findSavedCanaryStore(*savedLoad, stackPointerRegister));
  llvm::SmallVector<llvm::WeakTrackingVH, 2> conditionFlagStoreHandles;
  for (llvm::StoreInst *flagStore : condition->FlagStores) {
    conditionFlagStoreHandles.emplace_back(flagStore);
  }

  // `sub reg, fs:0x28` is lifted into several independent TLS canary loads:
  // the scalar sub feeds SF/PF, an `icmp ult` feeds CF and a
  // `llvm.*sub.with.overflow` feeds OF.  Collect every TLS canary load in the
  // check block so all of these projections die together.
  llvm::SmallPtrSet<llvm::Value *, 8> tlsCanaryLoads;
  std::vector<llvm::WeakTrackingVH> tlsCanaryLoadHandles;
  for (llvm::Instruction &inst : *checkBlock) {
    auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
    if (load == nullptr || !findTlsCanaryAddress(*load)) {
      continue;
    }
    tlsCanaryLoads.insert(load);
    tlsCanaryLoadHandles.emplace_back(load);
  }
  if (!tlsCanaryLoads.contains(tlsCanaryLoad)) {
    tlsCanaryLoads.insert(tlsCanaryLoad);
    tlsCanaryLoadHandles.emplace_back(tlsCanaryLoad);
  }

  auto isCanaryDifference = [&](llvm::Value *lhs, llvm::Value *rhs) {
    return (lhs == savedLoad && tlsCanaryLoads.contains(rhs)) ||
           (rhs == savedLoad && tlsCanaryLoads.contains(lhs));
  };

  // The canary compare is often lowered as `xor/sub saved, tls; store diff,
  // @RAX`.  Its CF/OF projections can come from independent `icmp ult` and
  // overflow intrinsics, so keep both kinds of roots for the dead-store scan.
  std::vector<llvm::WeakTrackingVH> canaryDiffs;
  std::vector<llvm::WeakTrackingVH> canaryFlagRoots;
  llvm::SmallPtrSet<llvm::Value *, 8> canaryRoots;
  for (llvm::Instruction &inst : *checkBlock) {
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(&inst)) {
      if ((binary->getOpcode() == llvm::Instruction::Xor ||
           binary->getOpcode() == llvm::Instruction::Sub) &&
          isCanaryDifference(binary->getOperand(0), binary->getOperand(1))) {
        canaryDiffs.emplace_back(binary);
        canaryRoots.insert(binary);
      }
      continue;
    }
    if (auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(&inst)) {
      if (isCanaryDifference(cmp->getOperand(0), cmp->getOperand(1))) {
        canaryFlagRoots.emplace_back(cmp);
        canaryRoots.insert(cmp);
      }
      continue;
    }
    if (auto *intrinsic = llvm::dyn_cast<llvm::IntrinsicInst>(&inst)) {
      llvm::Intrinsic::ID id = intrinsic->getIntrinsicID();
      if ((id == llvm::Intrinsic::ssub_with_overflow ||
           id == llvm::Intrinsic::usub_with_overflow) &&
          intrinsic->arg_size() == 2 &&
          isCanaryDifference(intrinsic->getArgOperand(0),
                             intrinsic->getArgOperand(1))) {
        canaryFlagRoots.emplace_back(intrinsic);
        canaryRoots.insert(intrinsic);
      }
    }
  }

  std::vector<llvm::WeakTrackingVH> registerStoresToErase;
  std::vector<llvm::WeakTrackingVH> diffStoresToZero;
  std::vector<llvm::WeakTrackingVH> flagStoresToErase;
  for (llvm::WeakTrackingVH &diffHandle : canaryDiffs) {
    auto *diff = llvm::dyn_cast_or_null<llvm::BinaryOperator>(diffHandle);
    if (diff == nullptr) {
      continue;
    }

    for (llvm::User *user : diff->users()) {
      auto *store = llvm::dyn_cast<llvm::StoreInst>(user);
      if (store == nullptr || store->getParent() != checkBlock ||
          store->getValueOperand() != diff) {
        continue;
      }
      llvm::GlobalVariable *registerGlobal =
          registerGlobalFromPointer(store->getPointerOperand());
      if (registerGlobal == nullptr) {
        continue;
      }
      if (!registerStoreIsDeadAfterCheck(*store, *registerGlobal, *success,
                                          abi)) {
        // The register is read on the success path (e.g. an inlined tail
        // call reads @RAX), so the store itself must stay.  Removing the
        // fail edge makes saved == tls hold on every remaining path, hence
        // sub/xor(saved, tls) is provably 0 there: rewrite the stored value
        // to constant 0 (applied after the fail edge is removed below) and
        // drop the preceding saved-value store that the zero store now
        // immediately overwrites.  This keeps the success path exact while
        // releasing %diff, the TLS canary load and the saved slot load.
        if (llvm::StoreInst *previous = findPrecedingSavedRegisterStore(
                *store, *registerGlobal, *savedLoad)) {
          registerStoresToErase.emplace_back(previous);
        }
        diffStoresToZero.emplace_back(store);
        continue;
      }
      if (llvm::StoreInst *previous = findPrecedingSavedRegisterStore(
              *store, *registerGlobal, *savedLoad)) {
        registerStoresToErase.emplace_back(previous);
      }
      registerStoresToErase.emplace_back(store);
    }
  }

  for (llvm::Instruction &inst : *checkBlock) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr) {
      continue;
    }
    llvm::GlobalVariable *registerGlobal =
        registerGlobalFromPointer(store->getPointerOperand());
    if (registerGlobal == nullptr ||
        !isFlagRegisterName(registerName(*registerGlobal))) {
      continue;
    }
    std::set<llvm::Value *> visiting;
    if (!valueDerivesOnlyFromDiff(store->getValueOperand(), canaryRoots,
                                  *checkBlock, visiting)) {
      continue;
    }
    if (!registerStoreIsDeadAfterCheck(*store, *registerGlobal, *success,
                                       abi)) {
      continue;
    }
    flagStoresToErase.emplace_back(store);
  }

  fail.removePredecessor(checkBlock);
  llvm::IRBuilder<> builder(&branch);
  builder.CreateBr(success);
  branch.eraseFromParent();

  // The fail edge is gone, so every surviving path has saved == tls and a
  // live diff store provably stores 0.  Zero those stores now (before the
  // diff itself is deleted below) so no user still references %diff.
  for (llvm::WeakTrackingVH &handle : diffStoresToZero) {
    if (auto *store = llvm::dyn_cast_or_null<llvm::StoreInst>(handle)) {
      store->setOperand(
          0, llvm::ConstantInt::get(store->getValueOperand()->getType(), 0));
    }
  }

  llvm::RecursivelyDeleteTriviallyDeadInstructions(oldCondition);
  for (llvm::WeakTrackingVH &handle : conditionFlagStoreHandles) {
    if (auto *flagStore =
            llvm::dyn_cast_or_null<llvm::StoreInst>(handle)) {
      eraseDeadFlagStoreAndValue(*flagStore);
    }
  }
  for (llvm::WeakTrackingVH &handle : registerStoresToErase) {
    if (auto *store = llvm::dyn_cast_or_null<llvm::StoreInst>(handle)) {
      store->eraseFromParent();
    }
  }
  for (llvm::WeakTrackingVH &handle : flagStoresToErase) {
    if (auto *store = llvm::dyn_cast_or_null<llvm::StoreInst>(handle)) {
      eraseDeadFlagStoreAndValue(*store);
    }
  }
  for (llvm::WeakTrackingVH &handle : canaryDiffs) {
    if (auto *diff = llvm::dyn_cast_or_null<llvm::BinaryOperator>(handle)) {
      llvm::RecursivelyDeleteTriviallyDeadInstructions(diff);
    }
  }
  for (llvm::WeakTrackingVH &handle : canaryFlagRoots) {
    if (auto *root = llvm::dyn_cast_or_null<llvm::Instruction>(handle)) {
      llvm::RecursivelyDeleteTriviallyDeadInstructions(root);
    }
  }

  std::optional<std::pair<llvm::AllocaInst *, int64_t>> liveRemovedCheckSlot;
  if (auto *liveFrame = llvm::dyn_cast_or_null<llvm::AllocaInst>(
          removedCheckFrameHandle)) {
    liveRemovedCheckSlot.emplace(liveFrame, removedCheckSlotOffset);
  }
  eraseEpilogueDummyCanaryPops(
      *function, success, checkBlock, liveRemovedCheckSlot,
      removedCheckSlotSize, fullWidthUnmaskedCompare, stackPointerRegister, abi,
      layout, onlyFrameAddressSpace, checkBlockSlotCleanAfterSavedLoad,
      summary);

  // Only drop the prologue save when the epilogue load really became dead.
  // Otherwise a non-canary user still reads the stack slot and removing the
  // store would turn it into a read of uninitialized stack memory.
  auto *remainingSavedLoad =
      llvm::dyn_cast_or_null<llvm::LoadInst>(savedLoadHandle);
  if (remainingSavedLoad != nullptr) {
    if (remainingSavedLoad->use_empty()) {
      eraseSavedCanaryStore(*remainingSavedLoad, stackPointerRegister);
      eraseDeadLoadAndPointer(*remainingSavedLoad);
    }
  } else if (auto *savedStore = llvm::dyn_cast_or_null<llvm::StoreInst>(
                 savedCanaryStoreHandle)) {
    auto *ignoredSavedLoad =
        llvm::dyn_cast_or_null<llvm::LoadInst>(savedLoadHandle);
    if (canSafelyEraseSavedCanaryStore(*savedStore, ignoredSavedLoad,
                                       stackPointerRegister)) {
      llvm::Value *storedValue = savedStore->getValueOperand();
      savedStore->eraseFromParent();
      if (auto *storedLoad = llvm::dyn_cast<llvm::LoadInst>(storedValue)) {
        eraseDeadLoadAndPointer(*storedLoad);
      }
    }
  }
  for (llvm::WeakTrackingVH &handle : tlsCanaryLoadHandles) {
    if (auto *tlsLoad = llvm::dyn_cast_or_null<llvm::LoadInst>(handle)) {
      eraseDeadLoadAndPointer(*tlsLoad);
    }
  }

  size_t blockCountBefore = function->size();
  if (llvm::removeUnreachableBlocks(*function) &&
      function->size() < blockCountBefore) {
    summary.FailBlocksRemoved += blockCountBefore - function->size();
  }
  if (removedCheckSlotIdentity) {
    recordCanaryCheckRemovedProof(*function, removedCheckSlotIdentity->first,
                                  removedCheckSlotIdentity->second);
  } else {
    recordCanaryCheckRemovedProof(*function, {}, std::nullopt);
  }
  ++summary.CanaryChecksRemoved;
  return true;
}

void eraseStackCanaryChecks(llvm::Function &function,
                            llvm::StringRef stackPointerRegister,
                            const NativeAbiSpec *abi,
                            NativeStackCanaryCleanupSummary &summary,
                            std::set<llvm::Function *> &failOnlyFunctions) {
  std::set<llvm::Function *> visitingFailSinks;
  std::map<llvm::Function *, bool> failSinkCache;
  bool changed = true;
  while (changed) {
    changed = false;
    for (llvm::BasicBlock &block : llvm::make_early_inc_range(function)) {
      bool failSink = blockOnlyCallsStackCheckFail(
          block, visitingFailSinks, failSinkCache, &failOnlyFunctions);
      if (!failSink) {
        continue;
      }

      // Treat the fail call as the anchor, then validate each incoming edge as
      // a real canary compare.  This keeps shared fail blocks natural: removing
      // one matching predecessor must not force unrelated predecessors to
      // match.
      std::vector<llvm::BranchInst *> predecessors;
      for (llvm::BasicBlock *predecessor : llvm::predecessors(&block)) {
        auto *branch = llvm::dyn_cast_or_null<llvm::BranchInst>(
            predecessor->getTerminator());
        if (branch != nullptr) {
          predecessors.push_back(branch);
        }
      }
      for (llvm::BranchInst *branch : predecessors) {
        if (eraseStackCanaryPredecessor(*branch, block, stackPointerRegister,
                                        abi, summary)) {
          changed = true;
          break;
        }
      }
      if (changed) {
        break;
      }
    }
  }
}

void eraseDeadFailOnlyFunctions(
    std::set<llvm::Function *> &failOnlyFunctions,
    NativeStackCanaryCleanupSummary &summary) {
  std::set<llvm::Function *> visiting;
  std::map<llvm::Function *, bool> cache;
  for (llvm::Function *function :
       llvm::make_early_inc_range(failOnlyFunctions)) {
    if (function == nullptr || function->getParent() == nullptr ||
        function->isDeclaration() || !function->hasLocalLinkage() ||
        !function->use_empty()) {
      continue;
    }
    if (!functionOnlyCallsStackCheckFail(*function, visiting, cache)) {
      continue;
    }
    function->eraseFromParent();
    ++summary.FailFunctionsRemoved;
  }
}

// Post-SSA variant of the stack-clash probe loop exit resolver: before
// InstCombine the loop may keep only an integer induction PHI and form the
// exit frame address as `add/sub*(intPhi, const)` (optionally wrapped in
// `inttoptr(...)` and outer constant GEPs already accumulated into
// `outerOff`).  Validate the same fixed probe-loop shape and recover the
// exact frame slot.
std::optional<std::pair<llvm::AllocaInst *, int64_t>>
resolveStackClashIntegerLoopExitFrameOffset(
    llvm::Value *intValue, int64_t outerOff,
    const llvm::Instruction *contextInst, const llvm::DataLayout &layout,
    const llvm::DominatorTree &domTree, bool *wrapped32 = nullptr,
    bool onlyFrameAddressSpace = false) {
  if (intValue == nullptr || !intValue->getType()->isIntegerTy()) {
    return std::nullopt;
  }
  const unsigned probeIntegerWidth =
      intValue->getType()->getIntegerBitWidth();
  if (probeIntegerWidth != 32 && probeIntegerWidth != 64) {
    return std::nullopt;
  }
  auto markWrapped32 = [&]() {
    if (wrapped32 != nullptr) {
      *wrapped32 = true;
    }
  };
  bool outerOffWrapped32 =
      probeIntegerWidth == 32 && !fitsPointerSignedOffset(outerOff, 32);

  llvm::SmallPtrSet<llvm::Value *, 8> peeledIntegers;
  llvm::Value *intCursor = intValue;
  while (intCursor != nullptr) {
    if (!peeledIntegers.insert(intCursor).second) {
      return std::nullopt;
    }
    auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(intCursor);
    if (binary == nullptr ||
        !binary->getType()->isIntegerTy(probeIntegerWidth)) {
      break;
    }
    if (binary->getOpcode() == llvm::Instruction::Add) {
      llvm::Value *nextValue = nullptr;
      int64_t delta = 0;
      if (std::optional<int64_t> rhs =
              signedConstantValue(binary->getOperand(1))) {
        nextValue = binary->getOperand(0);
        delta = *rhs;
      } else if (std::optional<int64_t> lhs =
                     signedConstantValue(binary->getOperand(0))) {
        nextValue = binary->getOperand(1);
        delta = *lhs;
      } else {
        break;
      }
      int64_t nextOff = 0;
      if (__builtin_add_overflow(outerOff, delta, &nextOff)) {
        return std::nullopt;
      }
      if (probeIntegerWidth == 32 &&
          !fitsPointerSignedOffset(nextOff, 32)) {
        outerOffWrapped32 = true;
      }
      outerOff = nextOff;
      intCursor = nextValue;
      continue;
    }
    if (binary->getOpcode() == llvm::Instruction::Sub) {
      std::optional<int64_t> subtrahend =
          signedConstantValue(binary->getOperand(1));
      if (!subtrahend) {
        break;
      }
      int64_t nextOff = 0;
      if (__builtin_sub_overflow(outerOff, *subtrahend, &nextOff)) {
        return std::nullopt;
      }
      if (probeIntegerWidth == 32 &&
          !fitsPointerSignedOffset(nextOff, 32)) {
        outerOffWrapped32 = true;
      }
      outerOff = nextOff;
      intCursor = binary->getOperand(0);
      continue;
    }
    break;
  }

  auto *intPhi = llvm::dyn_cast_or_null<llvm::PHINode>(intCursor);
  if (intPhi == nullptr ||
      !intPhi->getType()->isIntegerTy(probeIntegerWidth) ||
      intPhi->getNumIncomingValues() != 2) {
    return std::nullopt;
  }
  llvm::BasicBlock *loopBlock = intPhi->getParent();
  if (loopBlock == nullptr) {
    return std::nullopt;
  }

  llvm::BasicBlock *preheader = nullptr;
  bool hasSelfPredecessor = false;
  unsigned predecessorCount = 0;
  for (llvm::BasicBlock *pred : llvm::predecessors(loopBlock)) {
    ++predecessorCount;
    if (pred == loopBlock) {
      if (hasSelfPredecessor) {
        return std::nullopt;
      }
      hasSelfPredecessor = true;
    } else {
      if (preheader != nullptr) {
        return std::nullopt;
      }
      preheader = pred;
    }
  }
  if (predecessorCount != 2 || !hasSelfPredecessor || preheader == nullptr) {
    return std::nullopt;
  }

  auto *branch =
      llvm::dyn_cast_or_null<llvm::BranchInst>(loopBlock->getTerminator());
  if (branch == nullptr || !branch->isConditional() ||
      branch->getNumSuccessors() != 2) {
    return std::nullopt;
  }
  llvm::BasicBlock *succ0 = branch->getSuccessor(0);
  llvm::BasicBlock *succ1 = branch->getSuccessor(1);
  llvm::BasicBlock *exitBlock = nullptr;
  bool exitOnTrue = false;
  if (succ0 == loopBlock && succ1 != loopBlock) {
    exitBlock = succ1;
    exitOnTrue = false;
  } else if (succ1 == loopBlock && succ0 != loopBlock) {
    exitBlock = succ0;
    exitOnTrue = true;
  } else {
    return std::nullopt;
  }
  if (exitBlock == nullptr || exitBlock == loopBlock ||
      exitBlock->getUniquePredecessor() != loopBlock) {
    return std::nullopt;
  }
  if (contextInst == nullptr || contextInst->getParent() == nullptr) {
    return std::nullopt;
  }
  if (!domTree.isReachableFromEntry(exitBlock) ||
      !domTree.isReachableFromEntry(contextInst->getParent())) {
    return std::nullopt;
  }
  if (!domTree.dominates(exitBlock, contextInst->getParent())) {
    return std::nullopt;
  }

  auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(branch->getCondition());
  if (cmp == nullptr) {
    return std::nullopt;
  }
  bool exitRequiresEqual =
      (exitOnTrue && cmp->getPredicate() == llvm::CmpInst::ICMP_EQ) ||
      (!exitOnTrue && cmp->getPredicate() == llvm::CmpInst::ICMP_NE);
  if (!exitRequiresEqual) {
    return std::nullopt;
  }

  auto incomingForBlock = [](llvm::PHINode *phi,
                             llvm::BasicBlock *block) -> llvm::Value * {
    llvm::Value *found = nullptr;
    unsigned matches = 0;
    for (unsigned i = 0; i < phi->getNumIncomingValues(); ++i) {
      if (phi->getIncomingBlock(i) == block) {
        found = phi->getIncomingValue(i);
        ++matches;
      }
    }
    return matches == 1 ? found : nullptr;
  };
  llvm::Value *intInitValue = incomingForBlock(intPhi, preheader);
  llvm::Value *intBackValue = incomingForBlock(intPhi, loopBlock);
  if (intInitValue == nullptr || intBackValue == nullptr) {
    return std::nullopt;
  }
  std::optional<std::pair<llvm::AllocaInst *, int64_t>> intInit =
      resolveNativeFrameIntegerConstantOffset(intInitValue, layout);
  if (!intInit) {
    return std::nullopt;
  }
  llvm::AllocaInst *frame = intInit->first;
  int64_t initOff = intInit->second;
  const unsigned frameAddressSpace = frame->getAddressSpace();
  if (layout.getPointerSizeInBits(frameAddressSpace) != probeIntegerWidth ||
      layout.getIndexSizeInBits(frameAddressSpace) != probeIntegerWidth) {
    return std::nullopt;
  }
  if (!onlyFrameAddressSpace &&
      !valueExpressionStaysInAddressSpace(intInitValue, frameAddressSpace)) {
    return std::nullopt;
  }
  if (!fitsPointerSignedOffset(initOff, probeIntegerWidth)) {
    if (probeIntegerWidth == 32) {
      markWrapped32();
    }
    return std::nullopt;
  }
  if (probeIntegerWidth == 32 && outerOffWrapped32) {
    markWrapped32();
    return std::nullopt;
  }

  auto parseBackStep = [&](llvm::Value *candidate, int64_t &step) -> bool {
    auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(candidate);
    if (binary == nullptr ||
        !binary->getType()->isIntegerTy(probeIntegerWidth)) {
      return false;
    }
    if (binary->getOpcode() == llvm::Instruction::Add) {
      for (unsigned i = 0; i < 2; ++i) {
        if (binary->getOperand(i) != intPhi) {
          continue;
        }
        std::optional<int64_t> delta =
            signedConstantValue(binary->getOperand(1 - i));
        if (!delta || *delta >= 0) {
          return false;
        }
        step = *delta;
        return true;
      }
      return false;
    }
    if (binary->getOpcode() == llvm::Instruction::Sub) {
      if (binary->getOperand(0) != intPhi) {
        return false;
      }
      std::optional<int64_t> subtrahend =
          signedConstantValue(binary->getOperand(1));
      if (!subtrahend ||
          *subtrahend == std::numeric_limits<int64_t>::min()) {
        return false;
      }
      int64_t delta = -*subtrahend;
      if (delta >= 0) {
        return false;
      }
      step = delta;
      return true;
    }
    return false;
  };

  int64_t step = 0;
  if (!parseBackStep(intBackValue, step) || step >= 0 ||
      step == std::numeric_limits<int64_t>::min() ||
      !fitsPointerSignedOffset(step, probeIntegerWidth)) {
    return std::nullopt;
  }

  std::optional<std::pair<llvm::AllocaInst *, int64_t>> lhsBound =
      resolveNativeFrameIntegerConstantOffset(cmp->getOperand(0), layout);
  std::optional<std::pair<llvm::AllocaInst *, int64_t>> rhsBound =
      resolveNativeFrameIntegerConstantOffset(cmp->getOperand(1), layout);
  bool lhsIsBound = lhsBound && lhsBound->first == frame;
  bool rhsIsBound = rhsBound && rhsBound->first == frame;
  llvm::Value *cmpInt = nullptr;
  llvm::Value *boundValue = nullptr;
  int64_t boundOff = 0;
  if (lhsIsBound && !rhsIsBound) {
    cmpInt = cmp->getOperand(1);
    boundValue = cmp->getOperand(0);
    boundOff = lhsBound->second;
  } else if (rhsIsBound && !lhsIsBound) {
    cmpInt = cmp->getOperand(0);
    boundValue = cmp->getOperand(1);
    boundOff = rhsBound->second;
  } else {
    return std::nullopt;
  }
  if (!onlyFrameAddressSpace &&
      !valueExpressionStaysInAddressSpace(boundValue, frameAddressSpace)) {
    return std::nullopt;
  }
  if (!fitsPointerSignedOffset(boundOff, probeIntegerWidth)) {
    if (probeIntegerWidth == 32) {
      markWrapped32();
    }
    return std::nullopt;
  }

  bool requirePositiveSteps = false;
  int64_t exitBaseOff = 0;
  if (cmpInt == intBackValue) {
    requirePositiveSteps = true;
    if (__builtin_sub_overflow(boundOff, step, &exitBaseOff)) {
      if (probeIntegerWidth == 32) {
        markWrapped32();
      }
      return std::nullopt;
    }
    if (!fitsPointerSignedOffset(exitBaseOff, probeIntegerWidth)) {
      if (probeIntegerWidth == 32) {
        markWrapped32();
      }
      return std::nullopt;
    }
  } else if (cmpInt == intPhi) {
    requirePositiveSteps = false;
    exitBaseOff = boundOff;
    if (!fitsPointerSignedOffset(exitBaseOff, probeIntegerWidth)) {
      if (probeIntegerWidth == 32) {
        markWrapped32();
      }
      return std::nullopt;
    }
  } else {
    return std::nullopt;
  }

  int64_t diff = 0;
  if (__builtin_sub_overflow(initOff, boundOff, &diff)) {
    if (probeIntegerWidth == 32) {
      markWrapped32();
    }
    return std::nullopt;
  }
  if (diff < 0) {
    return std::nullopt;
  }
  if (requirePositiveSteps && diff == 0) {
    return std::nullopt;
  }
  int64_t positiveStep = -step;
  if (positiveStep <= 0 || diff % positiveStep != 0) {
    return std::nullopt;
  }

  int64_t exitOff = 0;
  if (__builtin_add_overflow(exitBaseOff, outerOff, &exitOff)) {
    if (probeIntegerWidth == 32) {
      markWrapped32();
    }
    return std::nullopt;
  }
  if (!fitsPointerSignedOffset(exitOff, probeIntegerWidth)) {
    if (probeIntegerWidth == 32) {
      markWrapped32();
    }
    return std::nullopt;
  }
  return std::make_pair(frame, exitOff);
}

std::optional<std::pair<llvm::AllocaInst *, int64_t>>
resolveStackClashIntegerIntToPtrLoopExitFrameOffset(
    llvm::Value *value, int64_t outerOff,
    const llvm::Instruction *contextInst, const llvm::DataLayout &layout,
    const llvm::DominatorTree &domTree, bool *wrapped32 = nullptr,
    bool onlyFrameAddressSpace = false) {
  if (value == nullptr) {
    return std::nullopt;
  }
  llvm::Value *intOperand = nullptr;
  if (auto *intToPtr = llvm::dyn_cast<llvm::Operator>(value);
      intToPtr != nullptr &&
      intToPtr->getOpcode() == llvm::Instruction::IntToPtr &&
      intToPtr->getNumOperands() == 1) {
    intOperand = intToPtr->getOperand(0);
  }
  if (intOperand == nullptr) {
    return std::nullopt;
  }
  auto *pointerType = llvm::dyn_cast<llvm::PointerType>(value->getType());
  if (pointerType == nullptr) {
    return std::nullopt;
  }
  const unsigned pointerAddressSpace = pointerType->getAddressSpace();
  const unsigned pointerWidth =
      layout.getPointerSizeInBits(pointerAddressSpace);
  if (pointerWidth != layout.getIndexSizeInBits(pointerAddressSpace) ||
      (pointerWidth != 32 && pointerWidth != 64)) {
    return std::nullopt;
  }
  if (!intOperand->getType()->isIntegerTy(pointerWidth)) {
    return std::nullopt;
  }
  std::optional<std::pair<llvm::AllocaInst *, int64_t>> result =
      resolveStackClashIntegerLoopExitFrameOffset(
          intOperand, outerOff, contextInst, layout, domTree, wrapped32,
          onlyFrameAddressSpace);
  if (!result || result->first == nullptr ||
      result->first->getAddressSpace() != pointerAddressSpace ||
      (!onlyFrameAddressSpace &&
       !valueExpressionStaysInAddressSpace(value, pointerAddressSpace))) {
    return std::nullopt;
  }
  return result;
}

// GCC -fstack-clash-protection lowers a fixed-size frame allocation into a
// probe loop that walks a pointer phi down by one page per iteration.  After
// the loop exits, the current phi value denotes a constant frame offset even
// though it is no longer a GEP chain rooted at the alloca.  Recognize exactly
// the fixed loop shape (single self-backedge, unique exit block dominating the
// use, synchronized pointer/integer phis) and recover the exact frame slot.
std::optional<std::pair<llvm::AllocaInst *, int64_t>>
resolveStackClashLoopExitFrameOffset(llvm::Value *ptr,
                                     const llvm::Instruction *contextInst,
                                     const llvm::DataLayout &layout,
                                     const llvm::DominatorTree &domTree,
                                     bool *wrapped32,
                                     bool onlyFrameAddressSpace) {
  if (ptr == nullptr) {
    return std::nullopt;
  }
  auto markWrapped32 = [&]() {
    if (wrapped32 != nullptr) {
      *wrapped32 = true;
    }
  };

  llvm::Value *value = stripSameAddressSpacePointerCasts(ptr);
  int64_t outerOff = 0;
  bool outerOffWrapped32 = false;
  llvm::SmallPtrSet<llvm::Value *, 8> peeled;
  while (value != nullptr && peeled.insert(value).second) {
    auto *gep = llvm::dyn_cast<llvm::GEPOperator>(value);
    if (gep == nullptr) {
      break;
    }
    llvm::APInt accumulated(
        layout.getIndexSizeInBits(gep->getPointerAddressSpace()), 0);
    if (!gep->accumulateConstantOffset(layout, accumulated)) {
      break;
    }
    int64_t nextOff = 0;
    if (__builtin_add_overflow(outerOff, accumulated.getSExtValue(),
                               &nextOff)) {
      return std::nullopt;
    }
    if (layout.getPointerSizeInBits(gep->getPointerAddressSpace()) == 32 &&
        !fitsPointerSignedOffset(nextOff, 32)) {
      outerOffWrapped32 = true;
    }
    outerOff = nextOff;
    value = stripSameAddressSpacePointerCasts(gep->getPointerOperand());
  }

  auto *ptrPhi = llvm::dyn_cast_or_null<llvm::PHINode>(value);
  if (ptrPhi == nullptr || ptrPhi->getNumIncomingValues() != 2 ||
      !ptrPhi->getType()->isPointerTy()) {
    std::optional<std::pair<llvm::AllocaInst *, int64_t>> result =
        resolveStackClashIntegerIntToPtrLoopExitFrameOffset(
            value, outerOff, contextInst, layout, domTree, wrapped32,
            onlyFrameAddressSpace);
    if (result && outerOffWrapped32) {
      markWrapped32();
      return std::nullopt;
    }
    return result;
  }
  auto *ptrPhiType = llvm::dyn_cast<llvm::PointerType>(ptrPhi->getType());
  if (ptrPhiType == nullptr) {
    return std::nullopt;
  }
  const unsigned pointerAddressSpace = ptrPhiType->getAddressSpace();
  const unsigned pointerWidth =
      layout.getPointerSizeInBits(pointerAddressSpace);
  if (pointerWidth != layout.getIndexSizeInBits(pointerAddressSpace) ||
      (pointerWidth != 32 && pointerWidth != 64)) {
    return std::nullopt;
  }
  const unsigned probeIntegerWidth = pointerWidth;
  if (pointerWidth == 32 && !fitsPointerSignedOffset(outerOff, 32)) {
    outerOffWrapped32 = true;
  }
  llvm::BasicBlock *loopBlock = ptrPhi->getParent();
  if (loopBlock == nullptr) {
    return std::nullopt;
  }

  llvm::BasicBlock *preheader = nullptr;
  bool hasSelfPredecessor = false;
  unsigned predecessorCount = 0;
  for (llvm::BasicBlock *pred : llvm::predecessors(loopBlock)) {
    ++predecessorCount;
    if (pred == loopBlock) {
      if (hasSelfPredecessor) {
        return std::nullopt;
      }
      hasSelfPredecessor = true;
    } else {
      if (preheader != nullptr) {
        return std::nullopt;
      }
      preheader = pred;
    }
  }
  if (predecessorCount != 2 || !hasSelfPredecessor || preheader == nullptr) {
    return std::nullopt;
  }

  auto *branch =
      llvm::dyn_cast_or_null<llvm::BranchInst>(loopBlock->getTerminator());
  if (branch == nullptr || !branch->isConditional() ||
      branch->getNumSuccessors() != 2) {
    return std::nullopt;
  }
  llvm::BasicBlock *succ0 = branch->getSuccessor(0);
  llvm::BasicBlock *succ1 = branch->getSuccessor(1);
  llvm::BasicBlock *exitBlock = nullptr;
  bool exitOnTrue = false;
  if (succ0 == loopBlock && succ1 != loopBlock) {
    exitBlock = succ1;
    exitOnTrue = false;
  } else if (succ1 == loopBlock && succ0 != loopBlock) {
    exitBlock = succ0;
    exitOnTrue = true;
  } else {
    return std::nullopt;
  }
  if (exitBlock == nullptr || exitBlock == loopBlock ||
      exitBlock->getUniquePredecessor() != loopBlock) {
    return std::nullopt;
  }
  if (contextInst == nullptr || contextInst->getParent() == nullptr) {
    return std::nullopt;
  }
  if (!domTree.isReachableFromEntry(exitBlock) ||
      !domTree.isReachableFromEntry(contextInst->getParent())) {
    return std::nullopt;
  }
  if (!domTree.dominates(exitBlock, contextInst->getParent())) {
    return std::nullopt;
  }

  auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(branch->getCondition());
  if (cmp == nullptr) {
    return std::nullopt;
  }
  bool exitRequiresEqual =
      (exitOnTrue && cmp->getPredicate() == llvm::CmpInst::ICMP_EQ) ||
      (!exitOnTrue && cmp->getPredicate() == llvm::CmpInst::ICMP_NE);
  if (!exitRequiresEqual) {
    return std::nullopt;
  }

  auto incomingForBlock = [](llvm::PHINode *phi,
                             llvm::BasicBlock *block) -> llvm::Value * {
    llvm::Value *found = nullptr;
    unsigned matches = 0;
    for (unsigned i = 0; i < phi->getNumIncomingValues(); ++i) {
      if (phi->getIncomingBlock(i) == block) {
        found = phi->getIncomingValue(i);
        ++matches;
      }
    }
    return matches == 1 ? found : nullptr;
  };

  llvm::Value *ptrInitValue = incomingForBlock(ptrPhi, preheader);
  llvm::Value *ptrBackValue = incomingForBlock(ptrPhi, loopBlock);
  if (ptrInitValue == nullptr || ptrBackValue == nullptr) {
    return std::nullopt;
  }
  std::optional<std::pair<llvm::AllocaInst *, int64_t>> ptrInit =
      resolveNativeFrameConstantOffset(ptrInitValue, layout);
  if (!ptrInit) {
    return std::nullopt;
  }
  llvm::AllocaInst *frame = ptrInit->first;
  int64_t initOff = ptrInit->second;
  if (frame->getAddressSpace() != pointerAddressSpace ||
      (!onlyFrameAddressSpace &&
       !valueExpressionStaysInAddressSpace(ptrInitValue,
                                           frame->getAddressSpace()))) {
    return std::nullopt;
  }
  if (!fitsPointerSignedOffset(initOff, probeIntegerWidth)) {
    if (probeIntegerWidth == 32) {
      markWrapped32();
    }
    return std::nullopt;
  }
  if (probeIntegerWidth == 32 && outerOffWrapped32) {
    markWrapped32();
    return std::nullopt;
  }

  auto *stepGep = llvm::dyn_cast<llvm::GEPOperator>(
      stripSameAddressSpacePointerCasts(ptrBackValue));
  if (stepGep == nullptr ||
      stepGep->getPointerAddressSpace() != pointerAddressSpace ||
      stripSameAddressSpacePointerCasts(stepGep->getPointerOperand()) !=
          ptrPhi ||
      !stepGep->getSourceElementType()->isIntegerTy(8) ||
      stepGep->getNumIndices() != 1) {
    return std::nullopt;
  }
  auto *stepConstant =
      llvm::dyn_cast<llvm::ConstantInt>(stepGep->getOperand(1));
  if (stepConstant == nullptr ||
      !stepConstant->getType()->isIntegerTy(probeIntegerWidth)) {
    return std::nullopt;
  }
  int64_t step = stepConstant->getSExtValue();
  if (step >= 0 || !fitsPointerSignedOffset(step, probeIntegerWidth)) {
    return std::nullopt;
  }

  llvm::Value *cmpLhs = cmp->getOperand(0);
  llvm::Value *cmpRhs = cmp->getOperand(1);
  std::optional<std::pair<llvm::AllocaInst *, int64_t>> lhsBound =
      resolveNativeFrameIntegerConstantOffset(cmpLhs, layout);
  std::optional<std::pair<llvm::AllocaInst *, int64_t>> rhsBound =
      resolveNativeFrameIntegerConstantOffset(cmpRhs, layout);
  bool lhsIsBound = lhsBound && lhsBound->first == frame;
  bool rhsIsBound = rhsBound && rhsBound->first == frame;
  llvm::Value *cmpInt = nullptr;
  llvm::Value *boundValue = nullptr;
  int64_t boundOff = 0;
  if (lhsIsBound && !rhsIsBound) {
    cmpInt = cmpRhs;
    boundValue = cmpLhs;
    boundOff = lhsBound->second;
  } else if (rhsIsBound && !lhsIsBound) {
    cmpInt = cmpLhs;
    boundValue = cmpRhs;
    boundOff = rhsBound->second;
  } else {
    return std::nullopt;
  }
  if (!onlyFrameAddressSpace &&
      !valueExpressionStaysInAddressSpace(boundValue,
                                          frame->getAddressSpace())) {
    return std::nullopt;
  }
  if (!fitsPointerSignedOffset(boundOff, probeIntegerWidth)) {
    if (probeIntegerWidth == 32) {
      markWrapped32();
    }
    return std::nullopt;
  }

  auto checkStepLegality = [&](bool requirePositiveSteps) {
    if (step >= 0 || step == std::numeric_limits<int64_t>::min()) {
      return false;
    }
    int64_t diff = 0;
    if (__builtin_sub_overflow(initOff, boundOff, &diff)) {
      if (probeIntegerWidth == 32) {
        markWrapped32();
      }
      return false;
    }
    if (diff < 0) {
      return false;
    }
    if (requirePositiveSteps && diff == 0) {
      return false;
    }
    int64_t positiveStep = -step;
    return positiveStep > 0 && diff % positiveStep == 0;
  };

  auto validateSynchronizedIntPhi =
      [&](llvm::PHINode *intPhi,
          llvm::Value *requiredBackValue) -> bool {
    if (intPhi == nullptr || intPhi->getParent() != loopBlock ||
        intPhi->getNumIncomingValues() != 2 ||
        !intPhi->getType()->isIntegerTy(probeIntegerWidth)) {
      return false;
    }
    llvm::Value *intInitValue = incomingForBlock(intPhi, preheader);
    llvm::Value *intBackValue = incomingForBlock(intPhi, loopBlock);
    if (intInitValue == nullptr || intBackValue == nullptr) {
      return false;
    }
    if (requiredBackValue != nullptr && intBackValue != requiredBackValue) {
      return false;
    }
    std::optional<std::pair<llvm::AllocaInst *, int64_t>> intInit =
        resolveNativeFrameIntegerConstantOffset(intInitValue, layout);
    return intInit && intInit->first == frame && intInit->second == initOff &&
           (onlyFrameAddressSpace ||
            valueExpressionStaysInAddressSpace(
                intInitValue, frame->getAddressSpace()));
  };

  auto matchAddPhiStep = [&](llvm::Value *candidate) -> llvm::PHINode * {
    auto *add = llvm::dyn_cast<llvm::BinaryOperator>(candidate);
    if (add == nullptr || add->getOpcode() != llvm::Instruction::Add ||
        !add->getType()->isIntegerTy(probeIntegerWidth)) {
      return nullptr;
    }
    for (unsigned i = 0; i < 2; ++i) {
      auto *phi = llvm::dyn_cast<llvm::PHINode>(add->getOperand(i));
      if (phi == nullptr || phi->getParent() != loopBlock ||
          phi->getNumIncomingValues() != 2 ||
          !phi->getType()->isIntegerTy(probeIntegerWidth)) {
        continue;
      }
      std::optional<int64_t> delta =
          signedConstantValue(add->getOperand(1 - i));
      if (delta && *delta == step) {
        return phi;
      }
    }
    return nullptr;
  };

  if (llvm::PHINode *addIntPhi = matchAddPhiStep(cmpInt)) {
    if (!validateSynchronizedIntPhi(addIntPhi, cmpInt) ||
        !checkStepLegality(/*requirePositiveSteps=*/true)) {
      return std::nullopt;
    }
    int64_t exitBaseOff = 0;
    if (__builtin_sub_overflow(boundOff, step, &exitBaseOff)) {
      if (probeIntegerWidth == 32) {
        markWrapped32();
      }
      return std::nullopt;
    }
    if (!fitsPointerSignedOffset(exitBaseOff, probeIntegerWidth)) {
      if (probeIntegerWidth == 32) {
        markWrapped32();
      }
      return std::nullopt;
    }
    int64_t exitOff = 0;
    if (__builtin_add_overflow(exitBaseOff, outerOff, &exitOff)) {
      if (probeIntegerWidth == 32) {
        markWrapped32();
      }
      return std::nullopt;
    }
    if (!fitsPointerSignedOffset(exitOff, probeIntegerWidth)) {
      if (probeIntegerWidth == 32) {
        markWrapped32();
      }
      return std::nullopt;
    }
    return std::make_pair(frame, exitOff);
  }

  auto *directIntPhi = llvm::dyn_cast<llvm::PHINode>(cmpInt);
  if (!validateSynchronizedIntPhi(directIntPhi, nullptr)) {
    return std::nullopt;
  }
  llvm::Value *directBackValue = incomingForBlock(directIntPhi, loopBlock);
  if (directBackValue == nullptr ||
      matchAddPhiStep(directBackValue) != directIntPhi) {
    return std::nullopt;
  }
  if (!checkStepLegality(/*requirePositiveSteps=*/false)) {
    return std::nullopt;
  }
  int64_t exitBaseOff = boundOff;
  if (!fitsPointerSignedOffset(exitBaseOff, probeIntegerWidth)) {
    if (probeIntegerWidth == 32) {
      markWrapped32();
    }
    return std::nullopt;
  }
  int64_t exitOff = 0;
  if (__builtin_add_overflow(exitBaseOff, outerOff, &exitOff)) {
    if (probeIntegerWidth == 32) {
      markWrapped32();
    }
    return std::nullopt;
  }
  if (!fitsPointerSignedOffset(exitOff, probeIntegerWidth)) {
    if (probeIntegerWidth == 32) {
      markWrapped32();
    }
    return std::nullopt;
  }
  return std::make_pair(frame, exitOff);
}

std::optional<std::pair<llvm::AllocaInst *, int64_t>>
resolveFrameConstantOffset(llvm::Value *value,
                           const llvm::Instruction *contextInst,
                           const llvm::DataLayout &layout,
                           const llvm::DominatorTree &domTree,
                           bool onlyFrameAddressSpace) {
  if (value == nullptr) {
    return std::nullopt;
  }
  if (std::optional<std::pair<llvm::AllocaInst *, int64_t>> slot =
          resolveNativeFrameConstantOffset(value, layout)) {
    if (slot->first == nullptr ||
        (!onlyFrameAddressSpace &&
         !valueExpressionStaysInAddressSpace(
             value, slot->first->getAddressSpace()))) {
      return std::nullopt;
    }
    if (layout.getPointerSizeInBits(slot->first->getAddressSpace()) == 32 &&
        !fitsPointerSignedOffset(slot->second, 32)) {
      return std::nullopt;
    }
    return slot;
  }
  return resolveStackClashLoopExitFrameOffset(value, contextInst, layout,
                                              domTree, nullptr,
                                              onlyFrameAddressSpace);
}

using InstructionContextKey =
    std::pair<llvm::Value *, const llvm::Instruction *>;
using InstructionContextSet = std::set<InstructionContextKey>;

std::optional<std::pair<llvm::AllocaInst *, int64_t>>
resolveFrameConstantOffsetAtPhiIncoming(
    llvm::Value *incomingVal, const llvm::PHINode *phi,
    const llvm::BasicBlock *incomingBlock, const llvm::DataLayout &layout,
    const llvm::DominatorTree &domTree, bool onlyFrameAddressSpace = false) {
  if (incomingVal == nullptr) {
    return std::nullopt;
  }
  if (incomingBlock != nullptr &&
      incomingBlock->getTerminator() != nullptr) {
    if (std::optional<std::pair<llvm::AllocaInst *, int64_t>> slot =
            resolveFrameConstantOffset(
                incomingVal, incomingBlock->getTerminator(), layout,
                domTree, onlyFrameAddressSpace)) {
      return slot;
    }
  }
  if (phi != nullptr && phi->getParent() != nullptr &&
      incomingBlock != nullptr &&
      phi->getParent()->getUniquePredecessor() == incomingBlock) {
    return resolveFrameConstantOffset(incomingVal, phi, layout, domTree,
                                      onlyFrameAddressSpace);
  }
  return std::nullopt;
}

std::optional<std::pair<llvm::AllocaInst *, int64_t>>
resolveFrameIntegerConstantOffsetAtPhiIncoming(
    llvm::Value *incomingVal, const llvm::PHINode *phi,
    const llvm::BasicBlock *incomingBlock, const llvm::DataLayout &layout,
    const llvm::DominatorTree &domTree, bool onlyFrameAddressSpace = false) {
  if (incomingVal == nullptr || !incomingVal->getType()->isIntegerTy()) {
    return std::nullopt;
  }
  auto resolveWithContext = [&](const llvm::Instruction *contextInst)
      -> std::optional<std::pair<llvm::AllocaInst *, int64_t>> {
    if (std::optional<std::pair<llvm::AllocaInst *, int64_t>> slot =
            resolveNativeFrameIntegerConstantOffset(incomingVal, layout)) {
      return slot;
    }
    if (contextInst == nullptr) {
      return std::nullopt;
    }
    return resolveStackClashIntegerLoopExitFrameOffset(
        incomingVal, 0, contextInst, layout, domTree, nullptr,
        onlyFrameAddressSpace);
  };
  if (incomingBlock != nullptr &&
      incomingBlock->getTerminator() != nullptr) {
    if (std::optional<std::pair<llvm::AllocaInst *, int64_t>> slot =
            resolveWithContext(incomingBlock->getTerminator())) {
      return slot;
    }
  }
  if (phi != nullptr && phi->getParent() != nullptr &&
      incomingBlock != nullptr &&
      phi->getParent()->getUniquePredecessor() == incomingBlock) {
    return resolveWithContext(phi);
  }
  return std::nullopt;
}

bool pointerDerivesFromAlloca(llvm::Value *value,
                              const llvm::AllocaInst *alloca,
                              llvm::SmallPtrSetImpl<llvm::Value *> &seen) {
  if (value == nullptr || alloca == nullptr) {
    return false;
  }
  constexpr unsigned NodeBudget = 64;
  auto isDerivationNode = [](llvm::Value *node) {
    if (node == nullptr) {
      return false;
    }
    if (llvm::isa<llvm::AllocaInst>(node) ||
        llvm::isa<llvm::PHINode>(node) || llvm::isa<llvm::SelectInst>(node) ||
        llvm::isa<llvm::FreezeInst>(node) ||
        llvm::isa<llvm::GEPOperator>(node) ||
        llvm::isa<llvm::CastInst>(node) ||
        llvm::isa<llvm::BinaryOperator>(node) ||
        llvm::isa<llvm::PtrToIntOperator>(node) ||
        llvm::isa<llvm::BitCastOperator>(node) ||
        llvm::isa<llvm::AddrSpaceCastOperator>(node) ||
        llvm::isa<llvm::ConstantExpr>(node)) {
      return true;
    }
    auto *op = llvm::dyn_cast<llvm::Operator>(node);
    return op != nullptr && op->getOpcode() == llvm::Instruction::IntToPtr;
  };
  llvm::SmallVector<llvm::Value *, 16> worklist{value};
  auto enqueue = [&](llvm::Value *operand) {
    if (!isDerivationNode(operand)) {
      return true;
    }
    worklist.push_back(operand);
    return worklist.size() < NodeBudget;
  };
  while (!worklist.empty()) {
    llvm::Value *current = worklist.pop_back_val();
    if (current == nullptr) {
      continue;
    }
    current = current->stripPointerCasts();
    if (current == alloca) {
      return true;
    }
    if (!seen.insert(current).second) {
      continue;
    }
    // Fail closed on budget exhaustion: the value may still derive from the
    // frame, and callers rely on a conservative true to keep canary stores.
    if (seen.size() >= NodeBudget) {
      return true;
    }
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(current)) {
      for (llvm::Value *incoming : phi->incoming_values()) {
        if (!enqueue(incoming)) {
          return true;
        }
      }
      continue;
    }
    if (auto *select = llvm::dyn_cast<llvm::SelectInst>(current)) {
      if (!enqueue(select->getTrueValue()) ||
          !enqueue(select->getFalseValue())) {
        return true;
      }
      continue;
    }
    if (auto *freeze = llvm::dyn_cast<llvm::FreezeInst>(current)) {
      if (!enqueue(freeze->getOperand(0))) {
        return true;
      }
      continue;
    }
    if (auto *gep = llvm::dyn_cast<llvm::GEPOperator>(current)) {
      for (llvm::Use &operand : gep->operands()) {
        if (!enqueue(operand.get())) {
          return true;
        }
      }
      continue;
    }
    if (auto *cast = llvm::dyn_cast<llvm::CastInst>(current)) {
      if (!enqueue(cast->getOperand(0))) {
        return true;
      }
      continue;
    }
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(current)) {
      for (llvm::Use &operand : binary->operands()) {
        if (!enqueue(operand.get())) {
          return true;
        }
      }
      continue;
    }
    if (auto *op = llvm::dyn_cast<llvm::Operator>(current)) {
      if (llvm::isa<llvm::PtrToIntOperator>(op) ||
          llvm::isa<llvm::BitCastOperator>(op) ||
          llvm::isa<llvm::AddrSpaceCastOperator>(op) ||
          op->getOpcode() == llvm::Instruction::IntToPtr ||
          llvm::isa<llvm::ConstantExpr>(op)) {
        for (llvm::Use &operand : op->operands()) {
          if (!enqueue(operand.get())) {
            return true;
          }
        }
      }
    }
  }
  return false;
}

bool valueDerivesFromFrameAcrossAddressSpace(llvm::Value *value,
                                             const llvm::AllocaInst &frame,
                                             bool onlyFrameAddressSpace) {
  if (value == nullptr || onlyFrameAddressSpace ||
      valueExpressionStaysInAddressSpace(value, frame.getAddressSpace())) {
    return false;
  }
  llvm::SmallPtrSet<llvm::Value *, 16> seen;
  return pointerDerivesFromAlloca(value, &frame, seen);
}

bool pointerNativeFrameOffsetWraps32(llvm::Value *value,
                                     const llvm::AllocaInst &frame,
                                     const llvm::DataLayout &layout,
                                     const llvm::Instruction *contextInst,
                                     const llvm::DominatorTree &domTree,
                                     bool onlyFrameAddressSpace) {
  if (value == nullptr || !value->getType()->isPointerTy() ||
      layout.getPointerSizeInBits(frame.getAddressSpace()) != 32) {
    return false;
  }
  if (std::optional<std::pair<llvm::AllocaInst *, int64_t>> slot =
          resolveNativeFrameConstantOffset(value, layout)) {
    return slot->first == &frame &&
           !fitsPointerSignedOffset(slot->second, 32);
  }
  if (contextInst == nullptr) {
    return false;
  }
  bool wrapped32 = false;
  (void)resolveStackClashLoopExitFrameOffset(
      value, contextInst, layout, domTree, &wrapped32, onlyFrameAddressSpace);
  return wrapped32;
}

bool integerNativeFrameOffsetWraps32(llvm::Value *value,
                                     const llvm::AllocaInst &frame,
                                     const llvm::DataLayout &layout,
                                     const llvm::Instruction *contextInst,
                                     const llvm::DominatorTree &domTree,
                                     bool onlyFrameAddressSpace) {
  if (value == nullptr || !value->getType()->isIntegerTy() ||
      layout.getPointerSizeInBits(frame.getAddressSpace()) != 32) {
    return false;
  }
  if (std::optional<std::pair<llvm::AllocaInst *, int64_t>> slot =
          resolveNativeFrameIntegerConstantOffset(value, layout)) {
    return slot->first == &frame &&
           !fitsPointerSignedOffset(slot->second, 32);
  }
  if (contextInst == nullptr) {
    return false;
  }
  bool wrapped32 = false;
  (void)resolveStackClashIntegerLoopExitFrameOffset(
      value, 0, contextInst, layout, domTree, &wrapped32,
      onlyFrameAddressSpace);
  return wrapped32;
}

bool pointerMayOverlapFrameSlot(
    llvm::Value *value, llvm::AllocaInst &frame, int64_t slotOffset,
    uint64_t slotSize, uint64_t accessSize, const llvm::DataLayout &layout,
    const llvm::DominatorTree &domTree, const llvm::Instruction *contextInst,
    InstructionContextSet &visited, bool onlyFrameAddressSpace) {
  if (value == nullptr) {
    return false;
  }
  if (!visited.insert({value, contextInst}).second) {
    return false;
  }
  if (std::optional<std::pair<llvm::AllocaInst *, int64_t>> slot =
          resolveFrameConstantOffset(value, contextInst, layout, domTree,
                                     onlyFrameAddressSpace)) {
    if (slot->first != &frame) {
      return false;
    }
    return nativeByteRangesOverlap(slotOffset, slotSize, slot->second,
                                    accessSize);
  }
  if (valueDerivesFromFrameAcrossAddressSpace(value, frame,
                                              onlyFrameAddressSpace) ||
      pointerNativeFrameOffsetWraps32(value, frame, layout, contextInst,
                                      domTree, onlyFrameAddressSpace)) {
    return true;
  }
  llvm::Value *controlValue =
      value->getType()->isPointerTy()
          ? value->stripPointerCastsSameRepresentation()
          : value;
  if (auto *phi = llvm::dyn_cast<llvm::PHINode>(controlValue)) {
    if (phi->getNumIncomingValues() == 0) {
      return true;
    }
    for (unsigned i = 0; i < phi->getNumIncomingValues(); ++i) {
      llvm::Value *incoming = phi->getIncomingValue(i);
      llvm::BasicBlock *incomingBlock = phi->getIncomingBlock(i);
      if (std::optional<std::pair<llvm::AllocaInst *, int64_t>> slot =
              resolveFrameConstantOffsetAtPhiIncoming(
                  incoming, phi, incomingBlock, layout, domTree,
                  onlyFrameAddressSpace)) {
        if (slot->first == &frame &&
            nativeByteRangesOverlap(slotOffset, slotSize, slot->second,
                                    accessSize)) {
          return true;
        }
        continue;
      }
      const llvm::Instruction *edgeContext =
          incomingBlock != nullptr && incomingBlock->getTerminator() != nullptr
              ? incomingBlock->getTerminator()
              : contextInst;
      if (edgeContext != nullptr &&
          pointerMayOverlapFrameSlot(incoming, frame, slotOffset, slotSize,
                                     accessSize, layout, domTree, edgeContext,
                                     visited, onlyFrameAddressSpace)) {
        return true;
      }
      if (incomingBlock != nullptr && phi->getParent() != nullptr &&
          phi->getParent()->getUniquePredecessor() == incomingBlock &&
          pointerMayOverlapFrameSlot(incoming, frame, slotOffset, slotSize,
                                     accessSize, layout, domTree, phi,
                                     visited, onlyFrameAddressSpace)) {
        return true;
      }
    }
    return false;
  }
  if (auto *select = llvm::dyn_cast<llvm::SelectInst>(controlValue)) {
    return pointerMayOverlapFrameSlot(select->getTrueValue(), frame, slotOffset,
                                      slotSize, accessSize, layout, domTree,
                                      contextInst, visited,
                                      onlyFrameAddressSpace) ||
           pointerMayOverlapFrameSlot(select->getFalseValue(), frame,
                                      slotOffset, slotSize, accessSize, layout,
                                      domTree, contextInst, visited,
                                      onlyFrameAddressSpace);
  }
  llvm::SmallPtrSet<llvm::Value *, 16> seen;
  return pointerDerivesFromAlloca(value, &frame, seen);
}

// For an already-matched canary epilogue check we rely on the compile-time
// `-fstack-protector-strong` semantics: without out-of-bounds stack buffer
// access UB, the compiler-inserted canary slot is disjoint from user local
// arrays and other local variables at known offsets.  An active reader
// therefore only blocks erasure when it explicitly resolves to an overlapping
// slot offset (possibly through PHI/Select); a dynamic user array index (e.g.
// `gep(gep %frame, 128), %idx * 8`) cannot read the compile-time canary slot,
// unlike the conservative pointerMayOverlapFrameSlot used for unmatched
// orphan prologue stores (which orphanCanaryStoreIsSafe keeps fully
// conservative).
bool pointerExplicitlyOverlapsFrameSlot(
    llvm::Value *value, llvm::AllocaInst &frame, int64_t slotOffset,
    uint64_t slotSize, uint64_t accessSize, const llvm::DataLayout &layout,
    const llvm::DominatorTree &domTree, const llvm::Instruction *contextInst,
    InstructionContextSet &visited, bool onlyFrameAddressSpace) {
  if (value == nullptr) {
    return false;
  }
  if (!visited.insert({value, contextInst}).second) {
    return false;
  }
  if (std::optional<std::pair<llvm::AllocaInst *, int64_t>> slot =
          resolveFrameConstantOffset(value, contextInst, layout, domTree,
                                     onlyFrameAddressSpace)) {
    if (slot->first != &frame) {
      return false;
    }
    return nativeByteRangesOverlap(slotOffset, slotSize, slot->second,
                                    accessSize);
  }
  if (valueDerivesFromFrameAcrossAddressSpace(value, frame,
                                              onlyFrameAddressSpace) ||
      pointerNativeFrameOffsetWraps32(value, frame, layout, contextInst,
                                      domTree, onlyFrameAddressSpace)) {
    return true;
  }
  llvm::Value *controlValue =
      value->getType()->isPointerTy()
          ? value->stripPointerCastsSameRepresentation()
          : value;
  if (auto *phi = llvm::dyn_cast<llvm::PHINode>(controlValue)) {
    if (phi->getNumIncomingValues() == 0) {
      return true;
    }
    for (unsigned i = 0; i < phi->getNumIncomingValues(); ++i) {
      llvm::Value *incoming = phi->getIncomingValue(i);
      llvm::BasicBlock *incomingBlock = phi->getIncomingBlock(i);
      if (std::optional<std::pair<llvm::AllocaInst *, int64_t>> slot =
              resolveFrameConstantOffsetAtPhiIncoming(
                  incoming, phi, incomingBlock, layout, domTree,
                  onlyFrameAddressSpace)) {
        if (slot->first == &frame &&
            nativeByteRangesOverlap(slotOffset, slotSize, slot->second,
                                    accessSize)) {
          return true;
        }
        continue;
      }
      const llvm::Instruction *edgeContext =
          incomingBlock != nullptr && incomingBlock->getTerminator() != nullptr
              ? incomingBlock->getTerminator()
              : contextInst;
      if (edgeContext != nullptr &&
          pointerExplicitlyOverlapsFrameSlot(
              incoming, frame, slotOffset, slotSize, accessSize, layout,
              domTree, edgeContext, visited, onlyFrameAddressSpace)) {
        return true;
      }
      if (incomingBlock != nullptr && phi->getParent() != nullptr &&
          phi->getParent()->getUniquePredecessor() == incomingBlock &&
          pointerExplicitlyOverlapsFrameSlot(
              incoming, frame, slotOffset, slotSize, accessSize, layout,
              domTree, phi, visited, onlyFrameAddressSpace)) {
        return true;
      }
    }
    return false;
  }
  if (auto *select = llvm::dyn_cast<llvm::SelectInst>(controlValue)) {
    return pointerExplicitlyOverlapsFrameSlot(
               select->getTrueValue(), frame, slotOffset, slotSize, accessSize,
               layout, domTree, contextInst, visited, onlyFrameAddressSpace) ||
           pointerExplicitlyOverlapsFrameSlot(
               select->getFalseValue(), frame, slotOffset, slotSize, accessSize,
               layout, domTree, contextInst, visited, onlyFrameAddressSpace);
  }
  return false;
}

bool canSafelyEraseSavedCanaryStore(llvm::StoreInst &store,
                                    const llvm::LoadInst *ignoredSavedLoad,
                                    llvm::StringRef stackPointerRegister) {
  if (store.getParent() == nullptr) {
    return false;
  }
  llvm::Function *function = store.getFunction();
  if (function == nullptr || function->getParent() == nullptr) {
    return false;
  }
  const llvm::DataLayout &layout = function->getParent()->getDataLayout();
  llvm::DominatorTree dominators(*function);
  const bool onlyFrameAddressSpace = functionUsesOnlyAddressSpace(
      *function, store.getPointerAddressSpace());
  if (std::optional<std::pair<llvm::AllocaInst *, int64_t>> storeSlot =
          resolveFrameConstantOffset(store.getPointerOperand(), &store, layout,
                                     dominators, onlyFrameAddressSpace)) {
    llvm::AllocaInst *frame = storeSlot->first;
    int64_t slotOffset = storeSlot->second;
    uint64_t slotSize =
        layout.getTypeStoreSize(store.getValueOperand()->getType())
            .getFixedValue();
    // For an already-matched compile-time canary check, GCC/Clang
    // -fstack-protector-strong packs local arrays right below the canary slot.
    // The one-past-the-end sentinel `&buf[N]` then has exactly the canary slot
    // offset and is legitimately stored into a register or passed to a call,
    // but never dereferenced through a load.  Only active explicit-overlap
    // LoadInst readers need to block erasure.
    for (llvm::Instruction &inst : llvm::instructions(*function)) {
      auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
      if (load == nullptr || load == ignoredSavedLoad || load->use_empty()) {
        continue;
      }
      uint64_t loadSize =
          layout.getTypeStoreSize(load->getType()).getFixedValue();
      InstructionContextSet visited;
      if (pointerExplicitlyOverlapsFrameSlot(
              load->getPointerOperand(), *frame, slotOffset, slotSize,
              loadSize, layout, dominators, load, visited,
              onlyFrameAddressSpace)) {
        return false;
      }
    }
    return true;
  }

  std::optional<std::pair<llvm::GlobalVariable *, int64_t>> storeFrame =
      framePointerRegisterOffset(store.getPointerOperand(),
                                 stackPointerRegister);
  for (llvm::Instruction &inst : llvm::instructions(*function)) {
    auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
    if (load == nullptr || load == ignoredSavedLoad || load->use_empty()) {
      continue;
    }
    if (samePointerValue(load->getPointerOperand(),
                         store.getPointerOperand())) {
      return false;
    }
    if (storeFrame) {
      std::optional<std::pair<llvm::GlobalVariable *, int64_t>> loadFrame =
          framePointerRegisterOffset(load->getPointerOperand(),
                                     stackPointerRegister);
      if (loadFrame && *loadFrame == *storeFrame) {
        return false;
      }
    }
  }
  return true;
}

bool orphanCanaryStoreIsSafe(llvm::StoreInst &store, llvm::AllocaInst &frame,
                             int64_t offset, uint64_t size,
                             const llvm::DominatorTree &domTree,
                             bool hasStackCheckFail,
                             bool onlyFrameAddressSpace) {
  llvm::Function *function = store.getFunction();
  if (function == nullptr || function->getParent() == nullptr) {
    return false;
  }
  if (hasStackCheckFail) {
    return false;
  }
  const llvm::DataLayout &layout = function->getParent()->getDataLayout();
  auto slotContainsAddress = [&](int64_t addressOffset) {
    return nativeByteRangesOverlap(offset, size, addressOffset, 1);
  };
  auto pointerEscapesSlot = [&](llvm::Value *value, llvm::Instruction &inst) {
    if (value == nullptr) {
      return false;
    }
    bool staysInAddressSpace =
        onlyFrameAddressSpace ||
        valueExpressionStaysInAddressSpace(value, frame.getAddressSpace());
    auto derivesFromFrame = [&]() {
      llvm::SmallPtrSet<llvm::Value *, 16> seen;
      return pointerDerivesFromAlloca(value, &frame, seen);
    };
    if (!staysInAddressSpace && derivesFromFrame()) {
      return true;
    }
    std::optional<std::pair<llvm::AllocaInst *, int64_t>> slot;
    if (value->getType()->isPointerTy()) {
      slot = resolveFrameConstantOffset(value, &inst, layout, domTree,
                                        onlyFrameAddressSpace);
      if (!slot &&
          pointerNativeFrameOffsetWraps32(value, frame, layout, &inst,
                                          domTree, onlyFrameAddressSpace)) {
        return true;
      }
    } else if (value->getType()->isIntegerTy()) {
      if (std::optional<std::pair<llvm::AllocaInst *, int64_t>> native =
              resolveNativeFrameIntegerConstantOffset(value, layout)) {
        slot = native;
      } else {
        bool wrapped32 = false;
        slot = resolveStackClashIntegerLoopExitFrameOffset(
            value, 0, &inst, layout, domTree, &wrapped32,
            onlyFrameAddressSpace);
        if (!slot && wrapped32) {
          return true;
        }
      }
      if (slot && slot->first == &frame &&
          layout.getPointerSizeInBits(frame.getAddressSpace()) == 32 &&
          !fitsPointerSignedOffset(slot->second, 32)) {
        return true;
      }
    }
    if (slot) {
      if (slot->first != &frame) {
        return false;
      }
      if (!staysInAddressSpace && derivesFromFrame()) {
        return true;
      }
      return slotContainsAddress(slot->second);
    }
    // An exact frame offset that does not overlap this slot is harmless. Only
    // fall back to the derivation check when the offset cannot be determined,
    // because that check also treats a non-overlapping ptrtoint as an escape.
    return derivesFromFrame();
  };
  for (llvm::BasicBlock &block : *function) {
    for (llvm::Instruction &inst : block) {
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        // 死 load 不构成读者；活跃 load 只要与该槽重叠就保留 store。
        if (load->use_empty()) {
          continue;
        }
        uint64_t loadSize =
            layout.getTypeStoreSize(load->getType()).getFixedValue();
        InstructionContextSet seen;
        if (pointerMayOverlapFrameSlot(load->getPointerOperand(), frame, offset,
                                       size, loadSize, layout, domTree, &inst,
                                       seen, onlyFrameAddressSpace)) {
          return false;
        }
        continue;
      }
      if (auto *toInt = llvm::dyn_cast<llvm::PtrToIntInst>(&inst)) {
        if (pointerEscapesSlot(toInt->getPointerOperand(), *toInt)) {
          return false;
        }
        continue;
      }
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
        if (isNativeFrameKeepCall(*call)) {
          continue;
        }
        for (llvm::Value *operand : call->args()) {
          if (pointerEscapesSlot(operand, *call)) {
            return false;
          }
        }
        continue;
      }
      if (auto *escapeStore = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        if (escapeStore->getValueOperand()->getType()->isPointerTy() &&
            pointerEscapesSlot(escapeStore->getValueOperand(), *escapeStore)) {
          return false;
        }
        continue;
      }
      if (auto *ret = llvm::dyn_cast<llvm::ReturnInst>(&inst)) {
        if (ret->getReturnValue() != nullptr &&
            ret->getReturnValue()->getType()->isPointerTy() &&
            pointerEscapesSlot(ret->getReturnValue(), *ret)) {
          return false;
        }
      }
    }
  }
  return true;
}

bool functionCallsStackCheckFail(const llvm::Function &function) {
  std::set<llvm::Function *> visiting;
  std::map<llvm::Function *, bool> cache;
  for (const llvm::Instruction &inst : llvm::instructions(function)) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call == nullptr) {
      continue;
    }
    const llvm::Function *callee = resolveDirectCallTarget(*call);
    if (callee != nullptr &&
        isStackCheckFailCallee(callee, visiting, cache, nullptr)) {
      return true;
    }
  }
  return false;
}

bool valueDirectlyUsesOrEscapesSlot(
    llvm::Value *value, llvm::AllocaInst &frame, int64_t offset, uint64_t size,
    const llvm::DataLayout &layout, const llvm::DominatorTree &domTree,
    const llvm::Instruction *contextInst, InstructionContextSet &visited,
    bool onlyFrameAddressSpace) {
  if (value == nullptr) {
    return false;
  }
  if (!visited.insert({value, contextInst}).second) {
    return false;
  }
  auto slotContainsAddress = [&](int64_t addressOffset) {
    return nativeByteRangesOverlap(offset, size, addressOffset, 1);
  };
  auto framePointerWidth32 = [&]() {
    return layout.getPointerSizeInBits(frame.getAddressSpace()) == 32;
  };
  bool derivesFromFrame = false;
  auto valueDerivesFromFrame = [&]() {
    if (derivesFromFrame) {
      return true;
    }
    llvm::SmallPtrSet<llvm::Value *, 16> seen;
    derivesFromFrame = pointerDerivesFromAlloca(value, &frame, seen);
    return derivesFromFrame;
  };
  if (!onlyFrameAddressSpace &&
      !valueExpressionStaysInAddressSpace(value, frame.getAddressSpace()) &&
      valueDerivesFromFrame()) {
    return true;
  }
  std::optional<std::pair<llvm::AllocaInst *, int64_t>> slot;
  if (value->getType()->isPointerTy()) {
    slot = resolveFrameConstantOffset(value, contextInst, layout, domTree,
                                      onlyFrameAddressSpace);
    if (!slot && pointerNativeFrameOffsetWraps32(value, frame, layout,
                                                 contextInst, domTree,
                                                 onlyFrameAddressSpace)) {
      return true;
    }
  } else if (value->getType()->isIntegerTy()) {
    slot = resolveNativeFrameIntegerConstantOffset(value, layout);
    if (!slot) {
      bool wrapped32 = false;
      slot = resolveStackClashIntegerLoopExitFrameOffset(
          value, 0, contextInst, layout, domTree, &wrapped32,
          onlyFrameAddressSpace);
      if (!slot && wrapped32) {
        return true;
      }
    }
    if (!slot && integerNativeFrameOffsetWraps32(value, frame, layout,
                                                 contextInst, domTree,
                                                 onlyFrameAddressSpace)) {
      return true;
    }
  }
  if (slot) {
    if (slot->first != &frame) {
      return false;
    }
    if (framePointerWidth32() && !fitsPointerSignedOffset(slot->second, 32)) {
      return true;
    }
    if (!onlyFrameAddressSpace &&
        !valueExpressionStaysInAddressSpace(value, frame.getAddressSpace()) &&
        valueDerivesFromFrame()) {
      return true;
    }
    return slotContainsAddress(slot->second);
  }
  if (value->getType()->isPointerTy() &&
      pointerNativeFrameOffsetWraps32(value, frame, layout, contextInst,
                                      domTree, onlyFrameAddressSpace)) {
    return true;
  }
  if (value->getType()->isIntegerTy() &&
      integerNativeFrameOffsetWraps32(value, frame, layout, contextInst,
                                      domTree, onlyFrameAddressSpace)) {
    return true;
  }
  llvm::Value *controlValue =
      value->getType()->isPointerTy()
          ? value->stripPointerCastsSameRepresentation()
          : value;
  if (auto *phi = llvm::dyn_cast<llvm::PHINode>(controlValue)) {
    if (phi->getNumIncomingValues() == 0) {
      return true;
    }
    bool pointerIncoming = value->getType()->isPointerTy();
    for (unsigned i = 0; i < phi->getNumIncomingValues(); ++i) {
      llvm::Value *incoming = phi->getIncomingValue(i);
      llvm::BasicBlock *incomingBlock = phi->getIncomingBlock(i);
      std::optional<std::pair<llvm::AllocaInst *, int64_t>> incomingSlot;
      if (pointerIncoming) {
        incomingSlot = resolveFrameConstantOffsetAtPhiIncoming(
            incoming, phi, incomingBlock, layout, domTree,
            onlyFrameAddressSpace);
      } else if (incoming != nullptr &&
                 incoming->getType()->isIntegerTy()) {
        incomingSlot = resolveFrameIntegerConstantOffsetAtPhiIncoming(
            incoming, phi, incomingBlock, layout, domTree,
            onlyFrameAddressSpace);
      }
      if (incomingSlot) {
        if (incomingSlot->first == &frame) {
          if (framePointerWidth32() &&
              !fitsPointerSignedOffset(incomingSlot->second, 32)) {
            return true;
          }
          if (!onlyFrameAddressSpace &&
              !valueExpressionStaysInAddressSpace(
                  incoming, frame.getAddressSpace())) {
            llvm::SmallPtrSet<llvm::Value *, 16> seen;
            if (pointerDerivesFromAlloca(incoming, &frame, seen)) {
              return true;
            }
          }
          if (slotContainsAddress(incomingSlot->second)) {
            return true;
          }
        }
        continue;
      }
      const llvm::Instruction *edgeContext =
          incomingBlock != nullptr && incomingBlock->getTerminator() != nullptr
              ? incomingBlock->getTerminator()
              : contextInst;
      if (edgeContext != nullptr &&
          valueDirectlyUsesOrEscapesSlot(incoming, frame, offset, size, layout,
                                         domTree, edgeContext, visited,
                                         onlyFrameAddressSpace)) {
        return true;
      }
      if (incomingBlock != nullptr && phi->getParent() != nullptr &&
          phi->getParent()->getUniquePredecessor() == incomingBlock &&
          valueDirectlyUsesOrEscapesSlot(incoming, frame, offset, size, layout,
                                         domTree, phi, visited,
                                         onlyFrameAddressSpace)) {
        return true;
      }
    }
    return false;
  }
  if (auto *select = llvm::dyn_cast<llvm::SelectInst>(controlValue)) {
    return valueDirectlyUsesOrEscapesSlot(
               select->getTrueValue(), frame, offset, size, layout, domTree,
               contextInst, visited, onlyFrameAddressSpace) ||
           valueDirectlyUsesOrEscapesSlot(
               select->getFalseValue(), frame, offset, size, layout, domTree,
               contextInst, visited, onlyFrameAddressSpace);
  }
  return false;
}

bool orphanCanarySlotHasDirectUseOrEscape(llvm::Function &function,
                                          llvm::AllocaInst &frame,
                                          int64_t offset, uint64_t size,
                                          const llvm::DominatorTree &domTree,
                                          bool onlyFrameAddressSpace) {
  llvm::Module *module = function.getParent();
  if (module == nullptr) {
    return true;
  }
  const llvm::DataLayout &layout = module->getDataLayout();
  for (llvm::BasicBlock &block : function) {
    for (llvm::Instruction &inst : block) {
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        if (load->use_empty()) {
          continue;
        }
        uint64_t loadSize =
            layout.getTypeStoreSize(load->getType()).getFixedValue();
        InstructionContextSet seen;
        if (pointerExplicitlyOverlapsFrameSlot(
                load->getPointerOperand(), frame, offset, size, loadSize,
                layout, domTree, &inst, seen, onlyFrameAddressSpace)) {
          return true;
        }
        continue;
      }
      if (auto *toInt = llvm::dyn_cast<llvm::PtrToIntInst>(&inst)) {
        InstructionContextSet seen;
        if (valueDirectlyUsesOrEscapesSlot(toInt->getPointerOperand(), frame,
                                           offset, size, layout, domTree, &inst,
                                           seen, onlyFrameAddressSpace)) {
          return true;
        }
        continue;
      }
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
        if (isNativeFrameKeepCall(*call)) {
          continue;
        }
        for (llvm::Value *arg : call->args()) {
          InstructionContextSet seen;
          if (valueDirectlyUsesOrEscapesSlot(arg, frame, offset, size, layout,
                                             domTree, &inst, seen,
                                             onlyFrameAddressSpace)) {
            return true;
          }
        }
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        InstructionContextSet seen;
        if (valueDirectlyUsesOrEscapesSlot(store->getValueOperand(), frame,
                                           offset, size, layout, domTree,
                                           store, seen,
                                           onlyFrameAddressSpace)) {
          return true;
        }
        continue;
      }
      if (auto *ret = llvm::dyn_cast<llvm::ReturnInst>(&inst)) {
        InstructionContextSet seen;
        if (valueDirectlyUsesOrEscapesSlot(ret->getReturnValue(), frame,
                                           offset, size, layout, domTree, ret,
                                           seen, onlyFrameAddressSpace)) {
          return true;
        }
      }
    }
  }
  return false;
}

llvm::StoreInst *matchGccOrphanPrologueCanaryStore(
    llvm::StoreInst &store, llvm::LoadInst &tlsLoad,
    llvm::AllocaInst &frame, int64_t slotOffset, uint64_t size,
    llvm::StringRef stackPointerRegister,
    unsigned confirmedCanaryLoadCount, const llvm::DominatorTree &domTree,
    bool hasStackCheckFail, bool onlyFrameAddressSpace) {
  llvm::Function *function = store.getFunction();
  if (function == nullptr || function->getParent() == nullptr ||
      store.getParent() == nullptr || tlsLoad.getParent() == nullptr) {
    return nullptr;
  }
  if (hasStackCheckFail) {
    return nullptr;
  }
  if (confirmedCanaryLoadCount != 1) {
    // Inlined tail-call prologues can leave several confirmed TLS canary
    // loads in one function.  Allow that only when every other confirmed
    // load is itself an orphan candidate (its users are solely stores to a
    // native-frame slot or a register global); a confirmed load feeding any
    // other user (e.g. stored to a plain global) keeps the conservative
    // bail-out.  When the function calls __stack_chk_fail the check above
    // has already returned, so this relaxation applies exactly to the
    // !callsStackCheckFail case.
    const llvm::DataLayout &layout = function->getParent()->getDataLayout();
    for (llvm::BasicBlock &block : *function) {
      for (llvm::Instruction &inst : block) {
        auto *otherLoad = llvm::dyn_cast<llvm::LoadInst>(&inst);
        if (otherLoad == nullptr || otherLoad == &tlsLoad ||
            !findTlsCanaryAddress(*otherLoad)) {
          continue;
        }
        for (llvm::User *user : otherLoad->users()) {
          auto *otherStore = llvm::dyn_cast<llvm::StoreInst>(user);
          if (otherStore == nullptr ||
              otherStore->getValueOperand() != otherLoad) {
            return nullptr;
          }
          if (registerGlobalFromPointer(
                  otherStore->getPointerOperand()) == nullptr &&
              !resolveFrameConstantOffset(otherStore->getPointerOperand(),
                                          otherStore, layout, domTree,
                                          onlyFrameAddressSpace)
                   .has_value()) {
            return nullptr;
          }
        }
      }
    }
  }
  // The orphan pair may live in an inlined tail-call block rather than the
  // entry block; only require the frame store and the scratch-register
  // store to share a block (checked below), within which the scan below
  // looks forward for the zero clear.
  unsigned userCount = 0;
  llvm::StoreInst *scratchRegStore = nullptr;
  for (llvm::User *user : tlsLoad.users()) {
    ++userCount;
    if (user == &store) {
      continue;
    }
    auto *candidate = llvm::dyn_cast<llvm::StoreInst>(user);
    if (candidate == nullptr || scratchRegStore != nullptr) {
      return nullptr;
    }
    scratchRegStore = candidate;
  }
  if (userCount != 2 || scratchRegStore == nullptr) {
    return nullptr;
  }
  if (scratchRegStore->isVolatile() || scratchRegStore->isAtomic()) {
    return nullptr;
  }
  if (scratchRegStore->getParent() == nullptr ||
      scratchRegStore->getParent() != store.getParent()) {
    return nullptr;
  }
  if (scratchRegStore->getValueOperand() != &tlsLoad) {
    return nullptr;
  }
  llvm::GlobalVariable *regGlobal =
      registerGlobalFromPointer(scratchRegStore->getPointerOperand());
  if (regGlobal == nullptr) {
    return nullptr;
  }
  std::string regNameStorage = registerName(*regGlobal);
  llvm::StringRef regName(regNameStorage);
  if (regName.empty() || isFlagRegisterName(regName)) {
    return nullptr;
  }
  if (!stackPointerRegister.empty() && regName == stackPointerRegister) {
    return nullptr;
  }
  if (!storeOverwritesRegisterGlobal(*scratchRegStore, *regGlobal)) {
    return nullptr;
  }

  llvm::BasicBlock *scanBlock = scratchRegStore->getParent();
  bool foundZeroClear = false;
  unsigned scanned = 0;
  for (auto it = std::next(scratchRegStore->getIterator());
       it != scanBlock->end() && scanned < 16; ++it) {
    ++scanned;
    llvm::Instruction &inst = *it;
    if (&inst == &store) {
      continue;
    }
    if (instructionReadsRegisterGlobal(inst, *regGlobal)) {
      return nullptr;
    }
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
      if (std::optional<NativeRegisterPartialWriteInfo> write =
              parseNativeRegisterPartialWrite(*call)) {
        if (write->Global == regGlobal) {
          auto *value = llvm::dyn_cast_or_null<llvm::ConstantInt>(write->Value);
          if (value == nullptr || !value->isZero()) {
            return nullptr;
          }
        }
      } else if (!isIgnorableHelperCall(*call)) {
        return nullptr;
      }
      continue;
    }
    if (auto *laterStore = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      if (storeOverwritesRegisterGlobal(*laterStore, *regGlobal)) {
        auto *value =
            llvm::dyn_cast<llvm::ConstantInt>(laterStore->getValueOperand());
        if (value != nullptr && value->isZero()) {
          foundZeroClear = true;
          break;
        }
        return nullptr;
      }
      if (laterStore->getPointerOperand()->stripPointerCasts() == regGlobal) {
        return nullptr;
      }
      continue;
    }
    if (inst.isTerminator()) {
      return nullptr;
    }
  }
  if (!foundZeroClear) {
    return nullptr;
  }
  if (orphanCanarySlotHasDirectUseOrEscape(*function, frame, slotOffset, size,
                                          domTree, onlyFrameAddressSpace)) {
    return nullptr;
  }
  return scratchRegStore;
}

bool isTlsCanaryBaseLoad(const llvm::LoadInst &load) {
  for (const TlsCanarySpec &spec : TlsCanarySpecs) {
    if (loadReadsRegister(load, spec.BaseRegister)) {
      return true;
    }
  }
  return false;
}

// Collect the loads that read the TLS canary slot by walking forward from the
// FS_OFFSET/GS_OFFSET base load(s). This keeps the orphan-store scan linear in
// the number of stores while still visiting every TLS canary load exactly once.
void collectTlsCanaryLoads(llvm::Function &function,
                           llvm::SmallVectorImpl<llvm::LoadInst *> &loads) {
  llvm::SmallVector<llvm::LoadInst *, 4> baseLoads;
  llvm::SmallPtrSet<llvm::LoadInst *, 8> seenLoads;
  for (llvm::BasicBlock &block : function) {
    for (llvm::Instruction &inst : block) {
      auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
      if (load == nullptr) {
        continue;
      }
      if (isGlobalStackCanaryLoad(*load) && seenLoads.insert(load).second) {
        loads.push_back(load);
      }
      if (isTlsCanaryBaseLoad(*load)) {
        baseLoads.push_back(load);
      }
    }
  }
  if (baseLoads.empty()) {
    return;
  }

  constexpr size_t MaxVisitedValues = 4096;
  llvm::SmallPtrSet<llvm::Value *, 32> visited;
  llvm::SmallVector<llvm::Value *, 32> worklist;
  for (llvm::LoadInst *baseLoad : baseLoads) {
    visited.insert(baseLoad);
    worklist.push_back(baseLoad);
  }

  while (!worklist.empty() && visited.size() <= MaxVisitedValues) {
    llvm::Value *value = worklist.pop_back_val();
    for (llvm::User *user : value->users()) {
      auto *instruction = llvm::dyn_cast<llvm::Instruction>(user);
      if (instruction == nullptr) {
        continue;
      }
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(instruction)) {
        if (seenLoads.insert(load).second) {
          loads.push_back(load);
        }
        continue;
      }
      if (llvm::isa<llvm::StoreInst>(instruction)) {
        continue;
      }
      switch (instruction->getOpcode()) {
      case llvm::Instruction::Add:
      case llvm::Instruction::Sub:
      case llvm::Instruction::ZExt:
      case llvm::Instruction::SExt:
      case llvm::Instruction::PHI:
      case llvm::Instruction::IntToPtr:
      case llvm::Instruction::BitCast:
      case llvm::Instruction::GetElementPtr:
        break;
      default:
        continue;
      }
      if (visited.insert(instruction).second) {
        worklist.push_back(instruction);
      }
    }
  }
}

void collectTlsCanaryStoreUsers(
    llvm::LoadInst &tlsLoad,
    llvm::SmallVectorImpl<llvm::StoreInst *> &stores) {
  for (llvm::User *user : tlsLoad.users()) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(user);
    if (store != nullptr && store->getValueOperand() == &tlsLoad) {
      stores.push_back(store);
    }
  }
}

bool isOnlyNativeStackFrameAlloca(llvm::Function &function,
                                  const llvm::AllocaInst &frame) {
  const llvm::AllocaInst *onlyFrame = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&inst);
    if (alloca == nullptr ||
        !isNativeStackAlloca(*alloca, /*includeAligned=*/true,
                             /*includeShadow=*/false)) {
      continue;
    }
    if (onlyFrame != nullptr) {
      return false;
    }
    onlyFrame = alloca;
  }
  return onlyFrame == &frame;
}

// 序言已把 TLS canary 保存进 native 帧，但函数没有可识别的尾声检查
// （noreturn 截断、verror/abort 路径等），槽位也没有任何活跃读者。此类
// 保存和它的 TLS load 都是孤儿，可安全删除；仍被读取或经 ptrtoint/调用
// 取址的槽保持原样。
void eraseOrphanPrologueCanaryStores(
    llvm::Function &function, llvm::StringRef stackPointerRegister,
    NativeStackCanaryCleanupSummary &summary) {
  llvm::Module *module = function.getParent();
  if (module == nullptr) {
    return;
  }
  const bool hasStackCheckFail = functionCallsStackCheckFail(function);
  const llvm::DataLayout &layout = module->getDataLayout();
  llvm::DominatorTree domTree(function);
  std::map<unsigned, bool> onlyAddressSpaceCache;
  auto onlyAddressSpace = [&](unsigned addressSpace) {
    auto found = onlyAddressSpaceCache.find(addressSpace);
    if (found != onlyAddressSpaceCache.end()) {
      return found->second;
    }
    bool result = functionUsesOnlyAddressSpace(function, addressSpace);
    onlyAddressSpaceCache.emplace(addressSpace, result);
    return result;
  };
  llvm::SmallVector<llvm::LoadInst *, 4> tlsLoads;
  collectTlsCanaryLoads(function, tlsLoads);
  llvm::SmallVector<bool, 4> confirmedTlsCanaries;
  confirmedTlsCanaries.reserve(tlsLoads.size());
  unsigned confirmedCanaryLoadCount = 0;
  for (llvm::LoadInst *tlsLoad : tlsLoads) {
    bool confirmed = tlsLoad != nullptr &&
                     tlsLoad->getParent() != nullptr &&
                     findTlsCanaryAddress(*tlsLoad).has_value();
    confirmedTlsCanaries.push_back(confirmed);
    if (confirmed) {
      ++confirmedCanaryLoadCount;
    }
  }
  for (size_t tlsLoadIndex = 0; tlsLoadIndex < tlsLoads.size();
       ++tlsLoadIndex) {
    llvm::LoadInst *tlsLoad = tlsLoads[tlsLoadIndex];
    if (tlsLoad == nullptr || tlsLoad->getParent() == nullptr ||
        !confirmedTlsCanaries[tlsLoadIndex]) {
      continue;
    }
    llvm::SmallVector<llvm::StoreInst *, 4> stores;
    collectTlsCanaryStoreUsers(*tlsLoad, stores);
    llvm::SmallVector<llvm::WeakTrackingVH, 4> storesToErase;
    bool erasedStore = false;
    for (llvm::StoreInst *store : stores) {
      if (store->getParent() == nullptr || store->isVolatile() ||
          store->isAtomic()) {
        continue;
      }
      const bool storeOnlyFrameAddressSpace = onlyAddressSpace(
          store->getPointerOperand()->getType()->getPointerAddressSpace());
      std::optional<std::pair<llvm::AllocaInst *, int64_t>> slot =
          resolveFrameConstantOffset(store->getPointerOperand(), store, layout,
                                     domTree, storeOnlyFrameAddressSpace);
      if (!slot) {
        continue;
      }
      const bool onlyFrameAddressSpace =
          onlyAddressSpace(slot->first->getAddressSpace());
      uint64_t size = layout.getTypeStoreSize(store->getValueOperand()->getType())
                          .getFixedValue();
      if (size != 4 && size != 8) {
        continue;
      }
      if (orphanCanaryStoreIsSafe(*store, *slot->first, slot->second, size,
                                  domTree, hasStackCheckFail,
                                  onlyFrameAddressSpace)) {
        storesToErase.emplace_back(store);
        erasedStore = true;
        continue;
      }
      if (!hasStackCheckFail && tlsLoad->hasOneUse() &&
          !orphanCanarySlotHasDirectUseOrEscape(function, *slot->first,
                                                slot->second, size, domTree,
                                                onlyFrameAddressSpace)) {
        // Post-SSA shape: SSA already consumed the scratch-register store
        // and the xor zero-clear, so the TLS canary load feeds only this
        // frame store.  orphanCanaryStoreIsSafe may still bail out solely
        // because an unknown-offset frame pointer escapes to a call; that
        // alone must not pin the orphan.  A live load that may overlap the
        // slot (including through a dynamic/PHI address) is a real reader
        // and still blocks the erasure.
        //
        // When an earlier phase already removed a confirmed
        // __stack_chk_fail canary check in this function, the saved canary
        // store is known to belong to the compiler-inserted canary slot.
        // Keep the fast path narrow: the slot must resolve to a fixed-size
        // native frame alloca and cover [offset, offset + size) inside that
        // frame, AND the handoff metadata must prove this slot identity:
        //   1) an exact `!{!"slot", !frameName, i64 slotOffset}` record; or
        //   2) a `!{!"raw_sp"}` phase marker with a unique confirmed TLS
        //      canary load, a single store user, and a unique native stack
        //      frame alloca.  Bare/empty metadata carries no proof.
        // Without that proof the conservative dynamic-overlap scan below
        // stays in force.
        llvm::MDNode *checkRemovedMetadata =
            function.getMetadata(CanaryCheckRemovedMetadataName);
        bool fixedInFrameCanarySlot = false;
        if (checkRemovedMetadata != nullptr && slot->second >= 0 &&
            isNativeStackAlloca(*slot->first, /*includeAligned=*/true,
                                /*includeShadow=*/false)) {
          std::optional<llvm::TypeSize> frameSize =
              slot->first->getAllocationSize(layout);
          if (frameSize && frameSize->isFixed()) {
            uint64_t frameBytes = frameSize->getFixedValue();
            uint64_t slotBegin = static_cast<uint64_t>(slot->second);
            uint64_t slotEnd = 0;
            if (!__builtin_add_overflow(slotBegin, size, &slotEnd) &&
                slotEnd <= frameBytes) {
              bool exactSlotMatch =
                  canaryCheckRemovedMetadataHasExactSlot(
                      checkRemovedMetadata, slot->first->getName(),
                      slot->second);
              bool rawSpHandoffMatch =
                  !exactSlotMatch &&
                  canaryCheckRemovedMetadataHasRawSp(checkRemovedMetadata) &&
                  confirmedCanaryLoadCount == 1 && stores.size() == 1 &&
                  isOnlyNativeStackFrameAlloca(function, *slot->first);
              fixedInFrameCanarySlot = exactSlotMatch || rawSpHandoffMatch;
            }
          }
        }
        if (fixedInFrameCanarySlot) {
          storesToErase.emplace_back(store);
          erasedStore = true;
          continue;
        }
        bool loadMayOverlapSlot = false;
        for (llvm::BasicBlock &block : function) {
          for (llvm::Instruction &inst : block) {
            auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
            if (load == nullptr || load->use_empty()) {
              continue;
            }
            uint64_t loadSize = layout
                                    .getTypeStoreSize(load->getType())
                                    .getFixedValue();
            InstructionContextSet seen;
            if (pointerMayOverlapFrameSlot(load->getPointerOperand(),
                                           *slot->first, slot->second, size,
                                           loadSize, layout, domTree, load,
                                           seen, onlyFrameAddressSpace)) {
              loadMayOverlapSlot = true;
              break;
            }
          }
          if (loadMayOverlapSlot) {
            break;
          }
        }
        if (!loadMayOverlapSlot) {
          storesToErase.emplace_back(store);
          erasedStore = true;
          continue;
        }
      }
      if (llvm::StoreInst *scratchRegStore = matchGccOrphanPrologueCanaryStore(
              *store, *tlsLoad, *slot->first, slot->second, size,
              stackPointerRegister, confirmedCanaryLoadCount, domTree,
              hasStackCheckFail, onlyFrameAddressSpace)) {
        storesToErase.emplace_back(store);
        storesToErase.emplace_back(scratchRegStore);
        erasedStore = true;
      }
    }
    for (llvm::WeakTrackingVH &handle : storesToErase) {
      if (auto *storeToErase =
              llvm::dyn_cast_or_null<llvm::StoreInst>(handle)) {
        storeToErase->eraseFromParent();
        ++summary.OrphanStoresRemoved;
      }
    }
    if (erasedStore) {
      eraseDeadLoadAndPointer(*tlsLoad);
    }
  }
}

// ---------------------------------------------------------------------------
// Win64 MSVC /GS stack cookie cleanup.
//
// MSVC protects functions by storing `cookie ^ frame_value` in a frame slot
// and checking `__security_check_cookie(cookie)` before returning.  The
// helper compares the value against the same image cookie, checks the upper
// 16 bits, and tail-calls `__report_gsfailure` (which fast-fails via
// `int 0x29`) on mismatch.  Once we prove that a call site recomputes the
// original cookie from the same cookie address and the same frame value, the
// check and its dead prologue/epilogue arithmetic can be removed safely.
// ---------------------------------------------------------------------------

struct MsvcCookieAddress {
  bool IsConstant = false;
  uint64_t Constant = 0;
  llvm::GlobalVariable *Global = nullptr;

  bool operator==(const MsvcCookieAddress &other) const {
    if (IsConstant != other.IsConstant) {
      return false;
    }
    return IsConstant ? Constant == other.Constant : Global == other.Global;
  }
};

struct MsvcReportGsFailureInfo {
  llvm::Function *Body = nullptr;
  llvm::SmallVector<llvm::Function *, 4> Chain;
};

struct MsvcCookieCheckInfo {
  MsvcCookieAddress CookieAddr;
  llvm::Function *ReportFn = nullptr;
  llvm::Function *CheckFn = nullptr;
  llvm::Function *CheckThunk = nullptr;
  llvm::SmallVector<llvm::Function *, 4> ReportHelperChain;
};

using MsvcReportCache =
    llvm::DenseMap<llvm::Function *, std::optional<MsvcReportGsFailureInfo>>;

bool isKnownRegisterGlobalName(llvm::StringRef name) {
  return name == "RAX" || name == "EAX" || name == "RBX" ||
         name == "EBX" || name == "RCX" || name == "ECX" ||
         name == "RDX" || name == "EDX" || name == "RSI" ||
         name == "ESI" || name == "RDI" || name == "EDI" ||
         name == "RBP" || name == "EBP" || name == "RSP" ||
         name == "ESP" || name == "R8" || name == "R9" ||
         name == "R10" || name == "R11" || name == "R12" ||
         name == "R13" || name == "R14" || name == "R15" ||
         name == "CF" || name == "OF" || name == "SF" ||
         name == "ZF" || name == "PF" || name == "AF";
}

std::string msvcRegisterNameFromPointer(llvm::Value *pointer) {
  if (pointer == nullptr) {
    return {};
  }
  auto *global =
      llvm::dyn_cast<llvm::GlobalVariable>(pointer->stripPointerCasts());
  if (global == nullptr) {
    return {};
  }
  if (global->getMetadata("notdec.register") != nullptr) {
    return registerName(*global);
  }
  if (isKnownRegisterGlobalName(global->getName())) {
    return global->getName().str();
  }
  return {};
}

llvm::GlobalVariable *msvcRegisterGlobalFromPointer(llvm::Value *pointer) {
  if (pointer == nullptr) {
    return nullptr;
  }
  auto *global =
      llvm::dyn_cast<llvm::GlobalVariable>(pointer->stripPointerCasts());
  if (global == nullptr) {
    return nullptr;
  }
  if (global->getMetadata("notdec.register") != nullptr ||
      isKnownRegisterGlobalName(global->getName())) {
    return global;
  }
  return nullptr;
}

std::optional<MsvcCookieAddress>
msvcCookieAddressFromPointer(llvm::Value *pointer) {
  if (pointer == nullptr) {
    return std::nullopt;
  }
  llvm::Value *stripped = pointer->stripPointerCasts();
  auto extractConstant = [](llvm::Value *value) -> std::optional<uint64_t> {
    auto *constant = llvm::dyn_cast<llvm::ConstantInt>(value);
    if (constant == nullptr || !constant->getType()->isIntegerTy(64)) {
      return std::nullopt;
    }
    return constant->getZExtValue();
  };
  if (auto *global = llvm::dyn_cast<llvm::GlobalVariable>(stripped)) {
    // Register globals are architectural registers, never the image cookie.
    if (global->getMetadata("notdec.register") != nullptr ||
        isKnownRegisterGlobalName(global->getName())) {
      return std::nullopt;
    }
    MsvcCookieAddress address;
    address.Global = global;
    return address;
  }
  if (auto *intToPtr = llvm::dyn_cast<llvm::IntToPtrInst>(stripped)) {
    if (auto constant = extractConstant(intToPtr->getOperand(0))) {
      MsvcCookieAddress address;
      address.IsConstant = true;
      address.Constant = *constant;
      return address;
    }
  }
  if (auto *expression = llvm::dyn_cast<llvm::ConstantExpr>(stripped)) {
    if (expression->getOpcode() == llvm::Instruction::IntToPtr) {
      if (auto constant = extractConstant(expression->getOperand(0))) {
        MsvcCookieAddress address;
        address.IsConstant = true;
        address.Constant = *constant;
        return address;
      }
    }
  }
  return std::nullopt;
}

bool msvcCookieLoadMatchesAddress(llvm::LoadInst *load,
                                  const MsvcCookieAddress &address) {
  if (load == nullptr ||
      load->getType() != llvm::Type::getInt64Ty(load->getContext()) ||
      load->isVolatile() || load->isAtomic()) {
    return false;
  }
  std::optional<MsvcCookieAddress> loadAddress =
      msvcCookieAddressFromPointer(load->getPointerOperand());
  return loadAddress && *loadAddress == address;
}

bool isMsvcFastFailUseropCall(const llvm::CallBase &call) {
  llvm::Function *callee = call.getCalledFunction();
  if (callee == nullptr ||
      callee->getName() != "notdec.register.userop.swi.i64.i8" ||
      call.arg_size() != 1) {
    return false;
  }
  auto *argument = llvm::dyn_cast<llvm::ConstantInt>(call.getArgOperand(0));
  return argument != nullptr && argument->getZExtValue() == 41;
}

bool isMsvcIsProcessorFeaturePresent23Call(llvm::CallBase &call) {
  llvm::Function *callee = call.getCalledFunction();
  if (callee == nullptr || callee->getName() != "IsProcessorFeaturePresent") {
    return false;
  }
  if (call.arg_size() > 0) {
    auto *argument = llvm::dyn_cast<llvm::ConstantInt>(call.getArgOperand(0));
    return argument != nullptr && argument->getZExtValue() == 23;
  }
  llvm::BasicBlock *block = call.getParent();
  if (block == nullptr) {
    return false;
  }
  for (auto it = call.getIterator(); it != block->begin();) {
    --it;
    llvm::Instruction &instruction = *it;
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
      std::string name = msvcRegisterNameFromPointer(store->getPointerOperand());
      if (name == "RCX" || name == "ECX") {
        auto *value =
            llvm::dyn_cast<llvm::ConstantInt>(store->getValueOperand());
        return value != nullptr && value->getZExtValue() == 23;
      }
      continue;
    }
    if (auto *otherCall = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
      if (std::optional<NativeRegisterPartialWriteInfo> write =
              parseNativeRegisterPartialWrite(*otherCall)) {
        std::string name = registerName(*write->Global);
        if (name == "RCX" || name == "ECX") {
          auto *value = llvm::dyn_cast<llvm::ConstantInt>(write->Value);
          return value != nullptr && value->getZExtValue() == 23;
        }
      }
      if (!isIgnorableHelperCall(*otherCall)) {
        return false;
      }
    }
  }
  return false;
}

bool hasMsvcReportGsFailureBody(llvm::Function &function) {
  bool hasProcessorFeature = false;
  bool hasFastFail = false;
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
    if (call == nullptr) {
      continue;
    }
    if (isMsvcIsProcessorFeaturePresent23Call(*call)) {
      hasProcessorFeature = true;
    }
    if (isMsvcFastFailUseropCall(*call)) {
      hasFastFail = true;
    }
  }
  return hasProcessorFeature && hasFastFail;
}

std::optional<MsvcReportGsFailureInfo> resolveMsvcReportGsFailure(
    llvm::Function &function, MsvcReportCache &cache,
    llvm::SmallPtrSetImpl<llvm::Function *> &visiting, unsigned depth) {
  if (function.isDeclaration() || function.empty()) {
    return std::nullopt;
  }
  auto cached = cache.find(&function);
  if (cached != cache.end()) {
    return cached->second;
  }
  if (depth > 8 || !visiting.insert(&function).second) {
    return std::nullopt;
  }

  std::optional<MsvcReportGsFailureInfo> result;
  if (hasMsvcReportGsFailureBody(function)) {
    MsvcReportGsFailureInfo info;
    info.Body = &function;
    info.Chain.push_back(&function);
    result = std::move(info);
  } else {
    for (llvm::Instruction &instruction : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
      if (call == nullptr ||
          call->getIntrinsicID() != llvm::Intrinsic::not_intrinsic) {
        continue;
      }
      llvm::Function *callee = call->getCalledFunction();
      if (callee == nullptr || callee == &function) {
        continue;
      }
      llvm::StringRef name = callee->getName();
      if (name.starts_with("notdec.") || name.starts_with("llvm.")) {
        continue;
      }
      std::optional<MsvcReportGsFailureInfo> nested =
          resolveMsvcReportGsFailure(*callee, cache, visiting, depth + 1);
      if (!nested || nested->Chain.size() >= 8) {
        continue;
      }
      MsvcReportGsFailureInfo info;
      info.Body = nested->Body;
      info.Chain.push_back(&function);
      info.Chain.append(nested->Chain.begin(), nested->Chain.end());
      result = std::move(info);
      break;
    }
  }

  visiting.erase(&function);
  cache[&function] = result;
  return result;
}

bool isMsvcReportGsFailure(const llvm::Function &function) {
  MsvcReportCache cache;
  llvm::SmallPtrSet<llvm::Function *, 8> visiting;
  return resolveMsvcReportGsFailure(const_cast<llvm::Function &>(function),
                                    cache, visiting, 0)
      .has_value();
}

bool isAllowedCheckBodyIntrinsic(const llvm::CallBase &call) {
  llvm::Intrinsic::ID id = call.getIntrinsicID();
  if (id == llvm::Intrinsic::not_intrinsic) {
    return false;
  }
  switch (id) {
  case llvm::Intrinsic::fshl:
  case llvm::Intrinsic::fshr:
  case llvm::Intrinsic::ctpop:
  case llvm::Intrinsic::ssub_with_overflow:
  case llvm::Intrinsic::usub_with_overflow:
  case llvm::Intrinsic::sadd_with_overflow:
  case llvm::Intrinsic::uadd_with_overflow:
  case llvm::Intrinsic::bitreverse:
  case llvm::Intrinsic::bswap:
  case llvm::Intrinsic::ctlz:
  case llvm::Intrinsic::cttz:
    return true;
  default:
    return call.doesNotAccessMemory() || call.onlyReadsMemory();
  }
}

bool isMsvcHigh16ZeroCheck(const llvm::Instruction &instruction) {
  llvm::Type *i64Ty = llvm::Type::getInt64Ty(instruction.getContext());
  if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
    if (call->getIntrinsicID() != llvm::Intrinsic::fshl ||
        call->getType() != i64Ty || call->arg_size() != 3) {
      return false;
    }
    auto *shift = llvm::dyn_cast<llvm::ConstantInt>(call->getArgOperand(2));
    llvm::Value *lhs = call->getArgOperand(0);
    llvm::Value *rhs = call->getArgOperand(1);
    if (shift == nullptr || shift->getZExtValue() != 16 || lhs != rhs) {
      return false;
    }
    auto *load = llvm::dyn_cast<llvm::LoadInst>(lhs);
    return load != nullptr && load->getType() == i64Ty &&
           msvcRegisterNameFromPointer(load->getPointerOperand()) == "RCX";
  }
  if (auto *compare = llvm::dyn_cast<llvm::ICmpInst>(&instruction)) {
    if (compare->getPredicate() != llvm::ICmpInst::ICMP_ULT ||
        compare->getOperand(0)->getType() != i64Ty) {
      return false;
    }
    auto *limit =
        llvm::dyn_cast<llvm::ConstantInt>(compare->getOperand(1));
    auto *load = llvm::dyn_cast<llvm::LoadInst>(compare->getOperand(0));
    return limit != nullptr &&
           limit->getZExtValue() == (uint64_t{1} << 48) &&
           load != nullptr && load->getType() == i64Ty &&
           msvcRegisterNameFromPointer(load->getPointerOperand()) == "RCX";
  }
  return false;
}

std::optional<MsvcCookieCheckInfo>
matchMsvcCookieCheckBody(llvm::Function &function, MsvcReportCache &cache) {
  if (function.isDeclaration() || function.empty()) {
    return std::nullopt;
  }
  llvm::LLVMContext &context = function.getContext();
  llvm::Type *i64Ty = llvm::Type::getInt64Ty(context);
  llvm::BasicBlock &entry = function.getEntryBlock();

  std::optional<MsvcCookieAddress> cookieAddress;
  llvm::LoadInst *cookieLoad = nullptr;
  for (llvm::Instruction &instruction : entry) {
    auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction);
    if (load == nullptr || load->getType() != i64Ty || load->isVolatile() ||
        load->isAtomic()) {
      continue;
    }
    std::optional<MsvcCookieAddress> candidate =
        msvcCookieAddressFromPointer(load->getPointerOperand());
    if (!candidate) {
      continue;
    }
    if (!cookieAddress) {
      cookieAddress = candidate;
      cookieLoad = load;
    } else if (!(*cookieAddress == *candidate)) {
      return std::nullopt;
    }
  }
  if (!cookieAddress || cookieLoad == nullptr) {
    return std::nullopt;
  }

  llvm::LoadInst *rcxLoad = nullptr;
  for (llvm::Instruction &instruction : entry) {
    auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction);
    if (load == nullptr || load->getType() != i64Ty || load->isVolatile() ||
        load->isAtomic()) {
      continue;
    }
    if (msvcRegisterNameFromPointer(load->getPointerOperand()) == "RCX") {
      rcxLoad = load;
      break;
    }
  }
  if (rcxLoad == nullptr) {
    return std::nullopt;
  }

  bool hasEqualCompare = false;
  bool hasHigh16Check = false;
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    if (llvm::isa<llvm::InvokeInst>(&instruction)) {
      return std::nullopt;
    }
    if (auto *compare = llvm::dyn_cast<llvm::ICmpInst>(&instruction)) {
      if (compare->getPredicate() == llvm::ICmpInst::ICMP_EQ) {
        llvm::Value *lhs = compare->getOperand(0);
        llvm::Value *rhs = compare->getOperand(1);
        if ((lhs == cookieLoad && rhs == rcxLoad) ||
            (lhs == rcxLoad && rhs == cookieLoad)) {
          hasEqualCompare = true;
        }
      }
    }
    if (isMsvcHigh16ZeroCheck(instruction)) {
      hasHigh16Check = true;
    }
  }
  if (!hasEqualCompare || !hasHigh16Check) {
    return std::nullopt;
  }

  bool sawReportCall = false;
  llvm::Function *reportCallee = nullptr;
  std::optional<MsvcReportGsFailureInfo> reportInfo;
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
      if (store->isVolatile() || store->isAtomic()) {
        return std::nullopt;
      }
      std::string name =
          msvcRegisterNameFromPointer(store->getPointerOperand());
      if (name != "RCX" && !isFlagRegisterName(name)) {
        return std::nullopt;
      }
      continue;
    }
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
      if (call->getIntrinsicID() != llvm::Intrinsic::not_intrinsic) {
        if (!isAllowedCheckBodyIntrinsic(*call)) {
          return std::nullopt;
        }
        continue;
      }
      llvm::Function *callee = call->getCalledFunction();
      std::string calleeName =
          callee != nullptr ? callee->getName().str() : std::string();
      if (llvm::StringRef(calleeName).starts_with("llvm.")) {
        if (!call->doesNotAccessMemory() && !call->onlyReadsMemory()) {
          return std::nullopt;
        }
        continue;
      }
      if (std::optional<NativeRegisterPartialWriteInfo> write =
              parseNativeRegisterPartialWrite(*call)) {
        std::string name = registerName(*write->Global);
        if (name != "RCX" && !isFlagRegisterName(name)) {
          return std::nullopt;
        }
        continue;
      }
      if (llvm::StringRef(calleeName).starts_with("notdec.partial_read.") ||
          isNativeFrameKeepIntrinsicName(calleeName)) {
        continue;
      }
      if (sawReportCall || callee == nullptr || callee->isDeclaration()) {
        return std::nullopt;
      }
      if (!isMsvcReportGsFailure(*callee)) {
        return std::nullopt;
      }
      llvm::SmallPtrSet<llvm::Function *, 8> visiting;
      std::optional<MsvcReportGsFailureInfo> resolved =
          resolveMsvcReportGsFailure(*callee, cache, visiting, 0);
      if (!resolved) {
        return std::nullopt;
      }
      sawReportCall = true;
      reportCallee = callee;
      reportInfo = std::move(resolved);
      continue;
    }
    if (instruction.mayWriteToMemory()) {
      return std::nullopt;
    }
  }
  if (!sawReportCall || reportCallee == nullptr || !reportInfo) {
    return std::nullopt;
  }

  MsvcCookieCheckInfo info;
  info.CookieAddr = *cookieAddress;
  info.ReportFn = reportCallee;
  info.CheckFn = &function;
  info.ReportHelperChain.append(reportInfo->Chain.begin(),
                                reportInfo->Chain.end());
  return info;
}

llvm::Function *matchMsvcThinThunkTarget(llvm::Function &function) {
  if (function.isDeclaration() || function.empty() ||
      !function.hasInternalLinkage() || function.arg_size() != 0 ||
      function.size() != 1) {
    return nullptr;
  }
  llvm::BasicBlock &block = function.getEntryBlock();
  llvm::CallBase *call = nullptr;
  llvm::ReturnInst *ret = nullptr;
  for (llvm::Instruction &instruction : block) {
    if (auto *candidate = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
      if (call != nullptr) {
        return nullptr;
      }
      call = candidate;
    } else if (auto *returnInst =
                   llvm::dyn_cast<llvm::ReturnInst>(&instruction)) {
      if (ret != nullptr) {
        return nullptr;
      }
      ret = returnInst;
    } else {
      return nullptr;
    }
  }
  if (call == nullptr || ret == nullptr ||
      call->getIntrinsicID() != llvm::Intrinsic::not_intrinsic ||
      call->arg_size() != 0 || !call->getType()->isVoidTy()) {
    return nullptr;
  }
  llvm::Function *target = call->getCalledFunction();
  if (target == nullptr || target == &function ||
      target->isDeclaration()) {
    return nullptr;
  }
  return target;
}

std::optional<MsvcCookieCheckInfo>
matchMsvcSecurityCheckCookieImpl(llvm::Function &function,
                                 MsvcReportCache &cache) {
  if (auto info = matchMsvcCookieCheckBody(function, cache)) {
    info->CheckFn = &function;
    info->CheckThunk = nullptr;
    return info;
  }
  if (llvm::Function *target = matchMsvcThinThunkTarget(function)) {
    if (auto info = matchMsvcCookieCheckBody(*target, cache)) {
      info->CheckFn = target;
      info->CheckThunk = &function;
      return info;
    }
  }
  return std::nullopt;
}

std::optional<MsvcCookieCheckInfo>
matchMsvcSecurityCheckCookie(const llvm::Function &function) {
  MsvcReportCache cache;
  return matchMsvcSecurityCheckCookieImpl(
      const_cast<llvm::Function &>(function), cache);
}

bool isWin64LocalSlotPointer(llvm::Value *pointer,
                             llvm::StringRef stackPointerRegister) {
  if (pointer == nullptr) {
    return false;
  }
  llvm::Value *value = pointer->stripPointerCasts();
  while (auto *gep = llvm::dyn_cast<llvm::GEPOperator>(value)) {
    value = gep->getPointerOperand()->stripPointerCasts();
  }
  if (llvm::isa<llvm::AllocaInst>(value)) {
    return true;
  }
  if (stackAllocaPointer(pointer)) {
    return true;
  }
  return !stackPointerRegister.empty() &&
         framePointerRegisterOffset(pointer, stackPointerRegister).has_value();
}

llvm::LoadInst *isWin64LocalSlotLoadOperand(
    llvm::Value *value, llvm::StringRef stackPointerRegister) {
  auto *load = llvm::dyn_cast<llvm::LoadInst>(value);
  if (load == nullptr ||
      load->getType() != llvm::Type::getInt64Ty(load->getContext()) ||
      load->isVolatile() || load->isAtomic()) {
    return nullptr;
  }
  if (!isWin64LocalSlotPointer(load->getPointerOperand(),
                               stackPointerRegister)) {
    return nullptr;
  }
  return load;
}

bool isWin64StableSaltRegister(const llvm::GlobalVariable &regGlobal,
                               const NativeAbiSpec *abi) {
  std::string nameStorage = registerName(regGlobal);
  llvm::StringRef name(nameStorage);
  if (name.empty()) {
    return false;
  }
  if (abi != nullptr && !abi->Effects.empty()) {
    if (!abi->StackPointerRegister.empty() &&
        name == abi->StackPointerRegister) {
      return true;
    }
    bool unaffected = false;
    for (const NativeAbiEffect &effect : abi->Effects) {
      if (effect.Storage.Kind != NativeAbiStorageKind::Register ||
          effect.Storage.Name != name) {
        continue;
      }
      if (effect.Kind == NativeAbiEffectKind::KilledByCall) {
        return false;
      }
      if (effect.Kind == NativeAbiEffectKind::Unaffected) {
        unaffected = true;
      }
    }
    return unaffected;
  }
  return name == "RSP" || name == "RBP" || name == "RBX" ||
         name == "RDI" || name == "RSI" || name == "R12" ||
         name == "R13" || name == "R14" || name == "R15";
}

bool saltValuesEquivalent(llvm::Value *lhs, llvm::Value *rhs,
                          const NativeAbiSpec *abi) {
  if (lhs == nullptr || rhs == nullptr) {
    return false;
  }
  if (lhs == rhs) {
    return true;
  }
  std::set<std::pair<llvm::Value *, llvm::Value *>> seen;
  if (sameAddressExpression(lhs, rhs, seen)) {
    return true;
  }
  auto *lhsLoad = llvm::dyn_cast<llvm::LoadInst>(lhs);
  auto *rhsLoad = llvm::dyn_cast<llvm::LoadInst>(rhs);
  if (lhsLoad == nullptr || rhsLoad == nullptr || lhsLoad->isVolatile() ||
      lhsLoad->isAtomic() || rhsLoad->isVolatile() || rhsLoad->isAtomic()) {
    return false;
  }
  auto *lhsGlobal = llvm::dyn_cast<llvm::GlobalVariable>(
      lhsLoad->getPointerOperand()->stripPointerCasts());
  auto *rhsGlobal = llvm::dyn_cast<llvm::GlobalVariable>(
      rhsLoad->getPointerOperand()->stripPointerCasts());
  if (lhsGlobal == nullptr || lhsGlobal != rhsGlobal ||
      lhsGlobal->getMetadata("notdec.register") == nullptr) {
    return false;
  }
  // Calls clobber volatile registers, so only registers the Win64 ABI marks
  // unaffected (callee-saved GPRs) or the stack pointer can be compared across
  // an arbitrary region.  Volatile registers such as RAX/RCX/RDX/R8-R11 must
  // not reach registerUnmodifiedBetween, which ignores call clobbers.
  if (!isWin64StableSaltRegister(*lhsGlobal, abi)) {
    return false;
  }
  return registerUnmodifiedBetween(*lhsLoad, *rhsLoad, *lhsGlobal);
}

bool addressExpressionOnlyUsedBySlot(
    llvm::Value *value, const llvm::Instruction *allowedStore,
    const llvm::Instruction *allowedLoad,
    llvm::SmallPtrSetImpl<llvm::Value *> &visited, bool mayStopAtBase) {
  if (value == nullptr) {
    return false;
  }
  if (!visited.insert(value).second) {
    return true;
  }
  if (llvm::isa<llvm::AllocaInst>(value) ||
      llvm::isa<llvm::GlobalVariable>(value) ||
      llvm::isa<llvm::Constant>(value)) {
    if (mayStopAtBase) {
      return true;
    }
  } else if (auto *load = llvm::dyn_cast<llvm::LoadInst>(value)) {
    if (mayStopAtBase) {
      return !msvcRegisterNameFromPointer(load->getPointerOperand()).empty();
    }
    return false;
  } else if (llvm::isa<llvm::Argument>(value)) {
    return false;
  }

  for (llvm::User *user : value->users()) {
    if (user == allowedStore || user == allowedLoad) {
      continue;
    }
    auto *instruction = llvm::dyn_cast<llvm::Instruction>(user);
    if (instruction == nullptr) {
      return false;
    }
    bool addressOperation =
        llvm::isa<llvm::GetElementPtrInst>(instruction) ||
        llvm::isa<llvm::BitCastInst>(instruction) ||
        llvm::isa<llvm::IntToPtrInst>(instruction) ||
        llvm::isa<llvm::PtrToIntInst>(instruction) ||
        (llvm::isa<llvm::BinaryOperator>(instruction) &&
         (instruction->getOpcode() == llvm::Instruction::Add ||
          instruction->getOpcode() == llvm::Instruction::Sub));
    if (!addressOperation) {
      return false;
    }
    if (!addressExpressionOnlyUsedBySlot(instruction, allowedStore,
                                         allowedLoad, visited, true)) {
      return false;
    }
  }

  if (auto *gep = llvm::dyn_cast<llvm::GEPOperator>(value)) {
    return addressExpressionOnlyUsedBySlot(gep->getPointerOperand(),
                                           allowedStore, allowedLoad, visited,
                                           true);
  }
  if (auto *op = llvm::dyn_cast<llvm::Operator>(value)) {
    for (unsigned index = 0; index < op->getNumOperands(); ++index) {
      if (!addressExpressionOnlyUsedBySlot(op->getOperand(index), allowedStore,
                                           allowedLoad, visited, true)) {
        return false;
      }
    }
  }
  return true;
}

bool registerDeadAfterInstruction(llvm::Instruction &anchor,
                                  llvm::GlobalVariable &regGlobal,
                                  const NativeAbiSpec *abi) {
  llvm::BasicBlock *anchorBlock = anchor.getParent();
  if (anchorBlock == nullptr) {
    return false;
  }
  auto scanRange = [&](llvm::BasicBlock &block,
                       llvm::BasicBlock::iterator begin) -> int {
    for (auto it = begin; it != block.end(); ++it) {
      llvm::Instruction &instruction = *it;
      if (instructionReadsRegisterGlobal(instruction, regGlobal)) {
        return -1;
      }
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
        if (!isIgnorableHelperCall(*call)) {
          if (externalCallKillsRegisterWithoutReading(*call, regGlobal, abi)) {
            return 1;
          }
          return -1;
        }
      }
      if (auto *laterStore = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
        if (storeOverwritesRegisterGlobal(*laterStore, regGlobal)) {
          return 1;
        }
      }
    }
    return 0;
  };

  int sameBlock = scanRange(*anchorBlock, std::next(anchor.getIterator()));
  if (sameBlock != 0) {
    return sameBlock > 0;
  }

  constexpr std::size_t MaxBlocks = 32;
  std::vector<llvm::BasicBlock *> worklist;
  for (llvm::BasicBlock *successor : llvm::successors(anchorBlock)) {
    worklist.push_back(successor);
  }
  std::set<llvm::BasicBlock *> visited;
  while (!worklist.empty()) {
    llvm::BasicBlock *block = worklist.back();
    worklist.pop_back();
    if (block == nullptr || !visited.insert(block).second) {
      continue;
    }
    if (visited.size() > MaxBlocks) {
      return false;
    }
    int result = scanRange(*block, block->begin());
    if (result < 0) {
      return false;
    }
    if (result > 0) {
      continue;
    }
    llvm::Instruction *terminator = block->getTerminator();
    if (terminator == nullptr ||
        llvm::isa<llvm::ReturnInst>(terminator) ||
        llvm::isa<llvm::UnreachableInst>(terminator)) {
      continue;
    }
    for (llvm::BasicBlock *successor : llvm::successors(block)) {
      worklist.push_back(successor);
    }
  }
  return true;
}

bool registerStoreDeadAfterRemoval(llvm::StoreInst &store,
                                   llvm::GlobalVariable &regGlobal,
                                   const NativeAbiSpec *abi) {
  return registerDeadAfterInstruction(store, regGlobal, abi);
}

struct MsvcWin64CallSiteMatch {
  llvm::StoreInst *RcxStore = nullptr;
  llvm::StoreInst *PrecedingRcxStore = nullptr;
  llvm::LoadInst *Loaded = nullptr;
  llvm::Value *CheckValue = nullptr;
  llvm::StoreInst *SlotStore = nullptr;
  llvm::LoadInst *CookieLoad = nullptr;
  llvm::SmallVector<llvm::WeakTrackingVH, 8> FlagStores;
};

bool matchWin64GsCookieCallSite(llvm::CallInst &call,
                                const MsvcCookieCheckInfo &info,
                                const NativeAbiSpec &abi,
                                MsvcWin64CallSiteMatch &match) {
  llvm::BasicBlock *block = call.getParent();
  llvm::Function *function = call.getFunction();
  if (block == nullptr || function == nullptr ||
      !call.getType()->isVoidTy()) {
    return false;
  }
  llvm::StringRef stackPointerRegister = abi.StackPointerRegister;
  llvm::Type *i64Ty = llvm::Type::getInt64Ty(function->getContext());

  llvm::StoreInst *rcxStore = nullptr;
  for (auto it = call.getIterator(); it != block->begin();) {
    --it;
    llvm::Instruction &instruction = *it;
    if (llvm::isa<llvm::InvokeInst>(&instruction)) {
      return false;
    }
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
      if (msvcRegisterNameFromPointer(store->getPointerOperand()) == "RCX") {
        if (store->getValueOperand()->getType() != i64Ty ||
            store->isVolatile() || store->isAtomic()) {
          return false;
        }
        rcxStore = store;
        break;
      }
      continue;
    }
    if (auto *otherCall = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
      if (std::optional<NativeRegisterPartialWriteInfo> write =
              parseNativeRegisterPartialWrite(*otherCall)) {
        if (registerName(*write->Global) == "RCX") {
          return false;
        }
      }
      if (!isIgnorableHelperCall(*otherCall)) {
        return false;
      }
    }
  }
  if (rcxStore == nullptr) {
    return false;
  }
  llvm::GlobalVariable *rcxGlobal =
      msvcRegisterGlobalFromPointer(rcxStore->getPointerOperand());
  if (rcxGlobal == nullptr) {
    return false;
  }
  for (auto it = std::next(rcxStore->getIterator()); it != call.getIterator();
       ++it) {
    if (instructionReadsRegisterGlobal(*it, *rcxGlobal)) {
      return false;
    }
  }

  llvm::Value *checkValue = rcxStore->getValueOperand();
  llvm::LoadInst *loaded = nullptr;
  llvm::Value *epilogueSalt = nullptr;
  bool epilogueXor = false;
  if (auto *load = llvm::dyn_cast<llvm::LoadInst>(checkValue)) {
    if (isWin64LocalSlotLoadOperand(load, stackPointerRegister) == nullptr) {
      return false;
    }
    loaded = load;
  } else if (auto *xorOp = llvm::dyn_cast<llvm::BinaryOperator>(checkValue)) {
    if (xorOp->getOpcode() != llvm::Instruction::Xor ||
        xorOp->getType() != i64Ty) {
      return false;
    }
    llvm::LoadInst *lhs = isWin64LocalSlotLoadOperand(
        xorOp->getOperand(0), stackPointerRegister);
    llvm::LoadInst *rhs = isWin64LocalSlotLoadOperand(
        xorOp->getOperand(1), stackPointerRegister);
    if ((lhs == nullptr) == (rhs == nullptr)) {
      return false;
    }
    loaded = lhs != nullptr ? lhs : rhs;
    epilogueSalt = lhs != nullptr ? xorOp->getOperand(1)
                                  : xorOp->getOperand(0);
    epilogueXor = true;
  } else {
    return false;
  }
  if (loaded == nullptr || loaded->getFunction() != function) {
    return false;
  }

  llvm::DominatorTree dominators(*function);
  llvm::Value *savedPtr = loaded->getPointerOperand();
  std::optional<std::pair<llvm::GlobalVariable *, int64_t>> savedFrame;
  if (!stackPointerRegister.empty()) {
    savedFrame =
        framePointerRegisterOffset(savedPtr, stackPointerRegister);
  }
  auto sameSlotAddress = [&](llvm::Value *candidatePtr) {
    if (samePointerValue(candidatePtr, savedPtr)) {
      return true;
    }
    if (savedFrame && !stackPointerRegister.empty()) {
      std::optional<std::pair<llvm::GlobalVariable *, int64_t>> candidate =
          framePointerRegisterOffset(candidatePtr, stackPointerRegister);
      return candidate && *candidate == *savedFrame;
    }
    return false;
  };

  llvm::SmallVector<llvm::StoreInst *, 2> slotStores;
  llvm::SmallVector<llvm::LoadInst *, 2> slotLoads;
  for (llvm::Instruction &instruction : llvm::instructions(*function)) {
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
      if (sameSlotAddress(store->getPointerOperand())) {
        slotStores.push_back(store);
      }
    } else if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
      if (sameSlotAddress(load->getPointerOperand())) {
        slotLoads.push_back(load);
      }
    }
  }
  if (slotStores.size() != 1 || slotLoads.size() != 1 ||
      slotLoads[0] != loaded) {
    return false;
  }
  llvm::StoreInst *slotStore = slotStores[0];
  if (slotStore->isVolatile() || slotStore->isAtomic() ||
      slotStore->getValueOperand()->getType() != i64Ty ||
      !dominators.dominates(slotStore, loaded)) {
    return false;
  }
  if (savedFrame &&
      !registerUnmodifiedBetween(*slotStore, *loaded,
                                 *savedFrame->first)) {
    return false;
  }

  llvm::SmallPtrSet<llvm::Value *, 16> visited;
  if (!addressExpressionOnlyUsedBySlot(savedPtr, slotStore, loaded, visited,
                                       false)) {
    return false;
  }
  visited.clear();
  if (!addressExpressionOnlyUsedBySlot(slotStore->getPointerOperand(),
                                       slotStore, loaded, visited, false)) {
    return false;
  }

  llvm::Value *slotValue = slotStore->getValueOperand();
  llvm::LoadInst *cookieLoad = nullptr;
  llvm::Value *slotSalt = nullptr;
  bool slotXor = false;
  auto qualifiesCookieLoad = [&](llvm::LoadInst *load) {
    return load != nullptr && load->getFunction() == function &&
           msvcCookieLoadMatchesAddress(load, info.CookieAddr);
  };
  if (auto *load = llvm::dyn_cast<llvm::LoadInst>(slotValue)) {
    if (!qualifiesCookieLoad(load)) {
      return false;
    }
    cookieLoad = load;
  } else if (auto *xorOp = llvm::dyn_cast<llvm::BinaryOperator>(slotValue)) {
    if (xorOp->getOpcode() != llvm::Instruction::Xor ||
        xorOp->getType() != i64Ty) {
      return false;
    }
    auto *lhs = llvm::dyn_cast<llvm::LoadInst>(xorOp->getOperand(0));
    auto *rhs = llvm::dyn_cast<llvm::LoadInst>(xorOp->getOperand(1));
    bool lhsCookie = qualifiesCookieLoad(lhs);
    bool rhsCookie = qualifiesCookieLoad(rhs);
    if (lhsCookie == rhsCookie) {
      return false;
    }
    cookieLoad = lhsCookie ? lhs : rhs;
    slotSalt = lhsCookie ? xorOp->getOperand(1) : xorOp->getOperand(0);
    slotXor = true;
  } else {
    return false;
  }
  if (cookieLoad == nullptr ||
      !dominators.dominates(cookieLoad, slotStore)) {
    return false;
  }
  if (epilogueXor != slotXor) {
    return false;
  }
  if (epilogueXor &&
      !saltValuesEquivalent(slotSalt, epilogueSalt, &abi)) {
    return false;
  }

  llvm::StoreInst *precedingStore =
      findPrecedingSavedRegisterStore(*rcxStore, *rcxGlobal, *loaded);
  llvm::Instruction *regionStart =
      precedingStore != nullptr
          ? static_cast<llvm::Instruction *>(precedingStore)
          : static_cast<llvm::Instruction *>(rcxStore);
  llvm::SmallVector<llvm::WeakTrackingVH, 8> flagStores;
  for (auto it = std::next(regionStart->getIterator());
       it != call.getIterator(); ++it) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&*it);
    if (store == nullptr) {
      continue;
    }
    std::string name = msvcRegisterNameFromPointer(store->getPointerOperand());
    if (isFlagRegisterName(name)) {
      flagStores.emplace_back(store);
    }
  }

  match.RcxStore = rcxStore;
  match.PrecedingRcxStore = precedingStore;
  match.Loaded = loaded;
  match.CheckValue = checkValue;
  match.SlotStore = slotStore;
  match.CookieLoad = cookieLoad;
  match.FlagStores = std::move(flagStores);
  return true;
}

bool cleanupWin64GsCallSite(llvm::CallInst &call,
                            const MsvcCookieCheckInfo &info,
                            const NativeAbiSpec &abi,
                            NativeStackCanaryCleanupSummary &summary) {
  MsvcWin64CallSiteMatch match;
  if (!matchWin64GsCookieCallSite(call, info, abi, match)) {
    return false;
  }

  llvm::GlobalVariable *rcxGlobal =
      msvcRegisterGlobalFromPointer(match.RcxStore->getPointerOperand());
  if (rcxGlobal == nullptr) {
    return false;
  }
  // Removing the check call also removes its RCX read.  Only proceed when RCX
  // is guaranteed dead after the call; otherwise later code may still observe
  // the value the call was meant to consume.
  if (!registerDeadAfterInstruction(call, *rcxGlobal, &abi)) {
    return false;
  }

  llvm::WeakTrackingVH rcxStoreHandle(match.RcxStore);
  llvm::WeakTrackingVH precedingStoreHandle(match.PrecedingRcxStore);
  llvm::WeakTrackingVH loadedHandle(match.Loaded);
  llvm::WeakTrackingVH checkValueHandle(match.CheckValue);
  llvm::WeakTrackingVH slotStoreHandle(match.SlotStore);
  llvm::SmallVector<
      std::pair<llvm::WeakTrackingVH, llvm::GlobalVariable *>, 8>
      flagStores;
  for (llvm::WeakTrackingVH &handle : match.FlagStores) {
    if (auto *store = llvm::dyn_cast_or_null<llvm::StoreInst>(handle)) {
      if (llvm::GlobalVariable *global =
              msvcRegisterGlobalFromPointer(store->getPointerOperand())) {
        flagStores.emplace_back(handle, global);
      }
    }
  }

  call.eraseFromParent();
  ++summary.CanaryChecksRemoved;

  if (auto *store =
          llvm::dyn_cast_or_null<llvm::StoreInst>(rcxStoreHandle)) {
    if (store->getParent() != nullptr &&
        registerStoreDeadAfterRemoval(*store, *rcxGlobal, &abi)) {
      store->eraseFromParent();
    }
  }
  if (auto *store =
          llvm::dyn_cast_or_null<llvm::StoreInst>(precedingStoreHandle)) {
    if (store->getParent() != nullptr &&
        registerStoreDeadAfterRemoval(*store, *rcxGlobal, &abi)) {
      store->eraseFromParent();
    }
  }
  for (auto &entry : flagStores) {
    auto *store = llvm::dyn_cast_or_null<llvm::StoreInst>(entry.first);
    if (store == nullptr || store->getParent() == nullptr) {
      continue;
    }
    if (registerStoreDeadAfterRemoval(*store, *entry.second, &abi)) {
      eraseDeadFlagStoreAndValue(*store);
    }
  }

  if (llvm::Value *value = checkValueHandle) {
    llvm::RecursivelyDeleteTriviallyDeadInstructions(value);
  }
  if (auto *load = llvm::dyn_cast_or_null<llvm::LoadInst>(loadedHandle)) {
    if (load->use_empty()) {
      eraseDeadLoadAndPointer(*load);
    }
  }

  if (!loadedHandle) {
    if (auto *slotStore =
            llvm::dyn_cast_or_null<llvm::StoreInst>(slotStoreHandle)) {
      if (slotStore->getParent() != nullptr && !slotStore->isVolatile() &&
          !slotStore->isAtomic()) {
        llvm::WeakTrackingVH slotValueHandle(slotStore->getValueOperand());
        llvm::WeakTrackingVH slotPointerHandle(slotStore->getPointerOperand());
        slotStore->eraseFromParent();
        if (llvm::Value *value = slotValueHandle) {
          llvm::RecursivelyDeleteTriviallyDeadInstructions(value);
        }
        if (llvm::Value *pointer = slotPointerHandle) {
          llvm::RecursivelyDeleteTriviallyDeadInstructions(pointer);
        }
      }
    }
  }
  return true;
}

void cleanupWin64GsStackCookies(llvm::Module &module, const NativeAbiSpec &abi,
                                NativeStackCanaryCleanupSummary &summary) {
  llvm::SmallDenseMap<llvm::Function *, MsvcCookieCheckInfo, 8> checkFunctions;
  llvm::SmallPtrSet<llvm::Function *, 16> helperFunctions;
  llvm::SmallVector<llvm::Function *, 8> checkThunks;
  llvm::SmallVector<llvm::Function *, 8> checkBodies;
  llvm::SmallVector<llvm::Function *, 8> reportWrappers;
  llvm::SmallVector<llvm::Function *, 8> reportBodies;
  llvm::SmallPtrSet<llvm::Function *, 16> seenCheckThunks;
  llvm::SmallPtrSet<llvm::Function *, 16> seenCheckBodies;
  llvm::SmallPtrSet<llvm::Function *, 16> seenReportWrappers;
  llvm::SmallPtrSet<llvm::Function *, 16> seenReportBodies;

  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    std::optional<MsvcCookieCheckInfo> info =
        matchMsvcSecurityCheckCookie(function);
    if (!info) {
      continue;
    }
    checkFunctions[&function] = *info;
    helperFunctions.insert(&function);
    if (info->CheckFn != nullptr) {
      helperFunctions.insert(info->CheckFn);
    }
    if (info->CheckThunk != nullptr) {
      helperFunctions.insert(info->CheckThunk);
      if (seenCheckThunks.insert(info->CheckThunk).second) {
        checkThunks.push_back(info->CheckThunk);
      }
    }
    if (info->CheckFn != nullptr &&
        seenCheckBodies.insert(info->CheckFn).second) {
      checkBodies.push_back(info->CheckFn);
    }
    for (size_t index = 0; index < info->ReportHelperChain.size(); ++index) {
      llvm::Function *helper = info->ReportHelperChain[index];
      if (helper == nullptr) {
        continue;
      }
      helperFunctions.insert(helper);
      if (index + 1 == info->ReportHelperChain.size()) {
        if (seenReportBodies.insert(helper).second) {
          reportBodies.push_back(helper);
        }
      } else {
        if (seenReportWrappers.insert(helper).second) {
          reportWrappers.push_back(helper);
        }
      }
    }
  }
  if (checkFunctions.empty()) {
    return;
  }

  for (llvm::Function &function : module) {
    if (function.isDeclaration() || helperFunctions.contains(&function)) {
      continue;
    }
    llvm::SmallVector<llvm::CallInst *, 8> callSites;
    for (llvm::Instruction &instruction : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallInst>(&instruction);
      if (call == nullptr) {
        continue;
      }
      llvm::Function *callee = call->getCalledFunction();
      if (callee != nullptr && checkFunctions.contains(callee)) {
        callSites.push_back(call);
      }
    }
    for (llvm::CallInst *call : callSites) {
      if (call == nullptr || call->getParent() == nullptr) {
        continue;
      }
      auto found = checkFunctions.find(call->getCalledFunction());
      if (found == checkFunctions.end()) {
        continue;
      }
      cleanupWin64GsCallSite(*call, found->second, abi, summary);
    }
  }

  auto eraseIfDeadInternalHelper = [&](llvm::Function *function) {
    if (function == nullptr || function->getParent() == nullptr ||
        function->isDeclaration() || !function->hasInternalLinkage() ||
        !function->use_empty()) {
      return;
    }
    ++summary.FailFunctionsRemoved;
    function->eraseFromParent();
  };
  for (llvm::Function *function : checkThunks) {
    eraseIfDeadInternalHelper(function);
  }
  for (llvm::Function *function : checkBodies) {
    eraseIfDeadInternalHelper(function);
  }
  for (llvm::Function *function : reportWrappers) {
    eraseIfDeadInternalHelper(function);
  }
  for (llvm::Function *function : reportBodies) {
    eraseIfDeadInternalHelper(function);
  }
}

} // namespace

NativeStackCanaryCleanupSummary
runNativeStackCanaryCleanup(llvm::Module &module,
                            const NativeStackCanaryCleanupOptions &options) {
  NativeStackCanaryCleanupSummary summary;
  std::string stackPointerRegister;
  std::optional<NativeAbiSpec> abi = readNativeAbiMetadata(module);
  if (abi) {
    stackPointerRegister = abi->StackPointerRegister;
  }
  const NativeAbiSpec *abiPtr = abi ? &*abi : nullptr;
  std::set<llvm::Function *> failOnlyFunctions;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    ++summary.FunctionsSeen;
    eraseStackCanaryChecks(function, stackPointerRegister, abiPtr, summary,
                           failOnlyFunctions);
    eraseOrphanPrologueCanaryStores(function, stackPointerRegister, summary);
  }
  eraseDeadFailOnlyFunctions(failOnlyFunctions, summary);
  if (abi && isX86_64Win64Abi(*abi)) {
    cleanupWin64GsStackCookies(module, *abi, summary);
  }
  if (options.PrintSummary) {
    printNativeStackCanaryCleanupSummary(summary, llvm::errs());
  }
  return summary;
}

void printNativeStackCanaryCleanupSummary(
    const NativeStackCanaryCleanupSummary &summary, llvm::raw_ostream &os) {
  os << "Native stack canary cleanup: functions=" << summary.FunctionsSeen
     << " checks_removed=" << summary.CanaryChecksRemoved
     << " fail_blocks_removed=" << summary.FailBlocksRemoved
     << " fail_functions_removed=" << summary.FailFunctionsRemoved << '\n';
}

} // namespace notdec::bin2llvm
