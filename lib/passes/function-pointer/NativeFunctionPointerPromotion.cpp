#include "notdec-bin2llvm/passes/function-pointer/NativeFunctionPointerPromotion.h"

#include "notdec-bin2llvm/elf/NativeRelocationMetadata.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"

#include <map>
#include <optional>
#include <set>

namespace notdec::bin2llvm {
namespace {

constexpr unsigned MaxAddressChainDepth = 8;

std::optional<uint64_t> constantUint64(llvm::Value *value) {
  auto *constant = llvm::dyn_cast_or_null<llvm::ConstantInt>(value);
  if (constant == nullptr || constant->getBitWidth() > 64) {
    return std::nullopt;
  }
  return constant->getZExtValue();
}

std::optional<llvm::Function *>
functionFromPointerToIntConstant(llvm::Value *value) {
  auto *constant = llvm::dyn_cast_or_null<llvm::Constant>(value);
  if (constant == nullptr) {
    return std::nullopt;
  }
  auto *expression = llvm::dyn_cast<llvm::ConstantExpr>(constant);
  if (expression == nullptr ||
      expression->getOpcode() != llvm::Instruction::PtrToInt ||
      expression->getNumOperands() != 1) {
    return std::nullopt;
  }
  auto *function = llvm::dyn_cast<llvm::Function>(expression->getOperand(0));
  if (function == nullptr) {
    return std::nullopt;
  }
  return function;
}

std::optional<uint64_t> metadataOperandUint64(const llvm::MDOperand &operand) {
  auto *constant =
      llvm::dyn_cast_or_null<llvm::ConstantAsMetadata>(operand.get());
  if (constant == nullptr) {
    return std::nullopt;
  }
  auto *integer =
      llvm::dyn_cast_or_null<llvm::ConstantInt>(constant->getValue());
  if (integer == nullptr || integer->getBitWidth() > 64) {
    return std::nullopt;
  }
  return integer->getZExtValue();
}

// The metadata reader exposes only resolved Function pointers, but a RELRO
// GOT slot can name an external function that has no declaration in the
// module yet (for example a single-function lift snippet).  Keep the metadata
// target names available so such a declaration can be materialized lazily
// when a foldable load actually references it.
std::map<uint64_t, std::string> metadataFunctionNames(llvm::Module &module) {
  std::map<uint64_t, std::string> names;
  llvm::NamedMDNode *named =
      module.getNamedMetadata("notdec.relocation.function_pointer");
  if (named == nullptr) {
    return names;
  }
  for (const llvm::MDNode *node : named->operands()) {
    if (node == nullptr ||
        (node->getNumOperands() != 3 && node->getNumOperands() != 4)) {
      continue;
    }
    auto address = metadataOperandUint64(node->getOperand(0));
    auto width = metadataOperandUint64(node->getOperand(1));
    auto *name = llvm::dyn_cast<llvm::MDString>(node->getOperand(2).get());
    if (!address || !width || name == nullptr) {
      continue;
    }
    if (node->getNumOperands() == 4 &&
        !metadataOperandUint64(node->getOperand(3))) {
      continue;
    }
    names[*address] = name->getString().str();
  }
  return names;
}

// A constant anchor inside an integer address chain: the only constant leaf
// reachable through add/sub/or/xor/zext/sext wrappers, plus whether the chain
// also has dynamic input.
struct IntegerChain {
  std::optional<uint64_t> Constant;
  bool Dynamic = false;
};

IntegerChain analyzeIntegerChain(llvm::Value *value, unsigned depth) {
  IntegerChain result;
  if (value == nullptr || depth > MaxAddressChainDepth) {
    result.Dynamic = true;
    return result;
  }
  if (auto address = constantUint64(value)) {
    result.Constant = *address;
    return result;
  }
  auto *op = llvm::dyn_cast<llvm::Operator>(value);
  if (op == nullptr) {
    result.Dynamic = true;
    return result;
  }
  switch (op->getOpcode()) {
  case llvm::Instruction::Add:
  case llvm::Instruction::Sub:
  case llvm::Instruction::Or:
  case llvm::Instruction::Xor: {
    IntegerChain lhs = analyzeIntegerChain(op->getOperand(0), depth + 1);
    IntegerChain rhs = analyzeIntegerChain(op->getOperand(1), depth + 1);
    result.Dynamic = lhs.Dynamic || rhs.Dynamic;
    if (lhs.Constant && rhs.Constant) {
      switch (op->getOpcode()) {
      case llvm::Instruction::Add:
        result.Constant = *lhs.Constant + *rhs.Constant;
        break;
      case llvm::Instruction::Sub:
        result.Constant = *lhs.Constant - *rhs.Constant;
        break;
      default:
        result.Constant = *lhs.Constant | *rhs.Constant;
        break;
      }
    } else if (lhs.Constant) {
      result.Constant = lhs.Constant;
    } else if (rhs.Constant) {
      result.Constant = rhs.Constant;
    }
    return result;
  }
  case llvm::Instruction::ZExt:
  case llvm::Instruction::SExt:
  case llvm::Instruction::Trunc:
  case llvm::Instruction::PtrToInt:
    return analyzeIntegerChain(op->getOperand(0), depth + 1);
  default:
    result.Dynamic = true;
    return result;
  }
}

// An inttoptr-based pointer reduced to its constant anchor.  Only the common
// "constant slot address (+/- constant or dynamic offset)" shapes are
// recognized; anything else returns an invalid chain.
struct AddressChain {
  uint64_t Base = 0;
  bool Dynamic = false;
  bool Valid = false;
};

AddressChain analyzePointerChain(llvm::Value *pointer,
                                 const llvm::DataLayout &layout,
                                 unsigned depth) {
  AddressChain result;
  if (pointer == nullptr || depth > MaxAddressChainDepth) {
    return result;
  }
  pointer = pointer->stripPointerCasts();
  if (auto *gep = llvm::dyn_cast<llvm::GEPOperator>(pointer)) {
    AddressChain base =
        analyzePointerChain(gep->getPointerOperand(), layout, depth + 1);
    if (!base.Valid) {
      return result;
    }
    llvm::APInt accumulated(layout.getIndexSizeInBits(0), 0);
    if (gep->accumulateConstantOffset(layout, accumulated)) {
      base.Base += accumulated.getSExtValue();
    } else {
      base.Dynamic = true;
    }
    return base;
  }
  llvm::Value *integer = nullptr;
  if (auto *intToPtr = llvm::dyn_cast<llvm::IntToPtrInst>(pointer)) {
    integer = intToPtr->getOperand(0);
  } else if (auto *expression = llvm::dyn_cast<llvm::ConstantExpr>(pointer)) {
    if (expression->getOpcode() == llvm::Instruction::IntToPtr &&
        expression->getNumOperands() == 1) {
      integer = expression->getOperand(0);
    }
  } else if (auto *cast = llvm::dyn_cast<llvm::CastInst>(pointer)) {
    return analyzePointerChain(cast->getOperand(0), layout, depth + 1);
  }
  if (integer == nullptr) {
    return result;
  }
  IntegerChain chain = analyzeIntegerChain(integer, depth + 1);
  if (!chain.Constant) {
    return result;
  }
  result.Base = *chain.Constant;
  result.Dynamic = chain.Dynamic;
  result.Valid = true;
  return result;
}

struct SlotState {
  llvm::Function *Target = nullptr;
  std::string TargetName;
  std::set<llvm::Function *> Targets;
  bool UnknownWrite = false;
  bool Escaped = false;
  bool IsRelroImmutable = false;
};

// Collects the metadata slots, the visible writes to each slot, and whether a
// slot address escapes as a plain integer (a callee receiving the address can
// write it without this pass seeing the store).
class PromotionAnalysis {
public:
  explicit PromotionAnalysis(llvm::Module &module)
      : Layout(module.getDataLayout()) {
    std::map<uint64_t, std::string> names = metadataFunctionNames(module);
    for (const NativeFunctionPointerSlotInfo &slot :
         readNativeFunctionPointerMetadata(module)) {
      SlotState state;
      state.Target = slot.Target;
      state.IsRelroImmutable = slot.IsRelroImmutable;
      auto nameIt = names.find(slot.Address);
      if (nameIt != names.end()) {
        state.TargetName = nameIt->second;
      }
      if (slot.Target != nullptr) {
        state.Targets.insert(slot.Target);
      }
      Slots[slot.Address] = state;
    }
    if (Slots.empty()) {
      return;
    }
    scanModule(module);
  }

  bool empty() const { return Slots.empty(); }

  const SlotState *stateFor(uint64_t address) const {
    auto it = Slots.find(address);
    return it == Slots.end() ? nullptr : &it->second;
  }

  SlotState *mutableStateFor(uint64_t address) {
    auto it = Slots.find(address);
    return it == Slots.end() ? nullptr : &it->second;
  }

private:
  void scanModule(llvm::Module &module) {
    for (llvm::Function &function : module) {
      if (function.isDeclaration()) {
        continue;
      }
      for (llvm::Instruction &instruction : llvm::instructions(function)) {
        scanEscapes(instruction);
        if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
          scanStore(*store);
        }
      }
    }
    for (llvm::GlobalVariable &global : module.globals()) {
      if (global.hasInitializer()) {
        scanEscapesInConstant(global.getInitializer());
      }
    }
  }

  void scanEscapes(llvm::Instruction &instruction) {
    for (unsigned index = 0; index < instruction.getNumOperands(); ++index) {
      auto *constant =
          llvm::dyn_cast<llvm::ConstantInt>(instruction.getOperand(index));
      if (constant == nullptr || constant->getBitWidth() > 64) {
        continue;
      }
      auto slot = Slots.find(constant->getZExtValue());
      if (slot == Slots.end()) {
        continue;
      }
      // Converting the constant to a pointer is the read path, not an escape.
      if (auto *cast = llvm::dyn_cast<llvm::IntToPtrInst>(&instruction)) {
        if (cast->getOperand(0) == constant) {
          continue;
        }
      }
      slot->second.Escaped = true;
    }
  }

  void scanEscapesInConstant(llvm::Constant *constant, unsigned depth = 0) {
    if (constant == nullptr || depth > MaxAddressChainDepth) {
      return;
    }
    if (auto *integer = llvm::dyn_cast<llvm::ConstantInt>(constant)) {
      if (integer->getBitWidth() <= 64) {
        auto slot = Slots.find(integer->getZExtValue());
        if (slot != Slots.end()) {
          slot->second.Escaped = true;
        }
      }
      return;
    }
    for (const llvm::Use &operand : constant->operands()) {
      scanEscapesInConstant(llvm::dyn_cast<llvm::Constant>(operand.get()),
                            depth + 1);
    }
  }

  void scanStore(llvm::StoreInst &store) {
    AddressChain chain =
        analyzePointerChain(store.getPointerOperand(), Layout, 0);
    if (!chain.Valid) {
      return;
    }
    auto slot = Slots.find(chain.Base);
    if (slot == Slots.end()) {
      return;
    }
    if (chain.Dynamic) {
      // A dynamic offset from this base can land on the slot.
      slot->second.UnknownWrite = true;
      return;
    }
    auto function = functionFromPointerToIntConstant(store.getValueOperand());
    if (function && *function == slot->second.Target) {
      return;
    }
    if (function) {
      slot->second.Targets.insert(*function);
      return;
    }
    slot->second.UnknownWrite = true;
  }

  const llvm::DataLayout &Layout;
  std::map<uint64_t, SlotState> Slots;
};

// Trace a call target back to "load from a relocation slot".
std::optional<uint64_t> slotLoadedByCall(llvm::Value *value,
                                         const llvm::DataLayout &layout,
                                         unsigned depth = 0) {
  if (value == nullptr || depth > MaxAddressChainDepth) {
    return std::nullopt;
  }
  if (auto *load = llvm::dyn_cast<llvm::LoadInst>(value)) {
    AddressChain chain = analyzePointerChain(load->getPointerOperand(), layout,
                                             depth + 1);
    if (!chain.Valid || chain.Dynamic) {
      return std::nullopt;
    }
    return chain.Base;
  }
  if (auto *intToPtr = llvm::dyn_cast<llvm::IntToPtrInst>(value)) {
    return slotLoadedByCall(intToPtr->getOperand(0), layout, depth + 1);
  }
  if (auto *constant = llvm::dyn_cast<llvm::ConstantExpr>(value)) {
    if ((constant->getOpcode() == llvm::Instruction::IntToPtr ||
         constant->getOpcode() == llvm::Instruction::BitCast) &&
        constant->getNumOperands() == 1) {
      return slotLoadedByCall(constant->getOperand(0), layout, depth + 1);
    }
    return std::nullopt;
  }
  if (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
    return slotLoadedByCall(cast->getOperand(0), layout, depth + 1);
  }
  return std::nullopt;
}

void promoteCall(llvm::CallInst &oldCall, llvm::Function &target) {
  llvm::SmallVector<llvm::Value *, 8> arguments(oldCall.arg_begin(),
                                                oldCall.arg_end());
  llvm::IRBuilder<> builder(&oldCall);
  llvm::CallInst *newCall = builder.CreateCall(
      oldCall.getFunctionType(), &target, arguments, oldCall.getName());
  newCall->setCallingConv(oldCall.getCallingConv());
  newCall->setTailCallKind(oldCall.getTailCallKind());
  newCall->setAttributes(oldCall.getAttributes());
  newCall->copyMetadata(oldCall);
  newCall->setDebugLoc(oldCall.getDebugLoc());
  oldCall.replaceAllUsesWith(newCall);
  oldCall.eraseFromParent();
}

// A load that directly feeds an indirect call is still a sound constant to
// fold, but replacing it turns the call into a direct call to @target.  If
// @target is an external declaration whose signature differs from the call's
// own function type, skip the load fold to preserve the existing indirect
// external call typing invariants.
bool loadFeedsMismatchedExternalCallee(llvm::LoadInst &load,
                                       llvm::Function &target) {
  if (!target.isDeclaration()) {
    return false;
  }
  llvm::SmallVector<llvm::Value *, 8> worklist;
  std::set<llvm::Value *> visited;
  worklist.push_back(&load);
  while (!worklist.empty()) {
    llvm::Value *value = worklist.pop_back_val();
    if (!visited.insert(value).second) {
      continue;
    }
    for (llvm::Use &use : value->uses()) {
      llvm::User *user = use.getUser();
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(user)) {
        if (call->getCalledOperand() == value &&
            call->getFunctionType() != target.getFunctionType()) {
          return true;
        }
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::CastInst>(user)) {
        switch (cast->getOpcode()) {
        case llvm::Instruction::IntToPtr:
        case llvm::Instruction::BitCast:
        case llvm::Instruction::PtrToInt:
        case llvm::Instruction::Trunc:
        case llvm::Instruction::ZExt:
        case llvm::Instruction::SExt:
          worklist.push_back(cast);
          break;
        default:
          break;
        }
      }
    }
  }
  return false;
}

llvm::Function *getOrInsertDeclaration(llvm::Module &module,
                                       const std::string &name) {
  if (name.empty()) {
    return nullptr;
  }
  if (llvm::Function *existing = module.getFunction(name)) {
    return existing;
  }
  auto *functionType = llvm::FunctionType::get(
      llvm::Type::getVoidTy(module.getContext()), false);
  llvm::FunctionCallee callee = module.getOrInsertFunction(name, functionType);
  return llvm::dyn_cast_or_null<llvm::Function>(callee.getCallee());
}

} // namespace

NativeFunctionPointerPromotionSummary runNativeFunctionPointerPromotion(
    llvm::Module &module,
    const NativeFunctionPointerPromotionOptions &options) {
  (void)options;
  NativeFunctionPointerPromotionSummary summary;
  PromotionAnalysis analysis(module);
  if (analysis.empty()) {
    return summary;
  }

  // Collect first: promoteCall() erases the old call and would invalidate an
  // in-flight instruction iterator.
  std::vector<llvm::CallInst *> calls;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::Instruction &instruction : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallInst>(&instruction);
      if (call == nullptr || call->getCalledFunction() != nullptr ||
          call->isMustTailCall()) {
        continue;
      }
      ++summary.IndirectCallsSeen;
      calls.push_back(call);
    }
  }

  for (llvm::CallInst *call : calls) {
    auto address =
        slotLoadedByCall(call->getCalledOperand(), module.getDataLayout());
    if (!address) {
      continue;
    }
    const SlotState *state = analysis.stateFor(*address);
    // A RELRO slot is frozen read-only by the loader after relocation, so
    // an escaped address cannot be used to rewrite it: with no unknown
    // write and a single known target it still promotes directly. A
    // mutable escaped slot keeps the conservative rejection.
    if (state == nullptr || state->UnknownWrite ||
        state->Targets.size() != 1 ||
        (state->Escaped && !state->IsRelroImmutable)) {
      continue;
    }
    llvm::Function *target = *state->Targets.begin();
    if (target->isDeclaration()) {
      continue;
    }
    promoteCall(*call, *target);
    ++summary.IndirectCallsPromoted;
  }

  // A RELRO-frozen slot with a single known target always holds that target's
  // address at runtime.  Fold ordinary pointer-width loads from the exact
  // constant slot address into the symbol value, including external function
  // declarations (for example strcmp@GOT in a read-only .got).
  const llvm::DataLayout &layout = module.getDataLayout();
  const unsigned pointerBits = layout.getPointerSizeInBits(0);
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    std::vector<llvm::LoadInst *> loads;
    for (llvm::Instruction &instruction : llvm::instructions(function)) {
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
        loads.push_back(load);
      }
    }
    for (llvm::LoadInst *load : loads) {
      if (load->isVolatile() || load->isAtomic()) {
        continue;
      }
      if (load->getPointerAddressSpace() != 0) {
        continue;
      }
      llvm::Type *loadedType = load->getType();
      const bool isPointerLoad = loadedType->isPointerTy();
      if (isPointerLoad) {
        if (loadedType->getPointerAddressSpace() != 0) {
          continue;
        }
      } else if (!loadedType->isIntegerTy() ||
                 loadedType->getIntegerBitWidth() != pointerBits) {
        continue;
      }
      AddressChain chain = analyzePointerChain(load->getPointerOperand(),
                                               layout, 0);
      if (!chain.Valid || chain.Dynamic) {
        continue;
      }
      SlotState *state = analysis.mutableStateFor(chain.Base);
      if (state == nullptr || !state->IsRelroImmutable ||
          state->UnknownWrite) {
        continue;
      }
      if (state->Targets.size() > 1) {
        continue;
      }
      if (state->Target == nullptr && !state->TargetName.empty()) {
        llvm::Function *materialized =
            getOrInsertDeclaration(module, state->TargetName);
        if (materialized == nullptr) {
          continue;
        }
        state->Target = materialized;
        state->Targets.insert(materialized);
      }
      if (state->Targets.size() != 1) {
        continue;
      }
      llvm::Function *target = *state->Targets.begin();
      if (loadFeedsMismatchedExternalCallee(*load, *target)) {
        continue;
      }
      llvm::Constant *replacement = nullptr;
      if (isPointerLoad) {
        if (loadedType != target->getType()) {
          continue;
        }
        replacement = target;
      } else {
        replacement = llvm::ConstantExpr::getPtrToInt(target, loadedType);
      }
      load->replaceAllUsesWith(replacement);
      load->eraseFromParent();
      ++summary.RelroLoadsFolded;
    }
  }

  for (const NativeFunctionPointerSlotInfo &slot :
       readNativeFunctionPointerMetadata(module)) {
    const SlotState *state = analysis.stateFor(slot.Address);
    if (state == nullptr) {
      continue;
    }
    if (state->UnknownWrite) {
      ++summary.SlotsWithUnknownWrites;
    } else if (state->IsRelroImmutable && !state->UnknownWrite &&
               state->Targets.size() == 1) {
      ++summary.SlotsWithKnownSingleTarget;
    } else if (state->Escaped) {
      ++summary.SlotsWithEscapedAddress;
    } else if (state->Targets.size() > 1) {
      ++summary.SlotsWithMultipleTargets;
    } else if (state->Targets.size() == 1) {
      ++summary.SlotsWithKnownSingleTarget;
    }
  }
  return summary;
}

} // namespace notdec::bin2llvm
