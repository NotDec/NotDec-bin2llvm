#include "notdec-bin2llvm/passes/stack/NativeStackAddress.h"

#include "notdec-bin2llvm/passes/stack/NativeFrameUtils.h"

#include "llvm/ADT/PostOrderIterator.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"

#include <algorithm>
#include <functional>
#include <limits>
#include <optional>

namespace notdec::bin2llvm {
namespace {

std::optional<llvm::StringRef> metadataField(const llvm::MDNode *node,
                                             llvm::StringRef key) {
  if (node == nullptr) {
    return std::nullopt;
  }
  std::string prefix = (key + "=").str();
  for (const llvm::MDOperand &operand : node->operands()) {
    auto *text = llvm::dyn_cast_or_null<llvm::MDString>(operand.get());
    if (text == nullptr) {
      continue;
    }
    llvm::StringRef value = text->getString();
    if (value.starts_with(prefix)) {
      return value.drop_front(prefix.size());
    }
  }
  return std::nullopt;
}

llvm::StringRef nativeRegisterName(const llvm::GlobalVariable &global) {
  if (std::optional<llvm::StringRef> name =
          metadataField(global.getMetadata("notdec.register"), "name");
      name && !name->empty()) {
    return *name;
  }
  return global.getName();
}

bool isStackAlignmentMask(llvm::Value *value) {
  auto *constant = llvm::dyn_cast<llvm::ConstantInt>(value);
  if (constant == nullptr || constant->getBitWidth() > 64) {
    return false;
  }
  int64_t mask = constant->getSExtValue();
  if (mask >= -1) {
    return false;
  }
  // Do not negate INT64_MIN as a signed value.  The bit pattern is still a
  // valid power-of-two alignment mask, and unsigned subtraction gives its
  // magnitude without overflow.
  uint64_t magnitude = 0 - static_cast<uint64_t>(mask);
  return llvm::isPowerOf2_64(magnitude);
}

std::optional<int64_t> signedConstantValue(llvm::Value *value) {
  auto *constant = llvm::dyn_cast<llvm::ConstantInt>(value);
  if (constant == nullptr || constant->getBitWidth() > 64) {
    return std::nullopt;
  }
  return constant->getSExtValue();
}

std::optional<int64_t> subtractionOffset(int64_t offset) {
  if (offset == std::numeric_limits<int64_t>::min()) {
    return std::nullopt;
  }
  return -offset;
}

} // namespace

std::optional<NativeStackAddress>
nativeStackAddressWithOffset(NativeStackAddress address, int64_t offset) {
  if ((offset > 0 &&
       address.Offset > std::numeric_limits<int64_t>::max() - offset) ||
      (offset < 0 &&
       address.Offset < std::numeric_limits<int64_t>::min() - offset)) {
    return std::nullopt;
  }
  address.Offset += offset;
  return address;
}

llvm::GlobalVariable *findNativeStackPointerGlobal(llvm::Module &module,
                                                   llvm::StringRef name) {
  llvm::GlobalVariable *result = nullptr;
  for (llvm::GlobalVariable &global : module.globals()) {
    if (nativeRegisterName(global) != name) {
      continue;
    }
    if (result != nullptr && result != &global) {
      return nullptr;
    }
    result = &global;
  }
  return result;
}

NativeStackAddressAnalysis::NativeStackAddressAnalysis(
    llvm::Function &function, llvm::GlobalVariable *stackPointer,
    llvm::StringRef stackPointerName)
    : Function(function), StackPointer(stackPointer),
      StackPointerName(stackPointerName) {
  llvm::StringRef framePointerName;
  if (StackPointerName == "RSP") {
    framePointerName = "RBP";
  } else if (StackPointerName == "ESP") {
    framePointerName = "EBP";
  } else if (StackPointerName == "sp") {
    framePointerName = "x29";
  }
  if (!framePointerName.empty() && Function.getParent() != nullptr) {
    FramePointer =
        findNativeStackPointerGlobal(*Function.getParent(), framePointerName);
  }
  build();
}

std::optional<NativeStackAddress>
NativeStackAddressAnalysis::stackPointerBefore(
    const llvm::Instruction &instruction) const {
  auto found = Before.find(&instruction);
  if (found == Before.end() || !found->second.Reachable) {
    return std::nullopt;
  }
  return found->second.Address;
}

std::optional<NativeStackAddress>
NativeStackAddressAnalysis::framePointerBefore(
    const llvm::Instruction &instruction) const {
  auto found = Before.find(&instruction);
  if (found == Before.end() || !found->second.Reachable) {
    return std::nullopt;
  }
  return found->second.FramePointerAddress;
}

std::optional<NativeStackAddress>
NativeStackAddressAnalysis::addressForPointer(llvm::Value *pointer) const {
  if (pointer == nullptr) {
    return std::nullopt;
  }
  if (std::optional<NativeStackAddress> frame =
          addressForNativeFramePointer(pointer)) {
    return frame;
  }
  pointer = pointer->stripPointerCasts();
  auto *intToPtr = llvm::dyn_cast<llvm::IntToPtrInst>(pointer);
  return intToPtr == nullptr ? std::nullopt
                             : addressForInteger(intToPtr->getOperand(0));
}

std::optional<NativeStackAddress>
NativeStackAddressAnalysis::addressForIntegerValue(llvm::Value *value) const {
  return value == nullptr ? std::nullopt : addressForInteger(value);
}

void NativeStackAddressAnalysis::build() {
  if (StackPointer == nullptr || Function.empty()) {
    return;
  }

  llvm::SmallVector<llvm::BasicBlock *, 32> order;
  order.reserve(Function.size());
  for (llvm::BasicBlock *block :
       llvm::ReversePostOrderTraversal<llvm::Function *>(&Function)) {
    order.push_back(block);
  }
  if (order.empty()) {
    return;
  }

  // RPO worklist: only record the states that transfer() can actually observe
  // (stack-pointer loads), and only revisit successors whose block-out fact
  // changed. This avoids rebuilding a red-black tree for every instruction on
  // every iteration while preserving the converged facts.
  llvm::SmallVector<llvm::BasicBlock *, 32> worklist;
  llvm::SmallPtrSet<llvm::BasicBlock *, 32> queued;
  auto enqueue = [&](llvm::BasicBlock *block) {
    if (queued.insert(block).second) {
      worklist.push_back(block);
    }
  };
  enqueue(&Function.getEntryBlock());

  const size_t maxVisits = std::max<size_t>(1024, Function.size() * 16);
  size_t visits = 0;
  for (size_t head = 0; head < worklist.size() && visits < maxVisits;
       ++head) {
    llvm::BasicBlock *block = worklist[head];
    queued.erase(block);
    ++visits;
    StackPointerState state = blockEntryState(*block);
    for (llvm::Instruction &instruction : *block) {
      if (isStackPointerLoad(instruction) ||
          isFramePointerLoad(instruction)) {
        Before[&instruction] = state;
      }
      transfer(instruction, state);
    }
    auto found = BlockOut.find(block);
    if (found == BlockOut.end() || found->second != state) {
      BlockOut[block] = state;
      for (llvm::BasicBlock *successor : llvm::successors(block)) {
        enqueue(successor);
      }
    }
  }

  // Refill per-instruction states once after predecessor facts converged. RPO
  // order guarantees a dominating block's stack-pointer loads are already in
  // Before when a later block's transfer consults them.
  size_t instructionCount = 0;
  for (const llvm::BasicBlock &block : Function) {
    instructionCount += block.size();
  }
  Before.clear();
  Before.reserve(static_cast<unsigned>(instructionCount));
  llvm::SmallPtrSet<llvm::BasicBlock *, 32> filled;
  for (llvm::BasicBlock *block : order) {
    filled.insert(block);
    StackPointerState state = blockEntryState(*block);
    for (llvm::Instruction &instruction : *block) {
      Before[&instruction] = state;
      transfer(instruction, state);
    }
  }
  // RPO omits unreachable blocks; fill them too so every instruction has an
  // explicit (unreachable) fact, matching the old full-function refill.
  for (llvm::BasicBlock &block : Function) {
    if (filled.count(&block) != 0) {
      continue;
    }
    StackPointerState state = blockEntryState(block);
    for (llvm::Instruction &instruction : block) {
      Before[&instruction] = state;
      transfer(instruction, state);
    }
  }
}

NativeStackAddressAnalysis::StackPointerState
NativeStackAddressAnalysis::blockEntryState(
    const llvm::BasicBlock &block) const {
  if (&block == &Function.getEntryBlock()) {
    return {true, NativeStackAddress{}, std::nullopt};
  }

  StackPointerState result;
  bool sawPredecessor = false;
  for (const llvm::BasicBlock *predecessor : llvm::predecessors(&block)) {
    auto found = BlockOut.find(predecessor);
    if (found == BlockOut.end() || !found->second.Reachable) {
      continue;
    }
    if (!sawPredecessor) {
      result = found->second;
      sawPredecessor = true;
      continue;
    }
    result.Reachable = true;
    if (result.Address != found->second.Address) {
      result.Address = std::nullopt;
    }
    if (result.FramePointerAddress != found->second.FramePointerAddress) {
      result.FramePointerAddress = std::nullopt;
    }
  }
  return result;
}

void NativeStackAddressAnalysis::transfer(const llvm::Instruction &instruction,
                                          StackPointerState &state) const {
  if (!state.Reachable) {
    return;
  }
  if (isStackPointerStore(instruction)) {
    const auto &store = llvm::cast<llvm::StoreInst>(instruction);
    state.Address =
        addressForInteger(const_cast<llvm::Value *>(store.getValueOperand()));
  }
  if (isFramePointerStore(instruction)) {
    const auto &store = llvm::cast<llvm::StoreInst>(instruction);
    state.FramePointerAddress =
        addressForInteger(const_cast<llvm::Value *>(store.getValueOperand()));
  }
  // Soundness guard: a partial_write to @RSP/@RBP redefines only the bits it
  // writes, so neither coordinate can be shown to still denote the old stack
  // address. Drop the affected coordinate instead of carrying a stale one.
  if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
    const llvm::Function *callee = call->getCalledFunction();
    if (callee != nullptr &&
        callee->getName().starts_with("notdec.partial_write.")) {
      llvm::Value *target =
          call->arg_size() > 0
              ? call->getArgOperand(0)->stripPointerCasts()
              : nullptr;
      if (StackPointer != nullptr && target == StackPointer) {
        state.Address = std::nullopt;
      }
      if (FramePointer != nullptr && target == FramePointer) {
        state.FramePointerAddress = std::nullopt;
      }
    }
  }
}

bool NativeStackAddressAnalysis::isStackPointerLoad(
    const llvm::Value &value) const {
  auto *load = llvm::dyn_cast<llvm::LoadInst>(&value);
  return load != nullptr && StackPointer != nullptr &&
         load->getType() == StackPointer->getValueType() &&
         load->getPointerOperand()->stripPointerCasts() == StackPointer;
}

bool NativeStackAddressAnalysis::isStackPointerStore(
    const llvm::Instruction &instruction) const {
  auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
  return store != nullptr && StackPointer != nullptr &&
         store->getValueOperand()->getType() == StackPointer->getValueType() &&
         store->getPointerOperand()->stripPointerCasts() == StackPointer;
}

bool NativeStackAddressAnalysis::isFramePointerLoad(
    const llvm::Value &value) const {
  auto *load = llvm::dyn_cast<llvm::LoadInst>(&value);
  return load != nullptr && FramePointer != nullptr &&
         load->getType() == FramePointer->getValueType() &&
         load->getPointerOperand()->stripPointerCasts() == FramePointer;
}

bool NativeStackAddressAnalysis::isFramePointerStore(
    const llvm::Instruction &instruction) const {
  auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
  return store != nullptr && FramePointer != nullptr &&
         store->getValueOperand()->getType() == FramePointer->getValueType() &&
         store->getPointerOperand()->stripPointerCasts() == FramePointer;
}

bool NativeStackAddressAnalysis::isSummaryStackPointerValue(
    const llvm::Value &value) const {
  auto *instruction = llvm::dyn_cast<llvm::Instruction>(&value);
  if (instruction == nullptr || StackPointerName.empty()) {
    return false;
  }
  if (std::optional<llvm::StringRef> name = metadataField(
          instruction->getMetadata("notdec.register.summary_ssa.phi"), "name");
      name && *name == StackPointerName) {
    return true;
  }
  std::string prefix = StackPointerName.str() + ".range_summary_ssa";
  return value.hasName() && value.getName().starts_with(prefix);
}

std::optional<NativeStackAddress>
NativeStackAddressAnalysis::addressForInteger(llvm::Value *value) const {
  // `visiting` is the active recursion stack (cycle detection); `memo` caches
  // already-resolved DAG nodes so shared operands / diamond PHIs are resolved
  // once instead of exponentially.  Results that depend on an active-cycle hit
  // or on exhausting the step budget are never written into `memo`.
  llvm::SmallPtrSet<llvm::Value *, 16> visiting;
  llvm::SmallDenseMap<llvm::Value *, std::optional<NativeStackAddress>, 16>
      memo;
  constexpr size_t MaxVisitSteps = 256;
  size_t steps = 0;
  struct VisitResult {
    std::optional<NativeStackAddress> Address;
    bool Cacheable = true;
  };
  struct VisitingGuard {
    llvm::SmallPtrSet<llvm::Value *, 16> &Visiting;
    llvm::Value *Value;
    ~VisitingGuard() { Visiting.erase(Value); }
  };
  std::function<VisitResult(llvm::Value *)> visit =
      [&](llvm::Value *candidate) -> VisitResult {
    if (candidate == nullptr) {
      return {std::nullopt, true};
    }
    candidate = candidate->stripPointerCasts();
    if (auto cached = memo.find(candidate); cached != memo.end()) {
      return {cached->second, true};
    }
    if (++steps > MaxVisitSteps) {
      return {std::nullopt, false};
    }
    if (!visiting.insert(candidate).second) {
      return {std::nullopt, false};
    }
    VisitingGuard guard{visiting, candidate};
    bool cacheable = true;
    auto finish =
        [&](std::optional<NativeStackAddress> address) -> VisitResult {
      if (cacheable) {
        memo[candidate] = address;
      }
      return {address, cacheable};
    };
    auto descend = [&](llvm::Value *child) -> VisitResult {
      VisitResult result = visit(child);
      if (!result.Cacheable) {
        cacheable = false;
      }
      return result;
    };
    if (isStackPointerLoad(*candidate)) {
      auto *load = llvm::cast<llvm::LoadInst>(candidate);
      return finish(stackPointerBefore(*load));
    }
    if (isFramePointerLoad(*candidate)) {
      auto *load = llvm::cast<llvm::LoadInst>(candidate);
      return finish(framePointerBefore(*load));
    }
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(candidate)) {
      // A PHI (including a summary-SSA RSP PHI) resolves to the exact stack
      // address only when at least one non-self incoming edge exists and every
      // non-self edge resolves to the exact same NativeStackAddress.  Direct
      // self-loops are ignored; cross-node PHI cycles fail conservatively.
      std::optional<NativeStackAddress> unified;
      bool hasConcreteIncoming = false;
      bool failed = false;
      for (llvm::Value *incoming : phi->incoming_values()) {
        if (incoming == phi) {
          continue;
        }
        if (incoming == nullptr || llvm::isa<llvm::UndefValue>(incoming) ||
            llvm::isa<llvm::PoisonValue>(incoming)) {
          failed = true;
          break;
        }
        VisitResult edge = descend(incoming);
        if (!edge.Address || edge.Address->Base == phi) {
          failed = true;
          break;
        }
        if (!hasConcreteIncoming) {
          unified = edge.Address;
          hasConcreteIncoming = true;
          continue;
        }
        if (*unified != *edge.Address) {
          failed = true;
          break;
        }
      }
      if (!failed && hasConcreteIncoming) {
        return finish(*unified);
      }
      if (isSummaryStackPointerValue(*phi)) {
        return finish(NativeStackAddress{
            NativeStackAddressKind::RelativeStackPointer, phi, 0});
      }
      return finish(std::nullopt);
    }
    if (isSummaryStackPointerValue(*candidate)) {
      return finish(NativeStackAddress{
          NativeStackAddressKind::RelativeStackPointer, candidate, 0});
    }
    if (auto *ptrToInt = llvm::dyn_cast<llvm::PtrToIntInst>(candidate)) {
      if (std::optional<NativeStackAddress> frame =
              addressForNativeFramePointer(ptrToInt->getPointerOperand())) {
        return finish(frame);
      }
    }
    auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(candidate);
    if (binary == nullptr) {
      return finish(std::nullopt);
    }
    if (binary->getOpcode() == llvm::Instruction::And) {
      llvm::Value *stackOperand = nullptr;
      if (isStackAlignmentMask(binary->getOperand(1))) {
        stackOperand = binary->getOperand(0);
      } else if (isStackAlignmentMask(binary->getOperand(0))) {
        stackOperand = binary->getOperand(1);
      }
      if (stackOperand != nullptr) {
        VisitResult base = descend(stackOperand);
        if (base.Address &&
            base.Address->Kind != NativeStackAddressKind::NativeFrame) {
          return finish(NativeStackAddress{
              NativeStackAddressKind::RelativeStackPointer, binary, 0});
        }
      }
      return finish(std::nullopt);
    }
    if (binary->getOpcode() != llvm::Instruction::Add &&
        binary->getOpcode() != llvm::Instruction::Sub) {
      return finish(std::nullopt);
    }
    VisitResult base = descend(binary->getOperand(0));
    if (base.Address) {
      if (std::optional<int64_t> offset =
              signedConstantValue(binary->getOperand(1))) {
        std::optional<int64_t> delta =
            binary->getOpcode() == llvm::Instruction::Sub
                ? subtractionOffset(*offset)
                : std::optional<int64_t>(*offset);
        if (!delta) {
          return finish(std::nullopt);
        }
        return finish(nativeStackAddressWithOffset(*base.Address, *delta));
      }
    }
    if (binary->getOpcode() == llvm::Instruction::Add) {
      base = descend(binary->getOperand(1));
      if (base.Address) {
        if (std::optional<int64_t> offset =
                signedConstantValue(binary->getOperand(0))) {
          return finish(
              nativeStackAddressWithOffset(*base.Address, *offset));
        }
      }
    }
    return finish(std::nullopt);
  };
  return visit(value).Address;
}

std::optional<NativeStackAddress>
NativeStackAddressAnalysis::addressForNativeFramePointer(
    llvm::Value *value) const {
  llvm::Module *module = Function.getParent();
  if (module == nullptr) {
    return std::nullopt;
  }
  auto resolved = resolveNativeFrameConstantOffset(
      value, module->getDataLayout(), /*includeAligned=*/true,
      /*includeShadow=*/true);
  if (!resolved) {
    return std::nullopt;
  }
  return NativeStackAddress{NativeStackAddressKind::NativeFrame,
                            resolved->first, resolved->second};
}

} // namespace notdec::bin2llvm
