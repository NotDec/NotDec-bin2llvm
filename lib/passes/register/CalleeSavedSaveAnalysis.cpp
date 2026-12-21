#include "CalleeSavedSaveAnalysis.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instructions.h"

#include <algorithm>
#include <cstdint>
#include <limits>

namespace notdec::bin2llvm {

namespace {

unsigned capObservedBits(unsigned current, unsigned limit) {
  if (limit == 0) {
    return current;
  }
  if (current == 0) {
    return limit;
  }
  return std::min(current, limit);
}

} // namespace

llvm::GlobalVariable *provePreservedCalleeSavedSaveGlobal(
    llvm::Value *root,
    llvm::function_ref<CalleeSavedLeafMatch(llvm::Value *value,
                                            unsigned maxObservedBits)>
        matchLeaf,
    llvm::function_ref<bool(llvm::LoadInst &load,
                            llvm::SmallVectorImpl<llvm::StoreInst *> &out)>
        collectFrameReachingStores) {
  // 每个节点需要的观察位宽单调不减：整型归一化到 [1, typeWidth]，非整型
  // 用 0 表示全宽。
  llvm::DenseMap<const llvm::Value *, unsigned> requiredBits;
  llvm::SmallVector<llvm::Value *, 32> worklist;
  llvm::SmallPtrSet<const llvm::Value *, 32> inWorklist;
  llvm::DenseMap<const llvm::Value *,
                 llvm::SmallVector<const llvm::Value *, 4>>
      dependents;
  llvm::DenseSet<std::pair<const llvm::Value *, const llvm::Value *>>
      recordedEdges;
  llvm::SmallVector<const llvm::Value *, 8> baseNodes;
  llvm::GlobalVariable *resolvedGlobal = nullptr;

  auto require = [&](llvm::Value *value, unsigned bits,
                     const llvm::Value *user) -> bool {
    if (value == nullptr || llvm::isa<llvm::Constant>(value)) {
      return false;
    }
    unsigned normalizedBits = bits;
    if (value->getType() != nullptr && value->getType()->isIntegerTy()) {
      unsigned width = value->getType()->getIntegerBitWidth();
      if (width == 0) {
        return false;
      }
      if (normalizedBits == 0 || normalizedBits > width) {
        normalizedBits = width;
      }
    }
    if (user != nullptr && recordedEdges.insert({value, user}).second) {
      dependents[value].push_back(user);
    }
    auto [it, inserted] = requiredBits.try_emplace(value, normalizedBits);
    if (inserted) {
      if (inWorklist.insert(value).second) {
        worklist.push_back(value);
      }
      return true;
    }
    unsigned oldBits = it->second;
    if (oldBits == 0 ||
        (normalizedBits != 0 && normalizedBits <= oldBits)) {
      return true;
    }
    // 观察位宽变宽（包括从部分宽度扩大到全宽 0）：更新后重新展开该节点。
    it->second = normalizedBits;
    if (inWorklist.insert(value).second) {
      worklist.push_back(value);
    }
    return true;
  };

  unsigned rootBits = 0;
  if (root != nullptr && root->getType() != nullptr &&
      root->getType()->isIntegerTy()) {
    rootBits = root->getType()->getIntegerBitWidth();
  }
  if (!require(root, rootBits, nullptr)) {
    return nullptr;
  }

  // 正向边 dependents 按 (operand, user) 对去重：节点因观察位宽增长重新
  // 展开时仍要登记本次新要求的操作数（例如 Or 在窄宽度下跳过高位 Shl、
  // 后续全宽重构又要求该 Shl 时），同时不重复叠加已有边。
  while (!worklist.empty()) {
    llvm::Value *value = worklist.pop_back_val();
    inWorklist.erase(value);
    auto bitsIt = requiredBits.find(value);
    if (bitsIt == requiredBits.end()) {
      continue;
    }
    unsigned observedBits = bitsIt->second;

    CalleeSavedLeafMatch match = matchLeaf(value, observedBits);
    if (match.Kind == CalleeSavedLeafMatchKind::InvalidLeaf) {
      return nullptr;
    }
    if (match.Kind == CalleeSavedLeafMatchKind::ValidLeaf) {
      if (match.Global == nullptr) {
        return nullptr;
      }
      if (resolvedGlobal != nullptr && resolvedGlobal != match.Global) {
        return nullptr;
      }
      resolvedGlobal = match.Global;
      baseNodes.push_back(value);
      continue;
    }

    auto requireOperand = [&](llvm::Value *operand, unsigned bits) -> bool {
      return require(operand, bits, value);
    };

    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
      if (phi->getNumIncomingValues() == 0) {
        return nullptr;
      }
      for (llvm::Value *incoming : phi->incoming_values()) {
        if (!requireOperand(incoming, observedBits)) {
          return nullptr;
        }
      }
      continue;
    }
    if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
      if (!requireOperand(select->getTrueValue(), observedBits) ||
          !requireOperand(select->getFalseValue(), observedBits)) {
        return nullptr;
      }
      continue;
    }
    if (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
      if (!llvm::isa<llvm::ZExtInst>(cast) &&
          !llvm::isa<llvm::TruncInst>(cast)) {
        return nullptr;
      }
      unsigned nextObservedBits = observedBits;
      if (llvm::isa<llvm::TruncInst>(cast)) {
        unsigned castWidth =
            cast->getType()->isIntegerTy()
                ? cast->getType()->getIntegerBitWidth()
                : 0;
        nextObservedBits =
            capObservedBits(observedBits, castWidth);
      } else {
        llvm::Type *operandType = cast->getOperand(0)->getType();
        unsigned operandWidth =
            operandType != nullptr && operandType->isIntegerTy()
                ? operandType->getIntegerBitWidth()
                : 0;
        nextObservedBits =
            capObservedBits(observedBits, operandWidth);
      }
      if (!requireOperand(cast->getOperand(0), nextObservedBits)) {
        return nullptr;
      }
      continue;
    }
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
      switch (binary->getOpcode()) {
      case llvm::Instruction::Or: {
        bool sawNonConstant = false;
        for (llvm::Value *operand : binary->operand_values()) {
          if (llvm::isa<llvm::ConstantInt>(operand)) {
            continue;
          }
          if (observedBits != 0) {
            // 低位观察时，`shl x, shift` 在 shift >= observedBits 时低
            // observedBits 位恒为 0，对当前观察位宽没有任何贡献，跳过且不
            // 计入 sawNonConstant；否则会把无关高位操作数误当成必需输入。
            // 但 `shift >= operandWidth` 在 LLVM IR 中是 poison，绝不能当
            // 作恒零跳过，必须落入 requireOperand 由 Shl 分支拒绝；带
            // nsw/nuw 的 Shl 可能因数学溢出产生 poison，只有能证明永不
            // 溢出的 nuw `zext` 情形才允许跳过。
            auto *shl = llvm::dyn_cast<llvm::BinaryOperator>(operand);
            if (shl != nullptr &&
                shl->getOpcode() == llvm::Instruction::Shl) {
              auto *shiftConst =
                  llvm::dyn_cast<llvm::ConstantInt>(shl->getOperand(1));
              if (shiftConst != nullptr) {
                uint64_t shift =
                    shiftConst->getValue().getLimitedValue();
                unsigned operandWidth = 0;
                llvm::Type *shiftedType = shl->getOperand(0)->getType();
                if (shiftedType != nullptr && shiftedType->isIntegerTy()) {
                  operandWidth = shiftedType->getIntegerBitWidth();
                }
                bool canSkip = operandWidth != 0 &&
                               shift < operandWidth &&
                               shift >= observedBits &&
                               !shl->hasNoSignedWrap();
                if (canSkip && shl->hasNoUnsignedWrap()) {
                  auto *zext =
                      llvm::dyn_cast<llvm::ZExtInst>(shl->getOperand(0));
                  unsigned srcBitWidth = 0;
                  if (zext != nullptr &&
                      zext->getSrcTy() != nullptr &&
                      zext->getSrcTy()->isIntegerTy()) {
                    srcBitWidth =
                        zext->getSrcTy()->getIntegerBitWidth();
                  }
                  canSkip = zext != nullptr && srcBitWidth != 0 &&
                            static_cast<uint64_t>(srcBitWidth) + shift <=
                                operandWidth;
                }
                if (canSkip) {
                  continue;
                }
              }
            }
          }
          sawNonConstant = true;
          if (!requireOperand(operand, observedBits)) {
            return nullptr;
          }
        }
        if (!sawNonConstant) {
          return nullptr;
        }
        continue;
      }
      case llvm::Instruction::And: {
        llvm::ConstantInt *maskConst = nullptr;
        llvm::Value *operand = nullptr;
        auto *lhs =
            llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(0));
        auto *rhs =
            llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
        if (lhs != nullptr && rhs == nullptr) {
          maskConst = lhs;
          operand = binary->getOperand(1);
        } else if (rhs != nullptr && lhs == nullptr) {
          maskConst = rhs;
          operand = binary->getOperand(0);
        }
        if (maskConst == nullptr || operand == nullptr) {
          return nullptr;
        }
        unsigned activeBits = maskConst->getValue().getActiveBits();
        if (activeBits == 0) {
          return nullptr;
        }
        unsigned nextObservedBits =
            capObservedBits(observedBits, activeBits);
        if (!requireOperand(operand, nextObservedBits)) {
          return nullptr;
        }
        continue;
      }
      case llvm::Instruction::Shl: {
        auto *shiftConst =
            llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
        if (shiftConst == nullptr) {
          return nullptr;
        }
        uint64_t shift = shiftConst->getValue().getLimitedValue();
        llvm::Value *operand = binary->getOperand(0);
        if (operand->getType() != nullptr &&
            operand->getType()->isIntegerTy()) {
          unsigned operandWidth =
              operand->getType()->getIntegerBitWidth();
          if (shift >= operandWidth) {
            return nullptr;
          }
        }
        if (observedBits != 0 && observedBits <= shift) {
          return nullptr;
        }
        unsigned nextObservedBits =
            observedBits != 0
                ? observedBits - static_cast<unsigned>(shift)
                : 0;
        if (!requireOperand(operand, nextObservedBits)) {
          return nullptr;
        }
        continue;
      }
      case llvm::Instruction::LShr: {
        auto *shiftConst =
            llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
        if (shiftConst == nullptr) {
          return nullptr;
        }
        uint64_t shift = shiftConst->getValue().getLimitedValue();
        llvm::Value *operand = binary->getOperand(0);
        unsigned operandWidth = 0;
        if (operand->getType() != nullptr &&
            operand->getType()->isIntegerTy()) {
          operandWidth = operand->getType()->getIntegerBitWidth();
          if (shift >= operandWidth) {
            return nullptr;
          }
        }
        unsigned nextObservedBits = 0;
        if (observedBits != 0) {
          uint64_t widened =
              static_cast<uint64_t>(observedBits) + shift;
          uint64_t limit =
              operandWidth != 0
                  ? operandWidth
                  : std::numeric_limits<unsigned>::max();
          nextObservedBits =
              widened > limit ? static_cast<unsigned>(limit)
                              : static_cast<unsigned>(widened);
        }
        if (!requireOperand(operand, nextObservedBits)) {
          return nullptr;
        }
        continue;
      }
      default:
        return nullptr;
      }
    }
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(value)) {
      llvm::SmallVector<llvm::StoreInst *, 8> reachingStores;
      if (!collectFrameReachingStores(*load, reachingStores)) {
        return nullptr;
      }
      if (reachingStores.empty()) {
        return nullptr;
      }
      for (llvm::StoreInst *store : reachingStores) {
        if (store == nullptr ||
            !requireOperand(store->getValueOperand(), observedBits)) {
          return nullptr;
        }
      }
      continue;
    }
    return nullptr;
  }

  if (resolvedGlobal == nullptr || baseNodes.empty()) {
    return nullptr;
  }
  // 良基性校验：从真实基例叶节点沿正向边 dependents 做 BFS，所有被要求的
  // 节点都必须能从基例到达。旁挂的独立纯环没有基例支撑，无法被到达，拒绝。
  llvm::SmallPtrSet<const llvm::Value *, 32> reachableFromBase;
  llvm::SmallVector<const llvm::Value *, 32> bfs;
  for (const llvm::Value *base : baseNodes) {
    if (reachableFromBase.insert(base).second) {
      bfs.push_back(base);
    }
  }
  while (!bfs.empty()) {
    const llvm::Value *node = bfs.pop_back_val();
    auto dependentIt = dependents.find(node);
    if (dependentIt == dependents.end()) {
      continue;
    }
    for (const llvm::Value *user : dependentIt->second) {
      if (user != nullptr && reachableFromBase.insert(user).second) {
        bfs.push_back(user);
      }
    }
  }
  if (reachableFromBase.size() != requiredBits.size()) {
    return nullptr;
  }
  return resolvedGlobal;
}

} // namespace notdec::bin2llvm
