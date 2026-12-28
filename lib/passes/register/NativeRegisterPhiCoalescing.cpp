#include "notdec-bin2llvm/passes/register/NativeRegisterPostRewritePeephole.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Type.h"

#include <algorithm>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace notdec::bin2llvm {
namespace {

using namespace llvm;

struct SliceInfo {
  PHINode *Phi = nullptr;
  uint64_t BitOffset = 0;
  unsigned BitWidth = 0;
};

struct EdgeInfo {
  BasicBlock *Pred = nullptr;
  int AlignedGroup = -1;
  bool AllConstant = false;
  bool SameSource = false;
  Value *Source = nullptr;
};

struct Group {
  BasicBlock *Block = nullptr;
  std::string RegName;
  uint64_t BaseOffset = 0;
  unsigned TotalWidth = 0;
  std::vector<SliceInfo> Slices;
  std::vector<std::map<BasicBlock *, Value *>> ValuesByPred;
  std::map<BasicBlock *, unsigned> PredCounts;
  std::map<BasicBlock *, EdgeInfo> Edges;
  bool Profitable = false;
  PHINode *WidePhi = nullptr;
  std::vector<Instruction *> ConcatRoots;
  std::vector<Instruction *> ConcatTreeInstrs;
  std::vector<Instruction *> SplitCandidates;
};

struct MatchedSource {
  Value *Source = nullptr;
  Instruction *Trunc = nullptr;
  Instruction *Shift = nullptr;
  Instruction *InnerTrunc = nullptr;
};

bool parsePhiMetadata(PHINode &phi, std::string &name, uint64_t &offset) {
  MDNode *metadata = phi.getMetadata("notdec.register.summary_ssa.phi");
  if (metadata == nullptr || metadata->getNumOperands() == 0) {
    return false;
  }
  auto *text =
      dyn_cast_or_null<MDString>(metadata->getOperand(0).get());
  if (text == nullptr) {
    return false;
  }
  StringRef value = text->getString();
  if (!value.starts_with("name=")) {
    return false;
  }
  name = value.drop_front(5).str();
  if (name.empty()) {
    return false;
  }
  offset = 0;
  if (metadata->getNumOperands() >= 2) {
    auto *constant =
        mdconst::dyn_extract<ConstantInt>(metadata->getOperand(1));
    if (constant == nullptr) {
      return false;
    }
    offset = constant->getZExtValue();
  }
  return true;
}

MDNode *makePhiMetadata(LLVMContext &context, StringRef name,
                        uint64_t bitOffset) {
  Metadata *fields[] = {
      MDString::get(context, std::string("name=") + name.str()),
      ConstantAsMetadata::get(ConstantInt::get(
          Type::getInt64Ty(context), bitOffset)),
  };
  return MDNode::get(context, fields);
}

bool valueDominatesTerminator(Value *value, BasicBlock *pred,
                              DominatorTree &domTree) {
  auto *inst = dyn_cast<Instruction>(value);
  if (inst == nullptr) {
    return true;
  }
  if (inst->getParent() == nullptr ||
      inst->getFunction() != pred->getParent()) {
    return false;
  }
  if (inst->getParent() == pred) {
    return inst->comesBefore(pred->getTerminator());
  }
  return domTree.dominates(inst->getParent(), pred);
}

std::optional<MatchedSource>
matchSliceSource(Value *value, const SliceInfo &slice, uint64_t relativeOffset,
                 unsigned totalWidth, bool allowWiderSource = false) {
  auto *trunc = dyn_cast<TruncInst>(value);
  if (trunc == nullptr) {
    return std::nullopt;
  }
  auto *resultType = dyn_cast<IntegerType>(trunc->getType());
  if (resultType == nullptr || resultType->getBitWidth() != slice.BitWidth) {
    return std::nullopt;
  }
  auto acceptsWidth = [&](unsigned width) {
    if (width == totalWidth) {
      return true;
    }
    return allowWiderSource && width > totalWidth && width <= 64;
  };
  Value *inner = trunc->getOperand(0);
  if (relativeOffset == 0) {
    Instruction *innerTrunc = nullptr;
    for (unsigned depth = 0; depth < 4 && inner != nullptr; ++depth) {
      auto *innerType = dyn_cast<IntegerType>(inner->getType());
      if (innerType == nullptr) {
        return std::nullopt;
      }
      if (acceptsWidth(innerType->getBitWidth())) {
        return MatchedSource{inner, trunc, nullptr, innerTrunc};
      }
      auto *nestedTrunc = dyn_cast<TruncInst>(inner);
      if (nestedTrunc == nullptr || innerType->getBitWidth() >= totalWidth) {
        break;
      }
      innerTrunc = nestedTrunc;
      inner = nestedTrunc->getOperand(0);
    }
    return std::nullopt;
  }
  auto *shift = dyn_cast<BinaryOperator>(inner);
  if (shift == nullptr || shift->getOpcode() != Instruction::LShr) {
    return std::nullopt;
  }
  auto *shiftType = dyn_cast<IntegerType>(shift->getType());
  if (shiftType == nullptr) {
    return std::nullopt;
  }
  unsigned shiftWidth = shiftType->getBitWidth();
  auto *amount = dyn_cast<ConstantInt>(shift->getOperand(1));
  if (amount == nullptr || amount->getZExtValue() != relativeOffset ||
      relativeOffset + slice.BitWidth > shiftWidth) {
    return std::nullopt;
  }
  Value *source = shift->getOperand(0);
  Instruction *innerTrunc = nullptr;
  for (unsigned depth = 0; depth < 4 && source != nullptr; ++depth) {
    auto *sourceType = dyn_cast<IntegerType>(source->getType());
    if (sourceType == nullptr) {
      return std::nullopt;
    }
    if (acceptsWidth(sourceType->getBitWidth())) {
      return MatchedSource{source, trunc, shift, innerTrunc};
    }
    // Look through intermediate narrowing truncations such as
    // `trunc (lshr (trunc i64 %x to i32), 8) to i24` whenever the shifted
    // slice lies completely inside the narrowed width.
    auto *nestedTrunc = dyn_cast<TruncInst>(source);
    if (nestedTrunc == nullptr || sourceType->getBitWidth() >= totalWidth) {
      break;
    }
    innerTrunc = nestedTrunc;
    source = nestedTrunc->getOperand(0);
  }
  return std::nullopt;
}

std::optional<uint64_t> inferExtractSliceOffset(Value *value, unsigned width) {
  if (value == nullptr || width == 0) {
    return std::nullopt;
  }
  auto *trunc = dyn_cast<TruncInst>(value);
  if (trunc == nullptr) {
    return std::nullopt;
  }
  auto *resultType = dyn_cast<IntegerType>(trunc->getType());
  if (resultType == nullptr || resultType->getBitWidth() != width) {
    return std::nullopt;
  }
  Value *inner = trunc->getOperand(0);
  auto *innerType = dyn_cast<IntegerType>(inner->getType());
  if (innerType == nullptr || innerType->getBitWidth() <= width) {
    return std::nullopt;
  }
  unsigned innerWidth = innerType->getBitWidth();
  if (auto *shift = dyn_cast<BinaryOperator>(inner)) {
    if (shift->getOpcode() == Instruction::LShr) {
      auto *amount = dyn_cast<ConstantInt>(shift->getOperand(1));
      if (amount == nullptr || !amount->getValue().ult(innerWidth)) {
        return std::nullopt;
      }
      uint64_t offset = amount->getValue().getZExtValue();
      if (offset + width > innerWidth) {
        return std::nullopt;
      }
      Value *source = shift->getOperand(0);
      auto *sourceType = dyn_cast<IntegerType>(source->getType());
      if (sourceType == nullptr ||
          sourceType->getBitWidth() != innerWidth) {
        return std::nullopt;
      }
      return offset;
    }
  }
  return 0;
}

bool sameIncomingPreds(PHINode *lhs, PHINode *rhs) {
  if (lhs == nullptr || rhs == nullptr ||
      lhs->getNumIncomingValues() != rhs->getNumIncomingValues()) {
    return false;
  }
  std::map<BasicBlock *, unsigned> lhsCounts;
  std::map<BasicBlock *, unsigned> rhsCounts;
  for (unsigned index = 0; index < lhs->getNumIncomingValues(); ++index) {
    ++lhsCounts[lhs->getIncomingBlock(index)];
    ++rhsCounts[rhs->getIncomingBlock(index)];
  }
  return lhsCounts == rhsCounts;
}

std::string deriveSliceBaseName(PHINode *phi) {
  std::string name = phi->getName().str();
  size_t marker = name.find(".off");
  if (marker != std::string::npos && marker > 0) {
    return name.substr(0, marker);
  }
  if (!name.empty()) {
    return name + ".slice";
  }
  return "range_slice";
}

void recordSplitCandidates(Value *value, Group &group) {
  auto *trunc = dyn_cast<TruncInst>(value);
  if (trunc == nullptr) {
    return;
  }
  group.SplitCandidates.push_back(trunc);
  Value *inner = trunc->getOperand(0);
  if (auto *shift = dyn_cast<BinaryOperator>(inner)) {
    if (shift->getOpcode() == Instruction::LShr) {
      group.SplitCandidates.push_back(shift);
      inner = shift->getOperand(0);
    }
  }
  if (auto *innerTrunc = dyn_cast<TruncInst>(inner)) {
    group.SplitCandidates.push_back(innerTrunc);
  }
}

bool decomposeConcat(Value *value, const Group &group, Type *wideType,
                     const std::map<const Value *, unsigned> &sliceIndex,
                     SmallVectorImpl<std::pair<unsigned, uint64_t>> &leaves,
                     SmallVectorImpl<Instruction *> &treeInstrs,
                     SmallPtrSetImpl<Value *> &visiting, unsigned depth) {
  if (value == nullptr || depth > 128) {
    return false;
  }
  if (auto *binary = dyn_cast<BinaryOperator>(value)) {
    if (binary->getType() == wideType &&
        binary->getOpcode() == Instruction::Or) {
      if (!visiting.insert(binary).second) {
        return false;
      }
      treeInstrs.push_back(binary);
      return decomposeConcat(binary->getOperand(0), group, wideType,
                             sliceIndex, leaves, treeInstrs, visiting,
                             depth + 1) &&
             decomposeConcat(binary->getOperand(1), group, wideType,
                             sliceIndex, leaves, treeInstrs, visiting,
                             depth + 1);
    }
    if (binary->getType() == wideType &&
        binary->getOpcode() == Instruction::Shl) {
      auto *amount = dyn_cast<ConstantInt>(binary->getOperand(1));
      if (amount == nullptr) {
        return false;
      }
      auto *zext = dyn_cast<ZExtInst>(binary->getOperand(0));
      if (zext == nullptr || zext->getType() != wideType) {
        return false;
      }
      auto it = sliceIndex.find(zext->getOperand(0));
      if (it == sliceIndex.end()) {
        return false;
      }
      if (it->second >= group.Slices.size()) {
        return false;
      }
      treeInstrs.push_back(binary);
      treeInstrs.push_back(zext);
      leaves.emplace_back(it->second, amount->getZExtValue());
      return true;
    }
    return false;
  }
  if (auto *zext = dyn_cast<ZExtInst>(value)) {
    if (zext->getType() != wideType) {
      return false;
    }
    Value *op = zext->getOperand(0);
    auto it = sliceIndex.find(op);
    if (it != sliceIndex.end() && it->second < group.Slices.size()) {
      treeInstrs.push_back(zext);
      leaves.emplace_back(it->second, 0);
      return true;
    }
    if (auto *subOr = dyn_cast<BinaryOperator>(op)) {
      if (subOr->getOpcode() == Instruction::Or &&
          subOr->getType()->isIntegerTy() &&
          subOr->getType()->getIntegerBitWidth() <
              wideType->getIntegerBitWidth()) {
        treeInstrs.push_back(zext);
        return decomposeConcat(subOr, group, subOr->getType(), sliceIndex,
                               leaves, treeInstrs, visiting, depth + 1);
      }
    }
    return false;
  }
  return false;
}

void findConcatRoots(Group &group,
                     const std::map<unsigned, std::vector<BinaryOperator *>>
                         &orsByWidth) {
  std::map<const Value *, unsigned> sliceIndex;
  for (unsigned index = 0; index < group.Slices.size(); ++index) {
    sliceIndex.emplace(group.Slices[index].Phi, index);
  }
  SmallVector<unsigned, 2> candidateWidths;
  candidateWidths.push_back(group.TotalWidth);
  if (group.BaseOffset == 0 && group.TotalWidth < 64) {
    candidateWidths.push_back(64);
  }
  for (unsigned rootWidth : candidateWidths) {
    auto candidates = orsByWidth.find(rootWidth);
    if (candidates == orsByWidth.end()) {
      continue;
    }
    Type *wideType =
        IntegerType::get(group.Block->getContext(), rootWidth);
    for (BinaryOperator *root : candidates->second) {
      if (rootWidth > group.TotalWidth) {
        bool feedsSameWidthOr = false;
        for (User *user : root->users()) {
          auto *userBin = dyn_cast<BinaryOperator>(user);
          if (userBin != nullptr &&
              userBin->getOpcode() == Instruction::Or &&
              userBin->getType() == wideType) {
            feedsSameWidthOr = true;
            break;
          }
        }
        if (feedsSameWidthOr) {
          continue;
        }
      }
      SmallVector<std::pair<unsigned, uint64_t>, 8> leaves;
      SmallVector<Instruction *, 16> treeInstrs;
      SmallPtrSet<Value *, 16> visiting;
      if (!decomposeConcat(root, group, wideType, sliceIndex, leaves,
                           treeInstrs, visiting, 0)) {
        continue;
      }
      if (leaves.size() != group.Slices.size()) {
        continue;
      }
      std::vector<bool> seen(group.Slices.size(), false);
      bool matches = true;
      for (const auto &[sliceIdx, shift] : leaves) {
        if (sliceIdx >= group.Slices.size() || seen[sliceIdx]) {
          matches = false;
          break;
        }
        seen[sliceIdx] = true;
        uint64_t expected =
            group.Slices[sliceIdx].BitOffset - group.BaseOffset;
        if (shift != expected) {
          matches = false;
          break;
        }
      }
      if (!matches) {
        continue;
      }
      group.ConcatRoots.push_back(root);
      group.ConcatTreeInstrs.insert(group.ConcatTreeInstrs.end(),
                                    treeInstrs.begin(), treeInstrs.end());
    }
  }
}

Value *getExtractedSlice(Group &group, const SliceInfo &slice,
                         std::map<PHINode *, Value *> &cache,
                         std::vector<Instruction *> &created) {
  auto cached = cache.find(slice.Phi);
  if (cached != cache.end()) {
    return cached->second;
  }
  uint64_t relativeOffset = slice.BitOffset - group.BaseOffset;
  auto *wideType = cast<IntegerType>(group.WidePhi->getType());
  IRBuilder<> builder(&*group.Block->getFirstInsertionPt());
  Value *value = group.WidePhi;
  if (relativeOffset > 0) {
    auto *shift = cast<Instruction>(builder.CreateLShr(
        value, ConstantInt::get(wideType, relativeOffset),
        group.RegName + ".coalesced_slice.shr"));
    created.push_back(shift);
    value = shift;
  }
  if (slice.BitWidth < group.TotalWidth) {
    auto *trunc = cast<Instruction>(builder.CreateTrunc(
        value, slice.Phi->getType(),
        group.RegName + ".coalesced_slice"));
    created.push_back(trunc);
    value = trunc;
  }
  cache.emplace(slice.Phi, value);
  return value;
}

Value *resolveIncomingSliceValue(
    Value *value, const std::map<PHINode *, std::pair<int, unsigned>> &phiToSlice,
    std::vector<Group> &groups, std::map<PHINode *, Value *> &extractionCache,
    std::vector<Instruction *> &createdExtractions) {
  auto *phi = dyn_cast<PHINode>(value);
  if (phi == nullptr) {
    return value;
  }
  auto it = phiToSlice.find(phi);
  if (it == phiToSlice.end()) {
    return value;
  }
  Group &sourceGroup = groups[it->second.first];
  if (!sourceGroup.Profitable) {
    return value;
  }
  const SliceInfo &sourceSlice = sourceGroup.Slices[it->second.second];
  return getExtractedSlice(sourceGroup, sourceSlice, extractionCache,
                           createdExtractions);
}

Value *buildWideIncoming(
    Group &group, BasicBlock *pred, const EdgeInfo &edge,
    std::vector<Group> &groups,
    const std::map<PHINode *, std::pair<int, unsigned>> &phiToSlice,
    DominatorTree &domTree, std::map<PHINode *, Value *> &extractionCache,
    std::vector<Instruction *> &createdExtractions) {
  Type *wideType =
      IntegerType::get(group.Block->getContext(), group.TotalWidth);
  if (edge.AlignedGroup >= 0) {
    Group &sourceGroup = groups[edge.AlignedGroup];
    if (sourceGroup.Profitable && sourceGroup.WidePhi != nullptr &&
        valueDominatesTerminator(sourceGroup.WidePhi, pred, domTree)) {
      return sourceGroup.WidePhi;
    }
  }
  if (edge.AllConstant) {
    APInt combined(group.TotalWidth, 0);
    for (unsigned index = 0; index < group.Slices.size(); ++index) {
      auto *constant = cast<ConstantInt>(
          group.ValuesByPred[index].at(pred));
      uint64_t relativeOffset =
          group.Slices[index].BitOffset - group.BaseOffset;
      APInt part = constant->getValue().zextOrTrunc(group.TotalWidth);
      combined |= part.shl(relativeOffset);
    }
    return ConstantInt::get(wideType, combined);
  }
  if (edge.SameSource && edge.Source != nullptr &&
      valueDominatesTerminator(edge.Source, pred, domTree)) {
    if (edge.Source->getType() == wideType) {
      return edge.Source;
    }
    if (group.BaseOffset == 0 && edge.Source->getType()->isIntegerTy() &&
        edge.Source->getType()->getIntegerBitWidth() > group.TotalWidth) {
      IRBuilder<> builder(pred->getTerminator());
      return builder.CreateTrunc(edge.Source, wideType,
                                 group.RegName + ".coalesced_edge.trunc");
    }
  }

  IRBuilder<> builder(pred->getTerminator());

  // Mixed edge: if one dominating wide base value (either another profitable
  // group's WidePhi or a wide extracted source) already supplies unchanged
  // slices — especially high-offset slices — preserve all of its bits in one
  // `and Base, preserveMask` and only splice in the modified slice(s).  This
  // avoids emitting per-slice `lshr + trunc` extractions on `WidePhi`, which
  // otherwise causes the final InstCombine stage to re-split coalesced PHIs.
  SmallVector<Value *, 8> sliceBases(group.Slices.size(), nullptr);
  SmallVector<Value *, 4> candidateOrder;
  std::map<Value *, std::pair<unsigned, bool>> baseStats;
  for (unsigned index = 0; index < group.Slices.size(); ++index) {
    const SliceInfo &slice = group.Slices[index];
    uint64_t relativeOffset = slice.BitOffset - group.BaseOffset;
    Value *sliceValue = group.ValuesByPred[index].at(pred);
    Value *candidateBase = nullptr;
    if (auto *phi = dyn_cast<PHINode>(sliceValue)) {
      auto it = phiToSlice.find(phi);
      if (it != phiToSlice.end()) {
        Group &sourceGroup = groups[it->second.first];
        if (sourceGroup.Profitable && sourceGroup.WidePhi != nullptr &&
            sourceGroup.TotalWidth == group.TotalWidth &&
            valueDominatesTerminator(sourceGroup.WidePhi, pred, domTree)) {
          const SliceInfo &sourceSlice = sourceGroup.Slices[it->second.second];
          if (sourceSlice.BitOffset - sourceGroup.BaseOffset ==
              relativeOffset) {
            candidateBase = sourceGroup.WidePhi;
          }
        }
      }
    }
    if (candidateBase == nullptr) {
      if (auto matched = matchSliceSource(sliceValue, slice, relativeOffset,
                                          group.TotalWidth)) {
        if (matched->Source != nullptr &&
            matched->Source->getType() == wideType &&
            valueDominatesTerminator(matched->Source, pred, domTree)) {
          candidateBase = matched->Source;
        }
      }
    }
    if (candidateBase != nullptr) {
      sliceBases[index] = candidateBase;
      auto inserted = baseStats.emplace(candidateBase,
                                        std::make_pair(0u, false));
      if (inserted.second) {
        candidateOrder.push_back(candidateBase);
      }
      inserted.first->second.first += slice.BitWidth;
      if (relativeOffset > 0) {
        inserted.first->second.second = true;
      }
    }
  }
  Value *dominantBase = nullptr;
  unsigned dominantBits = 0;
  for (Value *base : candidateOrder) {
    auto [bits, hasHigh] = baseStats[base];
    unsigned sliceCount = 0;
    for (Value *b : sliceBases) {
      if (b == base) {
        ++sliceCount;
      }
    }
    if (!(sliceCount >= 2 || hasHigh)) {
      continue;
    }
    if (bits > dominantBits) {
      dominantBits = bits;
      dominantBase = base;
    }
  }

  Value *result = nullptr;
  if (dominantBase != nullptr) {
    APInt preserveMask(group.TotalWidth, 0);
    for (unsigned index = 0; index < group.Slices.size(); ++index) {
      if (sliceBases[index] != dominantBase) {
        continue;
      }
      const SliceInfo &slice = group.Slices[index];
      uint64_t relativeOffset = slice.BitOffset - group.BaseOffset;
      preserveMask |= APInt::getLowBitsSet(group.TotalWidth, slice.BitWidth)
                          .shl(relativeOffset);
    }
    if (preserveMask.isAllOnes()) {
      return dominantBase;
    }
    result = builder.CreateAnd(
        dominantBase, ConstantInt::get(wideType, preserveMask),
        group.RegName + ".coalesced_edge.preserve");
  }

  for (unsigned index = 0; index < group.Slices.size(); ++index) {
    if (dominantBase != nullptr && sliceBases[index] == dominantBase) {
      continue;
    }
    const SliceInfo &slice = group.Slices[index];
    Value *sliceValue = group.ValuesByPred[index].at(pred);
    sliceValue = resolveIncomingSliceValue(
        sliceValue, phiToSlice, groups, extractionCache, createdExtractions);
    Value *widePart = builder.CreateZExt(
        sliceValue, wideType, group.RegName + ".coalesced_edge.zext");
    uint64_t relativeOffset = slice.BitOffset - group.BaseOffset;
    if (relativeOffset > 0) {
      widePart = builder.CreateShl(
          widePart, ConstantInt::get(wideType, relativeOffset),
          group.RegName + ".coalesced_edge.shl");
    }
    if (result == nullptr) {
      result = widePart;
    } else {
      result = builder.CreateOr(result, widePart,
                                group.RegName + ".coalesced_edge");
    }
  }
  return result != nullptr ? result : ConstantInt::get(wideType, 0);
}

void cleanupDeadPureInstructions(const std::vector<Instruction *> &instructions) {
  llvm::SmallPtrSet<Instruction *, 32> seen;
  std::vector<Instruction *> pending;
  pending.reserve(instructions.size());
  for (Instruction *inst : instructions) {
    if (inst != nullptr && seen.insert(inst).second) {
      pending.push_back(inst);
    }
  }
  bool changed = true;
  while (changed) {
    changed = false;
    std::vector<Instruction *> remaining;
    remaining.reserve(pending.size());
    for (Instruction *inst : pending) {
      if (inst->getParent() != nullptr && inst->use_empty()) {
        inst->eraseFromParent();
        changed = true;
      } else if (inst->getParent() != nullptr) {
        remaining.push_back(inst);
      }
    }
    pending.swap(remaining);
  }
}

} // namespace

void coalesceRegisterSlicePhis(
    llvm::Function &function,
    NativeRegisterPostRewritePeepholeSummary &summary) {
  std::map<BasicBlock *, unsigned> blockRanks;
  unsigned blockRank = 0;
  for (BasicBlock &block : function) {
    blockRanks.emplace(&block, blockRank++);
  }
  std::map<std::pair<unsigned, std::string>, std::vector<SliceInfo>> buckets;
  std::map<PHINode *, std::string> annotatedRegNames;
  std::vector<PHINode *> unannotatedPhis;
  std::map<PHINode *, uint64_t> knownOffsets;
  for (Instruction &inst : instructions(function)) {
    auto *phi = dyn_cast<PHINode>(&inst);
    if (phi == nullptr) {
      continue;
    }
    auto *intType = dyn_cast<IntegerType>(phi->getType());
    if (intType == nullptr || intType->getBitWidth() == 0) {
      continue;
    }
    std::string name;
    uint64_t offset = 0;
    if (parsePhiMetadata(*phi, name, offset)) {
      knownOffsets[phi] = offset;
      annotatedRegNames[phi] = name;
      auto rankIt = blockRanks.find(phi->getParent());
      unsigned blockRank =
          rankIt == blockRanks.end() ? ~0u : rankIt->second;
      buckets[std::make_pair(blockRank, std::move(name))].push_back(
          SliceInfo{phi, offset, intType->getBitWidth()});
      continue;
    }
    if (intType->getBitWidth() <= 64) {
      unannotatedPhis.push_back(phi);
    }
  }

  std::vector<Group> groups;
  std::map<PHINode *, std::pair<int, unsigned>> phiToSlice;
  std::vector<SliceInfo> leftoverSliceInfos;
  for (auto &[key, slices] : buckets) {
    BasicBlock *bucketBlock = slices.front().Phi->getParent();
    std::stable_sort(slices.begin(), slices.end(),
                     [](const SliceInfo &lhs, const SliceInfo &rhs) {
                       return lhs.BitOffset < rhs.BitOffset;
                     });
    bool conflict = false;
    for (size_t index = 1; index < slices.size(); ++index) {
      if (slices[index].BitOffset <
          slices[index - 1].BitOffset + slices[index - 1].BitWidth) {
        conflict = true;
        break;
      }
    }
    if (conflict) {
      continue;
    }
    size_t index = 0;
    while (index < slices.size()) {
      size_t end = index + 1;
      while (end < slices.size() &&
             slices[end].BitOffset ==
                 slices[end - 1].BitOffset + slices[end - 1].BitWidth) {
        ++end;
      }
      if (end - index >= 2) {
        uint64_t baseOffset = slices[index].BitOffset;
        uint64_t totalEnd =
            slices[end - 1].BitOffset + slices[end - 1].BitWidth;
        uint64_t totalWidth = totalEnd - baseOffset;
        if (totalWidth == 16 || totalWidth == 32 || totalWidth == 64) {
          Group group;
          group.Block = bucketBlock;
          group.RegName = key.second;
          group.BaseOffset = baseOffset;
          group.TotalWidth = static_cast<unsigned>(totalWidth);
          bool valid = true;
          for (size_t sliceIndex = index; sliceIndex < end; ++sliceIndex) {
            const SliceInfo &slice = slices[sliceIndex];
            PHINode *phi = slice.Phi;
            if (phi->getNumIncomingValues() == 0) {
              valid = false;
              break;
            }
            std::map<BasicBlock *, Value *> byPred;
            std::map<BasicBlock *, unsigned> counts;
            for (unsigned incoming = 0;
                 incoming < phi->getNumIncomingValues(); ++incoming) {
              BasicBlock *pred = phi->getIncomingBlock(incoming);
              Value *value = phi->getIncomingValue(incoming);
              auto inserted = byPred.emplace(pred, value);
              if (!inserted.second && inserted.first->second != value) {
                valid = false;
                break;
              }
              ++counts[pred];
            }
            if (!valid) {
              break;
            }
            group.Slices.push_back(slice);
            group.ValuesByPred.push_back(std::move(byPred));
            if (sliceIndex == index) {
              group.PredCounts = counts;
            } else if (counts != group.PredCounts) {
              valid = false;
              break;
            }
          }
          if (valid) {
            int groupIndex = static_cast<int>(groups.size());
            for (unsigned sliceIndex = 0;
                 sliceIndex < group.Slices.size(); ++sliceIndex) {
              phiToSlice.emplace(group.Slices[sliceIndex].Phi,
                                 std::make_pair(groupIndex, sliceIndex));
            }
            groups.push_back(std::move(group));
          }
        }
      }
      index = end;
    }
  }

  // LLVM 22 InstCombine can split a whole-range PHI into per-use bit-slice
  // PHIs (demanded-bit phi splitting) and drop its metadata.  Recover those
  // slice groups structurally: the incoming edge extracts encode both the
  // slice width and its bit offset, and identical predecessor sets identify
  // slices that belonged to one original PHI.  The existing profitability
  // rules below still require every edge to either be all-constant, extract
  // all slices from one wide source, or align with another profitable group,
  // so unrelated narrow PHIs remain untouched.
  std::set<PHINode *> invalidOffsets;
  for (PHINode *phi : unannotatedPhis) {
    auto width =
        cast<IntegerType>(phi->getType())->getBitWidth();
    bool sawOffset = false;
    uint64_t offset = 0;
    bool consistent = true;
    for (unsigned incoming = 0; incoming < phi->getNumIncomingValues();
         ++incoming) {
      std::optional<uint64_t> candidate = inferExtractSliceOffset(
          phi->getIncomingValue(incoming), width);
      if (!candidate) {
        continue;
      }
      if (sawOffset && offset != *candidate) {
        consistent = false;
        break;
      }
      sawOffset = true;
      offset = *candidate;
    }
    if (!consistent) {
      invalidOffsets.insert(phi);
    } else if (sawOffset) {
      knownOffsets[phi] = offset;
    }
  }
  bool progressed = true;
  while (progressed) {
    progressed = false;
    for (PHINode *phi : unannotatedPhis) {
      if (invalidOffsets.count(phi) != 0 || knownOffsets.count(phi) != 0) {
        continue;
      }
      unsigned width = cast<IntegerType>(phi->getType())->getBitWidth();
      bool sawOffset = false;
      uint64_t offset = 0;
      bool consistent = true;
      for (unsigned incoming = 0; incoming < phi->getNumIncomingValues();
           ++incoming) {
        auto *incomingPhi = dyn_cast<PHINode>(phi->getIncomingValue(incoming));
        if (incomingPhi == nullptr ||
            cast<IntegerType>(incomingPhi->getType())->getBitWidth() != width) {
          continue;
        }
        auto it = knownOffsets.find(incomingPhi);
        if (it == knownOffsets.end()) {
          continue;
        }
        if (sawOffset && offset != it->second) {
          consistent = false;
          break;
        }
        sawOffset = true;
        offset = it->second;
      }
      if (consistent && sawOffset) {
        knownOffsets[phi] = offset;
        progressed = true;
      }
    }
  }

  std::map<unsigned, std::vector<BinaryOperator *>> orsByWidth;
  for (Instruction &inst : instructions(function)) {
    auto *binary = dyn_cast<BinaryOperator>(&inst);
    if (binary == nullptr || binary->getOpcode() != Instruction::Or) {
      continue;
    }
    auto *intType = dyn_cast<IntegerType>(binary->getType());
    if (intType == nullptr) {
      continue;
    }
    unsigned width = intType->getBitWidth();
    if (width == 16 || width == 32 || width == 64) {
      orsByWidth[width].push_back(binary);
    }
  }

  // Pre-collect PHI-leaf sets of `or (shl (zext phi), shift)` trees so the
  // structural grouping pool below can prioritize slice chains that are
  // directly recombined by a real concat root (including mixed annotated +
  // unannotated slices and cross-register EarlyCSE-merged sibling slices).
  std::vector<std::set<PHINode *>> concatPhiSets;
  {
    std::function<bool(Value *, Type *, std::set<PHINode *> &,
                       SmallPtrSetImpl<Value *> &, unsigned)>
        collectPhiLeaves = [&](Value *value, Type *wideType,
                               std::set<PHINode *> &out,
                               SmallPtrSetImpl<Value *> &visiting,
                               unsigned depth) -> bool {
      if (value == nullptr || depth > 64) {
        return false;
      }
      if (auto *binary = dyn_cast<BinaryOperator>(value)) {
        if (binary->getType() == wideType &&
            binary->getOpcode() == Instruction::Or) {
          if (!visiting.insert(binary).second) {
            return false;
          }
          return collectPhiLeaves(binary->getOperand(0), wideType, out,
                                  visiting, depth + 1) &&
                 collectPhiLeaves(binary->getOperand(1), wideType, out,
                                  visiting, depth + 1);
        }
        if (binary->getType() == wideType &&
            binary->getOpcode() == Instruction::Shl) {
          if (!isa<ConstantInt>(binary->getOperand(1))) {
            return false;
          }
          auto *zext = dyn_cast<ZExtInst>(binary->getOperand(0));
          if (zext == nullptr || zext->getType() != wideType) {
            return false;
          }
          auto *phi = dyn_cast<PHINode>(zext->getOperand(0));
          if (phi == nullptr) {
            return false;
          }
          out.insert(phi);
          return true;
        }
        return false;
      }
      if (auto *zext = dyn_cast<ZExtInst>(value)) {
        if (zext->getType() != wideType) {
          return false;
        }
        Value *op = zext->getOperand(0);
        if (auto *phi = dyn_cast<PHINode>(op)) {
          out.insert(phi);
          return true;
        }
        if (auto *subOr = dyn_cast<BinaryOperator>(op)) {
          if (subOr->getOpcode() == Instruction::Or &&
              subOr->getType()->isIntegerTy() &&
              subOr->getType()->getIntegerBitWidth() <
                  wideType->getIntegerBitWidth()) {
            return collectPhiLeaves(subOr, subOr->getType(), out, visiting,
                                    depth + 1);
          }
        }
        return false;
      }
      return false;
    };
    for (const auto &[width, roots] : orsByWidth) {
      Type *wideType = IntegerType::get(function.getContext(), width);
      for (BinaryOperator *root : roots) {
        bool feedsSameWidthOr = false;
        for (User *user : root->users()) {
          auto *userBin = dyn_cast<BinaryOperator>(user);
          if (userBin != nullptr &&
              userBin->getOpcode() == Instruction::Or &&
              userBin->getType() == wideType) {
            feedsSameWidthOr = true;
            break;
          }
        }
        if (feedsSameWidthOr) {
          continue;
        }
        std::set<PHINode *> leaves;
        SmallPtrSet<Value *, 16> visiting;
        if (collectPhiLeaves(root, wideType, leaves, visiting, 0) &&
            leaves.size() >= 2) {
          concatPhiSets.push_back(std::move(leaves));
        }
      }
    }
  }

  std::map<unsigned, std::vector<SliceInfo>> unannotatedByBlock;
  // Include annotated PHIs that did not form a complete annotated group (for
  // instance when Stage 4 InstCombine split the low 32-bit PHI into unannotated
  // i8+i24 while leaving the high i32@32 annotated, or when EarlyCSE merged one
  // slice across two register names such as RSI@0 + RAX@32).  The strict
  // profitability rules below still prevent unrelated narrow PHIs from merging.
  for (const auto &[key, slices] : buckets) {
    unsigned blockRankKey = key.first;
    for (const SliceInfo &slice : slices) {
      if (phiToSlice.count(slice.Phi) != 0) {
        continue;
      }
      if (slice.BitWidth == 0 || slice.BitWidth > 64 ||
          slice.BitOffset > 64 || slice.BitOffset + slice.BitWidth > 64 ||
          slice.Phi->getNumIncomingValues() == 0) {
        continue;
      }
      unannotatedByBlock[blockRankKey].push_back(slice);
    }
  }
  for (PHINode *phi : unannotatedPhis) {
    if (invalidOffsets.count(phi) != 0 || knownOffsets.count(phi) == 0) {
      continue;
    }
    unsigned width = cast<IntegerType>(phi->getType())->getBitWidth();
    uint64_t offset = knownOffsets.at(phi);
    if (width == 0 || width > 64 || offset > 64 || offset + width > 64 ||
        phi->getNumIncomingValues() == 0) {
      continue;
    }
    auto rankIt = blockRanks.find(phi->getParent());
    unsigned blockRank =
        rankIt == blockRanks.end() ? ~0u : rankIt->second;
    unannotatedByBlock[blockRank].push_back(SliceInfo{phi, offset, width});
  }
  for (auto &[blockRankKey, entries] : unannotatedByBlock) {
    (void)blockRankKey;
    std::vector<std::vector<SliceInfo>> predBuckets;
    for (const SliceInfo &slice : entries) {
      bool placed = false;
      for (auto &bucket : predBuckets) {
        if (sameIncomingPreds(bucket.front().Phi, slice.Phi)) {
          bucket.push_back(slice);
          placed = true;
          break;
        }
      }
      if (!placed) {
        predBuckets.push_back({slice});
      }
    }
    for (auto &pool : predBuckets) {
      std::vector<SliceInfo> validSlices;
      std::vector<std::map<BasicBlock *, Value *>> validByPred;
      for (const SliceInfo &slice : pool) {
        PHINode *phi = slice.Phi;
        if (phi->getNumIncomingValues() == 0) {
          continue;
        }
        std::map<BasicBlock *, Value *> byPred;
        bool valid = true;
        for (unsigned incoming = 0; incoming < phi->getNumIncomingValues();
             ++incoming) {
          BasicBlock *pred = phi->getIncomingBlock(incoming);
          Value *value = phi->getIncomingValue(incoming);
          auto inserted = byPred.emplace(pred, value);
          if (!inserted.second && inserted.first->second != value) {
            valid = false;
            break;
          }
        }
        if (valid) {
          validSlices.push_back(slice);
          validByPred.push_back(std::move(byPred));
        }
      }
      if (validSlices.size() < 2) {
        continue;
      }
      std::vector<size_t> order(validSlices.size());
      for (size_t i = 0; i < order.size(); ++i) {
        order[i] = i;
      }
      std::stable_sort(order.begin(), order.end(), [&](size_t lhs, size_t rhs) {
        if (validSlices[lhs].BitOffset != validSlices[rhs].BitOffset) {
          return validSlices[lhs].BitOffset < validSlices[rhs].BitOffset;
        }
        return validSlices[lhs].BitWidth < validSlices[rhs].BitWidth;
      });
      {
        std::vector<SliceInfo> sortedSlices;
        std::vector<std::map<BasicBlock *, Value *>> sortedByPred;
        sortedSlices.reserve(validSlices.size());
        sortedByPred.reserve(validByPred.size());
        for (size_t idx : order) {
          sortedSlices.push_back(validSlices[idx]);
          sortedByPred.push_back(std::move(validByPred[idx]));
        }
        validSlices.swap(sortedSlices);
        validByPred.swap(sortedByPred);
      }

      auto scoreChain = [&](const std::vector<size_t> &chain,
                            unsigned totalWidth) -> unsigned {
        unsigned score = 0;
        std::set<PHINode *> chainPhis;
        for (size_t idx : chain) {
          chainPhis.insert(validSlices[idx].Phi);
        }
        for (const auto &leafSet : concatPhiSets) {
          if (leafSet == chainPhis) {
            score += 100;
            break;
          }
        }
        uint64_t baseOffset = validSlices[chain.front()].BitOffset;
        const bool allowWider = (baseOffset == 0 && totalWidth < 64);
        bool hasExactSameSource = false;
        bool hasWiderSameSource = false;
        for (const auto &[pred, _] : validByPred[chain.front()]) {
          Value *common = nullptr;
          bool allMatch = true;
          for (size_t idx : chain) {
            const SliceInfo &slice = validSlices[idx];
            uint64_t relOff = slice.BitOffset - baseOffset;
            auto matched = matchSliceSource(validByPred[idx].at(pred), slice,
                                            relOff, totalWidth, allowWider);
            if (!matched || matched->Source == nullptr) {
              allMatch = false;
              break;
            }
            if (common == nullptr) {
              common = matched->Source;
            } else if (common != matched->Source) {
              allMatch = false;
              break;
            }
          }
          if (allMatch && common != nullptr) {
            if (common->getType()->isIntegerTy(totalWidth)) {
              hasExactSameSource = true;
              break;
            }
            hasWiderSameSource = true;
          }
        }
        if (hasExactSameSource) {
          score += 50;
        } else if (hasWiderSameSource) {
          score += 30;
        }
        std::string commonReg;
        bool regConsistent = true;
        for (size_t idx : chain) {
          auto it = annotatedRegNames.find(validSlices[idx].Phi);
          std::string reg =
              it != annotatedRegNames.end()
                  ? it->second
                  : deriveSliceBaseName(validSlices[idx].Phi);
          size_t dot = reg.find('.');
          if (dot != std::string::npos) {
            reg = reg.substr(0, dot);
          }
          if (commonReg.empty()) {
            commonReg = std::move(reg);
          } else if (commonReg != reg) {
            regConsistent = false;
            break;
          }
        }
        if (regConsistent && !commonReg.empty()) {
          score += 20;
        }
        return score;
      };

      std::vector<bool> used(validSlices.size(), false);
      while (true) {
        std::vector<size_t> bestChain;
        unsigned bestScore = 0;
        unsigned bestTotalWidth = 0;
        for (size_t start = 0; start < validSlices.size(); ++start) {
          if (used[start]) {
            continue;
          }
          std::vector<size_t> chain{start};
          std::function<void(uint64_t, unsigned)> search =
              [&](uint64_t currentEnd, unsigned totalWidth) {
                if (chain.size() >= 2 &&
                    (totalWidth == 16 || totalWidth == 32 ||
                     totalWidth == 64)) {
                  unsigned score = scoreChain(chain, totalWidth);
                  if (bestChain.empty() || score > bestScore ||
                      (score == bestScore && totalWidth > bestTotalWidth) ||
                      (score == bestScore && totalWidth == bestTotalWidth &&
                       chain.size() > bestChain.size())) {
                    bestScore = score;
                    bestTotalWidth = totalWidth;
                    bestChain = chain;
                  }
                }
                if (totalWidth >= 64) {
                  return;
                }
                for (size_t candidate = 0; candidate < validSlices.size();
                     ++candidate) {
                  if (used[candidate] ||
                      std::find(chain.begin(), chain.end(), candidate) !=
                          chain.end()) {
                    continue;
                  }
                  if (validSlices[candidate].BitOffset != currentEnd) {
                    continue;
                  }
                  uint64_t nextWidth = validSlices[candidate].BitWidth;
                  if (currentEnd + nextWidth > 64) {
                    continue;
                  }
                  chain.push_back(candidate);
                  search(currentEnd + nextWidth,
                         totalWidth + static_cast<unsigned>(nextWidth));
                  chain.pop_back();
                }
              };
          uint64_t startOffset = validSlices[start].BitOffset;
          unsigned startWidth = validSlices[start].BitWidth;
          if (startOffset + startWidth <= 64) {
            search(startOffset + startWidth, startWidth);
          }
        }
        if (bestChain.empty()) {
          break;
        }
        Group group;
        group.Block = validSlices[bestChain.front()].Phi->getParent();
        std::string regName;
        for (size_t idx : bestChain) {
          auto regIt = annotatedRegNames.find(validSlices[idx].Phi);
          if (regIt != annotatedRegNames.end()) {
            regName = regIt->second;
            break;
          }
        }
        if (regName.empty()) {
          regName = deriveSliceBaseName(validSlices[bestChain.front()].Phi);
        }
        group.RegName = std::move(regName);
        group.BaseOffset = validSlices[bestChain.front()].BitOffset;
        group.TotalWidth = bestTotalWidth;
        bool valid = true;
        for (size_t sliceIndex = 0; sliceIndex < bestChain.size();
             ++sliceIndex) {
          const SliceInfo &slice = validSlices[bestChain[sliceIndex]];
          PHINode *phi = slice.Phi;
          std::map<BasicBlock *, Value *> byPred;
          std::map<BasicBlock *, unsigned> counts;
          for (unsigned incoming = 0; incoming < phi->getNumIncomingValues();
               ++incoming) {
            BasicBlock *pred = phi->getIncomingBlock(incoming);
            Value *value = phi->getIncomingValue(incoming);
            auto inserted = byPred.emplace(pred, value);
            if (!inserted.second && inserted.first->second != value) {
              valid = false;
              break;
            }
            ++counts[pred];
          }
          if (!valid) {
            break;
          }
          group.Slices.push_back(slice);
          group.ValuesByPred.push_back(std::move(byPred));
          if (sliceIndex == 0) {
            group.PredCounts = counts;
          } else if (counts != group.PredCounts) {
            valid = false;
            break;
          }
        }
        for (size_t index : bestChain) {
          used[index] = true;
        }
        if (!valid) {
          continue;
        }
        int groupIndex = static_cast<int>(groups.size());
        for (unsigned sliceIndex = 0;
             sliceIndex < group.Slices.size(); ++sliceIndex) {
          phiToSlice.emplace(group.Slices[sliceIndex].Phi,
                             std::make_pair(groupIndex, sliceIndex));
        }
        groups.push_back(std::move(group));
      }
      for (size_t index = 0; index < validSlices.size(); ++index) {
        if (!used[index]) {
          leftoverSliceInfos.push_back(validSlices[index]);
        }
      }
    }
  }
  if (groups.empty()) {
    return;
  }

  DominatorTree domTree(function);

  for (Group &group : groups) {
    findConcatRoots(group, orsByWidth);
  }

  std::vector<std::vector<int>> alignAdjacency(groups.size());
  for (int groupIndex = 0; groupIndex < static_cast<int>(groups.size());
       ++groupIndex) {
    Group &group = groups[groupIndex];
    for (auto &[pred, count] : group.PredCounts) {
      (void)count;
      for (unsigned sliceIndex = 0; sliceIndex < group.Slices.size();
           ++sliceIndex) {
        recordSplitCandidates(
            group.ValuesByPred[sliceIndex].at(pred), group);
      }
      EdgeInfo edge;
      edge.Pred = pred;
      std::vector<Value *> values;
      values.reserve(group.Slices.size());
      for (unsigned sliceIndex = 0; sliceIndex < group.Slices.size();
           ++sliceIndex) {
        values.push_back(group.ValuesByPred[sliceIndex].at(pred));
      }

      bool aligned = true;
      int alignedGroup = -2;
      for (unsigned sliceIndex = 0; sliceIndex < group.Slices.size();
           ++sliceIndex) {
        auto *phi = dyn_cast<PHINode>(values[sliceIndex]);
        if (phi == nullptr) {
          aligned = false;
          break;
        }
        auto it = phiToSlice.find(phi);
        if (it == phiToSlice.end()) {
          aligned = false;
          break;
        }
        int sourceIndex = it->second.first;
        unsigned sourceSliceIndex = it->second.second;
        if (sourceIndex == groupIndex) {
          if (sourceSliceIndex != sliceIndex) {
            aligned = false;
            break;
          }
        } else {
          Group &sourceGroup = groups[sourceIndex];
          if (sourceGroup.BaseOffset != group.BaseOffset ||
              sourceGroup.TotalWidth != group.TotalWidth ||
              sourceGroup.Slices.size() != group.Slices.size() ||
              sourceSliceIndex != sliceIndex ||
              sourceGroup.Slices[sourceSliceIndex].BitOffset !=
                  group.Slices[sliceIndex].BitOffset ||
              sourceGroup.Slices[sourceSliceIndex].BitWidth !=
                  group.Slices[sliceIndex].BitWidth) {
            aligned = false;
            break;
          }
        }
        if (alignedGroup == -2) {
          alignedGroup = sourceIndex;
        } else if (alignedGroup != sourceIndex) {
          aligned = false;
          break;
        }
      }
      if (aligned && alignedGroup >= 0) {
        edge.AlignedGroup = alignedGroup;
        if (alignedGroup != groupIndex) {
          alignAdjacency[groupIndex].push_back(alignedGroup);
          alignAdjacency[alignedGroup].push_back(groupIndex);
        }
      }

      bool allConstant = true;
      for (Value *value : values) {
        if (!isa<ConstantInt>(value)) {
          allConstant = false;
          break;
        }
      }
      edge.AllConstant = allConstant;
      if (!allConstant) {
        const bool allowWider =
            (group.BaseOffset == 0 && group.TotalWidth < 64);
        bool sameSource = true;
        Value *source = nullptr;
        for (unsigned sliceIndex = 0; sliceIndex < group.Slices.size();
             ++sliceIndex) {
          const SliceInfo &slice = group.Slices[sliceIndex];
          uint64_t relativeOffset = slice.BitOffset - group.BaseOffset;
          auto matched = matchSliceSource(values[sliceIndex], slice,
                                          relativeOffset, group.TotalWidth,
                                          allowWider);
          if (!matched) {
            sameSource = false;
            break;
          }
          if (source == nullptr) {
            source = matched->Source;
          } else if (source != matched->Source) {
            sameSource = false;
            break;
          }
        }
        if (sameSource && source != nullptr &&
            !valueDominatesTerminator(source, pred, domTree)) {
          sameSource = false;
        }
        if (sameSource && source != nullptr) {
          edge.SameSource = true;
          edge.Source = source;
        }
      }
      group.Edges.emplace(pred, std::move(edge));
      if (group.Edges.at(pred).SameSource) {
        group.Profitable = true;
      }
    }
    if (!group.ConcatRoots.empty()) {
      group.Profitable = true;
    }
  }

  std::vector<int> worklist;
  for (int index = 0; index < static_cast<int>(groups.size()); ++index) {
    if (groups[index].Profitable) {
      worklist.push_back(index);
    }
  }
  while (!worklist.empty()) {
    int current = worklist.back();
    worklist.pop_back();
    for (int neighbor : alignAdjacency[current]) {
      if (!groups[neighbor].Profitable) {
        groups[neighbor].Profitable = true;
        worklist.push_back(neighbor);
      }
    }
  }

  bool anyProfitable = false;
  for (Group &group : groups) {
    if (group.Profitable) {
      anyProfitable = true;
      break;
    }
  }
  if (!anyProfitable) {
    return;
  }

  std::map<PHINode *, Value *> extractionCache;
  std::vector<Instruction *> createdExtractions;

  for (Group &group : groups) {
    if (!group.Profitable) {
      continue;
    }
    IRBuilder<> builder(group.Block, group.Block->getFirstNonPHIIt());
    PHINode *widePhi = builder.CreatePHI(
        IntegerType::get(group.Block->getContext(), group.TotalWidth), 0,
        group.RegName + ".coalesced_ssa");
    widePhi->setMetadata(
        "notdec.register.summary_ssa.phi",
        makePhiMetadata(group.Block->getContext(), group.RegName,
                        group.BaseOffset));
    group.WidePhi = widePhi;
  }

  for (Group &group : groups) {
    if (!group.Profitable) {
      continue;
    }
    PHINode *firstSlicePhi = group.Slices.front().Phi;
    std::map<BasicBlock *, Value *> predCache;
    for (unsigned slot = 0; slot < firstSlicePhi->getNumIncomingValues();
         ++slot) {
      BasicBlock *pred = firstSlicePhi->getIncomingBlock(slot);
      auto cached = predCache.find(pred);
      Value *incoming = nullptr;
      if (cached != predCache.end()) {
        incoming = cached->second;
      } else {
        auto edgeIt = group.Edges.find(pred);
        EdgeInfo edge;
        if (edgeIt != group.Edges.end()) {
          edge = edgeIt->second;
        } else {
          edge.Pred = pred;
        }
        incoming = buildWideIncoming(group, pred, edge, groups, phiToSlice,
                                     domTree, extractionCache,
                                     createdExtractions);
        predCache.emplace(pred, incoming);
      }
      group.WidePhi->addIncoming(incoming, pred);
    }
  }

  std::vector<PHINode *> oldPhisToDelete;
  std::vector<Instruction *> deadConcatTreeInstructions;
  for (Group &group : groups) {
    if (!group.Profitable) {
      continue;
    }
    for (Instruction *root : group.ConcatRoots) {
      if (root->getType() == group.WidePhi->getType()) {
        root->replaceAllUsesWith(group.WidePhi);
      } else if (root->getType()->isIntegerTy() &&
                 root->getType()->getIntegerBitWidth() > group.TotalWidth) {
        IRBuilder<> builder(root);
        Value *widened = builder.CreateZExt(
            group.WidePhi, root->getType(),
            group.RegName + ".coalesced_concat.zext");
        root->replaceAllUsesWith(widened);
      }
    }
    deadConcatTreeInstructions.insert(
        deadConcatTreeInstructions.end(), group.ConcatTreeInstrs.begin(),
        group.ConcatTreeInstrs.end());
    for (const SliceInfo &slice : group.Slices) {
      PHINode *oldPhi = slice.Phi;
      oldPhisToDelete.push_back(oldPhi);
      if (oldPhi->use_empty()) {
        continue;
      }
      Value *extracted = getExtractedSlice(group, slice, extractionCache,
                                           createdExtractions);
      oldPhi->replaceAllUsesWith(extracted);
    }
  }

  for (PHINode *oldPhi : oldPhisToDelete) {
    oldPhi->replaceAllUsesWith(PoisonValue::get(oldPhi->getType()));
  }
  for (PHINode *oldPhi : oldPhisToDelete) {
    if (oldPhi->getParent() != nullptr) {
      oldPhi->eraseFromParent();
    }
  }

  // Recover overlapping slice PHIs (for example an i32@0 slice next to the
  // i8@0 + i24@8 pair of the same split PHI): replace them with an extract
  // from the coalesced wide PHI only when every incoming edge proves the
  // equality.
  bool leftoverChanged = true;
  while (leftoverChanged) {
    leftoverChanged = false;
    for (SliceInfo &leftover : leftoverSliceInfos) {
      PHINode *phi = leftover.Phi;
      if (phi == nullptr || phi->getParent() == nullptr) {
        continue;
      }
      if (phi->use_empty()) {
        phi->eraseFromParent();
        leftover.Phi = nullptr;
        leftoverChanged = true;
        continue;
      }
      bool hasSameBlockPhiUse = false;
      for (User *user : phi->users()) {
        auto *userPhi = dyn_cast<PHINode>(user);
        if (userPhi != nullptr && userPhi->getParent() == phi->getParent()) {
          hasSameBlockPhiUse = true;
          break;
        }
      }
      if (hasSameBlockPhiUse) {
        continue;
      }
      for (Group &group : groups) {
        if (!group.Profitable || group.WidePhi == nullptr ||
            group.Block != phi->getParent() ||
            leftover.BitOffset < group.BaseOffset ||
            leftover.BitOffset + leftover.BitWidth >
                group.BaseOffset + group.TotalWidth) {
          continue;
        }
        uint64_t relativeOffset = leftover.BitOffset - group.BaseOffset;
        bool matches = true;
        for (unsigned incoming = 0;
             incoming < phi->getNumIncomingValues(); ++incoming) {
          BasicBlock *pred = phi->getIncomingBlock(incoming);
          Value *value = phi->getIncomingValue(incoming);
          Value *wideIncoming = nullptr;
          for (unsigned wideIndex = 0;
               wideIndex < group.WidePhi->getNumIncomingValues();
               ++wideIndex) {
            if (group.WidePhi->getIncomingBlock(wideIndex) == pred) {
              wideIncoming = group.WidePhi->getIncomingValue(wideIndex);
              break;
            }
          }
          if (wideIncoming == nullptr) {
            matches = false;
            break;
          }
          if (auto *constant = dyn_cast<ConstantInt>(wideIncoming)) {
            auto *valueConstant = dyn_cast<ConstantInt>(value);
            if (valueConstant == nullptr) {
              matches = false;
              break;
            }
            APInt expected = constant->getValue()
                                 .lshr(relativeOffset)
                                 .zextOrTrunc(leftover.BitWidth);
            APInt actual =
                valueConstant->getValue().zextOrTrunc(leftover.BitWidth);
            if (expected != actual) {
              matches = false;
              break;
            }
          } else {
            std::optional<MatchedSource> matched =
                matchSliceSource(value, leftover, relativeOffset,
                                 group.TotalWidth);
            if (!matched || matched->Source != wideIncoming) {
              matches = false;
              break;
            }
          }
        }
        if (!matches) {
          continue;
        }
        IRBuilder<> builder(&*phi->getParent()->getFirstNonPHIIt());
        Value *wide = group.WidePhi;
        if (relativeOffset > 0) {
          wide = builder.CreateLShr(
              wide, ConstantInt::get(wide->getType(), relativeOffset),
              group.RegName + ".coalesced_slice.shr");
          createdExtractions.push_back(cast<Instruction>(wide));
        }
        Value *extracted = wide;
        if (extracted->getType() != phi->getType()) {
          extracted = builder.CreateTrunc(
              extracted, phi->getType(),
              group.RegName + ".coalesced_slice");
          createdExtractions.push_back(cast<Instruction>(extracted));
        }
        phi->replaceAllUsesWith(extracted);
        phi->eraseFromParent();
        leftover.Phi = nullptr;
        leftoverChanged = true;
        break;
      }
    }
  }

  cleanupDeadPureInstructions(deadConcatTreeInstructions);

  std::vector<Instruction *> splitCandidates;
  for (Group &group : groups) {
    if (!group.Profitable) {
      continue;
    }
    splitCandidates.insert(splitCandidates.end(),
                           group.SplitCandidates.begin(),
                           group.SplitCandidates.end());
    ++summary.PhiGroupsCoalesced;
  }
  cleanupDeadPureInstructions(splitCandidates);
  cleanupDeadPureInstructions(createdExtractions);
}

} // namespace notdec::bin2llvm
