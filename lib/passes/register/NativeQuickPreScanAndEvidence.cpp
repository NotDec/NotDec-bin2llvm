#include "RegisterEliminationInternal.h"

#include "notdec-bin2llvm/intrinsics/NativeRegisterBoundary.h"

#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Module.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace notdec::bin2llvm {

// Sound, read-only peel of the lossless bit-reassembly tree emitted by the
// pre-InstCombine local register SSA builder when a value is split into bit
// ranges and rebuilt before use:
//   `or (shl (zext (trunc (lshr x, k)) to iW) to iWidth, k),
//       (zext (trunc x to iW0) to iWidth)`
// including nested `or` trees and `and x, mask` leaf forms.  Every leaf must
// describe a disjoint contiguous bit segment of the same width-wide source and
// the union must cover all bits.  Any missing, overlapping, non-contiguous
// (`and` with holes), `ashr`, or mixed-source leaf returns nullptr.
const llvm::Value *peelLosslessBitReassembly(const llvm::Value *value) {
  if (value == nullptr) {
    return nullptr;
  }
  auto *integerType = llvm::dyn_cast<llvm::IntegerType>(value->getType());
  if (integerType == nullptr) {
    return nullptr;
  }
  const unsigned width = integerType->getBitWidth();
  // Cover every x86-64/AArch64 GPR and ZMM vector register while blocking
  // unbounded APInt allocation on absurd integer widths such as i1024 or
  // i1000000.
  constexpr unsigned MaxBitWidth = 512;
  if (width < 2 || width > MaxBitWidth) {
    return nullptr;
  }

  constexpr unsigned MaxTreeNodes = 16;
  llvm::SmallVector<const llvm::Value *, MaxTreeNodes> leaves;
  llvm::SmallVector<const llvm::Value *, MaxTreeNodes> worklist{value};
  llvm::SmallPtrSet<const llvm::Value *, MaxTreeNodes> seenOrs;
  unsigned visitedNodes = 0;
  while (!worklist.empty()) {
    const llvm::Value *node = worklist.pop_back_val();
    if (node == nullptr || ++visitedNodes > MaxTreeNodes ||
        node->getType() != value->getType()) {
      return nullptr;
    }
    const auto *op = llvm::dyn_cast<llvm::Operator>(node);
    if (op != nullptr && op->getOpcode() == llvm::Instruction::Or &&
        op->getNumOperands() == 2) {
      if (!seenOrs.insert(node).second) {
        return nullptr;
      }
      worklist.push_back(op->getOperand(0));
      worklist.push_back(op->getOperand(1));
      continue;
    }
    leaves.push_back(node);
  }
  if (leaves.size() < 2) {
    return nullptr;
  }

  auto readShiftAmount = [&](const llvm::Value *operand,
                             unsigned &out) -> bool {
    const auto *constant =
        llvm::dyn_cast_or_null<llvm::ConstantInt>(operand);
    if (constant == nullptr) {
      return false;
    }
    const llvm::APInt &amount = constant->getValue();
    if (amount.isNegative() || amount.getActiveBits() > 32) {
      return false;
    }
    const uint64_t raw = amount.getZExtValue();
    if (raw >= width) {
      return false;
    }
    out = static_cast<unsigned>(raw);
    return true;
  };

  const llvm::Value *source = nullptr;
  llvm::APInt covered(width, 0);
  for (const llvm::Value *leaf : leaves) {
    const auto *op = llvm::dyn_cast<llvm::Operator>(leaf);
    if (op == nullptr) {
      return nullptr;
    }
    const llvm::Value *leafSource = nullptr;
    unsigned segOffset = 0;
    unsigned segWidth = 0;

    switch (op->getOpcode()) {
    case llvm::Instruction::And: {
      if (op->getNumOperands() != 2) {
        return nullptr;
      }
      const llvm::Value *constantOperand =
          llvm::isa<llvm::ConstantInt>(op->getOperand(1))
              ? op->getOperand(1)
              : (llvm::isa<llvm::ConstantInt>(op->getOperand(0))
                     ? op->getOperand(0)
                     : nullptr);
      if (constantOperand == nullptr) {
        return nullptr;
      }
      const llvm::Value *dataOperand =
          op->getOperand(0) == constantOperand ? op->getOperand(1)
                                               : op->getOperand(0);
      if (dataOperand == nullptr ||
          dataOperand->getType() != value->getType()) {
        return nullptr;
      }
      const auto *mask = llvm::dyn_cast<llvm::ConstantInt>(constantOperand);
      if (mask == nullptr || mask->getBitWidth() != width) {
        return nullptr;
      }
      const llvm::APInt &maskBits = mask->getValue();
      if (maskBits.isZero()) {
        return nullptr;
      }
      const unsigned lo = maskBits.countTrailingZeros();
      const unsigned hi = width - maskBits.countLeadingZeros();
      if (lo >= hi || hi > width ||
          maskBits != llvm::APInt::getBitsSet(width, lo, hi)) {
        return nullptr;
      }
      leafSource = dataOperand;
      segOffset = lo;
      segWidth = hi - lo;
      break;
    }
    case llvm::Instruction::ZExt: {
      if (op->getNumOperands() != 1 ||
          op->getType() != value->getType()) {
        return nullptr;
      }
      const auto *trunc =
          llvm::dyn_cast_or_null<llvm::Operator>(op->getOperand(0));
      if (trunc == nullptr ||
          trunc->getOpcode() != llvm::Instruction::Trunc ||
          trunc->getNumOperands() != 1 ||
          !trunc->getType()->isIntegerTy() ||
          trunc->getOperand(0) == nullptr ||
          trunc->getOperand(0)->getType() != value->getType()) {
        return nullptr;
      }
      const unsigned lowWidth = trunc->getType()->getIntegerBitWidth();
      if (lowWidth == 0 || lowWidth >= width) {
        return nullptr;
      }
      leafSource = trunc->getOperand(0);
      segOffset = 0;
      segWidth = lowWidth;
      break;
    }
    case llvm::Instruction::Shl: {
      if (op->getNumOperands() != 2 ||
          op->getType() != value->getType()) {
        return nullptr;
      }
      unsigned shiftAmount = 0;
      if (!readShiftAmount(op->getOperand(1), shiftAmount) ||
          shiftAmount == 0) {
        return nullptr;
      }
      const llvm::Value *shifted = op->getOperand(0);
      if (shifted == nullptr ||
          shifted->getType() != value->getType()) {
        return nullptr;
      }
      const auto *shiftedOp = llvm::dyn_cast<llvm::Operator>(shifted);
      if (shiftedOp == nullptr) {
        return nullptr;
      }
      if (shiftedOp->getOpcode() == llvm::Instruction::LShr &&
          shiftedOp->getNumOperands() == 2) {
        // Top segment with both truncation and re-extension elided:
        // `shl (lshr src, k), k` gives bits [k, width) of `src`.
        unsigned innerShift = 0;
        if (!readShiftAmount(shiftedOp->getOperand(1), innerShift) ||
            innerShift != shiftAmount ||
            shiftedOp->getOperand(0) == nullptr ||
            shiftedOp->getOperand(0)->getType() != value->getType()) {
          return nullptr;
        }
        leafSource = shiftedOp->getOperand(0);
        segOffset = shiftAmount;
        segWidth = width - shiftAmount;
        break;
      }
      if (shiftedOp->getOpcode() != llvm::Instruction::ZExt ||
          shiftedOp->getNumOperands() != 1) {
        return nullptr;
      }
      const llvm::Value *inner = shiftedOp->getOperand(0);
      const auto *innerOp = llvm::dyn_cast_or_null<llvm::Operator>(inner);
      if (innerOp == nullptr ||
          innerOp->getOpcode() != llvm::Instruction::Trunc ||
          innerOp->getNumOperands() != 1 ||
          !innerOp->getType()->isIntegerTy()) {
        return nullptr;
      }
      const unsigned innerWidth = innerOp->getType()->getIntegerBitWidth();
      if (innerWidth == 0 || innerWidth >= width ||
          shiftAmount > width - innerWidth) {
        return nullptr;
      }
      const auto *lshr =
          llvm::dyn_cast_or_null<llvm::Operator>(innerOp->getOperand(0));
      if (lshr == nullptr ||
          lshr->getOpcode() != llvm::Instruction::LShr ||
          lshr->getNumOperands() != 2 ||
          lshr->getType() != value->getType() ||
          lshr->getOperand(0) == nullptr ||
          lshr->getOperand(0)->getType() != value->getType()) {
        return nullptr;
      }
      unsigned lshrAmount = 0;
      if (!readShiftAmount(lshr->getOperand(1), lshrAmount) ||
          lshrAmount != shiftAmount) {
        return nullptr;
      }
      leafSource = lshr->getOperand(0);
      segOffset = shiftAmount;
      segWidth = innerWidth;
      break;
    }
    default:
      return nullptr;
    }

    if (leafSource == nullptr ||
        leafSource->getType() != value->getType() ||
        segWidth == 0 || segOffset >= width ||
        segWidth > width - segOffset) {
      return nullptr;
    }
    if (source == nullptr) {
      source = leafSource;
    } else if (source != leafSource) {
      return nullptr;
    }
    const llvm::APInt segment =
        llvm::APInt::getBitsSet(width, segOffset, segOffset + segWidth);
    if (!(covered & segment).isZero()) {
      return nullptr;
    }
    covered |= segment;
  }
  if (source == nullptr || source == value || !covered.isAllOnes()) {
    return nullptr;
  }
  return source;
}

namespace {

unsigned registerWidthOf(const RegisterUnit &unit) {
  llvm::Type *type =
      unit.Global == nullptr ? nullptr : unit.Global->getValueType();
  if (auto *integer = llvm::dyn_cast_or_null<llvm::IntegerType>(type)) {
    return integer->getBitWidth();
  }
  if (type != nullptr && type->isSized()) {
    return static_cast<unsigned>(type->getScalarSizeInBits());
  }
  return static_cast<unsigned>(unit.Size * 8);
}

llvm::APInt zeroMask(unsigned width) {
  return width == 0 ? llvm::APInt() : llvm::APInt(width, 0);
}

llvm::APInt allOnesMask(unsigned width) {
  return width == 0 ? llvm::APInt() : llvm::APInt::getAllOnes(width);
}

bool isConstantNativeFramePointer(llvm::Value *pointer, unsigned depth = 0) {
  if (pointer == nullptr || depth > 32) {
    return false;
  }
  pointer = pointer->stripPointerCasts();
  if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(pointer)) {
    return alloca->hasName() &&
           alloca->getName().starts_with("notdec_stack.native");
  }
  if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(pointer)) {
    for (llvm::Value *index : gep->indices()) {
      if (!llvm::isa<llvm::ConstantInt>(index)) {
        return false;
      }
    }
    return isConstantNativeFramePointer(gep->getPointerOperand(), depth + 1);
  }
  return false;
}

bool readValueOnlySavedToNativeFrame(llvm::Value *value) {
  if (value == nullptr) {
    return false;
  }
  for (llvm::User *user : value->users()) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(user);
    if (store == nullptr || store->getValueOperand() != value ||
        !isConstantNativeFramePointer(store->getPointerOperand())) {
      return false;
    }
  }
  return true;
}

// ---------------------------------------------------------------------------
// Quick coarse-grained function-level Mod/Ref pre-scan.
// ---------------------------------------------------------------------------

struct QuickPreScanState {
  llvm::BitVector Mod;
  llvm::BitVector Ref;
  std::vector<llvm::Function *> Callees;
  bool HasReturn = false;
};

// ---------------------------------------------------------------------------
// Local SSA boundary graph helpers.
// ---------------------------------------------------------------------------

struct LocalBoundaryIndex {
  struct EntryUseSummary {
    bool HasOtherEntryUse = false;
    unsigned DistinctKnownFixedCallInOwners = 0;
    const llvm::CallBase *SingleKnownFixedCallInOwner = nullptr;
  };

  llvm::Function *Function = nullptr;
  std::map<llvm::GlobalVariable *, std::vector<llvm::CallInst *>> Entries;
  std::map<llvm::GlobalVariable *, EntryUseSummary> EntryUseSummaries;
  std::map<const llvm::CallBase *, llvm::CallBase *> CallInOwner;
  std::map<const llvm::CallBase *, llvm::CallBase *> CallOutOwner;
  std::map<const llvm::CallBase *,
           std::vector<std::pair<llvm::CallBase *,
                                 NativeRegisterBoundaryInfo>>>
      CallInsByOwner;
};

bool isNonBoundaryRealCall(llvm::CallBase &call) {
  if (parseNativeRegisterBoundary(call).has_value()) {
    return false;
  }
  if (parseNativeRegisterPartialRead(call).has_value() ||
      parseNativeRegisterPartialWrite(call).has_value()) {
    return false;
  }
  if (isNotDecRegisterHelperCall(call)) {
    return false;
  }
  llvm::Function *callee = call.getCalledFunction();
  return callee == nullptr || !callee->isIntrinsic();
}

llvm::CallBase *resolveLocalBoundaryOwner(
    llvm::Function &function, llvm::CallBase &node,
    const NativeRegisterBoundaryInfo &info,
    const std::map<uint64_t, std::vector<llvm::CallBase *>> &callsById) {
  (void)function;
  llvm::BasicBlock *nodeBlock = node.getParent();
  if (info.CallsiteId != 0) {
    auto idIt = callsById.find(info.CallsiteId);
    if (idIt != callsById.end()) {
      std::vector<llvm::CallBase *> sameBlock;
      for (llvm::CallBase *candidate : idIt->second) {
        if (candidate != nullptr && candidate->getParent() == nodeBlock &&
            isNonBoundaryRealCall(*candidate)) {
          sameBlock.push_back(candidate);
        }
      }
      if (sameBlock.size() == 1) {
        return sameBlock.front();
      }
      if (sameBlock.size() > 1) {
        if (info.Kind == NativeRegisterBoundaryKind::CallIn) {
          for (llvm::Instruction *cursor = node.getNextNode();
               cursor != nullptr; cursor = cursor->getNextNode()) {
            auto *candidate = llvm::dyn_cast<llvm::CallBase>(cursor);
            if (candidate != nullptr &&
                std::find(sameBlock.begin(), sameBlock.end(), candidate) !=
                    sameBlock.end()) {
              return candidate;
            }
          }
        } else {
          for (llvm::Instruction *cursor = node.getPrevNode();
               cursor != nullptr; cursor = cursor->getPrevNode()) {
            auto *candidate = llvm::dyn_cast<llvm::CallBase>(cursor);
            if (candidate != nullptr &&
                std::find(sameBlock.begin(), sameBlock.end(), candidate) !=
                    sameBlock.end()) {
              return candidate;
            }
          }
        }
        return sameBlock.front();
      }
      if (sameBlock.empty() && idIt->second.size() == 1) {
        llvm::CallBase *candidate = idIt->second.front();
        if (candidate != nullptr && isNonBoundaryRealCall(*candidate)) {
          return candidate;
        }
      }
    }
  }
  // Legacy / handwritten boundary IR without a surviving callsite id: walk to
  // the nearest real call in the same block.
  const bool forward = info.Kind == NativeRegisterBoundaryKind::CallIn;
  llvm::Instruction *cursor =
      forward ? node.getNextNode() : node.getPrevNode();
  unsigned budget = 4096;
  while (cursor != nullptr && budget-- != 0) {
    if (auto *candidate = llvm::dyn_cast<llvm::CallBase>(cursor)) {
      if (!isNonBoundaryRealCall(*candidate)) {
        cursor = forward ? candidate->getNextNode() : candidate->getPrevNode();
        continue;
      }
      return candidate;
    }
    cursor = forward ? cursor->getNextNode() : cursor->getPrevNode();
  }
  return nullptr;
}

bool isKnownFixedExternalCallInput(
    const llvm::CallBase *owner, llvm::GlobalVariable *global,
    const NativeExternalCallShapeMap &externalShapes) {
  if (owner == nullptr || global == nullptr) {
    return false;
  }
  llvm::Function *callee = owner->getCalledFunction();
  if (callee == nullptr) {
    return false;
  }
  auto shapeIt = externalShapes.find(callee->getName().str());
  if (shapeIt == externalShapes.end()) {
    return false;
  }
  for (const NativeRegisterCallInputSlot &slot : shapeIt->second.Inputs) {
    if (slot.Kind == NativeRegisterCallInputSlotKind::Register &&
        llvm::StringRef(slot.UnitName) == global->getName()) {
      return true;
    }
  }
  return false;
}

LocalBoundaryIndex
buildLocalBoundaryIndex(llvm::Function &function,
                        const NativeExternalCallShapeMap &externalShapes) {
  LocalBoundaryIndex index;
  index.Function = &function;
  std::map<uint64_t, std::vector<llvm::CallBase *>> callsById;
  std::vector<std::pair<llvm::CallInst *, NativeRegisterBoundaryInfo>>
      boundaryNodes;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (call == nullptr) {
      continue;
    }
    if (auto info = parseNativeRegisterBoundary(*call)) {
      auto *callInst = llvm::dyn_cast<llvm::CallInst>(call);
      if (callInst == nullptr) {
        continue;
      }
      boundaryNodes.emplace_back(callInst, *info);
      if (info->Kind == NativeRegisterBoundaryKind::Entry &&
          info->Global != nullptr) {
        index.Entries[info->Global].push_back(callInst);
      }
      continue;
    }
    uint64_t id = getNativeRegisterCallsiteId(*call);
    if (id != 0) {
      callsById[id].push_back(call);
    }
  }
  for (auto &[node, info] : boundaryNodes) {
    if (info.Kind == NativeRegisterBoundaryKind::CallIn) {
      llvm::CallBase *owner =
          resolveLocalBoundaryOwner(function, *node, info, callsById);
      index.CallInOwner[node] = owner;
      if (owner != nullptr) {
        index.CallInsByOwner[owner].emplace_back(node, info);
      }
    } else if (info.Kind == NativeRegisterBoundaryKind::CallOut) {
      index.CallOutOwner[node] =
          resolveLocalBoundaryOwner(function, *node, info, callsById);
    }
  }
  for (const auto &[global, entries] : index.Entries) {
    LocalBoundaryIndex::EntryUseSummary summary;
    llvm::SmallPtrSet<const llvm::Value *, 32> visited;
    llvm::SmallVector<llvm::Value *, 32> worklist;
    for (llvm::CallInst *entry : entries) {
      worklist.push_back(entry);
    }
    while (!worklist.empty() && !summary.HasOtherEntryUse) {
      llvm::Value *value = worklist.pop_back_val();
      if (value == nullptr || !visited.insert(value).second) {
        continue;
      }
      for (llvm::User *user : value->users()) {
        if (summary.HasOtherEntryUse) {
          break;
        }
        auto *inst = llvm::dyn_cast<llvm::Instruction>(user);
        if (inst == nullptr) {
          continue;
        }
        if (llvm::isInstructionTriviallyDead(inst)) {
          continue;
        }
        // 范围拆分/复制/合并节点本身不是真实消费，继续向使用者追踪。
        if (llvm::isa<llvm::TruncInst>(inst) ||
            llvm::isa<llvm::ZExtInst>(inst) ||
            llvm::isa<llvm::BitCastInst>(inst) ||
            llvm::isa<llvm::FreezeInst>(inst) ||
            llvm::isa<llvm::PHINode>(inst)) {
          worklist.push_back(inst);
          continue;
        }
        if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(inst)) {
          bool rangeNode = false;
          switch (binary->getOpcode()) {
          case llvm::Instruction::Shl:
          case llvm::Instruction::LShr:
            rangeNode =
                llvm::isa<llvm::ConstantInt>(binary->getOperand(1));
            break;
          case llvm::Instruction::And:
          case llvm::Instruction::Or:
            rangeNode = true;
            break;
          default:
            break;
          }
          if (rangeNode) {
            worklist.push_back(binary);
            continue;
          }
          summary.HasOtherEntryUse = true;
          break;
        }
        auto *boundaryCall = llvm::dyn_cast<llvm::CallBase>(inst);
        if (boundaryCall == nullptr) {
          summary.HasOtherEntryUse = true;
          break;
        }
        if (auto info = parseNativeRegisterBoundary(*boundaryCall)) {
          if (info->Kind == NativeRegisterBoundaryKind::Exit &&
              info->Global == global) {
            continue;
          }
          if (info->Kind == NativeRegisterBoundaryKind::CallOut &&
              info->Global == global) {
            continue;
          }
          if (info->Kind == NativeRegisterBoundaryKind::CallIn &&
              info->Global == global) {
            const llvm::CallBase *owner = nullptr;
            auto ownerIt = index.CallInOwner.find(boundaryCall);
            if (ownerIt != index.CallInOwner.end()) {
              owner = ownerIt->second;
            }
            // 未剪枝的候选 call_in（外部变参尾参、未知外部调用、间接调用、
            // 内部调用）不是调用者对入口值的真实使用，必须忽略。
            if (!isKnownFixedExternalCallInput(owner, global,
                                               externalShapes)) {
              continue;
            }
            if (summary.DistinctKnownFixedCallInOwners == 0) {
              summary.DistinctKnownFixedCallInOwners = 1;
              summary.SingleKnownFixedCallInOwner = owner;
            } else if (summary.DistinctKnownFixedCallInOwners == 1 &&
                       summary.SingleKnownFixedCallInOwner != owner) {
              summary.DistinctKnownFixedCallInOwners = 2;
              summary.SingleKnownFixedCallInOwner = nullptr;
            }
            continue;
          }
        }
        summary.HasOtherEntryUse = true;
        break;
      }
    }
    index.EntryUseSummaries.emplace(global, summary);
  }
  return index;
}

// ---------------------------------------------------------------------------
// Evidence classification helpers.
// ---------------------------------------------------------------------------

bool isFloatInstructionOpcode(unsigned opcode) {
  switch (opcode) {
  case llvm::Instruction::FAdd:
  case llvm::Instruction::FSub:
  case llvm::Instruction::FMul:
  case llvm::Instruction::FDiv:
  case llvm::Instruction::FRem:
  case llvm::Instruction::FNeg:
  case llvm::Instruction::SIToFP:
  case llvm::Instruction::UIToFP:
  case llvm::Instruction::FPExt:
  case llvm::Instruction::FPTrunc:
    return true;
  default:
    return false;
  }
}

bool isPenetratedBinaryOpcode(unsigned opcode) {
  switch (opcode) {
  case llvm::Instruction::And:
  case llvm::Instruction::Or:
  case llvm::Instruction::Shl:
  case llvm::Instruction::LShr:
    return true;
  default:
    return false;
  }
}

bool isByteAlignedContiguousMask(const llvm::APInt &mask) {
  if (mask.isZero()) {
    return false;
  }
  unsigned first = mask.countTrailingZeros();
  unsigned active = mask.getActiveBits();
  if (first % 8 != 0 || active % 8 != 0) {
    return false;
  }
  llvm::APInt expected =
      llvm::APInt::getBitsSet(mask.getBitWidth(), first, active);
  return mask == expected;
}

bool isReassemblyBinaryOperator(const llvm::BinaryOperator *binary) {
  if (binary == nullptr) {
    return false;
  }
  switch (binary->getOpcode()) {
  case llvm::Instruction::Or: {
    if (binary->getNumOperands() != 2) {
      return false;
    }
    for (llvm::Value *operand : binary->operands()) {
      if (auto *constant = llvm::dyn_cast<llvm::ConstantInt>(operand)) {
        if (!constant->isZero()) {
          return false;
        }
      }
    }
    return true;
  }
  case llvm::Instruction::And: {
    if (binary->getNumOperands() != 2) {
      return false;
    }
    for (llvm::Value *operand : binary->operands()) {
      if (auto *constant = llvm::dyn_cast<llvm::ConstantInt>(operand)) {
        if (isByteAlignedContiguousMask(constant->getValue())) {
          return true;
        }
      }
    }
    return false;
  }
  case llvm::Instruction::Shl:
  case llvm::Instruction::LShr: {
    if (binary->getNumOperands() != 2) {
      return false;
    }
    auto *constant =
        llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
    if (constant == nullptr) {
      return false;
    }
    uint64_t shift = constant->getValue().getLimitedValue();
    return shift % 8 == 0;
  }
  default:
    return false;
  }
}

bool isBareOrCastOtherEntry(llvm::Value *value,
                            llvm::GlobalVariable *slotGlobal) {
  llvm::SmallPtrSet<const llvm::Value *, 16> seen;
  while (value != nullptr && seen.insert(value).second) {
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(value)) {
      auto info = parseNativeRegisterBoundary(*call);
      if (!info) {
        return false;
      }
      if (info->Kind == NativeRegisterBoundaryKind::Entry) {
        return info->Global != slotGlobal;
      }
      return false;
    }
    auto *inst = llvm::dyn_cast<llvm::Instruction>(value);
    if (inst == nullptr) {
      return false;
    }
    if (llvm::isa<llvm::CastInst>(inst) ||
        llvm::isa<llvm::FreezeInst>(inst)) {
      value = inst->getOperand(0);
      continue;
    }
    return false;
  }
  return false;
}

const llvm::Value *stripCastAndFreezeValue(const llvm::Value *value) {
  for (unsigned depth = 0; value != nullptr && depth < 16; ++depth) {
    auto *inst = llvm::dyn_cast<llvm::Instruction>(value);
    if (inst == nullptr) {
      break;
    }
    if (!llvm::isa<llvm::CastInst>(inst) &&
        !llvm::isa<llvm::FreezeInst>(inst)) {
      break;
    }
    value = inst->getOperand(0);
  }
  return value;
}

// Repeatedly strip cast/freeze wrappers and lossless bit-reassembly trees,
// bounded to avoid cycles.  This runs pre-InstCombine where the local SSA
// builder may still present split-and-reassembled register values.
const llvm::Value *
stripCastsFreezeAndBitReassembly(const llvm::Value *value) {
  for (unsigned step = 0; value != nullptr && step < 16; ++step) {
    const llvm::Value *stripped = stripCastAndFreezeValue(value);
    const llvm::Value *peeled = peelLosslessBitReassembly(stripped);
    if (peeled == nullptr) {
      return stripped;
    }
    value = peeled;
  }
  // Budget exhausted after peeling: drop any outer cast/freeze left over.
  return stripCastAndFreezeValue(value);
}

// Strictly zero-preserving cast/freeze peel for dead-zero guard proofs.
// Unlike stripCastAndFreezeValue this never peels TruncInst: truncating a
// nonzero i64 to i8 can yield zero, so `icmp eq i8 (trunc %v), 0` does not
// prove `%v == 0`.
const llvm::Value *stripZeroPreservingCastAndFreeze(const llvm::Value *value) {
  for (unsigned depth = 0; value != nullptr && depth < 16; ++depth) {
    auto *inst = llvm::dyn_cast<llvm::Instruction>(value);
    if (inst == nullptr) {
      break;
    }
    if (!llvm::isa<llvm::ZExtInst>(inst) && !llvm::isa<llvm::SExtInst>(inst) &&
        !llvm::isa<llvm::BitCastInst>(inst) &&
        !llvm::isa<llvm::FreezeInst>(inst) &&
        !llvm::isa<llvm::PtrToIntInst>(inst) &&
        !llvm::isa<llvm::IntToPtrInst>(inst)) {
      break;
    }
    value = inst->getOperand(0);
  }
  return value;
}

static bool isKnownZeroBitAssemblyValue(const llvm::Value *value,
                                        unsigned depth = 0) {
  if (value == nullptr || depth > 16) {
    return false;
  }
  if (auto *constant = llvm::dyn_cast<llvm::ConstantInt>(value)) {
    return constant->isZero();
  }
  if (llvm::isa<llvm::ConstantPointerNull>(value)) {
    return true;
  }
  if (auto *zext = llvm::dyn_cast<llvm::ZExtInst>(value)) {
    return isKnownZeroBitAssemblyValue(zext->getOperand(0), depth + 1);
  }
  if (auto *freeze = llvm::dyn_cast<llvm::FreezeInst>(value)) {
    return isKnownZeroBitAssemblyValue(freeze->getOperand(0), depth + 1);
  }
  if (auto *bitcast = llvm::dyn_cast<llvm::BitCastInst>(value)) {
    return isKnownZeroBitAssemblyValue(bitcast->getOperand(0), depth + 1);
  }
  if (auto *constantExpr = llvm::dyn_cast<llvm::ConstantExpr>(value)) {
    if (constantExpr->getOpcode() == llvm::Instruction::ZExt ||
        constantExpr->getOpcode() == llvm::Instruction::BitCast) {
      return isKnownZeroBitAssemblyValue(constantExpr->getOperand(0),
                                         depth + 1);
    }
  }
  return false;
}

// Lightweight may-be-nonzero query for a bit-assembly arm under liveMask.
// Returns false only when the arm is provably zero in every live bit;
// unknown shapes stay conservative (true) so they are never discarded.
static bool mayBeNonZeroInMask(const llvm::Value *value,
                               const llvm::APInt &liveMask) {
  if (value == nullptr || liveMask.isZero()) {
    return false;
  }
  const unsigned bitWidth = liveMask.getBitWidth();
  if (auto *constant = llvm::dyn_cast<llvm::ConstantInt>(value)) {
    llvm::APInt bits = constant->getValue().zextOrTrunc(bitWidth);
    return !(bits & liveMask).isZero();
  }
  if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
    if (binary->getOpcode() == llvm::Instruction::And) {
      auto *lhs = llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(0));
      auto *rhs = llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
      const llvm::ConstantInt *constant = rhs != nullptr ? rhs : lhs;
      if (constant != nullptr) {
        llvm::APInt bits = constant->getValue().zextOrTrunc(bitWidth);
        return !(bits & liveMask).isZero();
      }
    } else if (binary->getOpcode() == llvm::Instruction::Shl) {
      auto *amount = llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
      if (amount != nullptr) {
        const llvm::APInt &shiftValue = amount->getValue();
        if (shiftValue.uge(llvm::APInt(shiftValue.getBitWidth(), bitWidth))) {
          return false;
        }
        const unsigned shift = static_cast<unsigned>(shiftValue.getZExtValue());
        llvm::APInt shifted = llvm::APInt::getAllOnes(bitWidth).shl(shift);
        if ((shifted & liveMask).isZero()) {
          return false;
        }
        return !isKnownZeroBitAssemblyValue(binary->getOperand(0));
      }
    }
  }
  if (auto *zext = llvm::dyn_cast<llvm::ZExtInst>(value)) {
    if (!zext->getSrcTy()->isIntegerTy()) {
      return true;
    }
    const unsigned srcBits = zext->getSrcTy()->getIntegerBitWidth();
    if (srcBits == 0 || srcBits > bitWidth) {
      return true;
    }
    llvm::APInt lowBits = llvm::APInt::getLowBitsSet(bitWidth, srcBits);
    if ((lowBits & liveMask).isZero()) {
      return false;
    }
    return !isKnownZeroBitAssemblyValue(zext->getOperand(0));
  }
  return true;
}

// Bounded exact-mask peel for insertBitsIntoInteger bit-assembly trees.
// Only constant zero/no-overlap mask clearing is peeled: TruncInst and real
// arithmetic (Add/Sub/Mul/LShr/AShr/Xor...) always stop the walk.
static const llvm::Value *
peelBitAssemblyToUniqueSource(llvm::Value *value) {
  if (value == nullptr) {
    return nullptr;
  }
  if (!value->getType()->isIntegerTy()) {
    return stripCastAndFreezeValue(value);
  }
  const unsigned bitWidth = value->getType()->getIntegerBitWidth();
  if (bitWidth == 0) {
    return value;
  }
  llvm::APInt liveMask = llvm::APInt::getAllOnes(bitWidth);
  for (unsigned depth = 0; depth < 16 && value != nullptr; ++depth) {
    auto *inst = llvm::dyn_cast<llvm::Instruction>(value);
    if (inst == nullptr) {
      break;
    }
    if (llvm::isa<llvm::FreezeInst>(inst) ||
        llvm::isa<llvm::BitCastInst>(inst) ||
        llvm::isa<llvm::PtrToIntInst>(inst) ||
        llvm::isa<llvm::IntToPtrInst>(inst)) {
      llvm::Value *operand = inst->getOperand(0);
      if (operand->getType()->isIntegerTy()) {
        const unsigned operandWidth =
            operand->getType()->getIntegerBitWidth();
        if (operandWidth != liveMask.getBitWidth()) {
          liveMask = liveMask.zextOrTrunc(operandWidth);
        }
      }
      value = operand;
      continue;
    }
    if (auto *zext = llvm::dyn_cast<llvm::ZExtInst>(inst)) {
      if (!zext->getSrcTy()->isIntegerTy()) {
        return value;
      }
      const unsigned srcBits = zext->getSrcTy()->getIntegerBitWidth();
      if (srcBits == 0 || srcBits >= liveMask.getBitWidth()) {
        if (srcBits != liveMask.getBitWidth()) {
          return value;
        }
        value = zext->getOperand(0);
        continue;
      }
      liveMask = liveMask.trunc(srcBits);
      if (liveMask.isZero()) {
        return nullptr;
      }
      value = zext->getOperand(0);
      continue;
    }
    auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(inst);
    if (binary == nullptr) {
      break;
    }
    switch (binary->getOpcode()) {
    case llvm::Instruction::Shl: {
      auto *amount = llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
      if (amount == nullptr || !amount->isZero()) {
        return value;
      }
      value = binary->getOperand(0);
      continue;
    }
    case llvm::Instruction::And: {
      auto *lhs = llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(0));
      auto *rhs = llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
      if (lhs == nullptr && rhs == nullptr) {
        return value;
      }
      const llvm::ConstantInt *constant = rhs != nullptr ? rhs : lhs;
      llvm::Value *other =
          rhs != nullptr ? binary->getOperand(0) : binary->getOperand(1);
      llvm::APInt bits = constant->getValue().zextOrTrunc(liveMask.getBitWidth());
      liveMask &= bits;
      if (liveMask.isZero()) {
        return nullptr;
      }
      value = other;
      continue;
    }
    case llvm::Instruction::Or: {
      llvm::Value *lhs = binary->getOperand(0);
      llvm::Value *rhs = binary->getOperand(1);
      const bool lhsLive = mayBeNonZeroInMask(lhs, liveMask);
      const bool rhsLive = mayBeNonZeroInMask(rhs, liveMask);
      if (lhsLive == rhsLive) {
        return value;
      }
      value = lhsLive ? lhs : rhs;
      continue;
    }
    default:
      return value;
    }
  }
  return value;
}

bool isRegisterGlobalMemoryLoad(const llvm::LoadInst &load) {
  if (load.getMetadata("notdec.register.access") != nullptr) {
    return true;
  }
  return pointerIsRegisterGlobal(load.getPointerOperand());
}

const llvm::Value *stripChainConstantOffset(const llvm::Value *value) {
  // Bounded peel of nested casts/freezes and constant pointer offsets, matching
  // RegisterExternalShapes.cpp's stripConstantPointerOffset.  Operator walks
  // both Instruction and ConstantExpr forms so constant folded pointer casts
  // such as `ptr inttoptr (i64 CONST)` are peeled as well.
  for (unsigned step = 0; value != nullptr && step < 8; ++step) {
    auto *op = llvm::dyn_cast<llvm::Operator>(value);
    if (op == nullptr) {
      break;
    }
    const unsigned opcode = op->getOpcode();
    if (llvm::isa<llvm::FreezeInst>(value) ||
        llvm::Instruction::isCast(opcode)) {
      if (op->getNumOperands() == 0) {
        break;
      }
      value = op->getOperand(0);
      continue;
    }
    switch (opcode) {
    case llvm::Instruction::Add:
    case llvm::Instruction::Or: {
      const llvm::Value *lhs = op->getOperand(0);
      const llvm::Value *rhs = op->getOperand(1);
      if (llvm::isa<llvm::ConstantInt>(rhs)) {
        value = lhs;
        continue;
      }
      if (llvm::isa<llvm::ConstantInt>(lhs)) {
        value = rhs;
        continue;
      }
      return value;
    }
    case llvm::Instruction::Sub: {
      if (llvm::isa<llvm::ConstantInt>(op->getOperand(1))) {
        value = op->getOperand(0);
        continue;
      }
      return value;
    }
    case llvm::Instruction::GetElementPtr: {
      if (auto *gep = llvm::dyn_cast<llvm::GEPOperator>(value)) {
        if (gep->hasAllConstantIndices()) {
          value = gep->getPointerOperand();
          continue;
        }
      }
      return value;
    }
    default:
      return value;
    }
  }
  return value;
}

bool isNonzeroConstantAddressOrGlobalLoad(const llvm::Value *value) {
  auto *load = llvm::dyn_cast_or_null<llvm::LoadInst>(value);
  if (load == nullptr || isRegisterGlobalMemoryLoad(*load)) {
    return false;
  }
  const llvm::Value *pointer =
      stripChainConstantOffset(load->getPointerOperand());
  if (auto *integer = llvm::dyn_cast_or_null<llvm::ConstantInt>(pointer)) {
    return !integer->isZero();
  }
  return llvm::isa_and_nonnull<llvm::GlobalValue>(pointer);
}

bool isSlot0ChainHit(
    const llvm::Value *value, llvm::GlobalVariable *slot0Global,
    const llvm::SmallPtrSetImpl<const llvm::Value *> &slot0Values) {
  const llvm::Value *stripped = stripCastAndFreezeValue(value);
  if (stripped == nullptr) {
    return false;
  }
  if (slot0Values.count(value) != 0 || slot0Values.count(stripped) != 0) {
    return true;
  }
  auto *call = llvm::dyn_cast<llvm::CallBase>(stripped);
  if (call == nullptr) {
    return false;
  }
  auto info = parseNativeRegisterBoundary(*call);
  return info &&
         info->Global == slot0Global &&
         (info->Kind == NativeRegisterBoundaryKind::Entry ||
          info->Kind == NativeRegisterBoundaryKind::CallOut);
}

llvm::SmallPtrSet<const llvm::LoadInst *, 8>
collectIndirectCallTargetChainIntermediates(
    const llvm::CallBase &call, llvm::GlobalVariable *slot0Global,
    const llvm::SmallPtrSetImpl<const llvm::Value *> &slot0Values) {
  llvm::SmallPtrSet<const llvm::LoadInst *, 8> intermediates;
  if (slot0Global == nullptr || call.getCalledFunction() != nullptr) {
    return intermediates;
  }
  constexpr unsigned MaxChainLoads = 4;
  llvm::SmallVector<const llvm::LoadInst *, MaxChainLoads> chainLoads;
  const llvm::Value *cursor = call.getCalledOperand();
  bool reachedSlot0 = false;
  bool tooDeep = false;
  while (cursor != nullptr) {
    cursor = stripCastsFreezeAndBitReassembly(cursor);
    if (isSlot0ChainHit(cursor, slot0Global, slot0Values)) {
      reachedSlot0 = true;
      break;
    }
    auto *load = llvm::dyn_cast_or_null<llvm::LoadInst>(cursor);
    if (load == nullptr || isRegisterGlobalMemoryLoad(*load)) {
      break;
    }
    if (chainLoads.size() >= MaxChainLoads) {
      tooDeep = true;
      break;
    }
    chainLoads.push_back(load);
    const llvm::Value *pointer =
        stripCastsFreezeAndBitReassembly(load->getPointerOperand());
    cursor = stripChainConstantOffset(pointer);
    cursor = stripCastsFreezeAndBitReassembly(cursor);
  }
  if (!reachedSlot0 || tooDeep || chainLoads.size() < 2) {
    return intermediates;
  }
  for (const llvm::LoadInst *load : chainLoads) {
    if (slot0Values.count(load) == 0) {
      intermediates.insert(load);
    }
  }
  return intermediates;
}

struct ValueSourceFlags {
  bool SawEntry = false;
  bool SawOtherEntry = false;
  bool SawCallOut = false;
  bool SawLocal = false;
  bool SawFloatDef = false;
};

struct EvidenceClassifier {
  const std::map<llvm::GlobalVariable *, RegisterUnit> &Units;
  const AbiFacts &Abi;
  const LocalSsaCallsiteEvidenceOptions &Options;

  mutable std::map<llvm::Function *,
                   llvm::DenseSet<llvm::GlobalVariable *>>
      WrittenGlobals;
  mutable std::set<llvm::Function *> WrittenBuilt;

  const RegisterUnit *unitForGlobal(llvm::GlobalVariable *global) const {
    if (global == nullptr) {
      return nullptr;
    }
    auto it = Units.find(global);
    return it == Units.end() ? nullptr : &it->second;
  }

  bool registerIsUnaffected(llvm::GlobalVariable *global) const {
    const RegisterUnit *unit = unitForGlobal(global);
    return unit != nullptr && Abi.Unaffected.count(unit->Name) != 0;
  }

  const llvm::DenseSet<llvm::GlobalVariable *> &
  writtenGlobalsOf(llvm::Function &function) const {
    if (WrittenBuilt.count(&function) != 0) {
      return WrittenGlobals[&function];
    }
    WrittenBuilt.insert(&function);
    auto &written = WrittenGlobals[&function];
    if (function.isDeclaration()) {
      return written;
    }
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        RegisterAccess access = registerStore(*store, Units);
        if (access.Unit != nullptr) {
          written.insert(access.Unit->Global);
        }
        continue;
      }
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr) {
        continue;
      }
      if (auto partial = parseNativeRegisterPartialWrite(*call)) {
        if (partial->Global != nullptr) {
          written.insert(partial->Global);
        }
        continue;
      }
      if (auto info = parseNativeRegisterBoundary(*call)) {
        if ((info->Kind == NativeRegisterBoundaryKind::Exit ||
             info->Kind == NativeRegisterBoundaryKind::CallOut) &&
            info->Global != nullptr) {
          written.insert(info->Global);
        }
      }
    }
    return written;
  }

  bool calleePreservesRegister(llvm::Function *function,
                               llvm::GlobalVariable *global) const {
    if (registerIsUnaffected(global)) {
      return true;
    }
    if (function == nullptr || function->isDeclaration() ||
        function->isIntrinsic()) {
      return false;
    }
    const auto &written = writtenGlobalsOf(*function);
    return written.count(global) == 0;
  }

  void markFloatMetadata(llvm::Value *value,
                         ValueSourceFlags &flags) const {
    if (value == nullptr) {
      return;
    }
    if (Options.FloatWrittenValues != nullptr &&
        Options.FloatWrittenValues->count(value) != 0) {
      flags.SawFloatDef = true;
    }
    if (auto *inst = llvm::dyn_cast<llvm::Instruction>(value)) {
      if (inst->getMetadata("notdec.register.float_write") != nullptr) {
        flags.SawFloatDef = true;
      }
    }
  }

  void noteInstructionFloat(llvm::Instruction &inst,
                            ValueSourceFlags &flags) const {
    markFloatMetadata(&inst, flags);
    if (isFloatInstructionOpcode(inst.getOpcode())) {
      flags.SawFloatDef = true;
    }
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
      if (load->getType()->isFloatingPointTy()) {
        flags.SawFloatDef = true;
      }
    }
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
      if (call->getType()->isFloatingPointTy()) {
        flags.SawFloatDef = true;
      }
    }
  }

  void visit(llvm::Value *value, llvm::GlobalVariable *slotGlobal,
             ValueSourceFlags &flags,
             llvm::SmallPtrSet<const llvm::Value *, 32> &visited,
             const std::map<const llvm::CallBase *, llvm::CallBase *>
                 &callOutOwner) const {
    if (value == nullptr || visited.size() >= 512 ||
        !visited.insert(value).second) {
      return;
    }
    markFloatMetadata(value, flags);
    if (llvm::isa<llvm::Constant>(value) ||
        llvm::isa<llvm::GlobalValue>(value)) {
      flags.SawLocal = true;
      return;
    }
    if (llvm::isa<llvm::Argument>(value)) {
      flags.SawLocal = true;
      return;
    }
    auto *inst = llvm::dyn_cast<llvm::Instruction>(value);
    if (inst == nullptr) {
      flags.SawLocal = true;
      return;
    }
    noteInstructionFloat(*inst, flags);

    if (auto *call = llvm::dyn_cast<llvm::CallBase>(inst)) {
      if (auto info = parseNativeRegisterBoundary(*call)) {
        switch (info->Kind) {
        case NativeRegisterBoundaryKind::Entry:
          if (info->Global == slotGlobal) {
            flags.SawEntry = true;
          } else {
            flags.SawOtherEntry = true;
          }
          return;
        case NativeRegisterBoundaryKind::CallOut: {
          if (info->Global != slotGlobal) {
            // Cross-register use of another register's call result is a local
            // value written into this argument slot.
            flags.SawLocal = true;
            return;
          }
          llvm::CallBase *owner = nullptr;
          auto ownerIt = callOutOwner.find(call);
          if (ownerIt != callOutOwner.end()) {
            owner = ownerIt->second;
          }
          if (owner != nullptr &&
              calleePreservesRegister(owner->getCalledFunction(),
                                      info->Global)) {
            visit(info->Value, slotGlobal, flags, visited, callOutOwner);
            return;
          }
          flags.SawCallOut = true;
          return;
        }
        case NativeRegisterBoundaryKind::CallIn:
        case NativeRegisterBoundaryKind::Exit:
          flags.SawLocal = true;
          return;
        }
      }
      flags.SawLocal = true;
      return;
    }

    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(inst)) {
      for (llvm::Value *incoming : phi->incoming_values()) {
        visit(incoming, slotGlobal, flags, visited, callOutOwner);
      }
      return;
    }
    if (auto *select = llvm::dyn_cast<llvm::SelectInst>(inst)) {
      visit(select->getTrueValue(), slotGlobal, flags, visited, callOutOwner);
      visit(select->getFalseValue(), slotGlobal, flags, visited, callOutOwner);
      return;
    }
    if (llvm::isa<llvm::FreezeInst>(inst)) {
      visit(inst->getOperand(0), slotGlobal, flags, visited, callOutOwner);
      return;
    }
    if (llvm::isa<llvm::CastInst>(inst)) {
      visit(inst->getOperand(0), slotGlobal, flags, visited, callOutOwner);
      return;
    }
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(inst)) {
      if (isReassemblyBinaryOperator(binary)) {
        bool visitedDynamic = false;
        for (llvm::Value *operand : binary->operands()) {
          if (llvm::isa<llvm::Constant>(operand)) {
            continue;
          }
          visitedDynamic = true;
          visit(operand, slotGlobal, flags, visited, callOutOwner);
        }
        if (!visitedDynamic) {
          flags.SawLocal = true;
        }
        return;
      }
      flags.SawLocal = true;
      return;
    }
    if (llvm::isa<llvm::LoadInst>(inst)) {
      flags.SawLocal = true;
      return;
    }
    flags.SawLocal = true;
  }

  bool hasCallerEntryUse(const LocalBoundaryIndex &index,
                         llvm::GlobalVariable *global,
                         const llvm::CallBase *currentCall) const {
    auto summaryIt = index.EntryUseSummaries.find(global);
    if (summaryIt == index.EntryUseSummaries.end()) {
      return false;
    }
    const LocalBoundaryIndex::EntryUseSummary &summary = summaryIt->second;
    // 调用后默认沿用入口值只是出口透传状态，不是调用者对入口值的真实消费；
    // 否则未触碰的 RDI 会仅凭 call_out/exit 链被误判为 CallerInput，绕开
    // 间接虚调用前缀护栏。
    if (summary.HasOtherEntryUse) {
      return true;
    }
    if (summary.DistinctKnownFixedCallInOwners >= 2) {
      return true;
    }
    if (summary.DistinctKnownFixedCallInOwners == 1 &&
        summary.SingleKnownFixedCallInOwner != currentCall) {
      return true;
    }
    return false;
  }

  static bool isAddressConstantCounterpart(const llvm::Value *value) {
    if (value == nullptr) {
      return false;
    }
    if (auto *integer = llvm::dyn_cast<llvm::ConstantInt>(value)) {
      if (integer->isZero()) {
        return false;
      }
    }
    if (llvm::isa<llvm::ConstantPointerNull>(value)) {
      return false;
    }
    const llvm::Value *inner = value;
    if (auto *expression = llvm::dyn_cast<llvm::ConstantExpr>(inner)) {
      if (expression->getNumOperands() != 1) {
        return false;
      }
      inner = expression->getOperand(0);
    }
    return llvm::isa<llvm::Constant>(value) &&
           llvm::isa<llvm::GlobalValue>(inner);
  }

  static bool isGlobalAddressConstantValue(const llvm::Value *value) {
    if (value == nullptr) {
      return false;
    }
    const llvm::Value *inner = value;
    if (auto *expression = llvm::dyn_cast<llvm::ConstantExpr>(inner)) {
      if (expression->getNumOperands() != 1) {
        return false;
      }
      inner = expression->getOperand(0);
    }
    return llvm::isa<llvm::GlobalValue>(inner);
  }

  static bool isZeroConstantValue(const llvm::Value *value) {
    if (auto *integer = llvm::dyn_cast<llvm::ConstantInt>(value)) {
      return integer->isZero();
    }
    if (llvm::isa<llvm::ConstantPointerNull>(value)) {
      return true;
    }
    // High-bit zero-extension slice: `lshr (zext iM %v to iN), C` with C >= M
    // shifts out every meaningful source bit and leaves only zero extension
    // bits, so the result is always zero (e.g. RDX[8:24] before simplification).
    const llvm::Value *stripped = stripCastAndFreezeValue(value);
    auto *shift = llvm::dyn_cast_or_null<llvm::BinaryOperator>(stripped);
    if (shift == nullptr || shift->getOpcode() != llvm::Instruction::LShr ||
        !shift->getType()->isIntegerTy() || shift->getNumOperands() != 2) {
      return false;
    }
    auto *amount = llvm::dyn_cast<llvm::ConstantInt>(shift->getOperand(1));
    if (amount == nullptr) {
      return false;
    }
    auto *zext = llvm::dyn_cast_or_null<llvm::ZExtInst>(shift->getOperand(0));
    if (zext == nullptr || !zext->getSrcTy()->isIntegerTy() ||
        !zext->getType()->isIntegerTy()) {
      return false;
    }
    const unsigned resultWidth = shift->getType()->getIntegerBitWidth();
    if (zext->getType()->getIntegerBitWidth() != resultWidth) {
      return false;
    }
    const unsigned sourceWidth = zext->getSrcTy()->getIntegerBitWidth();
    const unsigned shiftWidth = amount->getBitWidth();
    if (shiftWidth != resultWidth) {
      return false;
    }
    const llvm::APInt &shiftAmount = amount->getValue();
    return shiftAmount.uge(llvm::APInt(shiftWidth, sourceWidth)) &&
           shiftAmount.ult(llvm::APInt(shiftWidth, resultWidth));
  }

  bool valueConsumedBeforeCall(llvm::Value *value, llvm::CallBase &call,
                               llvm::DominatorTree &domTree) const {
    if (value == nullptr) {
      return false;
    }
    llvm::SmallPtrSet<const llvm::Value *, 32> visited;
    llvm::SmallVector<llvm::Value *, 32> worklist{value};
    auto happensBeforeCall = [&](llvm::Instruction &inst) {
      if (inst.getParent() == call.getParent()) {
        return inst.comesBefore(&call);
      }
      return domTree.dominates(&inst, &call);
    };
    while (!worklist.empty() && visited.size() < 256) {
      llvm::Value *current = worklist.pop_back_val();
      if (current == nullptr || !visited.insert(current).second) {
        continue;
      }
      for (llvm::User *user : current->users()) {
        // 当前值（穿透 CastInst/FreezeInst 后）被该间接调用本身当作被调用
        // 函数指针消费：装目标地址的 scratch 寄存器（例如 `mov rdx, %fn;
        // call rdx` 的 RDX）是调用目标，不是实参。这里必须识别为已消费，否则
        // 它会被当成强 LocalDefinition 实参证据，隔着前面的 ForwardedEntry
        // 把未写的入口寄存器（如 RSI）一起架桥拉出来。
        if (user == &call && call.getCalledFunction() == nullptr &&
            call.getCalledOperand() == current) {
          return true;
        }
        if (auto *compare = llvm::dyn_cast<llvm::ICmpInst>(user)) {
          bool addressCompare = false;
          for (unsigned index = 0; index < 2; ++index) {
            if (compare->getOperand(index) != current) {
              continue;
            }
            const llvm::Value *other = compare->getOperand(1 - index);
            if (isAddressConstantCounterpart(other) ||
                (isGlobalAddressConstantValue(current) &&
                 !isZeroConstantValue(other))) {
              addressCompare = true;
              break;
            }
          }
          if (addressCompare && happensBeforeCall(*compare)) {
            return true;
          }
          continue;
        }
        auto *cast = llvm::dyn_cast<llvm::CastInst>(user);
        if (cast != nullptr) {
          worklist.push_back(cast);
          continue;
        }
        if (llvm::isa<llvm::FreezeInst>(user)) {
          worklist.push_back(const_cast<llvm::User *>(user));
          continue;
        }
        if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(user)) {
          if (isPenetratedBinaryOpcode(binary->getOpcode())) {
            worklist.push_back(binary);
          }
        }
      }
    }
    return false;
  }

  // True when `rawValue` (or an equivalent value reached through an upward
  // BitCast/Freeze layer, or a 32-bit range split `trunc`/constant `lshr` back
  // to the original scalar) is stored into the local `notdec_stack.native`
  // frame by a store that dominates `call`.  The local SSA builder has already
  // replaced `partial_read(@ZMM_j)` with the same SSA value that feeds
  // `call_in`, so this catches float spill evidence even when PcodeToLLVM CSE
  // removed the partial read.
  bool spilledToLocalNativeFrameBeforeCall(llvm::Value *rawValue,
                                           llvm::CallBase &call,
                                           llvm::DominatorTree &domTree) const {
    if (rawValue == nullptr || llvm::isa<llvm::Constant>(rawValue)) {
      return false;
    }
    struct PendingValue {
      llvm::Value *Value;
      unsigned Depth;
    };
    llvm::SmallVector<llvm::Value *, 16> candidates;
    llvm::SmallPtrSet<const llvm::Value *, 16> seenCandidates;
    llvm::SmallVector<PendingValue, 16> worklist{{rawValue, 0}};
    auto isNativeRegisterBoundaryValue = [](const llvm::Value *value) {
      const auto *call = llvm::dyn_cast_or_null<llvm::CallBase>(value);
      return call != nullptr && parseNativeRegisterBoundary(*call).has_value();
    };
    auto pushNonConstantOperand = [&](llvm::Value *operand, unsigned depth) {
      if (operand != nullptr && !llvm::isa<llvm::Constant>(operand) &&
          !isNativeRegisterBoundaryValue(operand)) {
        worklist.push_back({operand, depth});
      }
    };
    while (!worklist.empty() && candidates.size() < 16) {
      PendingValue pending = worklist.pop_back_val();
      llvm::Value *current = pending.Value;
      if (current == nullptr || llvm::isa<llvm::Constant>(current) ||
          isNativeRegisterBoundaryValue(current) || pending.Depth > 16 ||
          !seenCandidates.insert(current).second) {
        continue;
      }
      candidates.push_back(current);
      if (pending.Depth == 16) {
        continue;
      }
      auto *inst = llvm::dyn_cast<llvm::Instruction>(current);
      if (inst == nullptr) {
        continue;
      }
      if (llvm::isa<llvm::BitCastInst>(inst) ||
          llvm::isa<llvm::FreezeInst>(inst)) {
        llvm::Value *operand = inst->getOperand(0);
        if (operand != nullptr && !llvm::isa<llvm::Constant>(operand)) {
          pushNonConstantOperand(operand, pending.Depth + 1);
        }
        continue;
      }
      if (auto *trunc = llvm::dyn_cast<llvm::TruncInst>(inst)) {
        llvm::Value *operand = trunc->getOperand(0);
        llvm::Type *operandType =
            operand != nullptr ? operand->getType() : nullptr;
        if (operand != nullptr && operandType != nullptr &&
            operandType->isIntegerTy() &&
            operandType->getIntegerBitWidth() <= 64 &&
            !llvm::isa<llvm::Constant>(operand)) {
          pushNonConstantOperand(operand, pending.Depth + 1);
        }
        continue;
      }
      if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(inst)) {
        if (binary->getOpcode() == llvm::Instruction::LShr) {
          llvm::Value *operand = binary->getOperand(0);
          auto *shift =
              llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
          llvm::Type *operandType =
              operand != nullptr ? operand->getType() : nullptr;
          if (operand != nullptr && shift != nullptr &&
              operandType != nullptr && operandType->isIntegerTy() &&
              operandType->getIntegerBitWidth() <= 64 &&
              !llvm::isa<llvm::Constant>(operand)) {
            const uint64_t shiftBits = shift->getZExtValue();
            if (shiftBits < 64 && shiftBits % 8 == 0) {
              pushNonConstantOperand(operand, pending.Depth + 1);
            }
          }
        }
      }
    }
    for (llvm::Value *candidate : candidates) {
      if (candidate == nullptr) {
        continue;
      }
      llvm::SmallVector<llvm::Value *, 32> queue{candidate};
      llvm::SmallPtrSet<const llvm::Value *, 32> visited;
      while (!queue.empty() && visited.size() < 32) {
        llvm::Value *current = queue.pop_back_val();
        if (current == nullptr || !visited.insert(current).second) {
          continue;
        }
        for (llvm::User *user : current->users()) {
          if (auto *store = llvm::dyn_cast<llvm::StoreInst>(user)) {
            if (store->isVolatile() || store->isAtomic() ||
                store->getValueOperand() != current) {
              continue;
            }
            if (store->getFunction() != call.getFunction()) {
              continue;
            }
            const bool beforeCall =
                store->getParent() == call.getParent()
                    ? store->comesBefore(&call)
                    : (domTree.isReachableFromEntry(call.getParent()) &&
                       domTree.dominates(store, &call));
            if (!beforeCall) {
              continue;
            }
            const llvm::Value *obj =
                llvm::getUnderlyingObject(store->getPointerOperand());
            auto *alloca = llvm::dyn_cast_or_null<llvm::AllocaInst>(obj);
            if (alloca != nullptr && alloca->hasName() &&
                alloca->getName().starts_with("notdec_stack.native")) {
              return true;
            }
            continue;
          }
          if (visited.size() < 32 &&
              (llvm::isa<llvm::BitCastInst>(user) ||
               llvm::isa<llvm::FreezeInst>(user))) {
            queue.push_back(llvm::cast<llvm::Value>(user));
          }
        }
      }
    }
    return false;
  }

  // Sibling devirtualization target evidence: a residual value register is
  // consumed before the call when the same value is both compared against a
  // non-null address/global/constant-address load and used as another indirect
  // call target in the same function.  Traverse only CastInst/FreezeInst users
  // (max 16 steps) so derived masks/shifts (And/LShr) cannot manufacture this
  // evidence for the original argument slot.
  bool siblingDevirtTargetConsumedBeforeCall(
      llvm::Value *value, llvm::CallBase &call,
      llvm::DominatorTree &domTree) const {
    if (value == nullptr || call.getCalledFunction() != nullptr) {
      return false;
    }
    auto happensBeforeCall = [&](llvm::Instruction &inst) {
      if (inst.getParent() == call.getParent()) {
        return inst.comesBefore(&call);
      }
      return domTree.dominates(&inst, &call);
    };
    struct PendingValue {
      llvm::Value *Value;
      unsigned Depth;
    };
    llvm::SmallVector<PendingValue, 16> worklist{{value, 0}};
    llvm::SmallPtrSet<const llvm::Value *, 32> visited;
    bool sawDominatingEqNeCmp = false;
    bool sawSiblingIndirectCallTarget = false;
    while (!worklist.empty()) {
      PendingValue pending = worklist.pop_back_val();
      if (pending.Value == nullptr ||
          !visited.insert(pending.Value).second) {
        continue;
      }
      llvm::Value *current = pending.Value;
      for (llvm::User *user : current->users()) {
        if (auto *otherCall = llvm::dyn_cast<llvm::CallBase>(user)) {
          if (otherCall != &call &&
              otherCall->getCalledFunction() == nullptr &&
              otherCall->getCalledOperand() == current &&
              otherCall->getFunction() == call.getFunction()) {
            sawSiblingIndirectCallTarget = true;
          }
        }
        if (auto *compare = llvm::dyn_cast<llvm::ICmpInst>(user)) {
          const llvm::ICmpInst::Predicate predicate =
              compare->getPredicate();
          if ((predicate == llvm::ICmpInst::ICMP_EQ ||
               predicate == llvm::ICmpInst::ICMP_NE) &&
              happensBeforeCall(*compare)) {
            for (unsigned index = 0; index < 2; ++index) {
              if (compare->getOperand(index) != current) {
                continue;
              }
              const llvm::Value *other = compare->getOperand(1 - index);
              if (!isZeroConstantValue(other) &&
                  (isAddressConstantCounterpart(other) ||
                   isNonzeroConstantAddressOrGlobalLoad(other))) {
                sawDominatingEqNeCmp = true;
                break;
              }
            }
          }
          continue;
        }
        if (pending.Depth < 16 &&
            (llvm::isa<llvm::CastInst>(user) ||
             llvm::isa<llvm::FreezeInst>(user))) {
          worklist.push_back(
              {llvm::cast<llvm::Value>(user), pending.Depth + 1});
        }
      }
    }
    return sawDominatingEqNeCmp && sawSiblingIndirectCallTarget;
  }

  static bool isConstantOperandIntBinaryOp(llvm::Instruction *inst) {
    auto *binary = llvm::dyn_cast_or_null<llvm::BinaryOperator>(inst);
    if (binary == nullptr || !binary->getType()->isIntegerTy()) {
      return false;
    }
    switch (binary->getOpcode()) {
    case llvm::Instruction::Add:
    case llvm::Instruction::Sub:
    case llvm::Instruction::And:
    case llvm::Instruction::Or:
    case llvm::Instruction::Xor:
    case llvm::Instruction::LShr:
    case llvm::Instruction::Shl:
    case llvm::Instruction::AShr:
      break;
    default:
      return false;
    }
    return llvm::isa<llvm::ConstantInt>(binary->getOperand(0)) ||
           llvm::isa<llvm::ConstantInt>(binary->getOperand(1));
  }

  // Pure register-SSA bit-assembly fragment (casts around constant-mask And,
  // constant-shift Shl/LShr, and Or whose arms are themselves such fragments).
  // Used by the B2 strict reuse guard so the load->insertBitsIntoInteger
  // wrapper chain remains transparent without allowing arbitrary data-flow Or.
  static bool isBitAssemblyFragment(const llvm::Value *value,
                                    unsigned depth = 0) {
    if (value == nullptr || depth > 16) {
      return false;
    }
    if (llvm::isa<llvm::ConstantInt>(value)) {
      return true;
    }
    auto *inst = llvm::dyn_cast<llvm::Instruction>(value);
    if (inst == nullptr) {
      return false;
    }
    if (llvm::isa<llvm::CastInst>(inst) ||
        llvm::isa<llvm::FreezeInst>(inst)) {
      return inst->getNumOperands() > 0 &&
             isBitAssemblyFragment(inst->getOperand(0), depth + 1);
    }
    auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(inst);
    if (binary == nullptr) {
      return false;
    }
    switch (binary->getOpcode()) {
    case llvm::Instruction::And:
      return llvm::isa<llvm::ConstantInt>(binary->getOperand(0)) ||
             llvm::isa<llvm::ConstantInt>(binary->getOperand(1));
    case llvm::Instruction::Or:
      return llvm::isa<llvm::ConstantInt>(binary->getOperand(0)) ||
             llvm::isa<llvm::ConstantInt>(binary->getOperand(1)) ||
             (isBitAssemblyFragment(binary->getOperand(0), depth + 1) &&
              isBitAssemblyFragment(binary->getOperand(1), depth + 1));
    case llvm::Instruction::Shl:
    case llvm::Instruction::LShr:
      return llvm::isa<llvm::ConstantInt>(binary->getOperand(1));
    default:
      return false;
    }
  }

  // Sleigh overflow-flag intrinsic: `llvm.{s,u}{add,sub}.with.overflow.*`
  // computed against a constant immediate.  Only pure, side-effect-free
  // failures are treated as pass-through; arbitrary calls must still reject.
  static bool isOverflowWithConstantIntrinsicCall(const llvm::Value *value) {
    auto *call = llvm::dyn_cast_or_null<llvm::CallBase>(value);
    if (call == nullptr) {
      return false;
    }
    llvm::Function *callee = call->getCalledFunction();
    if (callee == nullptr || !callee->isIntrinsic()) {
      return false;
    }
    llvm::StringRef name = callee->getName();
    const bool isOverflowIntrinsic =
        name.starts_with("llvm.ssub.with.overflow.") ||
        name.starts_with("llvm.sadd.with.overflow.") ||
        name.starts_with("llvm.usub.with.overflow.") ||
        name.starts_with("llvm.uadd.with.overflow.");
    if (!isOverflowIntrinsic || call->arg_size() != 2) {
      return false;
    }
    return llvm::isa<llvm::ConstantInt>(call->getArgOperand(0)) ||
           llvm::isa<llvm::ConstantInt>(call->getArgOperand(1));
  }

  // Sleigh flag-computation intrinsics that are semantically pure but still
  // need their downstream users traversed as pass-through nodes.
  static bool isSleighFlagIntrinsicCall(const llvm::CallBase &call) {
    llvm::Function *callee = call.getCalledFunction();
    if (callee == nullptr || !callee->isIntrinsic()) {
      return false;
    }
    if (callee->getName().starts_with("llvm.ctpop.")) {
      return true;
    }
    return isOverflowWithConstantIntrinsicCall(&call);
  }

  unsigned globalBitWidth(const llvm::GlobalVariable *global) const {
    if (global == nullptr) {
      return 0;
    }
    if (const RegisterUnit *unit =
            unitForGlobal(const_cast<llvm::GlobalVariable *>(global))) {
      return registerWidthOf(*unit);
    }
    if (auto *integer =
            llvm::dyn_cast_or_null<llvm::IntegerType>(global->getValueType())) {
      return integer->getBitWidth();
    }
    return 0;
  }

  // Flag registers (CF/OF/SF/ZF/PF...) are registered <=8-bit globals.  A plain
  // i8 global without !notdec.register metadata is not a flag register, and
  // x86 flag synchronization through notdec.reg.* boundaries is not a semantic
  // escape for a boolean guard result, while wide GPR boundaries are.
  bool isFlagRegisterGlobal(const llvm::GlobalVariable *global) const {
    if (unitForGlobal(const_cast<llvm::GlobalVariable *>(global)) == nullptr) {
      return false;
    }
    unsigned width = globalBitWidth(global);
    return width > 0 && width <= 8;
  }

  static bool selectResultOnlyFeedsConditionalBranch(
      const llvm::SelectInst *select) {
    if (select == nullptr || !select->getType()->isIntegerTy(1)) {
      return false;
    }
    for (const llvm::User *user : select->users()) {
      auto *br = llvm::dyn_cast<llvm::BranchInst>(user);
      if (br == nullptr || !br->isConditional() ||
          br->getCondition() != select) {
        return false;
      }
    }
    return true;
  }

  // Bounded (32 nodes) forward boolean check for an ICmpInst result.  The
  // compare result may only be consumed by branch/switch guards, boolean
  // combination pass-throughs (i1/i8 And/Or/Xor, ZExt/Trunc to <=8 bits,
  // i1-only SelectInst feeding a conditional branch), or x86 flag-register
  // boundary synchronization (<=8-bit flag globals).  Any store, non-helper
  // call, return, wide-register boundary, or other semantic escape rejects.
  bool compareResultOnlyFeedsGuardsAndFlagBoundaries(
      llvm::ICmpInst *cmp) const {
    if (cmp == nullptr) {
      return false;
    }
    llvm::SmallPtrSet<const llvm::Value *, 32> seen;
    llvm::SmallPtrSet<const llvm::Value *, 32> expanded;
    llvm::SmallVector<llvm::Value *, 16> worklist;
    seen.insert(cmp);
    expanded.insert(cmp);
    worklist.push_back(cmp);
    while (!worklist.empty()) {
      llvm::Value *current = worklist.pop_back_val();
      for (llvm::User *user : current->users()) {
        auto *inst = llvm::dyn_cast<llvm::Instruction>(user);
        if (inst == nullptr) {
          return false;
        }
        if (seen.insert(inst).second && seen.size() > 32) {
          return false;
        }
        if (auto *br = llvm::dyn_cast<llvm::BranchInst>(inst)) {
          if (!br->isConditional() || br->getCondition() != current) {
            return false;
          }
          continue;
        }
        if (auto *sw = llvm::dyn_cast<llvm::SwitchInst>(inst)) {
          if (sw->getCondition() != current) {
            return false;
          }
          continue;
        }
        if (auto *select = llvm::dyn_cast<llvm::SelectInst>(inst)) {
          if (!select->getType()->isIntegerTy(1) ||
              !selectResultOnlyFeedsConditionalBranch(select)) {
            return false;
          }
          continue;
        }
        if (auto *call = llvm::dyn_cast<llvm::CallBase>(inst)) {
          if (std::optional<NativeRegisterBoundaryInfo> info =
                  parseNativeRegisterBoundary(*call)) {
            const bool isFlagBoundaryKind =
                info->Kind == NativeRegisterBoundaryKind::CallIn ||
                info->Kind == NativeRegisterBoundaryKind::CallOut ||
                info->Kind == NativeRegisterBoundaryKind::Exit;
            if (isFlagBoundaryKind &&
                isFlagRegisterGlobal(info->Global)) {
              continue;
            }
          }
          return false;
        }
        if (auto *phi = llvm::dyn_cast<llvm::PHINode>(inst)) {
          if (phi->getType()->isIntegerTy() &&
              (phi->getType()->getIntegerBitWidth() == 1 ||
               phi->getType()->getIntegerBitWidth() == 8)) {
            if (expanded.insert(phi).second) {
              worklist.push_back(phi);
            }
            continue;
          }
          return false;
        }
        if (llvm::isa<llvm::StoreInst>(inst) ||
            llvm::isa<llvm::LoadInst>(inst) ||
            llvm::isa<llvm::ReturnInst>(inst)) {
          return false;
        }
        if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(inst)) {
          const bool isBooleanOp =
              binary->getOpcode() == llvm::Instruction::And ||
              binary->getOpcode() == llvm::Instruction::Or ||
              binary->getOpcode() == llvm::Instruction::Xor;
          const bool narrowBoolean =
              binary->getType()->isIntegerTy() &&
              (binary->getType()->getIntegerBitWidth() == 1 ||
               binary->getType()->getIntegerBitWidth() == 8);
          if (isBooleanOp && narrowBoolean) {
            if (expanded.insert(binary).second) {
              worklist.push_back(binary);
            }
            continue;
          }
          return false;
        }
        if (auto *zext = llvm::dyn_cast<llvm::ZExtInst>(inst)) {
          if (zext->getType()->isIntegerTy() &&
              zext->getType()->getIntegerBitWidth() >= 1 &&
              zext->getType()->getIntegerBitWidth() <= 8) {
            if (expanded.insert(zext).second) {
              worklist.push_back(zext);
            }
            continue;
          }
          return false;
        }
        if (auto *trunc = llvm::dyn_cast<llvm::TruncInst>(inst)) {
          if (trunc->getType()->isIntegerTy() &&
              trunc->getType()->getIntegerBitWidth() >= 1 &&
              trunc->getType()->getIntegerBitWidth() <= 8) {
            if (expanded.insert(trunc).second) {
              worklist.push_back(trunc);
            }
            continue;
          }
          return false;
        }
        return false;
      }
    }
    return true;
  }

  // Bounded forward traversal from `root` that only allows CastInst /
  // FreezeInst / PHINode pass-through and register-boundary helper leaf uses.
  bool onlyBoundaryUses(llvm::Value *root, llvm::GlobalVariable *slotGlobal,
                        unsigned budget) const {
    if (root == nullptr) {
      return false;
    }
    llvm::SmallPtrSet<const llvm::Value *, 32> seenUsers;
    llvm::SmallPtrSet<const llvm::Value *, 32> expanded;
    llvm::SmallVector<llvm::Value *, 32> worklist;
    expanded.insert(root);
    worklist.push_back(root);
    while (!worklist.empty()) {
      llvm::Value *current = worklist.pop_back_val();
      for (llvm::User *user : current->users()) {
        auto *inst = llvm::dyn_cast<llvm::Instruction>(user);
        if (inst == nullptr) {
          return false;
        }
        if (seenUsers.insert(inst).second && seenUsers.size() > budget) {
          return false;
        }
        if (llvm::isa<llvm::CastInst>(inst) ||
            llvm::isa<llvm::FreezeInst>(inst) ||
            llvm::isa<llvm::PHINode>(inst)) {
          if (expanded.insert(inst).second) {
            worklist.push_back(inst);
          }
          continue;
        }
        if (auto *call = llvm::dyn_cast<llvm::CallBase>(inst)) {
          if (std::optional<NativeRegisterBoundaryInfo> info =
                  parseNativeRegisterBoundary(*call)) {
            if (info->Global == slotGlobal ||
                isFlagRegisterGlobal(info->Global)) {
              continue;
            }
          }
        }
        return false;
      }
    }
    return true;
  }

  // B1 (path-constant proof, always enabled): a dead-zero merge PHI before the
  // indirect call whose every incoming edge is either a zero constant or
  // selected by an `icmp eq/ne 0` guard on that incoming value.  The PHI
  // itself must only flow through register-SSA boundary helpers (no other
  // semantic consumption).
  bool allIncomingZeroGuardedPhiBeforeCall(
      llvm::Value *value, llvm::CallBase &call,
      llvm::GlobalVariable *slotGlobal,
      llvm::DominatorTree &domTree) const {
    if (value == nullptr) {
      return false;
    }
    llvm::Value *strippedValue =
        const_cast<llvm::Value *>(stripCastAndFreezeValue(value));
    auto *phi = llvm::dyn_cast_or_null<llvm::PHINode>(strippedValue);
    if (phi == nullptr || phi->getNumIncomingValues() < 2) {
      return false;
    }
    if (!domTree.dominates(phi, &call)) {
      return false;
    }
    for (unsigned i = 0; i < phi->getNumIncomingValues(); ++i) {
      llvm::Value *incoming = phi->getIncomingValue(i);
      llvm::BasicBlock *pred = phi->getIncomingBlock(i);
      if (isZeroConstantValue(incoming)) {
        continue;
      }
      auto *br = pred == nullptr
                     ? nullptr
                     : llvm::dyn_cast<llvm::BranchInst>(pred->getTerminator());
      if (br == nullptr || !br->isConditional()) {
        return false;
      }
      auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(br->getCondition());
      if (cmp == nullptr) {
        return false;
      }
      bool guardSelectsPhi = false;
      if (cmp->getPredicate() == llvm::ICmpInst::ICMP_EQ &&
          br->getSuccessor(0) == phi->getParent() &&
          br->getSuccessor(1) != phi->getParent()) {
        guardSelectsPhi = true;
      } else if (cmp->getPredicate() == llvm::ICmpInst::ICMP_NE &&
                 br->getSuccessor(1) == phi->getParent() &&
                 br->getSuccessor(0) != phi->getParent()) {
        guardSelectsPhi = true;
      }
      if (!guardSelectsPhi) {
        return false;
      }
      const llvm::Value *strippedIncoming =
          stripZeroPreservingCastAndFreeze(incoming);
      bool compareMatchesIncoming = false;
      for (unsigned opIndex = 0; opIndex < 2; ++opIndex) {
        const llvm::Value *zeroSide = cmp->getOperand(opIndex);
        const llvm::Value *otherSide = cmp->getOperand(1 - opIndex);
        if (isZeroConstantValue(zeroSide) &&
            stripZeroPreservingCastAndFreeze(otherSide) ==
                strippedIncoming) {
          compareMatchesIncoming = true;
          break;
        }
      }
      if (!compareMatchesIncoming) {
        return false;
      }
    }
    return onlyBoundaryUses(phi, slotGlobal, 64);
  }

  static bool isBooleanCombinationUser(llvm::Instruction *inst) {
    if (auto *binary = llvm::dyn_cast_or_null<llvm::BinaryOperator>(inst)) {
      switch (binary->getOpcode()) {
      case llvm::Instruction::And:
      case llvm::Instruction::Or:
      case llvm::Instruction::Xor:
        return true;
      default:
        return false;
      }
    }
    return llvm::isa_and_nonnull<llvm::SelectInst>(inst) ||
           llvm::isa_and_nonnull<llvm::ZExtInst>(inst) ||
           llvm::isa_and_nonnull<llvm::TruncInst>(inst);
  }

  bool feedsDominatingConditionalBranch(
      llvm::Value *start, llvm::CallBase &call,
      llvm::DominatorTree &domTree) const {
    struct PendingValue {
      llvm::Value *Value;
      unsigned Depth;
    };
    llvm::SmallPtrSet<const llvm::Value *, 32> visited;
    llvm::SmallVector<PendingValue, 16> worklist{{start, 0}};
    while (!worklist.empty()) {
      PendingValue pending = worklist.pop_back_val();
      if (pending.Value == nullptr || pending.Depth > 16) {
        continue;
      }
      if (!visited.insert(pending.Value).second) {
        continue;
      }
      if (visited.size() > 64) {
        return false;
      }
      for (llvm::User *user : pending.Value->users()) {
        auto *br = llvm::dyn_cast<llvm::BranchInst>(user);
        if (br != nullptr) {
          if (br->isConditional() && br->getCondition() == pending.Value &&
              br->getParent() != call.getParent() &&
              domTree.dominates(br->getParent(), call.getParent())) {
            return true;
          }
          continue;
        }
        if (pending.Depth >= 16) {
          continue;
        }
        auto *inst = llvm::dyn_cast<llvm::Instruction>(user);
        if (isBooleanCombinationUser(inst)) {
          worklist.push_back({inst, pending.Depth + 1});
        }
      }
    }
    return false;
  }

  // Reach a dominating branch guard (ICmp feeding a conditional branch in a
  // different, dominating block, or a SwitchInst terminator) from `defInst`
  // through register-SSA transparent operations only.
  bool hasDominatingBranchGuardFromDefinition(
      llvm::Instruction *defInst, llvm::CallBase &call,
      llvm::DominatorTree &domTree) const {
    auto happensBeforeCall = [&](llvm::Instruction &inst) {
      if (inst.getParent() == call.getParent()) {
        return inst.comesBefore(&call);
      }
      return domTree.dominates(&inst, &call);
    };
    struct PendingInst {
      llvm::Instruction *Inst;
      unsigned Depth;
    };
    llvm::SmallPtrSet<const llvm::Value *, 32> expanded;
    llvm::SmallVector<PendingInst, 16> worklist{{defInst, 0}};
    expanded.insert(defInst);
    while (!worklist.empty()) {
      PendingInst pending = worklist.pop_back_val();
      if (pending.Inst == nullptr) {
        continue;
      }
      for (llvm::User *user : pending.Inst->users()) {
        if (auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(user)) {
          if (happensBeforeCall(*cmp) &&
              feedsDominatingConditionalBranch(cmp, call, domTree)) {
            return true;
          }
          continue;
        }
        if (auto *sw = llvm::dyn_cast<llvm::SwitchInst>(user)) {
          if (sw->getParent() != call.getParent() &&
              domTree.dominates(sw->getParent(), call.getParent())) {
            return true;
          }
          continue;
        }
        auto *inst = llvm::dyn_cast<llvm::Instruction>(user);
        if (inst == nullptr) {
          continue;
        }
        bool transparent = llvm::isa<llvm::CastInst>(inst) ||
                           llvm::isa<llvm::FreezeInst>(inst) ||
                           llvm::isa<llvm::PHINode>(inst) ||
                           isConstantOperandIntBinaryOp(inst);
        if (!transparent) {
          continue;
        }
        if (expanded.insert(inst).second) {
          if (expanded.size() > 128) {
            return false;
          }
          worklist.push_back({inst, pending.Depth + 1});
        }
      }
    }
    return false;
  }

  // Strict no-other-semantic-reuse guard for B2: every forward user of
  // `defInst` must be either a transparent pass-through (cast/freeze/PHI or an
  // integer binary op with a ConstantInt operand), a branch-guard leaf
  // (ICmpInst/SwitchInst), or a register-boundary helper.  Compare results
  // must only feed guard/flag uses, and boundary helpers must target
  // `slotGlobal` itself or a <=8-bit flag register.
  bool definitionOnlyFeedsBranchGuardsAndBoundaries(
      llvm::Instruction *defInst,
      llvm::CallBase &call,
      llvm::GlobalVariable *slotGlobal) const {
    constexpr size_t kMaxCallPathBlocks = 512;
    llvm::SmallPtrSet<const llvm::BasicBlock *, 32> reachableFromCall;
    llvm::SmallPtrSet<const llvm::BasicBlock *, 32> reachesCall;
    bool fullFunctionScope = false;
    auto collectBounded = [&](const llvm::BasicBlock *start,
                              llvm::SmallPtrSetImpl<const llvm::BasicBlock *>
                                  &visited,
                              bool forward) {
      llvm::SmallVector<const llvm::BasicBlock *, 64> queue;
      visited.insert(start);
      queue.push_back(start);
      if (visited.size() > kMaxCallPathBlocks) {
        return false;
      }
      for (size_t index = 0; index < queue.size(); ++index) {
        const llvm::BasicBlock *bb = queue[index];
        if (forward) {
          for (const llvm::BasicBlock *next : llvm::successors(bb)) {
            if (visited.insert(next).second) {
              if (visited.size() > kMaxCallPathBlocks) {
                return false;
              }
              queue.push_back(next);
            }
          }
        } else {
          for (const llvm::BasicBlock *prev : llvm::predecessors(bb)) {
            if (visited.insert(prev).second) {
              if (visited.size() > kMaxCallPathBlocks) {
                return false;
              }
              queue.push_back(prev);
            }
          }
        }
      }
      return true;
    };
    if (call.getParent() != nullptr) {
      const bool forwardOk =
          collectBounded(call.getParent(), reachableFromCall, true);
      const bool backwardOk =
          collectBounded(call.getParent(), reachesCall, false);
      fullFunctionScope = !forwardOk || !backwardOk;
    } else {
      fullFunctionScope = true;
    }
    auto onCallPath = [&](const llvm::BasicBlock *bb) {
      if (fullFunctionScope || bb == nullptr) {
        return true;
      }
      return reachesCall.count(bb) != 0 || reachableFromCall.count(bb) != 0;
    };
    llvm::SmallPtrSet<const llvm::Value *, 32> seenUsers;
    llvm::SmallPtrSet<const llvm::Value *, 32> expanded;
    llvm::SmallVector<llvm::Instruction *, 32> worklist;
    expanded.insert(defInst);
    worklist.push_back(defInst);
    while (!worklist.empty()) {
      llvm::Instruction *current = worklist.pop_back_val();
      for (llvm::User *user : current->users()) {
        auto *inst = llvm::dyn_cast<llvm::Instruction>(user);
        if (inst == nullptr) {
          return false;
        }
        if (auto *phi = llvm::dyn_cast<llvm::PHINode>(inst)) {
          if (!onCallPath(phi->getParent())) {
            continue;
          }
          bool hasOnCallPathIncomingFromCurrent = false;
          for (unsigned i = 0; i < phi->getNumIncomingValues(); ++i) {
            if (phi->getIncomingValue(i) == current &&
                onCallPath(phi->getIncomingBlock(i))) {
              hasOnCallPathIncomingFromCurrent = true;
              break;
            }
          }
          if (!hasOnCallPathIncomingFromCurrent) {
            continue;
          }
        } else if (!onCallPath(inst->getParent())) {
          // A user in a sibling branch that is CFG-disjoint from the call
          // cannot execute together with the call; ignore its reuse.
          continue;
        }
        if (seenUsers.insert(inst).second && seenUsers.size() > 128) {
          return false;
        }
        if (auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(inst)) {
          if (!compareResultOnlyFeedsGuardsAndFlagBoundaries(cmp)) {
            return false;
          }
          continue;
        }
        if (llvm::isa<llvm::SwitchInst>(inst)) {
          continue;
        }
        if (auto *call = llvm::dyn_cast<llvm::CallBase>(inst)) {
          if (std::optional<NativeRegisterBoundaryInfo> info =
                  parseNativeRegisterBoundary(*call)) {
            if (info->Global == slotGlobal ||
                isFlagRegisterGlobal(info->Global)) {
              continue;
            }
          }
          if (isSleighFlagIntrinsicCall(*call)) {
            if (expanded.insert(inst).second) {
              if (expanded.size() > 128) {
                return false;
              }
              worklist.push_back(inst);
            }
            continue;
          }
          return false;
        }
        if (auto *extract = llvm::dyn_cast<llvm::ExtractValueInst>(inst)) {
          if (!isOverflowWithConstantIntrinsicCall(
                  extract->getAggregateOperand())) {
            return false;
          }
          if (expanded.insert(inst).second) {
            if (expanded.size() > 128) {
              return false;
            }
            worklist.push_back(inst);
          }
          continue;
        }
        if (llvm::isa<llvm::IntToPtrInst>(inst) ||
            llvm::isa<llvm::PtrToIntInst>(inst) ||
            llvm::isa<llvm::StoreInst>(inst) ||
            llvm::isa<llvm::LoadInst>(inst) ||
            llvm::isa<llvm::GetElementPtrInst>(inst) ||
            llvm::isa<llvm::ReturnInst>(inst) ||
            llvm::isa<llvm::AtomicRMWInst>(inst) ||
            llvm::isa<llvm::AtomicCmpXchgInst>(inst) ||
            llvm::isa<llvm::SelectInst>(inst)) {
          return false;
        }
        bool passThrough = llvm::isa<llvm::CastInst>(inst) ||
                           llvm::isa<llvm::FreezeInst>(inst) ||
                           llvm::isa<llvm::PHINode>(inst) ||
                           isConstantOperandIntBinaryOp(inst) ||
                           (llvm::isa<llvm::BinaryOperator>(inst) &&
                            isBitAssemblyFragment(inst));
        if (!passThrough) {
          return false;
        }
        if (expanded.insert(inst).second) {
          if (expanded.size() > 128) {
            return false;
          }
          worklist.push_back(inst);
        }
      }
    }
    return true;
  }

  // B2 only applies to load-backed flag/tag guards: the definition must be a
  // LoadInst, or a PHINode whose every non-zero incoming edge (after stripping
  // casts/freezes) is a LoadInst.  Arithmetic-computed arguments are never
  // matched.
  bool isNonRegisterGlobalLoad(const llvm::Value *value) const {
    auto *load = llvm::dyn_cast_or_null<llvm::LoadInst>(value);
    if (load == nullptr) {
      return false;
    }
    auto *global = llvm::dyn_cast_or_null<llvm::GlobalVariable>(
        load->getPointerOperand()->stripPointerCasts());
    if (global == nullptr) {
      return true;
    }
    return Units.count(const_cast<llvm::GlobalVariable *>(global)) == 0 &&
           global->getMetadata("notdec.register") == nullptr;
  }

  bool isLoadBackedDefinition(llvm::Instruction *defInst) const {
    if (defInst == nullptr) {
      return false;
    }
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(defInst)) {
      return isNonRegisterGlobalLoad(load);
    }
    auto *phi = llvm::dyn_cast<llvm::PHINode>(defInst);
    if (phi == nullptr) {
      return false;
    }
    bool sawNonZero = false;
    for (unsigned i = 0; i < phi->getNumIncomingValues(); ++i) {
      const llvm::Value *stripped =
          stripCastAndFreezeValue(phi->getIncomingValue(i));
      if (isZeroConstantValue(stripped)) {
        continue;
      }
      if (!isNonRegisterGlobalLoad(stripped)) {
        return false;
      }
      sawNonZero = true;
    }
    return sawNonZero;
  }

  // B2 (non-sound): a load-backed local definition consumed only by a
  // dominating branch guard and same-slot/flag register-SSA boundary helpers.
  bool branchGuardOnlyLocalBeforeCall(llvm::Value *rawValue,
                                      llvm::CallBase &call,
                                      llvm::GlobalVariable *slotGlobal,
                                      llvm::DominatorTree &domTree) const {
    if (rawValue == nullptr) {
      return false;
    }
    llvm::Value *strippedValue =
        const_cast<llvm::Value *>(peelBitAssemblyToUniqueSource(rawValue));
    auto *defInst =
        llvm::dyn_cast_or_null<llvm::Instruction>(strippedValue);
    if (defInst == nullptr) {
      return false;
    }
    if (!isLoadBackedDefinition(defInst)) {
      return false;
    }
    if (!hasDominatingBranchGuardFromDefinition(defInst, call, domTree)) {
      return false;
    }
    return definitionOnlyFeedsBranchGuardsAndBoundaries(defInst, call,
                                                        slotGlobal);
  }
};

std::optional<StackSlotKey>
resolveFastNativeFrameSlot(llvm::Value *ptr, const llvm::DataLayout &dl) {
  if (ptr == nullptr) {
    return std::nullopt;
  }
  ptr = ptr->stripPointerCasts();
  llvm::APInt offset(64, 0);
  llvm::Value *base = ptr->stripAndAccumulateConstantOffsets(
      dl, offset, /*AllowNonInbounds=*/true);
  auto *alloca = llvm::dyn_cast_or_null<llvm::AllocaInst>(base);
  if (alloca == nullptr || !alloca->hasName() ||
      !alloca->getName().starts_with("notdec_stack.native")) {
    return std::nullopt;
  }
  return StackSlotKey{alloca, offset.getSExtValue()};
}

struct LocalStackSlotHelper {
  const AbiFacts &Abi;
  llvm::GlobalVariable *StackPointer = nullptr;
  std::map<llvm::Function *, std::unique_ptr<NativeStackAddressAnalysis>>
      Analyses;
  std::map<llvm::Function *, std::unique_ptr<llvm::DominatorTree>> DomTrees;
  std::map<llvm::Function *,
           std::optional<std::pair<llvm::AllocaInst *, int64_t>>>
      FrameOrigins;

  LocalStackSlotHelper(
      const AbiFacts &abi, llvm::Module &module,
      const std::map<llvm::GlobalVariable *, RegisterUnit> &units)
      : Abi(abi) {
    if (const RegisterUnit *unit = unitByName(units, abi.StackPointer)) {
      StackPointer = unit->Global;
    }
    if (StackPointer == nullptr && !abi.StackPointer.empty()) {
      StackPointer = findNativeStackPointerGlobal(module, abi.StackPointer);
    }
  }

  NativeStackAddressAnalysis &analysisFor(llvm::Function &function) {
    auto &slot = Analyses[&function];
    if (!slot) {
      slot = std::make_unique<NativeStackAddressAnalysis>(
          function, StackPointer, Abi.StackPointer);
    }
    return *slot;
  }

  llvm::DominatorTree &domTreeFor(llvm::Function &function) {
    auto &slot = DomTrees[&function];
    if (!slot) {
      slot = std::make_unique<llvm::DominatorTree>(function);
    }
    return *slot;
  }

  std::optional<std::pair<llvm::AllocaInst *, int64_t>>
  frameOriginFor(llvm::Function &function) {
    auto found = FrameOrigins.find(&function);
    if (found != FrameOrigins.end()) {
      return found->second;
    }
    std::optional<std::pair<llvm::AllocaInst *, int64_t>> origin =
        nativeFrameOrigin(function);
    FrameOrigins.emplace(&function, origin);
    return origin;
  }

  std::optional<StackSlotKey> keyFor(const NativeStackAddress &address) const {
    llvm::Value *base =
        address.Kind == NativeStackAddressKind::EntryStackPointer
            ? StackPointer
            : address.Base;
    if (base == nullptr) {
      return std::nullopt;
    }
    return StackSlotKey{base, address.Offset};
  }

  std::optional<StackSlotKey>
  callsiteKey(llvm::CallBase &call,
              const NativeRegisterCallInputSlot &slot) {
    llvm::Function *function = call.getFunction();
    const auto *callInst = llvm::dyn_cast<llvm::CallInst>(&call);
    const bool isTailCall = callInst != nullptr && callInst->isTailCall();
    if (function == nullptr ||
        slot.StackOffset >
            static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) ||
        (!isTailCall &&
         Abi.StackShift >
             static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))) {
      return std::nullopt;
    }
    int64_t stackOffset = static_cast<int64_t>(slot.StackOffset);
    if (isTailCall) {
      return keyFor(NativeStackAddress{
          NativeStackAddressKind::EntryStackPointer, nullptr, stackOffset});
    }
    llvm::MDNode *spNode = call.getMetadata("notdec.callsite_sp_offset");
    if (spNode != nullptr && spNode->getNumOperands() == 1) {
      auto *constant = llvm::dyn_cast_or_null<llvm::ConstantAsMetadata>(
          spNode->getOperand(0).get());
      auto *frameOffset =
          constant == nullptr
              ? nullptr
              : llvm::dyn_cast_or_null<llvm::ConstantInt>(
                    constant->getValue());
      if (frameOffset != nullptr) {
        std::optional<std::pair<llvm::AllocaInst *, int64_t>> frame =
            frameOriginFor(*function);
        if (frame && frame->first != nullptr) {
          int64_t stackShift = static_cast<int64_t>(Abi.StackShift);
          int64_t delta = stackOffset >= stackShift
                              ? stackOffset - stackShift
                              : -(stackShift - stackOffset);
          return StackSlotKey{frame->first,
                              frameOffset->getSExtValue() + delta};
        }
      }
    }
    NativeStackAddressAnalysis &analysis = analysisFor(*function);
    std::optional<NativeStackAddress> current =
        analysis.stackPointerBefore(call);
    if (!current) {
      return std::nullopt;
    }
    int64_t stackShift = static_cast<int64_t>(Abi.StackShift);
    int64_t delta = stackOffset >= stackShift ? stackOffset - stackShift
                                              : -(stackShift - stackOffset);
    std::optional<NativeStackAddress> address =
        nativeStackAddressWithOffset(*current, delta);
    if (!address) {
      return std::nullopt;
    }
    return keyFor(*address);
  }

  std::map<StackSlotKey, llvm::StoreInst *>
  collectStackStoresAtCall(llvm::CallBase &call) {
    std::map<StackSlotKey, llvm::StoreInst *> stores;
    llvm::Function *function = call.getFunction();
    llvm::BasicBlock *block = call.getParent();
    if (function == nullptr || block == nullptr) {
      return stores;
    }
    // With callsite_sp_offset present and a valid native frame origin, every
    // expected stack slot is already expressed in notdec_stack.native
    // coordinates, so direct alloca + constant-offset GEP resolution is
    // equivalent to NativeStackAddressAnalysis without building the full
    // per-block SP dataflow (which is very expensive on huge functions).
    const bool useFastNativeFrame =
        call.getMetadata("notdec.callsite_sp_offset") != nullptr &&
        frameOriginFor(*function).has_value();
    NativeStackAddressAnalysis *analysis =
        useFastNativeFrame ? nullptr : &analysisFor(*function);
    const llvm::DataLayout &dl =
        function->getParent()->getDataLayout();
    auto scanBlock = [&](llvm::BasicBlock &scanBlock,
                         llvm::Instruction *start) -> bool {
      for (llvm::Instruction *cursor = start; cursor != nullptr;
           cursor = cursor->getPrevNode()) {
        if (auto *other = llvm::dyn_cast<llvm::CallBase>(cursor)) {
          if (isAnalyzableCall(*other)) {
            return false;
          }
        }
        auto *store = llvm::dyn_cast<llvm::StoreInst>(cursor);
        if (store == nullptr) {
          continue;
        }
        std::optional<StackSlotKey> storeKey;
        if (useFastNativeFrame) {
          storeKey = resolveFastNativeFrameSlot(
              store->getPointerOperand(), dl);
        } else {
          std::optional<NativeStackAddress> address =
              analysis->addressForPointer(store->getPointerOperand());
          if (address) {
            storeKey = keyFor(*address);
          }
        }
        if (!storeKey) {
          continue;
        }
        // 沿调用点向前扫描，同一 slot 首次遇到的就是最近 store。
        stores.emplace(*storeKey, store);
      }
      return true;
    };
    if (!scanBlock(*block, call.getPrevNode())) {
      return stores;
    }
    // 调用点 store 不在同一块时，沿支配前驱/单前驱链向上找（最多 4 块），
    // 碰到任何可分析调用就停止，绝不跨越调用。
    llvm::DominatorTree &domTree = domTreeFor(*function);
    llvm::SmallPtrSet<llvm::BasicBlock *, 16> visited;
    visited.insert(block);
    llvm::BasicBlock *current = block;
    for (unsigned depth = 0; depth < 4; ++depth) {
      llvm::SmallVector<llvm::BasicBlock *, 4> candidates;
      const unsigned predCount = llvm::pred_size(current);
      for (llvm::BasicBlock *pred : llvm::predecessors(current)) {
        if (visited.count(pred) != 0) {
          continue;
        }
        if (predCount == 1 || domTree.dominates(pred, current)) {
          candidates.push_back(pred);
        }
      }
      if (candidates.empty()) {
        break;
      }
      llvm::BasicBlock *pred = candidates.front();
      visited.insert(pred);
      if (!scanBlock(*pred, pred->getTerminator())) {
        break;
      }
      current = pred;
    }
    return stores;
  }

  void fillStackEvidence(
      llvm::CallBase &call, const NativeRegisterCallInputSlot &slot,
      const std::map<StackSlotKey, llvm::StoreInst *> &stackStoresAtCall,
      NativeRegisterCallsiteSlotEvidence &evidence) {
    llvm::Function *function = call.getFunction();
    if (function == nullptr) {
      return;
    }
    std::optional<StackSlotKey> expected = callsiteKey(call, slot);
    if (!expected) {
      return;
    }
    std::optional<StackSlotKey> expectedFrame;
    if (expected->Base == StackPointer) {
      expectedFrame = entrySlotToNativeFrameKey(*function, *expected);
    }
    llvm::StoreInst *store = nullptr;
    auto storeIt = stackStoresAtCall.find(*expected);
    if (storeIt != stackStoresAtCall.end()) {
      store = storeIt->second;
    } else if (expectedFrame) {
      auto frameIt = stackStoresAtCall.find(*expectedFrame);
      if (frameIt != stackStoresAtCall.end()) {
        store = frameIt->second;
      }
    }
    if (store == nullptr) {
      return;
    }
    evidence.Origin = NativeRegisterCallsiteValueOrigin::LocalDefinition;
    llvm::Type *valueType = store->getValueOperand()->getType();
    if (valueType != nullptr && valueType->isSized() &&
        (valueType->isIntegerTy() || valueType->isFloatingPointTy())) {
      evidence.StoreSizeBytes =
          static_cast<uint32_t>(valueType->getScalarSizeInBits() / 8);
      evidence.StoreIsFloat = valueType->isFloatingPointTy();
    }
  }
};

struct TargetCallsiteInfo {
  NativeRegisterExternalCallsiteKind Kind =
      NativeRegisterExternalCallsiteKind::UnknownExternal;
  const NativeExternalCallShape *Shape = nullptr;
};

std::optional<TargetCallsiteInfo>
classifyTargetCallsite(llvm::CallBase &call,
                       const NativeExternalCallShapeMap &externalShapes) {
  if (!isAnalyzableCall(call)) {
    return std::nullopt;
  }
  llvm::Function *callee = call.getCalledFunction();
  const NativeExternalCallShape *shape = nullptr;
  if (callee != nullptr) {
    auto shapeIt = externalShapes.find(callee->getName().str());
    if (shapeIt != externalShapes.end()) {
      shape = &shapeIt->second;
    }
  }
  if (shape != nullptr && shape->VarArg) {
    return TargetCallsiteInfo{
        NativeRegisterExternalCallsiteKind::KnownVarArg, shape};
  }
  if (callee == nullptr) {
    return TargetCallsiteInfo{
        NativeRegisterExternalCallsiteKind::UnknownExternal, nullptr};
  }
  if (callee->isDeclaration()) {
    if (shape != nullptr) {
      // Known non-vararg external call: no callsite evidence needed.
      return std::nullopt;
    }
    return TargetCallsiteInfo{
        NativeRegisterExternalCallsiteKind::UnknownExternal, nullptr};
  }
  if (isNativeVarArgFunction(*callee)) {
    return TargetCallsiteInfo{
        NativeRegisterExternalCallsiteKind::InternalVarArg, nullptr};
  }
  return std::nullopt;
}

NativeRegisterCallsiteValueOrigin
projectOrigin(const ValueSourceFlags &flags, bool slotFloat,
              bool topLevelOtherEntry, bool &forwardedEntryLike,
              bool &explicitCopy) {
  forwardedEntryLike = false;
  explicitCopy = false;
  const bool onlyEntry = flags.SawEntry && !flags.SawOtherEntry &&
                         !flags.SawCallOut && !flags.SawLocal;
  const bool onlyOther = flags.SawOtherEntry && !flags.SawEntry &&
                         !flags.SawCallOut && !flags.SawLocal;
  const bool onlyCallOut = flags.SawCallOut && !flags.SawEntry &&
                           !flags.SawOtherEntry && !flags.SawLocal;
  const bool localWithOther =
      flags.SawLocal && !flags.SawEntry && !flags.SawCallOut;
  if (onlyEntry) {
    forwardedEntryLike = true;
    return NativeRegisterCallsiteValueOrigin::ForwardedEntry;
  }
  if (onlyOther) {
    explicitCopy = true;
    forwardedEntryLike = true;
    return NativeRegisterCallsiteValueOrigin::LocalDefinition;
  }
  if (onlyCallOut) {
    return NativeRegisterCallsiteValueOrigin::CallClobber;
  }
  if (localWithOther) {
    if (slotFloat && !flags.SawFloatDef) {
      return NativeRegisterCallsiteValueOrigin::Mixed;
    }
    explicitCopy = topLevelOtherEntry;
    return NativeRegisterCallsiteValueOrigin::LocalDefinition;
  }
  return NativeRegisterCallsiteValueOrigin::Mixed;
}

bool isRegisterSlotCoveredByCallIns(
    const std::vector<std::pair<llvm::CallBase *,
                               NativeRegisterBoundaryInfo>> *nodes,
    llvm::GlobalVariable *global, uint64_t slotStart, uint64_t slotEnd,
    std::vector<std::pair<llvm::CallBase *,
                          NativeRegisterBoundaryInfo>> &overlaps) {
  if (nodes == nullptr) {
    return false;
  }
  for (const auto &entry : *nodes) {
    const NativeRegisterBoundaryInfo &info = entry.second;
    if (info.Global != global) {
      continue;
    }
    uint64_t nodeStart = info.BitOffset;
    uint64_t nodeEnd = nodeStart + info.BitWidth;
    if (nodeStart < slotEnd && slotStart < nodeEnd) {
      overlaps.push_back(entry);
    }
  }
  if (overlaps.empty()) {
    return false;
  }
  std::sort(overlaps.begin(), overlaps.end(),
            [](const auto &lhs, const auto &rhs) {
              return lhs.second.BitOffset < rhs.second.BitOffset;
            });
  uint64_t cursor = slotStart;
  for (const auto &entry : overlaps) {
    const NativeRegisterBoundaryInfo &info = entry.second;
    uint64_t nodeStart = info.BitOffset;
    uint64_t nodeEnd = nodeStart + info.BitWidth;
    if (nodeStart > cursor) {
      break;
    }
    cursor = std::max(cursor, nodeEnd);
  }
  return cursor >= slotEnd;
}

bool callInOverlapsSelectedSlots(
    const NativeRegisterBoundaryInfo &info,
    llvm::ArrayRef<NativeRegisterCallInputSlot> selected,
    const std::map<std::string, llvm::GlobalVariable *> &unitsByName,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units) {
  uint64_t callStart = info.BitOffset;
  uint64_t callEnd = callStart + info.BitWidth;
  unsigned registerWidth = 0;
  auto unitIt = units.find(info.Global);
  if (unitIt != units.end()) {
    registerWidth = registerWidthOf(unitIt->second);
  }
  for (const NativeRegisterCallInputSlot &slot : selected) {
    if (slot.Kind != NativeRegisterCallInputSlotKind::Register) {
      continue;
    }
    llvm::GlobalVariable *slotGlobal = nullptr;
    auto nameIt = unitsByName.find(slot.UnitName);
    if (nameIt != unitsByName.end()) {
      slotGlobal = nameIt->second;
    } else if (info.Global != nullptr &&
               info.Global->getName() == slot.UnitName) {
      slotGlobal = info.Global;
    }
    if (slotGlobal == nullptr || slotGlobal != info.Global) {
      continue;
    }
    uint64_t slotStart = slot.OffsetBits;
    uint64_t slotWidth = slot.SizeBits;
    if (slotWidth == 0 && registerWidth > slot.OffsetBits) {
      slotWidth = registerWidth - slot.OffsetBits;
    }
    if (slotWidth == 0) {
      continue;
    }
    uint64_t slotEnd = slotStart + slotWidth;
    if (callStart < slotEnd && slotStart < callEnd) {
      return true;
    }
  }
  return false;
}

// Strip only Freeze and lossless bit-reassembly wrappers.  Unlike
// stripCastsFreezeAndBitReassembly this never peels Trunc/ZExt/SExt/FPToUI or
// any other lossy/type-changing cast, so `zext(trunc(%S))` is never conflated
// with `%S`.
const llvm::Value *stripFreezeAndBitReassembly(const llvm::Value *value) {
  for (unsigned step = 0; value != nullptr && step < 16; ++step) {
    if (auto *freeze = llvm::dyn_cast<llvm::FreezeInst>(value)) {
      value = freeze->getOperand(0);
      continue;
    }
    const llvm::Value *peeled = peelLosslessBitReassembly(value);
    if (peeled == nullptr) {
      break;
    }
    value = peeled;
  }
  // Budget exhausted after peeling: drop any outer Freeze wrappers left over.
  for (unsigned depth = 0; value != nullptr && depth < 16; ++depth) {
    auto *freeze = llvm::dyn_cast<llvm::FreezeInst>(value);
    if (freeze == nullptr) {
      break;
    }
    value = freeze->getOperand(0);
  }
  return value;
}

// IntToPtr / BitCast are only lossless here when the source and destination
// scalar bit widths match (in particular a 64-bit pointer and a 64-bit
// integer).
bool isLosslessPointerCastOp(const llvm::Operator *op,
                             const llvm::DataLayout &dataLayout) {
  if (op == nullptr || op->getNumOperands() != 1) {
    return false;
  }
  const unsigned opcode = op->getOpcode();
  if (opcode != llvm::Instruction::IntToPtr &&
      opcode != llvm::Instruction::BitCast) {
    return false;
  }
  llvm::Type *sourceType = op->getOperand(0)->getType();
  llvm::Type *targetType = op->getType();
  if (opcode == llvm::Instruction::IntToPtr) {
    auto *integerType = llvm::dyn_cast<llvm::IntegerType>(sourceType);
    if (integerType == nullptr || !targetType->isPointerTy()) {
      return false;
    }
    llvm::TypeSize pointerSize = dataLayout.getTypeSizeInBits(targetType);
    return !pointerSize.isScalable() &&
           integerType->getBitWidth() == pointerSize.getFixedValue();
  }
  llvm::TypeSize sourceSize = dataLayout.getTypeSizeInBits(sourceType);
  llvm::TypeSize targetSize = dataLayout.getTypeSizeInBits(targetType);
  return !sourceSize.isScalable() && !targetSize.isScalable() &&
         sourceSize.getFixedValue() == targetSize.getFixedValue();
}

// Normalize a called operand through lossless wrappers only: Freeze,
// same-width IntToPtr/BitCast, and lossless bit reassembly.  Trunc/ZExt/SExt/
// FPToUI are intentionally never peeled.
const llvm::Value *
normalizeLosslessIndirectCallTarget(const llvm::Value *value,
                                    const llvm::DataLayout &dataLayout) {
  for (unsigned step = 0; value != nullptr && step < 16; ++step) {
    if (auto *freeze = llvm::dyn_cast<llvm::FreezeInst>(value)) {
      value = freeze->getOperand(0);
      continue;
    }
    if (auto *op = llvm::dyn_cast<llvm::Operator>(value)) {
      if (isLosslessPointerCastOp(op, dataLayout)) {
        value = op->getOperand(0);
        continue;
      }
      if (op->getOpcode() == llvm::Instruction::IntToPtr ||
          op->getOpcode() == llvm::Instruction::BitCast) {
        break;
      }
    }
    const llvm::Value *peeled = peelLosslessBitReassembly(value);
    if (peeled == nullptr) {
      break;
    }
    value = peeled;
  }
  // Budget exhausted after peeling: drop any outer Freeze or lossless
  // pointer/int cast wrappers left over.
  for (unsigned depth = 0; value != nullptr && depth < 16; ++depth) {
    if (auto *freeze = llvm::dyn_cast<llvm::FreezeInst>(value)) {
      value = freeze->getOperand(0);
      continue;
    }
    auto *op = llvm::dyn_cast<llvm::Operator>(value);
    if (op == nullptr || !isLosslessPointerCastOp(op, dataLayout)) {
      break;
    }
    value = op->getOperand(0);
  }
  return value;
}

// True when `value` reaches the callee operand of this indirect call through
// CastInst / FreezeInst edges (up to 16 steps), lossless bit-reassembly trees,
// and normalized lossless IntToPtr/BitCast wrappers.  Used to keep the scratch
// register that carries an indirect call target (`mov rdx, %fn; call rdx`)
// from being treated as a real argument; ordinary ExplicitCopy argument copies
// such as `mov rdi, rsi; call ...` are unaffected because their value is not
// the called operand.
bool valueUsedAsIndirectCallTarget(llvm::Value *value,
                                   const llvm::CallBase &call) {
  if (value == nullptr || call.getCalledFunction() != nullptr) {
    return false;
  }
  const llvm::Module *module =
      call.getFunction() == nullptr ? nullptr
                                    : call.getFunction()->getParent();
  const llvm::DataLayout emptyLayout("");
  const llvm::DataLayout &dataLayout =
      module == nullptr ? emptyLayout : module->getDataLayout();
  // Both sides may still carry a lossless bit-reassembly tree before
  // InstCombine (e.g. the target value was range-split and rebuilt before
  // `inttoptr`).  Normalize each side through lossless wrappers only; never
  // strip lossy casts such as zext/trunc here.
  const llvm::Value *valueRoot = stripFreezeAndBitReassembly(value);
  const llvm::Value *targetRoot =
      normalizeLosslessIndirectCallTarget(call.getCalledOperand(),
                                          dataLayout);
  if (valueRoot != nullptr && targetRoot != nullptr &&
      valueRoot == targetRoot &&
      valueRoot->getType() == targetRoot->getType()) {
    return true;
  }
  struct PendingValue {
    llvm::Value *Value;
    unsigned Depth;
  };
  llvm::SmallVector<PendingValue, 8> worklist{{value, 0}};
  llvm::SmallPtrSet<const llvm::Value *, 32> visited;
  while (!worklist.empty()) {
    PendingValue pending = worklist.pop_back_val();
    if (pending.Value == nullptr || pending.Depth > 16 ||
        !visited.insert(pending.Value).second) {
      continue;
    }
    if (pending.Value == targetRoot) {
      return true;
    }
    for (llvm::User *user : pending.Value->users()) {
      if (user == &call && call.getCalledFunction() == nullptr &&
          call.getCalledOperand() == pending.Value) {
        return true;
      }
      if (pending.Depth >= 16) {
        continue;
      }
      if (llvm::isa<llvm::CastInst>(user) ||
          llvm::isa<llvm::FreezeInst>(user)) {
        worklist.push_back(
            {llvm::cast<llvm::Value>(user), pending.Depth + 1});
        continue;
      }
      // Propagate through a lossless bit-reassembly tree rooted at a value
      // already reachable from this candidate (its peel is exactly an
      // ancestor identity), treating it as a transparent lossless edge.
      const llvm::Value *peeledUser = peelLosslessBitReassembly(user);
      if (peeledUser != nullptr &&
          (peeledUser == pending.Value ||
           visited.count(peeledUser) != 0)) {
        worklist.push_back(
            {llvm::cast<llvm::Value>(user), pending.Depth + 1});
      }
    }
  }
  return false;
}

} // namespace

std::map<llvm::Function *, FunctionSummaryFacts>
computeQuickRegisterPreScan(
    llvm::Module &module,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi, const std::set<std::string> &ignoredRegisters,
    const NativeExternalCallShapeMap &externalShapes) {
  std::vector<const RegisterUnit *> indexedUnits;
  llvm::DenseMap<llvm::GlobalVariable *, unsigned> indexByGlobal;
  std::map<std::string, llvm::GlobalVariable *> globalByName;
  for (const RegisterUnit *unitPtr : unitsInCreationOrder(module, units)) {
    const RegisterUnit &unit = *unitPtr;
    if (ignoredRegisters.count(unit.Name) != 0) {
      continue;
    }
    unsigned index = indexedUnits.size();
    indexedUnits.push_back(unitPtr);
    if (unit.Global != nullptr) {
      indexByGlobal[unit.Global] = index;
      globalByName.emplace(unit.Name, unit.Global);
    }
  }
  const unsigned unitCount = indexedUnits.size();

  std::map<llvm::Function *, QuickPreScanState> states;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    QuickPreScanState &state = states[&function];
    state.Mod.resize(unitCount);
    state.Ref.resize(unitCount);
  }

  auto markExternalClobbers = [&](QuickPreScanState &state) {
    for (unsigned index = 0; index < indexedUnits.size(); ++index) {
      const RegisterUnit &unit = *indexedUnits[index];
      if (abi.Unaffected.count(unit.Name) != 0 ||
          isSegmentBaseUnit(unit.Name) || unit.Global == nullptr) {
        continue;
      }
      state.Mod.set(index);
    }
  };

  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    QuickPreScanState &state = states[&function];
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      if (llvm::isa<llvm::ReturnInst>(inst)) {
        state.HasReturn = true;
        continue;
      }
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        RegisterAccess access = registerLoad(*load, units);
        if (access.Unit != nullptr) {
          auto indexIt = indexByGlobal.find(access.Unit->Global);
          if (indexIt != indexByGlobal.end()) {
            const bool unaffectedSave =
                abi.Unaffected.count(access.Unit->Name) != 0 &&
                readValueOnlySavedToNativeFrame(load);
            if (!unaffectedSave) {
              state.Ref.set(indexIt->second);
            }
          }
        }
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        RegisterAccess access = registerStore(*store, units);
        if (access.Unit != nullptr) {
          auto indexIt = indexByGlobal.find(access.Unit->Global);
          if (indexIt != indexByGlobal.end()) {
            state.Mod.set(indexIt->second);
          }
        }
        continue;
      }
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr) {
        continue;
      }
      if (auto partialRead = parseNativeRegisterPartialRead(*call)) {
        auto indexIt = indexByGlobal.find(partialRead->Global);
        if (indexIt != indexByGlobal.end()) {
          const RegisterUnit &unit = *indexedUnits[indexIt->second];
          const bool unaffectedSave =
              abi.Unaffected.count(unit.Name) != 0 &&
              readValueOnlySavedToNativeFrame(call);
          if (!unaffectedSave) {
            state.Ref.set(indexIt->second);
          }
        }
        continue;
      }
      if (auto partialWrite = parseNativeRegisterPartialWrite(*call)) {
        auto indexIt = indexByGlobal.find(partialWrite->Global);
        if (indexIt != indexByGlobal.end()) {
          state.Mod.set(indexIt->second);
        }
        continue;
      }
      if (!isAnalyzableCall(*call)) {
        continue;
      }
      llvm::Function *callee = call->getCalledFunction();
      if (callee != nullptr && !callee->isDeclaration()) {
        if (states.count(callee) != 0) {
          state.Callees.push_back(callee);
        }
        continue;
      }
      // External declaration or indirect call.
      markExternalClobbers(state);
      const NativeExternalCallShape *shape = nullptr;
      if (callee != nullptr) {
        auto shapeIt = externalShapes.find(callee->getName().str());
        if (shapeIt != externalShapes.end()) {
          shape = &shapeIt->second;
        }
      }
      if (shape != nullptr) {
        for (const NativeRegisterCallInputSlot &input : shape->Inputs) {
          if (input.Kind != NativeRegisterCallInputSlotKind::Register) {
            continue;
          }
          auto globalIt = globalByName.find(input.UnitName);
          if (globalIt == globalByName.end()) {
            continue;
          }
          auto indexIt = indexByGlobal.find(globalIt->second);
          if (indexIt != indexByGlobal.end()) {
            state.Ref.set(indexIt->second);
          }
        }
      } else {
        for (unsigned index = 0; index < indexedUnits.size(); ++index) {
          const RegisterUnit &unit = *indexedUnits[index];
          if (abi.Inputs.count(unit.Name) != 0) {
            state.Ref.set(index);
          }
        }
      }
    }
  }

  // Tarjan SCC over direct internal call edges. Tarjan emits SCCs in reverse
  // topological order (callees before callers), so ascending SCC id propagates
  // bottom-up and resolves cycles by taking the SCC-wide union.
  const unsigned functionCount = states.size();
  std::vector<llvm::Function *> functions;
  functions.reserve(functionCount);
  llvm::DenseMap<llvm::Function *, int> functionId;
  for (auto &entry : states) {
    functionId[entry.first] = static_cast<int>(functions.size());
    functions.push_back(entry.first);
  }
  std::vector<std::vector<int>> adjacency(functionCount);
  for (unsigned i = 0; i < functionCount; ++i) {
    for (llvm::Function *callee : states[functions[i]].Callees) {
      auto idIt = functionId.find(callee);
      if (idIt != functionId.end()) {
        adjacency[i].push_back(idIt->second);
      }
    }
  }
  std::vector<int> index(functionCount, -1);
  std::vector<int> low(functionCount, 0);
  std::vector<char> onStack(functionCount, 0);
  std::vector<int> stack;
  int nextIndex = 0;
  std::vector<std::vector<int>> sccs;
  std::function<void(int)> dfs = [&](int node) {
    index[node] = low[node] = nextIndex++;
    stack.push_back(node);
    onStack[node] = 1;
    for (int next : adjacency[node]) {
      if (index[next] == -1) {
        dfs(next);
        low[node] = std::min(low[node], low[next]);
      } else if (onStack[next]) {
        low[node] = std::min(low[node], index[next]);
      }
    }
    if (low[node] == index[node]) {
      std::vector<int> component;
      while (true) {
        int member = stack.back();
        stack.pop_back();
        onStack[member] = 0;
        component.push_back(member);
        if (member == node) {
          break;
        }
      }
      sccs.push_back(std::move(component));
    }
  };
  for (unsigned i = 0; i < functionCount; ++i) {
    if (index[i] == -1) {
      dfs(static_cast<int>(i));
    }
  }
  std::vector<llvm::BitVector> sccMod;
  std::vector<llvm::BitVector> sccRef;
  sccMod.reserve(sccs.size());
  sccRef.reserve(sccs.size());
  std::vector<int> sccOf(functionCount, -1);
  for (unsigned sccId = 0; sccId < sccs.size(); ++sccId) {
    for (int member : sccs[sccId]) {
      sccOf[member] = static_cast<int>(sccId);
    }
  }
  for (unsigned sccId = 0; sccId < sccs.size(); ++sccId) {
    llvm::BitVector aggregateMod(unitCount, false);
    llvm::BitVector aggregateRef(unitCount, false);
    for (int member : sccs[sccId]) {
      aggregateMod |= states[functions[member]].Mod;
      aggregateRef |= states[functions[member]].Ref;
    }
    for (int member : sccs[sccId]) {
      for (int callee : adjacency[member]) {
        int calleeScc = sccOf[callee];
        if (calleeScc >= static_cast<int>(sccId) || calleeScc < 0) {
          continue;
        }
        aggregateMod |= sccMod[calleeScc];
        aggregateRef |= sccRef[calleeScc];
      }
    }
    sccMod.push_back(aggregateMod);
    sccRef.push_back(aggregateRef);
    for (int member : sccs[sccId]) {
      states[functions[member]].Mod = aggregateMod;
      states[functions[member]].Ref = aggregateRef;
    }
  }

  std::map<llvm::Function *, FunctionSummaryFacts> result;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    auto stateIt = states.find(&function);
    if (stateIt == states.end()) {
      continue;
    }
    QuickPreScanState &state = stateIt->second;
    FunctionSummaryFacts facts;
    facts.NoReturn = !state.HasReturn;
    for (const RegisterUnit *unitPtr : unitsInNameOrder(units)) {
      const RegisterUnit &unit = *unitPtr;
      if (ignoredRegisters.count(unit.Name) != 0 ||
          unit.Global == nullptr) {
        continue;
      }
      unsigned width = registerWidthOf(unit);
      if (width == 0) {
        continue;
      }
      auto indexIt = indexByGlobal.find(unit.Global);
      bool mayBeDefined =
          indexIt != indexByGlobal.end() && state.Mod.test(indexIt->second);
      bool mayUseEntry =
          indexIt != indexByGlobal.end() && state.Ref.test(indexIt->second);
      SummaryRegisterFact fact;
      fact.MayBeDefinedMask = mayBeDefined ? allOnesMask(width)
                                           : zeroMask(width);
      fact.MayBeEntryMask = allOnesMask(width);
      fact.MayUseEntryMask = mayUseEntry ? allOnesMask(width)
                                         : zeroMask(width);
      fact.RawMayUseEntryMask = fact.MayUseEntryMask;
      fact.LiveInMask = zeroMask(width);
      fact.LiveOutMask = zeroMask(width);
      fact.ReturnEntryMask = zeroMask(width);
      fact.MayBeDefined = mayBeDefined;
      fact.MayBeEntry = true;
      fact.MayUseEntry = mayUseEntry;
      fact.LiveOut = false;
      facts.Registers.emplace(unit.Name, std::move(fact));
    }
    result.emplace(&function, std::move(facts));
  }
  return result;
}

std::vector<NativeRegisterExternalCallsite>
collectLocalSsaExternalCallsiteEvidence(
    llvm::Module &module,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi, const LocalSsaCallsiteEvidenceOptions &options) {
  std::vector<NativeRegisterExternalCallsite> result;
  const NativeExternalCallShapeMap emptyShapes;
  const NativeExternalCallShapeMap &externalShapes =
      options.ExternalShapes != nullptr ? *options.ExternalShapes
                                        : emptyShapes;
  std::vector<NativeRegisterCallInputSlot> defaultSlots;
  if (options.EvidenceSlots == nullptr) {
    defaultSlots = unknownExternalEvidenceSlots(abi, module);
  }
  const std::vector<NativeRegisterCallInputSlot> &evidenceSlots =
      options.EvidenceSlots != nullptr ? *options.EvidenceSlots
                                       : defaultSlots;

  std::map<std::string, llvm::GlobalVariable *> unitsByName;
  for (const auto &[global, unit] : units) {
    unitsByName.emplace(unit.Name, global);
  }
  EvidenceClassifier classifier{units, abi, options};
  LocalStackSlotHelper stackHelper(abi, module, units);

  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    bool hasTarget = false;
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call != nullptr && classifyTargetCallsite(*call, externalShapes)) {
        hasTarget = true;
        break;
      }
    }
    if (!hasTarget) {
      continue;
    }
    LocalBoundaryIndex index =
        buildLocalBoundaryIndex(function, externalShapes);
    std::unique_ptr<llvm::DominatorTree> domTree;
    auto getDomTree = [&]() -> llvm::DominatorTree & {
      if (!domTree) {
        domTree = std::make_unique<llvm::DominatorTree>(function);
      }
      return *domTree;
    };

    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *callPtr = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (callPtr == nullptr) {
        continue;
      }
      llvm::CallBase &call = *callPtr;
      std::optional<TargetCallsiteInfo> targetInfo =
          classifyTargetCallsite(call, externalShapes);
      if (!targetInfo) {
        continue;
      }
      NativeRegisterExternalCallsite evidence;
      evidence.Call = &call;
      evidence.CallerName = function.getName().str();
      llvm::Function *callee = call.getCalledFunction();
      evidence.Indirect = callee == nullptr;
      evidence.CalleeName =
          callee == nullptr ? std::string("<indirect>")
                            : callee->getName().str();
      evidence.Kind = targetInfo->Kind;
      const NativeExternalCallShape *shape = targetInfo->Shape;
      const std::vector<NativeRegisterCallInputSlot> *slots = &evidenceSlots;
      if (evidence.Kind == NativeRegisterExternalCallsiteKind::KnownVarArg &&
          shape != nullptr) {
        evidence.FixedInputs = shape->Inputs;
        evidence.FixedArgs = shape->FixedArgs;
        evidence.MaxArgs = shape->MaxArgs;
        evidence.FixedInputsComplete = shape->FixedInputsComplete;
        slots = &shape->VarArgInputs;
      }

      auto callInsIt = index.CallInsByOwner.find(&call);
      const auto *callIns =
          callInsIt == index.CallInsByOwner.end() ? nullptr : &callInsIt->second;

      llvm::GlobalVariable *slot0Global = nullptr;
      llvm::SmallPtrSet<const llvm::Value *, 16> slot0Values;
      llvm::SmallPtrSet<const llvm::LoadInst *, 8>
          indirectCallChainIntermediates;
      if (callee == nullptr) {
        const NativeRegisterCallInputSlot *slot0 = nullptr;
        for (const NativeRegisterCallInputSlot &slot : *slots) {
          if (slot.Float ||
              slot.Kind != NativeRegisterCallInputSlotKind::Register) {
            continue;
          }
          slot0 = &slot;
          auto globalIt = unitsByName.find(slot.UnitName);
          if (globalIt != unitsByName.end()) {
            slot0Global = globalIt->second;
          }
          break;
        }
        if (slot0 != nullptr && slot0Global != nullptr) {
          unsigned registerWidth = 0;
          auto unitIt = units.find(slot0Global);
          if (unitIt != units.end()) {
            registerWidth = registerWidthOf(unitIt->second);
          }
          uint64_t slotStart = slot0->OffsetBits;
          uint64_t slotWidth = slot0->SizeBits;
          if (slotWidth == 0 && registerWidth > slot0->OffsetBits) {
            slotWidth = registerWidth - slot0->OffsetBits;
          }
          uint64_t slotEnd = slotStart + slotWidth;
          std::vector<std::pair<llvm::CallBase *,
                                NativeRegisterBoundaryInfo>>
              slot0Overlaps;
          if (slotWidth != 0) {
            isRegisterSlotCoveredByCallIns(callIns, slot0Global, slotStart,
                                           slotEnd, slot0Overlaps);
          }
          for (const auto &entry : slot0Overlaps) {
            if (entry.second.Value != nullptr) {
              slot0Values.insert(
                  stripCastsFreezeAndBitReassembly(entry.second.Value));
            }
          }
          if (slot0Overlaps.empty()) {
            auto entriesIt = index.Entries.find(slot0Global);
            if (entriesIt != index.Entries.end()) {
              for (llvm::CallInst *entryNode : entriesIt->second) {
                if (entryNode != nullptr) {
                  slot0Values.insert(
                      stripCastsFreezeAndBitReassembly(entryNode));
                }
              }
            }
          }
          indirectCallChainIntermediates =
              collectIndirectCallTargetChainIntermediates(
                  call, slot0Global, slot0Values);
        }
      }

      bool hasStackSlot = false;
      for (const NativeRegisterCallInputSlot &slot : *slots) {
        if (slot.Kind == NativeRegisterCallInputSlotKind::Stack) {
          hasStackSlot = true;
          break;
        }
      }
      std::map<StackSlotKey, llvm::StoreInst *> stackStoresAtCall;
      if (hasStackSlot) {
        stackStoresAtCall = stackHelper.collectStackStoresAtCall(call);
      }

      for (unsigned slotIndex = 0; slotIndex < slots->size(); ++slotIndex) {
        const NativeRegisterCallInputSlot &slot = (*slots)[slotIndex];
        NativeRegisterCallsiteSlotEvidence slotEvidence;
        slotEvidence.Index = slotIndex;
        slotEvidence.Kind = slot.Kind;
        slotEvidence.UnitName = slot.UnitName;
        slotEvidence.StackSpace = slot.StackSpace;
        slotEvidence.StackOffset = slot.StackOffset;
        slotEvidence.StackSize = slot.StackSize;
        slotEvidence.StackAlign = slot.StackAlign;
        slotEvidence.OffsetBits = slot.OffsetBits;
        slotEvidence.SizeBits = slot.SizeBits;
        slotEvidence.Float = slot.Float;

        if (slot.Kind == NativeRegisterCallInputSlotKind::Stack) {
          stackHelper.fillStackEvidence(call, slot, stackStoresAtCall,
                                        slotEvidence);
          evidence.Slots.push_back(std::move(slotEvidence));
          continue;
        }

        llvm::GlobalVariable *global = nullptr;
        auto globalIt = unitsByName.find(slot.UnitName);
        if (globalIt != unitsByName.end()) {
          global = globalIt->second;
        }
        if (global == nullptr) {
          slotEvidence.Origin = NativeRegisterCallsiteValueOrigin::Unknown;
          evidence.Slots.push_back(std::move(slotEvidence));
          continue;
        }
        unsigned registerWidth = 0;
        auto unitIt = units.find(global);
        if (unitIt != units.end()) {
          registerWidth = registerWidthOf(unitIt->second);
        }
        uint64_t slotStart = slot.OffsetBits;
        uint64_t slotWidth = slot.SizeBits;
        if (slotWidth == 0 && registerWidth > slot.OffsetBits) {
          slotWidth = registerWidth - slot.OffsetBits;
        }
        uint64_t slotEnd = slotStart + slotWidth;
        std::vector<std::pair<llvm::CallBase *,
                              NativeRegisterBoundaryInfo>>
            overlaps;
        bool fullyCovered =
            slotWidth != 0 &&
            isRegisterSlotCoveredByCallIns(callIns, global, slotStart,
                                           slotEnd, overlaps);
        if (overlaps.empty()) {
          slotEvidence.Origin =
              NativeRegisterCallsiteValueOrigin::ForwardedEntry;
          slotEvidence.ForwardedEntryLike = true;
          slotEvidence.CallerInput =
              classifier.hasCallerEntryUse(index, global, &call);
          evidence.Slots.push_back(std::move(slotEvidence));
          continue;
        }

        ValueSourceFlags flags;
        bool topLevelOtherEntry = false;
        bool allExplicitCopy = true;
        bool anyConsumedLocal = false;
        llvm::SmallPtrSet<const llvm::Value *, 32> visited;
        for (const auto &entry : overlaps) {
          llvm::CallBase *node = entry.first;
          const NativeRegisterBoundaryInfo &nodeInfo = entry.second;
          if (node->getMetadata("notdec.register.explicit_copy") == nullptr) {
            allExplicitCopy = false;
          }
          if (node->getMetadata("notdec.register.consumed_local") != nullptr) {
            anyConsumedLocal = true;
          }
          classifier.markFloatMetadata(node, flags);
          if (nodeInfo.Value != nullptr) {
            classifier.visit(nodeInfo.Value, global, flags, visited,
                             index.CallOutOwner);
            if (isBareOrCastOtherEntry(nodeInfo.Value, global)) {
              topLevelOtherEntry = true;
            }
          }
        }
        if (!fullyCovered) {
          flags.SawEntry = true;
        }
        bool forwardedEntryLike = false;
        bool explicitCopy = false;
        slotEvidence.Origin =
            projectOrigin(flags, slot.Float, topLevelOtherEntry,
                          forwardedEntryLike, explicitCopy);
        // 32 位零扩展显式恢复：函数先把 32 位入口实参保存到 callee-saved
        // 寄存器，跨调用后再用 `mov %r14d, %edi` 恢复到 RDI。此时 RDI 被拆成
        // 两段显式拷贝 call_in：`RDI[0:32] = RDI.entry[0:32]`（只看到
        // SawEntry）与 `RDI[32:32] = i32 0`（只看到 SawLocal），因此
        // projectOrigin 会返回 Mixed。但整槽已被完整显式写回（低位入口值 +
        // 高位零扩展），应视为本地定义实参而不是真正的混合值。
        // 安全护栏：
        //   - fullyCovered：仅部分位被显式写、其余位未覆盖时不能提升；
        //   - allExplicitCopy：覆盖该槽的所有 call_in 都必须是显式拷贝；
        //   - !flags.SawCallOut：值链中含 call clobber 的路径不能提升；
        //   - (!slot.Float || flags.SawFloatDef)：浮点槽必须看到 float_write
        //     或浮点定义，避免整数 movq 打包进 XMM 被误判为浮点实参。
        const bool fullyExplicitZeroExtendRestore =
            fullyCovered && allExplicitCopy && !flags.SawCallOut &&
            (!slot.Float || flags.SawFloatDef) &&
            (slotEvidence.Origin ==
                 NativeRegisterCallsiteValueOrigin::ForwardedEntry ||
             slotEvidence.Origin == NativeRegisterCallsiteValueOrigin::Mixed);
        if (fullyExplicitZeroExtendRestore) {
          slotEvidence.Origin =
              NativeRegisterCallsiteValueOrigin::LocalDefinition;
          explicitCopy = true;
          forwardedEntryLike = true;
        }
        slotEvidence.ForwardedEntryLike = forwardedEntryLike;
        slotEvidence.ExplicitCopy = explicitCopy;
        slotEvidence.CallerInput =
            classifier.hasCallerEntryUse(index, global, &call);
        if (anyConsumedLocal) {
          slotEvidence.ConsumedLocal = true;
        }
        if (slotEvidence.Origin ==
            NativeRegisterCallsiteValueOrigin::LocalDefinition) {
          // 间接调用的目标值本身（例如 `mov rdx, rax; call rdx` 里拷贝进
          // RDX 的 %fn）是 call 目标而不是实参；显式拷贝给 call target 的槽
          // 同样要标记为已消费。这里只检查值是否直接就是
          // call.getCalledOperand()，不会影响普通 ExplicitCopy 实参
          // （`mov rdi, rsi; call ...`）。
          bool hasUntouchedEntryGapBefore = false;
          if (!options.Sound && slot.Float &&
              !slotEvidence.ConsumedLocal && !slotEvidence.ExplicitCopy) {
            bool hasUntouchedFloatEntryGapBefore = false;
            for (const auto &prevEntry : evidence.Slots) {
              if (prevEntry.Float &&
                  prevEntry.Kind ==
                      NativeRegisterCallInputSlotKind::Register &&
                  prevEntry.Origin ==
                      NativeRegisterCallsiteValueOrigin::ForwardedEntry &&
                  !prevEntry.CallerInput && !prevEntry.ExplicitCopy &&
                  !prevEntry.ConsumedLocal) {
                hasUntouchedFloatEntryGapBefore = true;
                break;
              }
            }
            if (hasUntouchedFloatEntryGapBefore) {
              llvm::DominatorTree &domTreeRef = getDomTree();
              bool sawNonZeroSegment = false;
              bool allNonZeroSegmentsSpilled = true;
              for (const auto &entry : overlaps) {
                llvm::Value *segmentValue = entry.second.Value;
                if (segmentValue == nullptr) {
                  allNonZeroSegmentsSpilled = false;
                  break;
                }
                if (EvidenceClassifier::isZeroConstantValue(segmentValue)) {
                  continue;
                }
                sawNonZeroSegment = true;
                if (!classifier.spilledToLocalNativeFrameBeforeCall(
                        segmentValue, call, domTreeRef)) {
                  allNonZeroSegmentsSpilled = false;
                  break;
                }
              }
              if (sawNonZeroSegment && allNonZeroSegmentsSpilled) {
                slotEvidence.ConsumedLocal = true;
              }
            }
          }
          if (callee == nullptr) {
            for (const auto &entry : overlaps) {
              if (entry.second.Value != nullptr &&
                  valueUsedAsIndirectCallTarget(entry.second.Value, call)) {
                slotEvidence.ConsumedLocal = true;
                break;
              }
            }
            if (!slot.Float && global != slot0Global) {
              // Only protect an intermediate table pointer when an untouched
              // non-input entry gap already sits before it in the integer
              // prefix (e.g. FUN_620250's untouched RSI before RDX).  Without
              // such a gap the pointer is a real argument (e.g. RSI=%tbl).
              for (const auto &prevEntry : evidence.Slots) {
                if (!prevEntry.Float &&
                    prevEntry.Kind ==
                        NativeRegisterCallInputSlotKind::Register &&
                    prevEntry.Origin ==
                        NativeRegisterCallsiteValueOrigin::ForwardedEntry &&
                    !prevEntry.CallerInput && !prevEntry.ExplicitCopy) {
                  hasUntouchedEntryGapBefore = true;
                  break;
                }
              }
              if (hasUntouchedEntryGapBefore) {
                for (const auto &entry : overlaps) {
                  if (entry.second.Value == nullptr) {
                    continue;
                  }
                  auto *load = llvm::dyn_cast<llvm::LoadInst>(
                      stripCastsFreezeAndBitReassembly(entry.second.Value));
                  if (load != nullptr &&
                      indirectCallChainIntermediates.count(load) != 0) {
                    slotEvidence.ConsumedLocal = true;
                    break;
                  }
                }
              }
              if (!slotEvidence.ConsumedLocal &&
                  !slotEvidence.ExplicitCopy && hasUntouchedEntryGapBefore) {
                // B1 (path-constant proof, always enabled): dead-zero merge
                // PHI guarded by `icmp eq 0` on every incoming edge; B2
                // (non-sound): load-backed local definition consumed only by
                // a dominating branch guard. Multi-segment slots ignore pure
                // zero-extension segments, but every non-zero segment must
                // satisfy B1 or B2.
                llvm::DominatorTree &domTreeRef = getDomTree();
                bool sawNonZeroSegment = false;
                bool allNonZeroSegmentsConsumed = true;
                for (const auto &entry : overlaps) {
                  llvm::Value *segmentValue = entry.second.Value;
                  if (segmentValue == nullptr ||
                      EvidenceClassifier::isZeroConstantValue(segmentValue)) {
                    continue;
                  }
                  sawNonZeroSegment = true;
                  bool consumed =
                      classifier.allIncomingZeroGuardedPhiBeforeCall(
                          segmentValue, call, global, domTreeRef);
                  if (!consumed && !options.Sound) {
                    consumed = classifier.branchGuardOnlyLocalBeforeCall(
                        segmentValue, call, global, domTreeRef);
                  }
                  if (!consumed) {
                    allNonZeroSegmentsConsumed = false;
                    break;
                  }
                }
                if (sawNonZeroSegment && allNonZeroSegmentsConsumed) {
                  slotEvidence.ConsumedLocal = true;
                }
              }
            }
          }
          if (!slotEvidence.ExplicitCopy) {
            llvm::DominatorTree &domTreeRef = getDomTree();
            for (const auto &entry : overlaps) {
              if (entry.second.Value != nullptr &&
                  classifier.valueConsumedBeforeCall(entry.second.Value, call,
                                                      domTreeRef)) {
                slotEvidence.ConsumedLocal = true;
                break;
              }
            }
            if (!slotEvidence.ConsumedLocal) {
              llvm::DominatorTree &domTreeRef = getDomTree();
              for (const auto &entry : overlaps) {
                if (entry.second.Value != nullptr &&
                    classifier.siblingDevirtTargetConsumedBeforeCall(
                        entry.second.Value, call, domTreeRef)) {
                  slotEvidence.ConsumedLocal = true;
                  break;
                }
              }
            }
          }
        }
        evidence.Slots.push_back(std::move(slotEvidence));
      }
      result.push_back(std::move(evidence));
    }
  }
  return result;
}

uint64_t pruneUnselectedLocalCallIns(
    llvm::Module &module,
    const std::map<const llvm::CallBase *,
                   std::vector<NativeRegisterCallInputSlot>> &selectedSlots,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units) {
  std::map<std::string, llvm::GlobalVariable *> unitsByName;
  for (const auto &[global, unit] : units) {
    unitsByName.emplace(unit.Name, global);
  }
  std::vector<llvm::Instruction *> toErase;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    static const NativeExternalCallShapeMap emptyShapes;
    LocalBoundaryIndex index = buildLocalBoundaryIndex(function, emptyShapes);
    for (const auto &[node, owner] : index.CallInOwner) {
      if (owner == nullptr) {
        continue;
      }
      auto selectedIt = selectedSlots.find(owner);
      if (selectedIt == selectedSlots.end()) {
        continue;
      }
      std::optional<NativeRegisterBoundaryInfo> info =
          parseNativeRegisterBoundary(*node);
      if (!info) {
        continue;
      }
      if (callInOverlapsSelectedSlots(*info, selectedIt->second, unitsByName,
                                      units)) {
        continue;
      }
      auto *instruction =
          llvm::dyn_cast<llvm::Instruction>(const_cast<llvm::CallBase *>(node));
      if (instruction != nullptr) {
        toErase.push_back(instruction);
      }
    }
  }
  uint64_t removed = 0;
  for (llvm::Instruction *instruction : toErase) {
    if (instruction->getParent() != nullptr) {
      instruction->eraseFromParent();
      ++removed;
    }
  }
  return removed;
}

} // namespace notdec::bin2llvm
