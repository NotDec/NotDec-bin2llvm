#include "notdec-bin2llvm/passes/rodata/NativeJumpTableSwitchIndex.h"

#include "notdec-bin2llvm/link/NativeAddressResolver.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace notdec::bin2llvm {
namespace {

constexpr uint64_t HardMaxTableEntries = 65536;

enum class IndexExtension { None, Zero, Sign };

struct JumpTableMatch {
  llvm::LoadInst *Load = nullptr;
  llvm::IntToPtrInst *IntToPtr = nullptr;
  llvm::Value *TableBaseValue = nullptr;
  uint64_t TableVA = 0;
  uint64_t Stride = 0;
  unsigned PointerBits = 0;
  unsigned LoadBits = 0;
  unsigned IndexBits = 0;
  IndexExtension Extension = IndexExtension::None;
  // The new switch condition (base value before the optional index offset).
  llvm::Value *Base = nullptr;
  // Index == Base + IndexOffset (mod 2^IndexBits).
  llvm::APInt IndexOffset;
  // Candidate dead instructions ordered from the load back to the index add.
  llvm::SmallVector<llvm::Instruction *, 8> EraseOrder;
};

struct BoundsProof {
  uint64_t Bound = 0;
  llvm::BasicBlock *GuardOtherDest = nullptr;
};

bool matchAddConstant(llvm::Value *value, llvm::Value *&dynamicOperand,
                      llvm::ConstantInt *&constantOperand) {
  auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value);
  if (binary == nullptr ||
      binary->getOpcode() != llvm::Instruction::Add) {
    return false;
  }
  if (auto *rhs = llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1))) {
    dynamicOperand = binary->getOperand(0);
    constantOperand = rhs;
    return true;
  }
  if (auto *lhs = llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(0))) {
    dynamicOperand = binary->getOperand(1);
    constantOperand = lhs;
    return true;
  }
  return false;
}

std::optional<JumpTableMatch>
matchJumpTableSwitch(llvm::SwitchInst *switchInst,
                     const NativeAddressResolver &resolver) {
  auto *load = llvm::dyn_cast<llvm::LoadInst>(switchInst->getCondition());
  if (load == nullptr || load->isVolatile() || load->isAtomic()) {
    return std::nullopt;
  }
  llvm::Type *loadType = load->getType();
  if (!loadType->isIntegerTy()) {
    return std::nullopt;
  }
  const unsigned loadBits = loadType->getIntegerBitWidth();
  if (loadBits != 32 && loadBits != 64) {
    return std::nullopt;
  }

  llvm::Module *module = switchInst->getModule();
  const llvm::DataLayout &layout = module->getDataLayout();
  const unsigned pointerBits = layout.getPointerSizeInBits(0);
  if ((pointerBits != 32 && pointerBits != 64) ||
      resolver.pointerByteSize() * 8 != pointerBits) {
    return std::nullopt;
  }

  auto *intToPtr =
      llvm::dyn_cast<llvm::IntToPtrInst>(load->getPointerOperand());
  if (intToPtr == nullptr || intToPtr->getAddressSpace() != 0 ||
      intToPtr->getOperand(0)->getType() !=
          llvm::IntegerType::get(module->getContext(), pointerBits)) {
    return std::nullopt;
  }

  llvm::Value *address = intToPtr->getOperand(0);
  llvm::Value *scaledIndex = nullptr;
  llvm::ConstantInt *tableBase = nullptr;
  if (!matchAddConstant(address, scaledIndex, tableBase) ||
      tableBase->getBitWidth() != pointerBits ||
      !scaledIndex->getType()->isIntegerTy(pointerBits)) {
    return std::nullopt;
  }
  auto *addressAdd = llvm::cast<llvm::Instruction>(address);

  auto *scaled = llvm::dyn_cast<llvm::BinaryOperator>(scaledIndex);
  if (scaled == nullptr) {
    return std::nullopt;
  }
  llvm::Value *extendedIndex = nullptr;
  uint64_t stride = 0;
  if (scaled->getOpcode() == llvm::Instruction::Shl) {
    auto *shiftAmount =
        llvm::dyn_cast<llvm::ConstantInt>(scaled->getOperand(1));
    if (shiftAmount == nullptr || shiftAmount->getBitWidth() > 64) {
      return std::nullopt;
    }
    const uint64_t shift = shiftAmount->getZExtValue();
    if (shift != 2 && shift != 3) {
      return std::nullopt;
    }
    extendedIndex = scaled->getOperand(0);
    stride = uint64_t{1} << shift;
  } else if (scaled->getOpcode() == llvm::Instruction::Mul) {
    llvm::Value *indexOperand = nullptr;
    if (auto *rhs =
            llvm::dyn_cast<llvm::ConstantInt>(scaled->getOperand(1))) {
      indexOperand = scaled->getOperand(0);
      stride = rhs->getZExtValue();
    } else if (auto *lhs =
                   llvm::dyn_cast<llvm::ConstantInt>(scaled->getOperand(0))) {
      indexOperand = scaled->getOperand(1);
      stride = lhs->getZExtValue();
    } else {
      return std::nullopt;
    }
    if (stride != 4 && stride != 8) {
      return std::nullopt;
    }
    extendedIndex = indexOperand;
  } else {
    return std::nullopt;
  }
  if (stride != loadBits / 8 ||
      !extendedIndex->getType()->isIntegerTy(pointerBits)) {
    return std::nullopt;
  }

  IndexExtension extension = IndexExtension::None;
  llvm::Instruction *indexCast = nullptr;
  llvm::Value *indexValue = extendedIndex;
  if (auto *cast = llvm::dyn_cast<llvm::CastInst>(extendedIndex)) {
    const bool isZExt = llvm::isa<llvm::ZExtInst>(cast);
    const bool isSExt = llvm::isa<llvm::SExtInst>(cast);
    if ((!isZExt && !isSExt) || !cast->getSrcTy()->isIntegerTy() ||
        cast->getSrcTy()->getIntegerBitWidth() > pointerBits) {
      return std::nullopt;
    }
    if (cast->getSrcTy()->getIntegerBitWidth() == pointerBits) {
      return std::nullopt;
    }
    extension = isZExt ? IndexExtension::Zero : IndexExtension::Sign;
    indexCast = cast;
    indexValue = cast->getOperand(0);
  }
  if (!indexValue->getType()->isIntegerTy()) {
    return std::nullopt;
  }
  const unsigned indexBits = indexValue->getType()->getIntegerBitWidth();
  if (indexBits < 8 || indexBits > 64) {
    return std::nullopt;
  }
  if (extension == IndexExtension::None && indexBits != pointerBits) {
    return std::nullopt;
  }

  llvm::Value *base = indexValue;
  llvm::APInt indexOffset(indexBits, 0);
  llvm::Instruction *indexOp = nullptr;
  if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(indexValue)) {
    if (binary->getType()->isIntegerTy(indexBits) &&
        binary->getOpcode() == llvm::Instruction::Add) {
      if (auto *rhs =
              llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1))) {
        base = binary->getOperand(0);
        indexOffset = rhs->getValue();
        indexOp = binary;
      } else if (auto *lhs =
                     llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(0))) {
        base = binary->getOperand(1);
        indexOffset = lhs->getValue();
        indexOp = binary;
      }
    } else if (binary->getType()->isIntegerTy(indexBits) &&
               binary->getOpcode() == llvm::Instruction::Sub) {
      if (auto *rhs =
              llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1))) {
        base = binary->getOperand(0);
        indexOffset = llvm::APInt(indexBits, 0) - rhs->getValue();
        indexOp = binary;
      }
    }
  }
  if (llvm::isa<llvm::Constant>(base) || !base->getType()->isIntegerTy() ||
      base->getType()->getIntegerBitWidth() != indexBits) {
    return std::nullopt;
  }

  JumpTableMatch match;
  match.Load = load;
  match.IntToPtr = intToPtr;
  match.TableBaseValue = tableBase;
  match.TableVA = tableBase->getZExtValue();
  match.Stride = stride;
  match.PointerBits = pointerBits;
  match.LoadBits = loadBits;
  match.IndexBits = indexBits;
  match.Extension = extension;
  match.Base = base;
  match.IndexOffset = indexOffset;
  match.EraseOrder.push_back(load);
  match.EraseOrder.push_back(intToPtr);
  match.EraseOrder.push_back(addressAdd);
  match.EraseOrder.push_back(scaled);
  if (indexCast != nullptr) {
    match.EraseOrder.push_back(indexCast);
  }
  if (indexOp != nullptr) {
    match.EraseOrder.push_back(indexOp);
  }
  return match;
}

std::optional<llvm::APInt> linearOffset(llvm::Value *value, llvm::Value *base,
                                        unsigned bits, unsigned depth = 0) {
  if (value == base) {
    return llvm::APInt(bits, 0);
  }
  if (depth > 4) {
    return std::nullopt;
  }
  auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value);
  if (binary == nullptr || !binary->getType()->isIntegerTy(bits)) {
    return std::nullopt;
  }
  if (binary->getOpcode() == llvm::Instruction::Add) {
    if (auto *constant =
            llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1))) {
      if (auto offset = linearOffset(binary->getOperand(0), base, bits,
                                     depth + 1)) {
        return *offset + constant->getValue();
      }
    }
    if (auto *constant =
            llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(0))) {
      if (auto offset = linearOffset(binary->getOperand(1), base, bits,
                                     depth + 1)) {
        return *offset + constant->getValue();
      }
    }
  } else if (binary->getOpcode() == llvm::Instruction::Sub) {
    if (auto *constant =
            llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1))) {
      if (auto offset = linearOffset(binary->getOperand(0), base, bits,
                                     depth + 1)) {
        return *offset - constant->getValue();
      }
    }
  }
  return std::nullopt;
}

std::optional<uint64_t>
proveGuardCondition(llvm::Value *condition, bool branchTrue,
                    const JumpTableMatch &match, uint64_t maxEntries) {
  auto *icmp = llvm::dyn_cast<llvm::ICmpInst>(condition);
  if (icmp == nullptr) {
    return std::nullopt;
  }
  const unsigned bits = match.IndexBits;
  if (!icmp->getOperand(0)->getType()->isIntegerTy(bits) ||
      !icmp->getOperand(1)->getType()->isIntegerTy(bits)) {
    return std::nullopt;
  }

  llvm::ICmpInst::Predicate predicate = icmp->getPredicate();
  llvm::Value *dynamicValue = icmp->getOperand(0);
  llvm::ConstantInt *boundConstant =
      llvm::dyn_cast<llvm::ConstantInt>(icmp->getOperand(1));
  if (boundConstant == nullptr) {
    boundConstant = llvm::dyn_cast<llvm::ConstantInt>(icmp->getOperand(0));
    if (boundConstant == nullptr) {
      return std::nullopt;
    }
    dynamicValue = icmp->getOperand(1);
    predicate = llvm::CmpInst::getSwappedPredicate(predicate);
  }
  if (!branchTrue) {
    predicate = llvm::CmpInst::getInversePredicate(predicate);
  }
  if (predicate != llvm::ICmpInst::ICMP_ULT &&
      predicate != llvm::ICmpInst::ICMP_ULE &&
      predicate != llvm::ICmpInst::ICMP_UGT &&
      predicate != llvm::ICmpInst::ICMP_UGE) {
    return std::nullopt;
  }

  std::optional<llvm::APInt> dynamicOffset =
      linearOffset(dynamicValue, match.Base, bits);
  if (!dynamicOffset) {
    return std::nullopt;
  }
  const llvm::APInt &offset = *dynamicOffset;
  const llvm::APInt &indexOffset = match.IndexOffset;
  const llvm::APInt constant = boundConstant->getValue();
  if (constant.getBitWidth() != bits) {
    return std::nullopt;
  }

  auto finishUpperBound = [&](const llvm::APInt &bound)
      -> std::optional<uint64_t> {
    if (bound.isZero() || offset != indexOffset) {
      return std::nullopt;
    }
    const uint64_t boundValue = bound.getZExtValue();
    if (boundValue == 0 || boundValue > maxEntries) {
      return std::nullopt;
    }
    return boundValue;
  };
  auto finishLowerBound = [&](const llvm::APInt &start)
      -> std::optional<uint64_t> {
    if (start.isZero()) {
      return std::nullopt;
    }
    if ((offset - start) != indexOffset) {
      return std::nullopt;
    }
    const llvm::APInt bound = llvm::APInt(bits, 0) - start;
    if (bound.isZero()) {
      return std::nullopt;
    }
    const uint64_t boundValue = bound.getZExtValue();
    if (boundValue == 0 || boundValue > maxEntries) {
      return std::nullopt;
    }
    return boundValue;
  };

  switch (predicate) {
  case llvm::ICmpInst::ICMP_ULT:
    return finishUpperBound(constant);
  case llvm::ICmpInst::ICMP_ULE:
    if (constant.isAllOnes()) {
      return std::nullopt;
    }
    return finishUpperBound(constant + 1);
  case llvm::ICmpInst::ICMP_UGT:
    if (constant.isAllOnes()) {
      return std::nullopt;
    }
    return finishLowerBound(constant + 1);
  case llvm::ICmpInst::ICMP_UGE:
    return finishLowerBound(constant);
  default:
    return std::nullopt;
  }
}

bool canReachAvoidingEdge(llvm::BasicBlock *start, llvm::BasicBlock *target,
                          llvm::BasicBlock *branchBlock,
                          unsigned forbiddenSuccessorIndex) {
  if (start == nullptr) {
    return false;
  }
  llvm::SmallVector<llvm::BasicBlock *, 16> worklist;
  llvm::SmallPtrSet<llvm::BasicBlock *, 32> visited;
  worklist.push_back(start);
  while (!worklist.empty()) {
    llvm::BasicBlock *block = worklist.pop_back_val();
    if (block == target) {
      return true;
    }
    if (!visited.insert(block).second) {
      continue;
    }
    llvm::Instruction *terminator = block->getTerminator();
    if (terminator == nullptr) {
      continue;
    }
    for (unsigned index = 0; index < terminator->getNumSuccessors();
         ++index) {
      if (block == branchBlock && index == forbiddenSuccessorIndex) {
        continue;
      }
      llvm::BasicBlock *successor = terminator->getSuccessor(index);
      if (successor == nullptr) {
        continue;
      }
      if (successor == target) {
        return true;
      }
      if (visited.insert(successor).second) {
        worklist.push_back(successor);
      }
    }
  }
  return false;
}

bool edgeDominatesBlock(const llvm::DominatorTree &dominatorTree,
                        llvm::BasicBlock *branchBlock,
                        unsigned successorIndex,
                        llvm::BasicBlock *targetBlock) {
  if (branchBlock == targetBlock ||
      !dominatorTree.isReachableFromEntry(targetBlock) ||
      !dominatorTree.isReachableFromEntry(branchBlock) ||
      !dominatorTree.dominates(branchBlock, targetBlock)) {
    return false;
  }
  llvm::Instruction *terminator = branchBlock->getTerminator();
  if (terminator == nullptr ||
      successorIndex >= terminator->getNumSuccessors() ||
      terminator->getNumSuccessors() < 2) {
    return false;
  }
  llvm::BasicBlock *successor =
      terminator->getSuccessor(successorIndex);
  if (successor == nullptr ||
      !dominatorTree.dominates(successor, targetBlock)) {
    return false;
  }
  for (unsigned index = 0; index < terminator->getNumSuccessors(); ++index) {
    if (index == successorIndex) {
      continue;
    }
    if (canReachAvoidingEdge(terminator->getSuccessor(index), targetBlock,
                             branchBlock, successorIndex)) {
      return false;
    }
  }
  return true;
}

std::optional<BoundsProof>
findBoundsProof(llvm::SwitchInst *switchInst, const JumpTableMatch &match,
                llvm::DominatorTree &dominatorTree, uint64_t maxEntries) {
  llvm::BasicBlock *switchBlock = switchInst->getParent();
  llvm::DomTreeNode *node = dominatorTree.getNode(switchBlock);
  if (node == nullptr ||
      !dominatorTree.isReachableFromEntry(switchBlock)) {
    return std::nullopt;
  }
  std::optional<BoundsProof> best;
  for (node = node->getIDom(); node != nullptr; node = node->getIDom()) {
    llvm::BasicBlock *dominator = node->getBlock();
    auto *branch =
        llvm::dyn_cast<llvm::BranchInst>(dominator->getTerminator());
    if (branch == nullptr || !branch->isConditional()) {
      continue;
    }
    for (unsigned successorIndex = 0; successorIndex < 2;
         ++successorIndex) {
      if (!edgeDominatesBlock(dominatorTree, dominator, successorIndex,
                              switchBlock)) {
        continue;
      }
      std::optional<uint64_t> bound = proveGuardCondition(
          branch->getCondition(), successorIndex == 0, match, maxEntries);
      if (!bound) {
        continue;
      }
      if (!best || *bound < best->Bound) {
        best = BoundsProof{*bound,
                           branch->getSuccessor(1 - successorIndex)};
      }
    }
  }
  return best;
}

bool isSafeDeadChainInstruction(llvm::Instruction *instruction) {
  if (instruction == nullptr || instruction->getParent() == nullptr ||
      !instruction->use_empty()) {
    return false;
  }
  if (auto *load = llvm::dyn_cast<llvm::LoadInst>(instruction)) {
    return !load->isVolatile() && !load->isAtomic();
  }
  return llvm::isa<llvm::BinaryOperator>(instruction) ||
         llvm::isa<llvm::CastInst>(instruction) ||
         llvm::isa<llvm::IntToPtrInst>(instruction);
}

llvm::APInt decodeTableEntry(const std::vector<uint8_t> &bytes,
                             unsigned bitWidth, bool littleEndian) {
  uint64_t raw = 0;
  for (size_t index = 0; index < bytes.size(); ++index) {
    const unsigned shift = static_cast<unsigned>(
        littleEndian ? index * 8 : (bytes.size() - 1 - index) * 8);
    raw |= static_cast<uint64_t>(bytes[index]) << shift;
  }
  return llvm::APInt(bitWidth, raw);
}

struct RewrittenTable {
  std::vector<llvm::BasicBlock *> Destinations;
};

std::optional<RewrittenTable>
readTableDestinations(llvm::SwitchInst *switchInst,
                      const JumpTableMatch &match,
                      const NativeAddressResolver &resolver,
                      uint64_t tableEntries) {
  llvm::DenseMap<llvm::APInt, llvm::BasicBlock *> caseDestinations;
  for (auto &caseHandle : switchInst->cases()) {
    caseDestinations[caseHandle.getCaseValue()->getValue()] =
        caseHandle.getCaseSuccessor();
  }
  const bool littleEndian =
      switchInst->getModule()->getDataLayout().isLittleEndian();
  const unsigned pointerBits = match.PointerBits;
  const unsigned entryBytes = match.LoadBits / 8;
  const llvm::APInt tableBase(pointerBits, match.TableVA);
  const llvm::APInt strideValue(pointerBits, match.Stride);

  RewrittenTable table;
  table.Destinations.reserve(static_cast<size_t>(tableEntries));
  for (uint64_t index = 0; index < tableEntries; ++index) {
    llvm::APInt indexValue(match.IndexBits, index);
    llvm::APInt extended;
    switch (match.Extension) {
    case IndexExtension::None:
      extended = indexValue;
      break;
    case IndexExtension::Zero:
      extended = indexValue.zext(pointerBits);
      break;
    case IndexExtension::Sign:
      extended = indexValue.sext(pointerBits);
      break;
    }
    const llvm::APInt address =
        tableBase + extended * strideValue;
    const uint64_t addressVA = address.getZExtValue();
    std::optional<std::vector<uint8_t>> bytes =
        resolver.readReadOnlyConstantBytes(addressVA, entryBytes);
    if (!bytes) {
      return std::nullopt;
    }
    const llvm::APInt loaded =
        decodeTableEntry(*bytes, match.LoadBits, littleEndian);
    auto found = caseDestinations.find(loaded);
    table.Destinations.push_back(found == caseDestinations.end()
                                     ? switchInst->getDefaultDest()
                                     : found->second);
  }
  return table;
}

llvm::BasicBlock *
chooseDefaultDestination(llvm::SwitchInst *switchInst,
                         const std::vector<llvm::BasicBlock *> &destinations,
                         llvm::BasicBlock *guardOtherDest) {
  struct Count {
    llvm::BasicBlock *Block;
    unsigned Occurrences;
  };
  llvm::SmallVector<Count, 16> counts;
  unsigned maxCount = 0;
  for (llvm::BasicBlock *destination : destinations) {
    auto found = std::find_if(counts.begin(), counts.end(),
                              [&](const Count &entry) {
                                return entry.Block == destination;
                              });
    if (found == counts.end()) {
      counts.push_back(Count{destination, 1});
      maxCount = std::max(maxCount, 1u);
    } else {
      ++found->Occurrences;
      maxCount = std::max(maxCount, found->Occurrences);
    }
  }
  auto occurrencesOf = [&](llvm::BasicBlock *block) -> unsigned {
    auto found = std::find_if(counts.begin(), counts.end(),
                              [&](const Count &entry) {
                                return entry.Block == block;
                              });
    return found == counts.end() ? 0 : found->Occurrences;
  };
  if (occurrencesOf(switchInst->getDefaultDest()) == maxCount) {
    return switchInst->getDefaultDest();
  }
  if (guardOtherDest != nullptr &&
      occurrencesOf(guardOtherDest) == maxCount) {
    return guardOtherDest;
  }
  for (const Count &entry : counts) {
    if (entry.Occurrences == maxCount) {
      return entry.Block;
    }
  }
  return switchInst->getDefaultDest();
}

class JumpTableSwitchIndexer {
public:
  JumpTableSwitchIndexer(llvm::Module &module,
                         const NativeJumpTableSwitchIndexOptions &options)
      : Module(module), Options(options), Resolver(*options.Resolver) {}

  NativeJumpTableSwitchIndexSummary run();

private:
  void processFunction(llvm::Function &function);

  llvm::Module &Module;
  const NativeJumpTableSwitchIndexOptions &Options;
  const NativeAddressResolver &Resolver;
  NativeJumpTableSwitchIndexSummary Summary;
};

void JumpTableSwitchIndexer::processFunction(llvm::Function &function) {
  llvm::SmallVector<llvm::SwitchInst *, 8> candidates;
  for (llvm::BasicBlock &block : function) {
    if (auto *switchInst =
            llvm::dyn_cast<llvm::SwitchInst>(block.getTerminator())) {
      candidates.push_back(switchInst);
    }
  }
  if (candidates.empty()) {
    return;
  }
  llvm::DominatorTree dominatorTree(function);
  for (llvm::SwitchInst *switchInst : candidates) {
    if (switchInst->getParent() == nullptr ||
        !dominatorTree.isReachableFromEntry(switchInst->getParent())) {
      continue;
    }
    std::optional<JumpTableMatch> match =
        matchJumpTableSwitch(switchInst, Resolver);
    if (!match) {
      continue;
    }
    const uint64_t maxEntries =
        std::min<uint64_t>(Options.MaxTableEntries, HardMaxTableEntries);
    std::optional<BoundsProof> bounds =
        findBoundsProof(switchInst, *match, dominatorTree, maxEntries);
    if (!bounds) {
      continue;
    }
    std::optional<RewrittenTable> table = readTableDestinations(
        switchInst, *match, Resolver, bounds->Bound);
    if (!table) {
      continue;
    }
    llvm::BasicBlock *newDefault = chooseDefaultDestination(
        switchInst, table->Destinations, bounds->GuardOtherDest);
    llvm::SmallVector<std::pair<llvm::ConstantInt *, llvm::BasicBlock *>, 16>
        newCases;
    for (uint64_t index = 0; index < bounds->Bound; ++index) {
      llvm::BasicBlock *destination =
          table->Destinations[static_cast<size_t>(index)];
      if (destination == newDefault) {
        continue;
      }
      llvm::APInt caseValue(match->IndexBits, index);
      caseValue -= match->IndexOffset;
      auto *constant = llvm::cast<llvm::ConstantInt>(
          llvm::ConstantInt::get(match->Base->getType(), caseValue));
      newCases.emplace_back(constant, destination);
    }

    llvm::DenseMap<llvm::BasicBlock *, unsigned> oldEdgeCounts;
    oldEdgeCounts[switchInst->getDefaultDest()] += 1;
    for (auto &caseHandle : switchInst->cases()) {
      oldEdgeCounts[caseHandle.getCaseSuccessor()] += 1;
    }
    llvm::DenseMap<llvm::BasicBlock *, unsigned> newEdgeCounts;
    newEdgeCounts[newDefault] += 1;
    for (const auto &[value, destination] : newCases) {
      (void)value;
      newEdgeCounts[destination] += 1;
    }

    llvm::BasicBlock *parent = switchInst->getParent();
    switchInst->setMetadata(llvm::LLVMContext::MD_prof, nullptr);
    switchInst->setCondition(match->Base);
    while (switchInst->getNumCases() != 0) {
      switchInst->removeCase(switchInst->case_begin());
    }
    switchInst->setDefaultDest(newDefault);
    for (const auto &[value, destination] : newCases) {
      switchInst->addCase(value, destination);
    }
    auto updateSuccessorPhis = [&](llvm::BasicBlock *successor,
                                   unsigned oldCount, unsigned newCount) {
      if (successor == nullptr || oldCount == newCount) {
        return;
      }
      llvm::SmallVector<llvm::PHINode *, 4> phis;
      for (llvm::PHINode &phi : successor->phis()) {
        phis.push_back(&phi);
      }
      for (llvm::PHINode *phi : phis) {
        llvm::Value *incomingValue = nullptr;
        if (oldCount > 0) {
          incomingValue = phi->getIncomingValueForBlock(parent);
        }
        int index = phi->getBasicBlockIndex(parent);
        while (index >= 0) {
          phi->removeIncomingValue(static_cast<unsigned>(index),
                                   /*DeletePHIIfEmpty=*/false);
          index = phi->getBasicBlockIndex(parent);
        }
        if (newCount == 0) {
          if (phi->getNumIncomingValues() == 0) {
            if (!phi->use_empty()) {
              phi->replaceAllUsesWith(llvm::PoisonValue::get(phi->getType()));
            }
            phi->eraseFromParent();
          }
          continue;
        }
        if (incomingValue == nullptr) {
          incomingValue = llvm::UndefValue::get(phi->getType());
        }
        for (unsigned count = 0; count < newCount; ++count) {
          phi->addIncoming(incomingValue, parent);
        }
      }
    };
    for (const auto &[successor, oldCount] : oldEdgeCounts) {
      updateSuccessorPhis(successor, oldCount,
                          newEdgeCounts.lookup(successor));
    }
    for (const auto &[successor, newCount] : newEdgeCounts) {
      if (oldEdgeCounts.find(successor) == oldEdgeCounts.end()) {
        updateSuccessorPhis(successor, 0, newCount);
      }
    }
    for (llvm::Instruction *instruction : match->EraseOrder) {
      if (isSafeDeadChainInstruction(instruction)) {
        instruction->eraseFromParent();
      }
    }
    ++Summary.SwitchesRewritten;
    Summary.CasesEmitted += newCases.size();
    Summary.TableEntriesRead += bounds->Bound;
  }
}

NativeJumpTableSwitchIndexSummary JumpTableSwitchIndexer::run() {
  for (llvm::Function &function : Module) {
    if (function.isDeclaration() ||
        function.hasMetadata("notdec.override")) {
      continue;
    }
    if (Options.SkipFunctions != nullptr &&
        Options.SkipFunctions->count(function.getName().str()) != 0) {
      continue;
    }
    processFunction(function);
  }
  return Summary;
}

} // namespace

NativeJumpTableSwitchIndexSummary runNativeJumpTableSwitchIndex(
    llvm::Module &module,
    const NativeJumpTableSwitchIndexOptions &options) {
  if (options.Resolver == nullptr ||
      options.Resolver->pointerByteSize() == 0 ||
      options.MaxTableEntries == 0) {
    return {};
  }
  JumpTableSwitchIndexer indexer(module, options);
  return indexer.run();
}

void printNativeJumpTableSwitchIndexSummary(
    const NativeJumpTableSwitchIndexSummary &summary, llvm::raw_ostream &os) {
  os << "Native jump-table switch index: switches="
     << summary.SwitchesRewritten << " cases=" << summary.CasesEmitted
     << " entries=" << summary.TableEntriesRead << '\n';
}

} // namespace notdec::bin2llvm
