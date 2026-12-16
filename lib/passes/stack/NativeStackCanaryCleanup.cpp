#include "notdec-bin2llvm/passes/stack/NativeStackCanaryCleanup.h"

#include "core/NotDecMetadata.h"

#include "notdec-bin2llvm/abi/NativeAbi.h"
#include "notdec-bin2llvm/abi/NativeExternalPrototype.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialRead.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialWrite.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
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

bool stackAllocaPointer(llvm::Value *value, std::set<llvm::Value *> &seen) {
  value = value->stripPointerCasts();
  if (!seen.insert(value).second) {
    return false;
  }

  auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(value);
  if (alloca != nullptr) {
    return alloca->hasName() &&
           (alloca->getName().starts_with("notdec_stack.native") ||
            alloca->getName().starts_with("notdec_stack.aligned"));
  }
  if (auto *gep = llvm::dyn_cast<llvm::GEPOperator>(value)) {
    return stackAllocaPointer(gep->getPointerOperand(), seen);
  }

  auto *op = llvm::dyn_cast<llvm::Operator>(value);
  if (op == nullptr) {
    return false;
  }
  if (op->getOpcode() != llvm::Instruction::IntToPtr &&
      op->getOpcode() != llvm::Instruction::PtrToInt &&
      op->getOpcode() != llvm::Instruction::ZExt &&
      op->getOpcode() != llvm::Instruction::And) {
    return false;
  }
  return llvm::any_of(op->operands(), [&](llvm::Use &operand) {
    return stackAllocaPointer(operand.get(), seen);
  });
}

bool stackAllocaPointer(llvm::Value *value) {
  std::set<llvm::Value *> seen;
  return stackAllocaPointer(value, seen);
}

std::optional<int64_t> offsetFromFramePointer(llvm::Value *value,
                                              std::set<llvm::Value *> &seen) {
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
    if (auto lhs = offsetFromFramePointer(op->getOperand(0), seen)) {
      if (auto rhs = signedConstantValue(op->getOperand(1))) {
        return *lhs + *rhs;
      }
    }
    if (auto rhs = offsetFromFramePointer(op->getOperand(1), seen)) {
      if (auto lhs = signedConstantValue(op->getOperand(0))) {
        return *lhs + *rhs;
      }
    }
  }
  if (op->getOpcode() == llvm::Instruction::Sub) {
    if (auto lhs = offsetFromFramePointer(op->getOperand(0), seen)) {
      if (auto rhs = signedConstantValue(op->getOperand(1))) {
        return *lhs - *rhs;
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
  std::set<llvm::Value *> seen;
  std::optional<int64_t> offset = offsetFromFramePointer(integer, seen);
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
                                      std::set<llvm::Value *> &seen) {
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
            op->getOperand(0), stackPointerRegister, seen)) {
      if (auto offset = signedConstantValue(op->getOperand(1))) {
        base->second += *offset;
        return base;
      }
    }
    if (auto base = framePointerRegisterOffsetFromInteger(
            op->getOperand(1), stackPointerRegister, seen)) {
      if (auto offset = signedConstantValue(op->getOperand(0))) {
        base->second += *offset;
        return base;
      }
    }
  }
  if (op->getOpcode() == llvm::Instruction::Sub) {
    if (auto base = framePointerRegisterOffsetFromInteger(
            op->getOperand(0), stackPointerRegister, seen)) {
      if (auto offset = signedConstantValue(op->getOperand(1))) {
        base->second -= *offset;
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
  std::set<llvm::Value *> seen;
  return framePointerRegisterOffsetFromInteger(integer, stackPointerRegister,
                                               seen);
}

std::optional<int64_t> offsetFromRegister(llvm::Value *value,
                                          llvm::StringRef registerName,
                                          std::set<llvm::Value *> &seen) {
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
    if (auto lhs = offsetFromRegister(op->getOperand(0), registerName, seen)) {
      if (auto rhs = signedConstantValue(op->getOperand(1))) {
        return *lhs + *rhs;
      }
    }
    if (auto rhs = offsetFromRegister(op->getOperand(1), registerName, seen)) {
      if (auto lhs = signedConstantValue(op->getOperand(0))) {
        return *lhs + *rhs;
      }
    }
  }
  if (op->getOpcode() == llvm::Instruction::Sub) {
    if (auto lhs = offsetFromRegister(op->getOperand(0), registerName, seen)) {
      if (auto rhs = signedConstantValue(op->getOperand(1))) {
        return *lhs - *rhs;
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
  std::set<llvm::Value *> seen;
  std::optional<int64_t> offset =
      offsetFromRegister(integer, stackPointerRegister, seen);
  // Raw lifted x64 can still address the saved canary from the current RSP
  // before stack-frame localization, so the offset may be positive or negative.
  return offset && *offset != 0;
}

bool loadIsSavedCanarySlot(llvm::LoadInst &load,
                           llvm::StringRef stackPointerRegister) {
  return !load.isVolatile() && !load.isAtomic() &&
         (stackAllocaPointer(load.getPointerOperand()) ||
          framePointerSavedCanaryPointer(load.getPointerOperand()) ||
          stackPointerSavedCanaryPointer(load.getPointerOperand(),
                                         stackPointerRegister));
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

bool isDirectStackCheckFailCallee(llvm::Function *callee) {
  return callee != nullptr && (callee->getName() == "__stack_chk_fail" ||
                               callee->getName() == "__stack_smash_handler");
}

bool functionOnlyCallsStackCheckFail(
    llvm::Function &function, std::set<llvm::Function *> &visiting,
    std::map<llvm::Function *, bool> &cache,
    std::set<llvm::Function *> *failOnlyFunctions = nullptr);

bool isStackCheckFailCallee(llvm::Function *callee,
                            std::set<llvm::Function *> &visiting,
                            std::map<llvm::Function *, bool> &cache,
                            std::set<llvm::Function *> *failOnlyFunctions) {
  if (isDirectStackCheckFailCallee(callee)) {
    return true;
  }
  if (callee == nullptr || callee->isDeclaration()) {
    return false;
  }
  return functionOnlyCallsStackCheckFail(*callee, visiting, cache,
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
        if (isStackCheckFailCallee(call->getCalledFunction(), visiting, cache,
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
            isDirectStackCheckFailCallee(call->getCalledFunction())) {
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

// The saved canary slot may be addressed through two independent `load @RBP`
// instructions. Pairing them is only sound when the frame register is not
// rewritten on any path between the prologue store and the epilogue load.
// Callee-saved RBP/EBP/BP survive ordinary calls, so calls are not blockers.
bool registerUnmodifiedBetween(llvm::StoreInst &store,
                               llvm::LoadInst &savedLoad,
                               const llvm::GlobalVariable &regGlobal) {
  llvm::BasicBlock *storeBlock = store.getParent();
  llvm::BasicBlock *loadBlock = savedLoad.getParent();
  if (storeBlock == nullptr || loadBlock == nullptr) {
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

  if (storeBlock == loadBlock) {
    return !rangeWritesRegister(std::next(store.getIterator()),
                                savedLoad.getIterator());
  }

  if (rangeWritesRegister(loadBlock->begin(), savedLoad.getIterator())) {
    return false;
  }
  if (rangeWritesRegister(std::next(store.getIterator()), storeBlock->end())) {
    return false;
  }

  constexpr std::size_t MaxBlocks = 512;
  std::vector<llvm::BasicBlock *> worklist;
  std::set<llvm::BasicBlock *> visited;
  for (llvm::BasicBlock *predecessor : llvm::predecessors(loadBlock)) {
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
    // Everything before the store executes before the region of interest, so
    // the reverse scan stops at the store block.
    if (block == storeBlock) {
      continue;
    }
    if (llvm::pred_empty(block)) {
      return false;
    }
    // A revisited load block only happens through a back edge; its whole body
    // then lies between the store and the saved load on that path.
    if (blockWritesRegisterGlobal(*block, regGlobal)) {
      return false;
    }
    for (llvm::BasicBlock *predecessor : llvm::predecessors(block)) {
      worklist.push_back(predecessor);
    }
  }
  return true;
}

llvm::StoreInst *findSavedCanaryStore(llvm::LoadInst &savedLoad,
                                      llvm::StringRef stackPointerRegister) {
  if (savedLoad.getParent() == nullptr) {
    return nullptr;
  }
  llvm::Function *function = savedLoad.getFunction();
  if (function == nullptr) {
    return nullptr;
  }

  llvm::DominatorTree dominators(*function);
  std::optional<std::pair<llvm::GlobalVariable *, int64_t>> savedFrame =
      framePointerRegisterOffset(savedLoad.getPointerOperand(),
                                 stackPointerRegister);
  llvm::StoreInst *match = nullptr;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr || store->isVolatile() || store->isAtomic()) {
      continue;
    }
    if (samePointerValue(store->getPointerOperand(),
                         savedLoad.getPointerOperand())) {
      if (!dominators.dominates(store, &savedLoad)) {
        continue;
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
      if (!registerUnmodifiedBetween(*store, savedLoad, *savedFrame->first)) {
        continue;
      }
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
  llvm::StoreInst *store =
      findSavedCanaryStore(savedLoad, stackPointerRegister);
  if (store == nullptr || store->getParent() == nullptr) {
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
  if (function == nullptr) {
    return false;
  }
  if (savedLoad == nullptr || tlsCanaryLoad == nullptr || !tlsAddress) {
    return false;
  }

  llvm::BasicBlock *checkBlock = branch.getParent();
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
    llvm::Value *storedValue = savedStore->getValueOperand();
    savedStore->eraseFromParent();
    if (auto *storedLoad = llvm::dyn_cast<llvm::LoadInst>(storedValue)) {
      eraseDeadLoadAndPointer(*storedLoad);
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

std::optional<std::pair<llvm::AllocaInst *, int64_t>>
nativeFrameConstantOffset(llvm::Value *value,
                          const llvm::DataLayout &layout) {
  value = value->stripPointerCasts();
  int64_t offset = 0;
  while (auto *gep = llvm::dyn_cast<llvm::GEPOperator>(value)) {
    llvm::APInt accumulated(
        layout.getIndexSizeInBits(gep->getPointerAddressSpace()), 0);
    if (!gep->accumulateConstantOffset(layout, accumulated)) {
      return std::nullopt;
    }
    offset += accumulated.getSExtValue();
    value = gep->getPointerOperand()->stripPointerCasts();
  }
  auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(value);
  if (alloca == nullptr || !alloca->hasName() ||
      !(alloca->getName().starts_with("notdec_stack.native") ||
        alloca->getName().starts_with("notdec_stack.aligned"))) {
    return std::nullopt;
  }
  return std::make_pair(alloca, offset);
}

// Integer counterpart of nativeFrameConstantOffset for addresses that were
// converted with ptrtoint before being passed around (e.g. a spilled frame
// address sent to an external call as i64). Only peel ZExt, lossless Or bit
// reassembly, and constant add/sub; any other arithmetic makes the exact slot
// unknown and the caller must fall back to the conservative derivation check.
// Local register SSA often rebuilds a 64-bit frame address from 32-bit halves:
// `or (shl (zext (trunc (lshr x, 32))), 32), (zext (trunc x))`. The reassembly
// is lossless, so the exact frame offset is still recoverable from `x`.
llvm::Value *peelLosslessBitReassembly(llvm::Value *value) {
  auto *orOp = llvm::dyn_cast<llvm::Operator>(value);
  if (orOp == nullptr || orOp->getOpcode() != llvm::Instruction::Or ||
      orOp->getNumOperands() != 2) {
    return nullptr;
  }
  auto *integerType = llvm::dyn_cast<llvm::IntegerType>(value->getType());
  if (integerType == nullptr) {
    return nullptr;
  }
  const unsigned width = integerType->getBitWidth();
  if (width < 2) {
    return nullptr;
  }

  auto matchLowSegment = [&](llvm::Value *segment)
      -> std::optional<std::pair<llvm::Value *, unsigned>> {
    auto *zext = llvm::dyn_cast<llvm::Operator>(segment);
    if (zext == nullptr || zext->getOpcode() != llvm::Instruction::ZExt ||
        zext->getNumOperands() != 1 || zext->getType() != integerType) {
      return std::nullopt;
    }
    auto *trunc = llvm::dyn_cast<llvm::Operator>(zext->getOperand(0));
    if (trunc == nullptr || trunc->getOpcode() != llvm::Instruction::Trunc ||
        trunc->getNumOperands() != 1) {
      return std::nullopt;
    }
    auto *lowType = llvm::dyn_cast<llvm::IntegerType>(trunc->getType());
    if (lowType == nullptr) {
      return std::nullopt;
    }
    unsigned lowWidth = lowType->getBitWidth();
    if (lowWidth == 0 || lowWidth >= width) {
      return std::nullopt;
    }
    auto *sourceType = llvm::dyn_cast<llvm::IntegerType>(
        trunc->getOperand(0)->getType());
    if (sourceType == nullptr || sourceType->getBitWidth() != width) {
      return std::nullopt;
    }
    return std::make_pair(trunc->getOperand(0), lowWidth);
  };

  auto matchHighSegment = [&](llvm::Value *segment, llvm::Value *source,
                              unsigned lowWidth) {
    auto *sourceType =
        llvm::dyn_cast<llvm::IntegerType>(source->getType());
    if (sourceType == nullptr || sourceType->getBitWidth() != width) {
      return false;
    }
    auto *op = llvm::dyn_cast<llvm::Operator>(segment);
    if (op == nullptr || op->getNumOperands() != 2) {
      return false;
    }

    if (op->getOpcode() == llvm::Instruction::Shl) {
      auto *shift = llvm::dyn_cast<llvm::ConstantInt>(op->getOperand(1));
      if (shift == nullptr ||
          shift->getValue().getLimitedValue() != lowWidth) {
        return false;
      }
      auto *zext = llvm::dyn_cast<llvm::Operator>(op->getOperand(0));
      if (zext == nullptr || zext->getOpcode() != llvm::Instruction::ZExt ||
          zext->getNumOperands() != 1 || zext->getType() != integerType) {
        return false;
      }
      llvm::Value *shifted = zext->getOperand(0);
      auto *trunc = llvm::dyn_cast<llvm::Operator>(shifted);
      if (trunc != nullptr && trunc->getOpcode() == llvm::Instruction::Trunc) {
        if (trunc->getNumOperands() != 1) {
          return false;
        }
        auto *truncType = llvm::dyn_cast<llvm::IntegerType>(trunc->getType());
        if (truncType == nullptr ||
            truncType->getBitWidth() < width - lowWidth) {
          return false;
        }
        shifted = trunc->getOperand(0);
      }
      auto *lshr = llvm::dyn_cast<llvm::Operator>(shifted);
      if (lshr == nullptr || lshr->getOpcode() != llvm::Instruction::LShr ||
          lshr->getNumOperands() != 2 || lshr->getType() != integerType) {
        return false;
      }
      auto *lshrAmount =
          llvm::dyn_cast<llvm::ConstantInt>(lshr->getOperand(1));
      if (lshrAmount == nullptr ||
          lshrAmount->getValue().getLimitedValue() != lowWidth) {
        return false;
      }
      return lshr->getOperand(0) == source;
    }

    if (op->getOpcode() == llvm::Instruction::And) {
      llvm::Value *maskValue = nullptr;
      if (op->getOperand(0) == source) {
        maskValue = op->getOperand(1);
      } else if (op->getOperand(1) == source) {
        maskValue = op->getOperand(0);
      } else {
        return false;
      }
      auto *mask = llvm::dyn_cast<llvm::ConstantInt>(maskValue);
      if (mask == nullptr || mask->getBitWidth() != width) {
        return false;
      }
      llvm::APInt highMask = llvm::APInt::getBitsSet(width, lowWidth, width);
      return (mask->getValue() & highMask) == highMask;
    }
    return false;
  };

  for (unsigned lowIndex = 0; lowIndex < 2; ++lowIndex) {
    std::optional<std::pair<llvm::Value *, unsigned>> low =
        matchLowSegment(orOp->getOperand(lowIndex));
    if (!low) {
      continue;
    }
    if (matchHighSegment(orOp->getOperand(1 - lowIndex), low->first,
                         low->second)) {
      return low->first;
    }
  }
  return nullptr;
}

std::optional<std::pair<llvm::AllocaInst *, int64_t>>
nativeFrameIntegerConstantOffset(llvm::Value *value,
                                 const llvm::DataLayout &layout) {
  int64_t offset = 0;
  llvm::SmallPtrSet<llvm::Value *, 8> seen;
  while (value != nullptr && seen.insert(value).second) {
    if (auto *ptrToInt = llvm::dyn_cast<llvm::PtrToIntOperator>(value)) {
      std::optional<std::pair<llvm::AllocaInst *, int64_t>> frame =
          nativeFrameConstantOffset(ptrToInt->getPointerOperand(), layout);
      if (!frame) {
        return std::nullopt;
      }
      return std::make_pair(frame->first, frame->second + offset);
    }
    if (auto *op = llvm::dyn_cast<llvm::Operator>(value)) {
      switch (op->getOpcode()) {
      case llvm::Instruction::ZExt:
        value = op->getOperand(0);
        continue;
      case llvm::Instruction::Add:
        if (auto rhs = signedConstantValue(op->getOperand(1))) {
          offset += *rhs;
          value = op->getOperand(0);
          continue;
        }
        if (auto lhs = signedConstantValue(op->getOperand(0))) {
          offset += *lhs;
          value = op->getOperand(1);
          continue;
        }
        return std::nullopt;
      case llvm::Instruction::Sub:
        if (auto rhs = signedConstantValue(op->getOperand(1))) {
          offset -= *rhs;
          value = op->getOperand(0);
          continue;
        }
        return std::nullopt;
      case llvm::Instruction::Or:
        if (llvm::Value *reassembled = peelLosslessBitReassembly(value)) {
          value = reassembled;
          continue;
        }
        return std::nullopt;
      default:
        return std::nullopt;
      }
    }
    return std::nullopt;
  }
  return std::nullopt;
}

bool pointerDerivesFromAlloca(llvm::Value *value,
                              const llvm::AllocaInst *alloca,
                              llvm::SmallPtrSetImpl<llvm::Value *> &seen) {
  value = value->stripPointerCasts();
  if (value == alloca) {
    return true;
  }
  if (!seen.insert(value).second) {
    return false;
  }
  if (auto *gep = llvm::dyn_cast<llvm::GEPOperator>(value)) {
    return pointerDerivesFromAlloca(gep->getPointerOperand(), alloca, seen);
  }
  if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
    for (llvm::Value *incoming : phi->incoming_values()) {
      if (pointerDerivesFromAlloca(incoming, alloca, seen)) {
        return true;
      }
    }
    return false;
  }
  if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
    return pointerDerivesFromAlloca(select->getTrueValue(), alloca, seen) ||
           pointerDerivesFromAlloca(select->getFalseValue(), alloca, seen);
  }
  auto *op = llvm::dyn_cast<llvm::Operator>(value);
  if (op == nullptr) {
    return false;
  }
  switch (op->getOpcode()) {
  case llvm::Instruction::IntToPtr:
  case llvm::Instruction::PtrToInt:
  case llvm::Instruction::Add:
  case llvm::Instruction::Sub:
  case llvm::Instruction::And:
  case llvm::Instruction::Or:
  case llvm::Instruction::ZExt:
  case llvm::Instruction::SExt:
  case llvm::Instruction::Trunc:
    return llvm::any_of(op->operands(), [&](llvm::Use &operand) {
      return pointerDerivesFromAlloca(operand.get(), alloca, seen);
    });
  default:
    return false;
  }
}

bool pointerMayOverlapFrameSlot(
    llvm::Value *value, llvm::AllocaInst &frame, int64_t slotOffset,
    uint64_t slotSize, uint64_t accessSize, const llvm::DataLayout &layout,
    llvm::SmallPtrSetImpl<llvm::Value *> &visited) {
  value = value->stripPointerCasts();
  if (!visited.insert(value).second) {
    return false;
  }
  if (std::optional<std::pair<llvm::AllocaInst *, int64_t>> slot =
          nativeFrameConstantOffset(value, layout)) {
    if (slot->first != &frame) {
      return false;
    }
    return slotOffset < slot->second + static_cast<int64_t>(accessSize) &&
           slot->second < slotOffset + static_cast<int64_t>(slotSize);
  }
  if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
    if (phi->getNumIncomingValues() == 0) {
      return true;
    }
    for (llvm::Value *incoming : phi->incoming_values()) {
      if (pointerMayOverlapFrameSlot(incoming, frame, slotOffset, slotSize,
                                     accessSize, layout, visited)) {
        return true;
      }
    }
    return false;
  }
  if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
    return pointerMayOverlapFrameSlot(select->getTrueValue(), frame, slotOffset,
                                      slotSize, accessSize, layout, visited) ||
           pointerMayOverlapFrameSlot(select->getFalseValue(), frame,
                                      slotOffset, slotSize, accessSize, layout,
                                      visited);
  }
  llvm::SmallPtrSet<llvm::Value *, 16> seen;
  return pointerDerivesFromAlloca(value, &frame, seen);
}

bool orphanCanaryStoreIsSafe(llvm::StoreInst &store, llvm::AllocaInst &frame,
                             int64_t offset, uint64_t size) {
  llvm::Function *function = store.getFunction();
  if (function == nullptr) {
    return false;
  }
  const llvm::DataLayout &layout = function->getParent()->getDataLayout();
  auto slotContainsAddress = [&](int64_t addressOffset) {
    return addressOffset >= offset &&
           addressOffset < offset + static_cast<int64_t>(size);
  };
  auto pointerEscapesSlot = [&](llvm::Value *value, llvm::Instruction &inst) {
    std::optional<std::pair<llvm::AllocaInst *, int64_t>> slot;
    if (value->getType()->isPointerTy()) {
      slot = nativeFrameConstantOffset(value, layout);
    } else if (value->getType()->isIntegerTy()) {
      slot = nativeFrameIntegerConstantOffset(value, layout);
    }
    if (slot) {
      return slot->first == &frame && slotContainsAddress(slot->second);
    }
    // An exact frame offset that does not overlap this slot is harmless. Only
    // fall back to the derivation check when the offset cannot be determined,
    // because that check also treats a non-overlapping ptrtoint as an escape.
    llvm::SmallPtrSet<llvm::Value *, 16> seen;
    return pointerDerivesFromAlloca(value, &frame, seen);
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
        llvm::SmallPtrSet<llvm::Value *, 16> seen;
        if (pointerMayOverlapFrameSlot(load->getPointerOperand(), frame, offset,
                                       size, loadSize, layout, seen)) {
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
        if (call->getCalledFunction() != nullptr &&
            call->getCalledFunction()->getName() ==
                "notdec.register.native_frame.keep") {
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
  for (const llvm::Instruction &inst : llvm::instructions(function)) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call == nullptr) {
      continue;
    }
    llvm::Function *callee = call->getCalledFunction();
    if (callee != nullptr &&
        (callee->getName() == "__stack_chk_fail" ||
         callee->getName() == "__stack_chk_fail_local")) {
      return true;
    }
  }
  return false;
}

bool pointerHasDirectOverlapWithFrameSlot(
    llvm::Value *value, llvm::AllocaInst &frame, int64_t slotOffset,
    uint64_t slotSize, uint64_t accessSize, const llvm::DataLayout &layout,
    llvm::SmallPtrSetImpl<llvm::Value *> &visited) {
  if (value == nullptr) {
    return false;
  }
  value = value->stripPointerCasts();
  if (!visited.insert(value).second) {
    return false;
  }
  if (std::optional<std::pair<llvm::AllocaInst *, int64_t>> slot =
          nativeFrameConstantOffset(value, layout)) {
    if (slot->first != &frame) {
      return false;
    }
    return slotOffset < slot->second + static_cast<int64_t>(accessSize) &&
           slot->second < slotOffset + static_cast<int64_t>(slotSize);
  }
  if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
    if (phi->getNumIncomingValues() == 0) {
      return true;
    }
    for (llvm::Value *incoming : phi->incoming_values()) {
      if (pointerHasDirectOverlapWithFrameSlot(incoming, frame, slotOffset,
                                               slotSize, accessSize, layout,
                                               visited)) {
        return true;
      }
    }
    return false;
  }
  if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
    return pointerHasDirectOverlapWithFrameSlot(select->getTrueValue(), frame,
                                                slotOffset, slotSize, accessSize,
                                                layout, visited) ||
           pointerHasDirectOverlapWithFrameSlot(select->getFalseValue(), frame,
                                                slotOffset, slotSize, accessSize,
                                                layout, visited);
  }
  return false;
}

bool orphanCanarySlotHasDirectUseOrEscape(llvm::Function &function,
                                          llvm::AllocaInst &frame,
                                          int64_t offset, uint64_t size) {
  const llvm::DataLayout &layout = function.getParent()->getDataLayout();
  auto slotContainsAddress = [&](int64_t addressOffset) {
    return addressOffset >= offset &&
           addressOffset < offset + static_cast<int64_t>(size);
  };
  auto directSlot = [&](llvm::Value *value)
      -> std::optional<std::pair<llvm::AllocaInst *, int64_t>> {
    if (value == nullptr) {
      return std::nullopt;
    }
    if (value->getType()->isPointerTy()) {
      return nativeFrameConstantOffset(value, layout);
    }
    if (value->getType()->isIntegerTy()) {
      return nativeFrameIntegerConstantOffset(value, layout);
    }
    return std::nullopt;
  };
  for (llvm::BasicBlock &block : function) {
    for (llvm::Instruction &inst : block) {
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        if (load->use_empty()) {
          continue;
        }
        uint64_t loadSize =
            layout.getTypeStoreSize(load->getType()).getFixedValue();
        llvm::SmallPtrSet<llvm::Value *, 16> seen;
        if (pointerHasDirectOverlapWithFrameSlot(load->getPointerOperand(),
                                                 frame, offset, size, loadSize,
                                                 layout, seen)) {
          return true;
        }
        continue;
      }
      if (auto *toInt = llvm::dyn_cast<llvm::PtrToIntInst>(&inst)) {
        if (std::optional<std::pair<llvm::AllocaInst *, int64_t>> slot =
                nativeFrameConstantOffset(toInt->getPointerOperand(), layout)) {
          if (slot->first == &frame && slotContainsAddress(slot->second)) {
            return true;
          }
        }
        continue;
      }
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
        if (call->getCalledFunction() != nullptr &&
            call->getCalledFunction()->getName() ==
                "notdec.register.native_frame.keep") {
          continue;
        }
        for (llvm::Value *arg : call->args()) {
          if (std::optional<std::pair<llvm::AllocaInst *, int64_t>> slot =
                  directSlot(arg)) {
            if (slot->first == &frame && slotContainsAddress(slot->second)) {
              return true;
            }
          }
        }
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        if (store->getValueOperand()->getType()->isPointerTy()) {
          if (std::optional<std::pair<llvm::AllocaInst *, int64_t>> slot =
                  nativeFrameConstantOffset(store->getValueOperand(), layout)) {
            if (slot->first == &frame && slotContainsAddress(slot->second)) {
              return true;
            }
          }
        }
        continue;
      }
      if (auto *ret = llvm::dyn_cast<llvm::ReturnInst>(&inst)) {
        if (ret->getReturnValue() != nullptr &&
            ret->getReturnValue()->getType()->isPointerTy()) {
          if (std::optional<std::pair<llvm::AllocaInst *, int64_t>> slot =
                  nativeFrameConstantOffset(ret->getReturnValue(), layout)) {
            if (slot->first == &frame && slotContainsAddress(slot->second)) {
              return true;
            }
          }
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
    unsigned confirmedCanaryLoadCount) {
  llvm::Function *function = store.getFunction();
  if (function == nullptr) {
    return nullptr;
  }
  bool callsStackCheckFail = functionCallsStackCheckFail(*function);
  if (callsStackCheckFail) {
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
              !nativeFrameConstantOffset(otherStore->getPointerOperand(),
                                         layout)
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
  if (orphanCanarySlotHasDirectUseOrEscape(*function, frame, slotOffset, size)) {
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

// 序言已把 TLS canary 保存进 native 帧，但函数没有可识别的尾声检查
// （noreturn 截断、verror/abort 路径等），槽位也没有任何活跃读者。此类
// 保存和它的 TLS load 都是孤儿，可安全删除；仍被读取或经 ptrtoint/调用
// 取址的槽保持原样。
void eraseOrphanPrologueCanaryStores(
    llvm::Function &function, llvm::StringRef stackPointerRegister,
    NativeStackCanaryCleanupSummary &summary) {
  (void)summary;
  const llvm::DataLayout &layout = function.getParent()->getDataLayout();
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
      std::optional<std::pair<llvm::AllocaInst *, int64_t>> slot =
          nativeFrameConstantOffset(store->getPointerOperand(), layout);
      if (!slot) {
        continue;
      }
      uint64_t size = layout.getTypeStoreSize(store->getValueOperand()->getType())
                          .getFixedValue();
      if (size != 4 && size != 8) {
        continue;
      }
      if (orphanCanaryStoreIsSafe(*store, *slot->first, slot->second, size)) {
        storesToErase.emplace_back(store);
        erasedStore = true;
        continue;
      }
      if (!functionCallsStackCheckFail(function) && tlsLoad->hasOneUse() &&
          !orphanCanarySlotHasDirectUseOrEscape(function, *slot->first,
                                                slot->second, size)) {
        // Post-SSA shape: SSA already consumed the scratch-register store
        // and the xor zero-clear, so the TLS canary load feeds only this
        // frame store.  orphanCanaryStoreIsSafe may still bail out solely
        // because an unknown-offset frame pointer escapes to a call; that
        // alone must not pin the orphan.  A live load that may overlap the
        // slot (including through a dynamic/PHI address) is a real reader
        // and still blocks the erasure.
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
            llvm::SmallPtrSet<llvm::Value *, 16> seen;
            if (pointerMayOverlapFrameSlot(load->getPointerOperand(),
                                           *slot->first, slot->second, size,
                                           loadSize, layout, seen)) {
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
              stackPointerRegister, confirmedCanaryLoadCount)) {
        storesToErase.emplace_back(store);
        storesToErase.emplace_back(scratchRegStore);
        erasedStore = true;
      }
    }
    for (llvm::WeakTrackingVH &handle : storesToErase) {
      if (auto *storeToErase =
              llvm::dyn_cast_or_null<llvm::StoreInst>(handle)) {
        storeToErase->eraseFromParent();
      }
    }
    if (erasedStore) {
      eraseDeadLoadAndPointer(*tlsLoad);
    }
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
