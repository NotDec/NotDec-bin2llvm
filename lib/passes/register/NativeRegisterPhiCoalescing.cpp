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
                 unsigned totalWidth) {
  auto *trunc = dyn_cast<TruncInst>(value);
  if (trunc == nullptr) {
    return std::nullopt;
  }
  auto *resultType = dyn_cast<IntegerType>(trunc->getType());
  if (resultType == nullptr || resultType->getBitWidth() != slice.BitWidth) {
    return std::nullopt;
  }
  Value *inner = trunc->getOperand(0);
  if (relativeOffset == 0) {
    auto *innerType = dyn_cast<IntegerType>(inner->getType());
    if (innerType == nullptr || innerType->getBitWidth() != totalWidth) {
      return std::nullopt;
    }
    return MatchedSource{inner, trunc, nullptr};
  }
  auto *shift = dyn_cast<BinaryOperator>(inner);
  if (shift == nullptr || shift->getOpcode() != Instruction::LShr) {
    return std::nullopt;
  }
  auto *shiftType = dyn_cast<IntegerType>(shift->getType());
  if (shiftType == nullptr || shiftType->getBitWidth() != totalWidth) {
    return std::nullopt;
  }
  auto *amount = dyn_cast<ConstantInt>(shift->getOperand(1));
  if (amount == nullptr || amount->getZExtValue() != relativeOffset) {
    return std::nullopt;
  }
  Value *source = shift->getOperand(0);
  auto *sourceType = dyn_cast<IntegerType>(source->getType());
  if (sourceType == nullptr || sourceType->getBitWidth() != totalWidth) {
    return std::nullopt;
  }
  return MatchedSource{source, trunc, shift};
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
  if (auto *shift = dyn_cast<BinaryOperator>(trunc->getOperand(0))) {
    if (shift->getOpcode() == Instruction::LShr) {
      group.SplitCandidates.push_back(shift);
    }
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
    auto it = sliceIndex.find(zext->getOperand(0));
    if (it == sliceIndex.end() || it->second >= group.Slices.size()) {
      return false;
    }
    treeInstrs.push_back(zext);
    leaves.emplace_back(it->second, 0);
    return true;
  }
  return false;
}

void findConcatRoots(Group &group,
                     const std::map<unsigned, std::vector<BinaryOperator *>>
                         &orsByWidth) {
  auto candidates = orsByWidth.find(group.TotalWidth);
  if (candidates == orsByWidth.end()) {
    return;
  }
  Type *wideType = IntegerType::get(group.Block->getContext(),
                                    group.TotalWidth);
  std::map<const Value *, unsigned> sliceIndex;
  for (unsigned index = 0; index < group.Slices.size(); ++index) {
    sliceIndex.emplace(group.Slices[index].Phi, index);
  }
  for (BinaryOperator *root : candidates->second) {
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
    return edge.Source;
  }

  IRBuilder<> builder(pred->getTerminator());
  Value *result = nullptr;
  for (unsigned index = 0; index < group.Slices.size(); ++index) {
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

  std::map<unsigned, std::vector<SliceInfo>> unannotatedByBlock;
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
        }
      }
      if (validSlices.size() < 2) {
        continue;
      }
      std::stable_sort(validSlices.begin(), validSlices.end(),
                       [](const SliceInfo &lhs, const SliceInfo &rhs) {
                         if (lhs.BitOffset != rhs.BitOffset) {
                           return lhs.BitOffset < rhs.BitOffset;
                         }
                         return lhs.BitWidth < rhs.BitWidth;
                       });
      std::vector<bool> used(validSlices.size(), false);
      for (size_t start = 0; start < validSlices.size(); ++start) {
        if (used[start]) {
          continue;
        }
        std::vector<size_t> chain{start};
        std::vector<size_t> bestChain;
        unsigned bestTotalWidth = 0;
        std::function<void(uint64_t, unsigned)> search =
            [&](uint64_t currentEnd, unsigned totalWidth) {
              if (chain.size() >= 2 &&
                  (totalWidth == 16 || totalWidth == 32 ||
                   totalWidth == 64)) {
                if (totalWidth > bestTotalWidth ||
                    (totalWidth == bestTotalWidth &&
                     chain.size() > bestChain.size())) {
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
        if (bestChain.empty()) {
          continue;
        }
        Group group;
        group.Block = validSlices[bestChain.front()].Phi->getParent();
        group.RegName = deriveSliceBaseName(validSlices[bestChain.front()].Phi);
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
        for (size_t index : bestChain) {
          used[index] = true;
        }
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
        bool sameSource = true;
        Value *source = nullptr;
        for (unsigned sliceIndex = 0; sliceIndex < group.Slices.size();
             ++sliceIndex) {
          const SliceInfo &slice = group.Slices[sliceIndex];
          uint64_t relativeOffset = slice.BitOffset - group.BaseOffset;
          auto matched = matchSliceSource(values[sliceIndex], slice,
                                          relativeOffset, group.TotalWidth);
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
      root->replaceAllUsesWith(group.WidePhi);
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
