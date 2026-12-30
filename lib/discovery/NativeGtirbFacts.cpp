#include "NativeAnalysisInternal.h"

namespace notdec::bin2llvm {

namespace {

// Source label for functions created by splitting a GTIRB function at an
// independent .eh_frame FDE boundary, or confirmed as independent when
// ddisasm already emitted the target as its own function (see
// splitGtirbFunctionsAtEhFrameFdes).  It is deliberately distinct from
// "gtirb-ddisasm": FlowFactNormalizer treats a gtirb-ddisasm function whose
// entry carries only an eh-frame seed and only flow xrefs from one owner as a
// ddisasm-split cold fragment and folds it back into that owner.  A function
// created here is instead confirmed by a distinct FDE boundary (the
// cross-FDE tail-jump target case), so the normalizer must not fold it back.
constexpr const char *kEhFrameTailSplitSource = "gtirb-ehframe-tail-split";

struct EhFrameFdeInterval {
  uint64_t Start = 0;
  uint64_t End = 0;
};

// NativeEhFrameFdeInfo carries only PcBegin/FdeAddress (no range end), so the
// recorded FDE interval is the seed range EhFrameAnalyzer stored via
// addFunctionRange(pcBegin, pcBegin, pcEnd, "eh-frame") in
// EhFrameReader::parseFde.  Require "eh-frame" among the seed sources (set
// only by parseFde for that PcBegin) and a well-formed half-open range that
// starts exactly at the seed address; anything else is not a definite FDE
// interval and is never used for splitting.
std::vector<EhFrameFdeInterval>
collectEhFrameFdeIntervals(const NativeProgramState &state) {
  std::vector<EhFrameFdeInterval> intervals;
  for (const auto &[address, seed] : state.functionSeeds()) {
    if (!hasSource(seed, "eh-frame")) {
      continue;
    }
    if (seed.RangeStart != address || seed.RangeEnd <= seed.RangeStart) {
      continue;
    }
    intervals.push_back({seed.RangeStart, seed.RangeEnd});
  }
  std::sort(intervals.begin(), intervals.end(),
            [](const EhFrameFdeInterval &lhs,
               const EhFrameFdeInterval &rhs) {
              if (lhs.Start != rhs.Start) {
                return lhs.Start < rhs.Start;
              }
              return lhs.End < rhs.End;
            });
  intervals.erase(std::unique(intervals.begin(), intervals.end(),
                              [](const EhFrameFdeInterval &lhs,
                                 const EhFrameFdeInterval &rhs) {
                                return lhs.Start == rhs.Start &&
                                       lhs.End == rhs.End;
                              }),
                  intervals.end());
  return intervals;
}

void sortAndPruneBlocks(
    std::vector<NativeBasicBlock> &blocks,
    std::vector<std::pair<uint64_t, uint64_t>> *prunedEdges = nullptr) {
  std::sort(blocks.begin(), blocks.end(),
            [](const NativeBasicBlock &lhs, const NativeBasicBlock &rhs) {
              return lhs.Start < rhs.Start;
            });
  std::set<uint64_t> blockStarts;
  for (const NativeBasicBlock &block : blocks) {
    blockStarts.insert(block.Start);
  }
  for (NativeBasicBlock &block : blocks) {
    auto removed = std::remove_if(
        block.Successors.begin(), block.Successors.end(),
        [&](uint64_t successor) {
          if (blockStarts.count(successor) != 0) {
            return false;
          }
          if (prunedEdges != nullptr) {
            prunedEdges->emplace_back(block.Start, successor);
          }
          return true;
        });
    block.Successors.erase(removed, block.Successors.end());
    std::sort(block.Successors.begin(), block.Successors.end());
    block.Successors.erase(
        std::unique(block.Successors.begin(), block.Successors.end()),
        block.Successors.end());
  }
}

bool recomputeRangeFromBlocks(NativeFunction &function) {
  if (function.Blocks.empty()) {
    return false;
  }
  uint64_t rangeStart = std::numeric_limits<uint64_t>::max();
  uint64_t rangeEnd = 0;
  for (const NativeBasicBlock &block : function.Blocks) {
    if (block.Start >= block.End) {
      return false;
    }
    rangeStart = std::min(rangeStart, block.Start);
    rangeEnd = std::max(rangeEnd, block.End);
  }
  function.RangeStart = rangeStart;
  function.RangeEnd = rangeEnd;
  return rangeStart < rangeEnd;
}

// Split blocks that belong to a distinct .eh_frame FDE out of GTIRB functions
// that ddisasm merged with the FDE's owner (cross-FDE tail-jump targets such
// as Os/cat quotearg_style and O2/dir filemodestring).  A block group is
// peeled only when the FDE interval [fdeStart, fdeEnd) satisfies all of:
// fdeStart != entry, entry is outside the interval, fdeStart is itself a
// block start of the merged function, and fdeStart is not already an
// independent NativeFunction.  Blocks starting inside the interval move as a
// whole; blocks starting before it (even if they span fdeStart) stay, which
// is why a non-block-start fdeStart never splits.  The merged function keeps
// its entry block and is left untouched when no candidate qualifies or when
// peeling would remove the entry block.  Returns the number of new functions
// created.  Entries and intervals are processed in address order so the
// result is deterministic.
//
// Real ddisasm output often does not merge the two functions at all: for
// Os/cat it emits separate GTIRB functions at 0x499f (blocks only inside
// [0x499f, 0x49ab)) and at 0x491e (blocks only inside [0x491e, 0x495f)), and
// for O2/dir separate functions at 0xf780 and 0xf600.  The merged-function
// peel above then never fires (the target start is not a block of the
// wrapper, and it already is an independent NativeFunction), and
// FlowFactNormalizer later folds the target gtirb-ddisasm function back into
// the wrapper on the strength of the single gtirb flow xref.  To cover that
// layout the second phase below confirms an already-independent target as a
// tail-split function (blocks untouched) when it would otherwise be folded:
// its entry is a distinct FDE start disjoint from the single flow owner's
// own FDE, no call xref reaches it, and every gtirb flow xref to it starts
// at a block-start of that owner whose block has no local successors (the
// shape importCfgEdges leaves for an unconditional jmp to a non-local
// target; a conditional branch to a cold fragment keeps its local
// fallthrough successor and is not confirmed, so cold folding is kept).
// Neither phase moves a block across functions except the merged peel, so
// total block count is conserved; both phases process entries in address
// order.  Returns how many new functions were peeled and how many existing
// functions were confirmed as independent.
struct EhFrameTailSplitResult {
  uint64_t Created = 0;
  uint64_t Confirmed = 0;
  uint64_t total() const { return Created + Confirmed; }
};

EhFrameTailSplitResult splitGtirbFunctionsAtEhFrameFdes(
    NativeProgramState &state) {
  const std::vector<EhFrameFdeInterval> intervals =
      collectEhFrameFdeIntervals(state);
  if (intervals.empty()) {
    return {};
  }

  std::vector<uint64_t> entries;
  entries.reserve(state.functions().size());
  for (const auto &[entry, function] : state.functions()) {
    (void)function;
    entries.push_back(entry);
  }

  struct FlowXrefRecord {
    uint64_t From = 0;
    uint64_t To = 0;
    uint64_t SourceEntry = 0;
  };
  // Keep value copies: the merged peel below may add flow xrefs via
  // state.addXref, which can reallocate state.xrefs() and invalidate raw
  // NativeXref pointers.
  std::vector<FlowXrefRecord> allFlowXrefs;
  std::map<uint64_t, std::vector<FlowXrefRecord>> flowXrefsBySource;
  allFlowXrefs.reserve(state.xrefs().size());
  for (const NativeXref &xref : state.xrefs()) {
    if (xref.Kind != NativeXrefKind::Flow) {
      continue;
    }
    const NativeFunction *source = state.functionContaining(xref.From);
    const uint64_t sourceEntry = source == nullptr ? 0 : source->Entry;
    FlowXrefRecord record{xref.From, xref.To, sourceEntry};
    allFlowXrefs.push_back(record);
    flowXrefsBySource[sourceEntry].push_back(record);
  }

  uint64_t created = 0;
  for (uint64_t entry : entries) {
    const NativeFunction *current = state.functionAt(entry);
    if (current == nullptr || current->Source != "gtirb-ddisasm" ||
        current->Blocks.empty()) {
      continue;
    }
    const NativeFunction original = *current;

    std::set<uint64_t> blockStarts;
    for (const NativeBasicBlock &block : original.Blocks) {
      blockStarts.insert(block.Start);
    }
    if (blockStarts.count(original.Entry) == 0) {
      continue;
    }

    std::vector<EhFrameFdeInterval> candidates;
    for (const EhFrameFdeInterval &interval : intervals) {
      if (interval.Start == original.Entry) {
        continue;
      }
      if (original.Entry >= interval.Start &&
          original.Entry < interval.End) {
        continue;
      }
      if (blockStarts.count(interval.Start) == 0) {
        continue;
      }
      if (state.functionAt(interval.Start) != nullptr) {
        continue;
      }
      candidates.push_back(interval);
    }
    if (candidates.empty()) {
      continue;
    }

    // Assign every block to the first candidate interval containing its
    // start (intervals sorted by start, deterministic under overlap);
    // blocks in no candidate interval stay with the original function.
    const size_t remainderRegion = candidates.size();
    std::vector<size_t> blockRegion;
    blockRegion.reserve(original.Blocks.size());
    for (const NativeBasicBlock &block : original.Blocks) {
      size_t owner = remainderRegion;
      for (size_t index = 0; index < candidates.size(); ++index) {
        if (block.Start >= candidates[index].Start &&
            block.Start < candidates[index].End) {
          owner = index;
          break;
        }
      }
      blockRegion.push_back(owner);
    }

    // Guard: a candidate FDE interval that has cross-region block successors,
    // flow xrefs or external inflows is a cold fragment of the same function,
    // not an independent tail-call target, so keep those blocks in the
    // remainder for normalizer folding.  Only an unconditional tail jump from
    // the remainder into a candidate entry may cross regions.
    std::vector<bool> peelAllowed(candidates.size(), true);
    std::vector<bool> externalConflict(candidates.size(), false);
    for (const FlowXrefRecord &xref : allFlowXrefs) {
      if (xref.SourceEntry == original.Entry) {
        continue;
      }
      for (size_t index = 0; index < candidates.size(); ++index) {
        if (xref.To >= candidates[index].Start &&
            xref.To < candidates[index].End &&
            xref.To != candidates[index].Start) {
          externalConflict[index] = true;
        }
      }
    }
    if (!candidates.empty()) {
      struct BlockSpan {
        uint64_t Start = 0;
        uint64_t End = 0;
        size_t Index = 0;
      };
      std::vector<BlockSpan> spans;
      spans.reserve(original.Blocks.size());
      for (size_t index = 0; index < original.Blocks.size(); ++index) {
        spans.push_back(
            {original.Blocks[index].Start, original.Blocks[index].End, index});
      }
      std::sort(spans.begin(), spans.end(),
                [](const BlockSpan &lhs, const BlockSpan &rhs) {
                  if (lhs.Start != rhs.Start) {
                    return lhs.Start < rhs.Start;
                  }
                  if (lhs.End != rhs.End) {
                    return lhs.End < rhs.End;
                  }
                  return lhs.Index < rhs.Index;
                });
      std::vector<uint64_t> maxEndPrefix(spans.size(), 0);
      for (size_t index = 0; index < spans.size(); ++index) {
        maxEndPrefix[index] =
            index == 0 ? spans[index].End
                       : std::max(maxEndPrefix[index - 1], spans[index].End);
      }
      struct CoveringBlock {
        size_t BlockIndex = 0;
        size_t Region = 0;
      };
      auto collectCoveringBlocks = [&](uint64_t address) {
        std::vector<CoveringBlock> covering;
        auto iterator = std::upper_bound(
            spans.begin(), spans.end(), address,
            [](uint64_t key, const BlockSpan &span) {
              return key < span.Start;
            });
        if (iterator == spans.begin()) {
          return covering;
        }
        size_t index = static_cast<size_t>(iterator - spans.begin() - 1);
        while (true) {
          if (maxEndPrefix[index] <= address) {
            break;
          }
          const BlockSpan &span = spans[index];
          if (span.Start <= address && address < span.End) {
            covering.push_back({span.Index, blockRegion[span.Index]});
          }
          if (index == 0) {
            break;
          }
          --index;
        }
        std::sort(covering.begin(), covering.end(),
                  [](const CoveringBlock &lhs, const CoveringBlock &rhs) {
                    if (lhs.BlockIndex != rhs.BlockIndex) {
                      return lhs.BlockIndex < rhs.BlockIndex;
                    }
                    return lhs.Region < rhs.Region;
                  });
        covering.erase(
            std::unique(covering.begin(), covering.end(),
                        [](const CoveringBlock &lhs,
                           const CoveringBlock &rhs) {
                          return lhs.BlockIndex == rhs.BlockIndex &&
                                 lhs.Region == rhs.Region;
                        }),
            covering.end());
        return covering;
      };
      auto collectCoveringRegions = [&](uint64_t address) {
        std::vector<size_t> regions;
        for (const CoveringBlock &block : collectCoveringBlocks(address)) {
          if (std::find(regions.begin(), regions.end(), block.Region) ==
              regions.end()) {
            regions.push_back(block.Region);
          }
        }
        std::sort(regions.begin(), regions.end());
        return regions;
      };
      auto hasSoleSuccessor = [](const std::vector<uint64_t> &successors,
                                 uint64_t target) {
        if (successors.empty()) {
          return false;
        }
        for (uint64_t successor : successors) {
          if (successor != target) {
            return false;
          }
        }
        return true;
      };
      auto sourceHasSoleSuccessor = [&](uint64_t sourceAddress,
                                        size_t sourceRegion, uint64_t target) {
        bool found = false;
        for (const CoveringBlock &block :
             collectCoveringBlocks(sourceAddress)) {
          if (block.Region != sourceRegion) {
            continue;
          }
          found = true;
          if (!hasSoleSuccessor(original.Blocks[block.BlockIndex].Successors,
                                target)) {
            return false;
          }
        }
        return found;
      };
      auto regionEntry = [&](size_t region) -> uint64_t {
        return region < candidates.size() ? candidates[region].Start
                                          : original.Entry;
      };
      bool changed = true;
      while (changed) {
        changed = false;
        std::vector<bool> conflict = externalConflict;
        auto noteEdge = [&](size_t sourceRegion, size_t targetRegion,
                            uint64_t target, bool sourceSoleSuccessor) {
          if (sourceRegion == targetRegion) {
            return;
          }
          if (sourceRegion == remainderRegion &&
              targetRegion < candidates.size() &&
              target == regionEntry(targetRegion) && sourceSoleSuccessor) {
            return;
          }
          if (sourceRegion < candidates.size()) {
            conflict[sourceRegion] = true;
          }
          if (targetRegion < candidates.size()) {
            conflict[targetRegion] = true;
          }
        };
        for (size_t index = 0; index < original.Blocks.size(); ++index) {
          const size_t sourceRegion = blockRegion[index];
          for (uint64_t successor : original.Blocks[index].Successors) {
            const bool sourceSole =
                hasSoleSuccessor(original.Blocks[index].Successors, successor);
            const std::vector<size_t> targetRegions =
                collectCoveringRegions(successor);
            for (size_t targetRegion : targetRegions) {
              noteEdge(sourceRegion, targetRegion, successor, sourceSole);
            }
          }
        }
        auto xrefIterator = flowXrefsBySource.find(original.Entry);
        if (xrefIterator != flowXrefsBySource.end()) {
          for (const FlowXrefRecord &xref : xrefIterator->second) {
            const std::vector<size_t> sourceRegions =
                collectCoveringRegions(xref.From);
            const std::vector<size_t> targetRegions =
                collectCoveringRegions(xref.To);
            for (size_t sourceRegion : sourceRegions) {
              const bool sourceSole =
                  sourceHasSoleSuccessor(xref.From, sourceRegion, xref.To);
              for (size_t targetRegion : targetRegions) {
                noteEdge(sourceRegion, targetRegion, xref.To, sourceSole);
              }
            }
          }
        }
        for (size_t index = 0; index < candidates.size(); ++index) {
          if (!peelAllowed[index] || !conflict[index]) {
            continue;
          }
          peelAllowed[index] = false;
          changed = true;
          for (size_t blockIndex = 0;
               blockIndex < original.Blocks.size(); ++blockIndex) {
            if (blockRegion[blockIndex] == index) {
              blockRegion[blockIndex] = remainderRegion;
            }
          }
        }
      }
    }

    std::vector<std::vector<NativeBasicBlock>> peeledBlocks(candidates.size());
    std::vector<NativeBasicBlock> remainingBlocks;
    for (size_t index = 0; index < original.Blocks.size(); ++index) {
      if (blockRegion[index] < candidates.size()) {
        peeledBlocks[blockRegion[index]].push_back(original.Blocks[index]);
      } else {
        remainingBlocks.push_back(original.Blocks[index]);
      }
    }

    bool hasEntryBlock = false;
    for (const NativeBasicBlock &block : remainingBlocks) {
      hasEntryBlock |= block.Start == original.Entry;
    }
    if (remainingBlocks.empty() || !hasEntryBlock) {
      continue;
    }

    std::vector<std::pair<uint64_t, uint64_t>> prunedEdges;
    sortAndPruneBlocks(remainingBlocks, &prunedEdges);
    NativeFunction remainder = original;
    remainder.Blocks = remainingBlocks;
    if (!recomputeRangeFromBlocks(remainder)) {
      continue;
    }

    std::vector<NativeFunction> peeled;
    bool valid = true;
    for (size_t index = 0; index < candidates.size(); ++index) {
      if (peeledBlocks[index].empty()) {
        continue;
      }
      std::vector<NativeBasicBlock> blocks = peeledBlocks[index];
      sortAndPruneBlocks(blocks, &prunedEdges);
      NativeFunction piece;
      piece.Entry = candidates[index].Start;
      piece.Blocks = std::move(blocks);
      piece.Source = kEhFrameTailSplitSource;
      auto seedIterator = state.functionSeeds().find(piece.Entry);
      if (seedIterator != state.functionSeeds().end()) {
        piece.Name = seedIterator->second.PrimaryName;
        piece.IsExternallyVisible = seedIterator->second.IsExternallyVisible;
      }
      if (!recomputeRangeFromBlocks(piece) ||
          !state.isExecutableAddress(piece.Entry)) {
        valid = false;
        break;
      }
      peeled.push_back(std::move(piece));
    }
    if (!valid || peeled.empty()) {
      continue;
    }

    state.removeFunction(original.Entry);
    if (!state.addFunction(remainder)) {
      // Remainder was pre-validated from the original blocks; restore the
      // original rather than lose code if adding it somehow still fails.
      state.addFunction(original);
      continue;
    }
    for (NativeFunction &piece : peeled) {
      state.addFunctionSeed(piece.Entry, piece.RangeEnd - piece.RangeStart,
                            piece.Name, kEhFrameTailSplitSource,
                            NativeFunctionConfidence::High);
      if (state.addFunction(piece)) {
        ++created;
      } else {
        state.addNote("eh-frame tail split could not add function at " +
                      hexAddress(piece.Entry));
      }
    }
    // Local successors pruned at the region boundary become flow xrefs so
    // the owner -> peeled-target tail jump and any cold-fragment back edge
    // are preserved after the blocks move to separate functions.
    std::sort(prunedEdges.begin(), prunedEdges.end());
    prunedEdges.erase(std::unique(prunedEdges.begin(), prunedEdges.end()),
                      prunedEdges.end());
    for (const auto &[from, to] : prunedEdges) {
      if (blockStarts.count(to) == 0) {
        continue;
      }
      NativeXref xref;
      xref.From = from;
      xref.To = to;
      xref.Kind = NativeXrefKind::Flow;
      xref.Source = "gtirb-ddisasm-flow";
      state.addXref(xref);
      const NativeFunction *sourceFunction =
          state.functionContaining(xref.From);
      const uint64_t sourceEntry =
          sourceFunction == nullptr ? 0 : sourceFunction->Entry;
      FlowXrefRecord record{xref.From, xref.To, sourceEntry};
      allFlowXrefs.push_back(record);
      flowXrefsBySource[sourceEntry].push_back(record);
    }
  }

  // Confirm already-independent GTIRB targets (see header comment).  This
  // phase needs the flow xrefs importCfgEdges creates, so the GTIRB import
  // runs splitGtirbFunctionsAtEhFrameFdes once after all modules' CFG edges
  // are attached.
  uint64_t confirmedCount = 0;
  std::map<uint64_t, EhFrameFdeInterval> intervalByStart;
  for (const EhFrameFdeInterval &interval : intervals) {
    intervalByStart.emplace(interval.Start, interval);
  }
  std::vector<uint64_t> confirmEntries;
  confirmEntries.reserve(state.functions().size());
  for (const auto &[entry, function] : state.functions()) {
    (void)function;
    confirmEntries.push_back(entry);
  }
  // Snapshot xrefs by value before the confirmation loop.  A candidate that
  // jumps back to the owner (entry or interior), or that is jumped into at a
  // non-entry block by another function, is a cold fragment of the same
  // function (GCC .text.unlikely), not an independent cross-FDE tail-call
  // target.
  struct RawXrefRecord {
    uint64_t From = 0;
    uint64_t To = 0;
    NativeXrefKind Kind = NativeXrefKind::Flow;
  };
  std::vector<RawXrefRecord> phase2Xrefs;
  phase2Xrefs.reserve(state.xrefs().size());
  for (const NativeXref &xref : state.xrefs()) {
    phase2Xrefs.push_back({xref.From, xref.To, xref.Kind});
  }
  std::map<uint64_t, std::vector<RawXrefRecord>> xrefsByTarget;
  for (const RawXrefRecord &xref : phase2Xrefs) {
    xrefsByTarget[xref.To].push_back(xref);
  }
  std::set<uint64_t> receivesExternalNonEntryFlow;
  std::map<uint64_t, std::set<uint64_t>> flowTargetsBySource;
  for (const RawXrefRecord &xref : phase2Xrefs) {
    if (xref.Kind != NativeXrefKind::Flow) {
      continue;
    }
    const NativeFunction *targetFunction =
        state.functionContaining(xref.To);
    if (targetFunction == nullptr) {
      targetFunction = state.functionAt(xref.To);
    }
    if (targetFunction == nullptr) {
      continue;
    }
    const NativeFunction *sourceFunction =
        state.functionContaining(xref.From);
    if (sourceFunction != nullptr &&
        sourceFunction->Entry == targetFunction->Entry) {
      continue;
    }
    if (xref.To != targetFunction->Entry) {
      receivesExternalNonEntryFlow.insert(targetFunction->Entry);
    }
    if (sourceFunction != nullptr) {
      flowTargetsBySource[sourceFunction->Entry].insert(
          targetFunction->Entry);
    }
  }
  for (uint64_t entry : confirmEntries) {
    const NativeFunction *current = state.functionAt(entry);
    if (current == nullptr || current->Source != "gtirb-ddisasm" ||
        current->Blocks.empty() || isNativeRuntimeFunction(state, *current)) {
      continue;
    }
    auto targetIntervalIterator = intervalByStart.find(entry);
    if (targetIntervalIterator == intervalByStart.end()) {
      continue;
    }
    const EhFrameFdeInterval targetInterval = targetIntervalIterator->second;
    const NativeFunction originalTarget = *current;

    bool hasEntryBlock = false;
    for (const NativeBasicBlock &block : originalTarget.Blocks) {
      hasEntryBlock |= block.Start == originalTarget.Entry;
    }
    if (!hasEntryBlock) {
      continue;
    }

    // Mirror the foldable shape: no call xref may reach the target, and all
    // flow xrefs must come from one owner, from that owner's block starts
    // with no local successors.  Data/string xrefs do not block folding in
    // the normalizer, so they do not block confirmation either.
    std::set<uint64_t> ownerEntries;
    bool hasFlowXref = false;
    bool foldableShape = true;
    const std::vector<RawXrefRecord> emptyXrefs;
    auto incomingIterator = xrefsByTarget.find(entry);
    const std::vector<RawXrefRecord> &incomingXrefs =
        incomingIterator == xrefsByTarget.end() ? emptyXrefs
                                                : incomingIterator->second;
    for (const RawXrefRecord &xref : incomingXrefs) {
      if (xref.Kind == NativeXrefKind::Call) {
        foldableShape = false;
        break;
      }
      if (xref.Kind != NativeXrefKind::Flow) {
        continue;
      }
      hasFlowXref = true;
      const NativeFunction *owner = state.functionContaining(xref.From);
      if (owner == nullptr || owner->Entry == entry) {
        foldableShape = false;
        break;
      }
      ownerEntries.insert(owner->Entry);
      bool sourceBlockIsTailBlock = false;
      for (const NativeBasicBlock &block : owner->Blocks) {
        sourceBlockIsTailBlock |=
            block.Start == xref.From && block.Successors.empty();
      }
      if (!sourceBlockIsTailBlock) {
        foldableShape = false;
        break;
      }
    }
    if (!foldableShape || !hasFlowXref || ownerEntries.size() != 1) {
      continue;
    }

    const uint64_t ownerEntry = *ownerEntries.begin();
    if (receivesExternalNonEntryFlow.count(entry) != 0) {
      continue;
    }
    auto sourceFlowTargets = flowTargetsBySource.find(entry);
    if (sourceFlowTargets != flowTargetsBySource.end() &&
        sourceFlowTargets->second.count(ownerEntry) != 0) {
      continue;
    }
    const NativeFunction *ownerCurrent = state.functionAt(ownerEntry);
    if (ownerCurrent == nullptr ||
        ownerCurrent->Source != "gtirb-ddisasm" ||
        ownerCurrent->Blocks.empty()) {
      continue;
    }
    const NativeFunction originalOwner = *ownerCurrent;

    // Both entries must lie in their own distinct, disjoint FDE intervals.
    const EhFrameFdeInterval *ownerInterval = nullptr;
    for (const EhFrameFdeInterval &interval : intervals) {
      if (ownerEntry >= interval.Start && ownerEntry < interval.End) {
        ownerInterval = &interval;
        break;
      }
    }
    if (ownerInterval == nullptr ||
        ownerInterval->Start == targetInterval.Start ||
        (ownerInterval->Start < targetInterval.End &&
         targetInterval.Start < ownerInterval->End) ||
        (ownerEntry >= targetInterval.Start &&
         ownerEntry < targetInterval.End) ||
        (entry >= ownerInterval->Start && entry < ownerInterval->End)) {
      continue;
    }

    // Neither function may already own blocks starting inside the other's
    // FDE interval; that is the merged layout handled by the peel above.
    bool ownerContainsTargetBlock = false;
    for (const NativeBasicBlock &block : originalOwner.Blocks) {
      ownerContainsTargetBlock |=
          block.Start >= targetInterval.Start &&
          block.Start < targetInterval.End;
    }
    bool targetContainsOwnerBlock = false;
    for (const NativeBasicBlock &block : originalTarget.Blocks) {
      targetContainsOwnerBlock |=
          block.Start >= ownerInterval->Start &&
          block.Start < ownerInterval->End;
    }
    if (ownerContainsTargetBlock || targetContainsOwnerBlock) {
      continue;
    }

    NativeFunction confirmed = originalTarget;
    confirmed.Source = kEhFrameTailSplitSource;
    state.removeFunction(entry);
    if (!state.addFunction(confirmed)) {
      state.addFunction(originalTarget);
      continue;
    }
    // Size the seed by the FDE interval so this does not fight the recorded
    // eh-frame range (the GTIRB function range can extend past it with
    // trailing padding blocks, as O2/dir 0xf600 does up to 0xf780).
    state.addFunctionSeed(entry, targetInterval.End - targetInterval.Start,
                          confirmed.Name, kEhFrameTailSplitSource,
                          NativeFunctionConfidence::High);
    ++confirmedCount;
  }
  return {created, confirmedCount};
}

class EhFrameFdeTailSplitAnalyzer final : public NativeAnalyzer {
public:
  std::string name() const override { return "EhFrameFdeTailSplitAnalyzer"; }
  // Runs immediately after GtirbFunctionFactsAnalyzer (55) and before Sleigh
  // seed decode (60), so split-off entries are decoded as their own functions
  // and CFG successors are attached per split function.
  int priority() const override { return 56; }

  void run(NativeProgramState &state, NativeAnalysisManager &) override {
    (void)splitGtirbFunctionsAtEhFrameFdes(state);
  }
};

} // namespace

class GtirbFunctionFactsAnalyzer final : public NativeAnalyzer {
public:
  explicit GtirbFunctionFactsAnalyzer(NativeGtirbDecodeOptions options)
      : Options(std::move(options)) {}

  std::string name() const override { return "GtirbFunctionFactsAnalyzer"; }
  int priority() const override { return 55; }

  void run(NativeProgramState &state, NativeAnalysisManager &) override {
#if NOTDEC_BIN2LLVM_ENABLE_GTIRB
    auto importGtirb = [&](const std::filesystem::path &gtirbPath,
                           const char *source) -> bool {
      std::ifstream input(gtirbPath, std::ios::binary);
      if (!input) {
        state.addNote(std::string("gtirb frontend could not open ") + source +
                      ": " + gtirbPath.string());
        return false;
      }

      gtirb::Context context;
      gtirb_pprint::registerAuxDataTypes();
      gtirb::ErrorOr<gtirb::IR *> loaded = gtirb::IR::load(context, input);
      if (!loaded) {
        state.addNote(std::string("gtirb frontend load failed from ") + source +
                      ": " + loaded.getError().message());
        return false;
      }

      uint64_t functionCount = 0;
      uint64_t blockCount = 0;
      uint64_t edgeCount = 0;
      // Import every module's functions and cfg edges first, then run the
      // eh-frame FDE split.  The merged-peel and confirmation guards need
      // the block successors and flow xrefs importCfgEdges attaches; running
      // the split before CFG import would make those guards no-ops.
      for (gtirb::Module &module : (*loaded)->modules()) {
        importFunctions(state, context, module, Options.RuntimeFilter,
                        functionCount, blockCount);
      }
      for (gtirb::Module &module : (*loaded)->modules()) {
        importCfgEdges(state, module, edgeCount);
      }
      const EhFrameTailSplitResult split =
          splitGtirbFunctionsAtEhFrameFdes(state);
      functionCount += split.Created;
      const uint64_t splitCount = split.total();
      uint64_t fallbackCount = importSeedRanges(state, Options.RuntimeFilter);
      state.setControlFlowAuthority(NativeControlFlowAuthority::Gtirb);
      state.addNote("gtirb frontend imported from " + std::string(source) +
                    ": " + std::to_string(functionCount) + " functions, " +
                    std::to_string(blockCount) + " blocks, " +
                    std::to_string(edgeCount) + " cfg edges, " +
                    std::to_string(fallbackCount) +
                    " seed-range fallbacks, " + std::to_string(splitCount) +
                    " eh-frame tail splits");
      return true;
    };

    std::optional<std::filesystem::path> gtirbPath = resolveGtirbPath(state);
    if (!gtirbPath) {
      return;
    }
    (void)importGtirb(*gtirbPath, "gtirb");
#else
    (void)state;
    state.addNote("gtirb frontend unavailable: rebuild with GTIRB");
#endif
  }

private:
  NativeGtirbDecodeOptions Options;

  static std::string shellQuote(const std::string &text) {
    std::string quoted = "'";
    for (char ch : text) {
      if (ch == '\'') {
        quoted += "'\\''";
      } else {
        quoted += ch;
      }
    }
    quoted += "'";
    return quoted;
  }

  std::optional<std::filesystem::path>
  resolveGtirbPath(NativeProgramState &state) const {
    if (!Options.GtirbPath.empty()) {
      return std::filesystem::path(Options.GtirbPath);
    }
    if (!Options.GenerateIfMissing || Options.ElfPath.empty()) {
      state.addNote("gtirb frontend skipped: no .gtirb path");
      return std::nullopt;
    }

    std::filesystem::path output =
        std::filesystem::temp_directory_path() /
        ("notdec-" +
         std::to_string(std::hash<std::string>{}(Options.ElfPath)) +
         ".gtirb");
    std::string command = shellQuote(Options.DdisasmPath) + " " +
                          shellQuote(Options.ElfPath) + " --ir " +
                          shellQuote(output.string()) + " >/dev/null 2>/dev/null";
    int exitCode = std::system(command.c_str());
    if (exitCode == 0 && std::filesystem::exists(output)) {
      return output;
    }

    std::filesystem::path fallback =
        std::filesystem::temp_directory_path() /
        ("notdec-" +
         std::to_string(std::hash<std::string>{}(Options.ElfPath)) +
         "-no-analysis.gtirb");
    command = shellQuote(Options.DdisasmPath) + " --no-analysis " +
              shellQuote(Options.ElfPath) + " --ir " +
              shellQuote(fallback.string()) + " >/dev/null 2>/dev/null";
    exitCode = std::system(command.c_str());
    if (exitCode == 0 && std::filesystem::exists(fallback)) {
      state.addNote("gtirb frontend ddisasm fell back to no-analysis for: " +
                    Options.ElfPath);
      return fallback;
    }

    state.addNote("gtirb frontend ddisasm failed for: " + Options.ElfPath);
    return std::nullopt;
  }

#if NOTDEC_BIN2LLVM_ENABLE_GTIRB
  static const gtirb::CodeBlock *codeBlockByUuid(const gtirb::Context &context,
                                                 const gtirb::UUID &uuid) {
    const gtirb::Node *node = gtirb::Node::getByUUID(context, uuid);
    if (node == nullptr || !gtirb::CodeBlock::classof(node)) {
      return nullptr;
    }
    return static_cast<const gtirb::CodeBlock *>(node);
  }

  static uint64_t codeBlockAddress(const gtirb::CodeBlock &block) {
    return static_cast<uint64_t>(*block.getAddress());
  }

  static std::string functionNameFor(const gtirb::Context &context,
                                     const gtirb::Module &module,
                                     const gtirb::UUID &functionUuid) {
    const auto *functionNames =
        module.getAuxData<gtirb::schema::FunctionNames>();
    if (functionNames == nullptr) {
      return "";
    }
    auto iterator = functionNames->find(functionUuid);
    if (iterator == functionNames->end()) {
      return "";
    }
    const gtirb::Node *node = gtirb::Node::getByUUID(context, iterator->second);
    if (node == nullptr || !gtirb::Symbol::classof(node)) {
      return "";
    }
    return static_cast<const gtirb::Symbol *>(node)->getName();
  }

  static void importFunctions(NativeProgramState &state,
                              const gtirb::Context &context,
                              const gtirb::Module &module,
                              const NativeRuntimeFilterOptions &runtimeFilter,
                              uint64_t &functionCount, uint64_t &blockCount) {
    const auto *functionEntries =
        module.getAuxData<gtirb::schema::FunctionEntries>();
    const auto *functionBlocks =
        module.getAuxData<gtirb::schema::FunctionBlocks>();
    if (functionEntries == nullptr || functionBlocks == nullptr) {
      state.addNote("gtirb frontend missing function auxdata");
      return;
    }

    // FunctionEntries is std::map<UUID, ...>: its iteration order is the
    // random UUID order ddisasm assigns, not address order.  Collect first and
    // sort by entry address before adding seeds/functions, otherwise the
    // discovery worklist (and any first-seed-wins range decision) changes from
    // run to run even for the same binary.
    struct CollectedFunction {
      NativeFunction Function;
      size_t RawBlockCount = 0;
    };
    std::vector<CollectedFunction> collected;
    for (const auto &[functionUuid, entryUuids] : *functionEntries) {
      if (entryUuids.empty()) {
        continue;
      }
      auto blocksIterator = functionBlocks->find(functionUuid);
      if (blocksIterator == functionBlocks->end()) {
        continue;
      }

      std::vector<NativeBasicBlock> blocks;
      uint64_t rangeStart = std::numeric_limits<uint64_t>::max();
      uint64_t rangeEnd = 0;
      for (const gtirb::UUID &blockUuid : blocksIterator->second) {
        const gtirb::CodeBlock *block = codeBlockByUuid(context, blockUuid);
        if (block == nullptr || !block->getAddress() || block->getSize() == 0) {
          continue;
        }
        uint64_t start = codeBlockAddress(*block);
        uint64_t end = start + block->getSize();
        if (!state.isExecutableAddress(start)) {
          continue;
        }
        NativeBasicBlock nativeBlock;
        nativeBlock.Start = start;
        nativeBlock.End = end;
        blocks.push_back(std::move(nativeBlock));
        rangeStart = std::min(rangeStart, start);
        rangeEnd = std::max(rangeEnd, end);
      }
      if (blocks.empty()) {
        continue;
      }

      uint64_t entryAddress = 0;
      for (const gtirb::UUID &entryUuid : entryUuids) {
        const gtirb::CodeBlock *entryBlock =
            codeBlockByUuid(context, entryUuid);
        if (entryBlock != nullptr && entryBlock->getAddress()) {
          entryAddress = codeBlockAddress(*entryBlock);
          break;
        }
      }
      if (entryAddress == 0) {
        continue;
      }

      std::sort(blocks.begin(), blocks.end(),
                [](const NativeBasicBlock &lhs,
                   const NativeBasicBlock &rhs) { return lhs.Start < rhs.Start; });
      std::string name = functionNameFor(context, module, functionUuid);
      if (runtimeFilter.SkipRuntimeFunctions &&
          (isNativeRuntimeFunctionName(name) ||
           isNativeRuntimeAddress(state, entryAddress))) {
        continue;
      }
      NativeFunction function;
      function.Entry = entryAddress;
      function.RangeStart = rangeStart;
      function.RangeEnd = rangeEnd;
      function.Name = std::move(name);
      function.Blocks = std::move(blocks);
      function.Source = "gtirb-ddisasm";
      collected.push_back(
          CollectedFunction{std::move(function), blocksIterator->second.size()});
    }

    std::sort(collected.begin(), collected.end(),
              [](const CollectedFunction &lhs, const CollectedFunction &rhs) {
                if (lhs.Function.Entry != rhs.Function.Entry) {
                  return lhs.Function.Entry < rhs.Function.Entry;
                }
                if (lhs.Function.RangeStart != rhs.Function.RangeStart) {
                  return lhs.Function.RangeStart < rhs.Function.RangeStart;
                }
                if (lhs.Function.RangeEnd != rhs.Function.RangeEnd) {
                  return lhs.Function.RangeEnd < rhs.Function.RangeEnd;
                }
                if (lhs.Function.Name != rhs.Function.Name) {
                  return lhs.Function.Name < rhs.Function.Name;
                }
                return lhs.Function.Blocks.size() < rhs.Function.Blocks.size();
              });

    for (CollectedFunction &item : collected) {
      NativeFunction &function = item.Function;
      state.addFunctionSeed(function.Entry,
                            function.RangeEnd - function.RangeStart,
                            function.Name, "gtirb-ddisasm",
                            NativeFunctionConfidence::High);
      if (state.addFunction(std::move(function))) {
        ++functionCount;
        blockCount += item.RawBlockCount;
      }
    }
  }

  static void importCfgEdges(NativeProgramState &state,
                             const gtirb::Module &module,
                             uint64_t &edgeCount) {
    const gtirb::CFG &cfg = module.getIR()->getCFG();
    std::map<uint64_t, const gtirb::CodeBlock *> codeBlocksByAddress;
    for (const gtirb::CodeBlock &block : module.code_blocks()) {
      if (!block.getAddress()) {
        continue;
      }
      uint64_t address = static_cast<uint64_t>(*block.getAddress());
      auto [iterator, inserted] = codeBlocksByAddress.emplace(address, &block);
      if (!inserted && block.getSize() > iterator->second->getSize()) {
        // Duplicate code blocks at one address exist for overlapping thunks.
        // module.code_blocks() order is GTIRB/UUID order; pick the larger block
        // explicitly so the CFG import does not depend on it.
        iterator->second = &block;
      }
    }

    for (const auto &[entry, function] : state.functions()) {
      (void)entry;
      std::set<uint64_t> blockStarts;
      for (const NativeBasicBlock &block : function.Blocks) {
        blockStarts.insert(block.Start);
      }
      // 原来的 functionContains 是线性扫本函数所有块；下面把它换成"按各块覆盖的
      // 地址区间查 code block"（见 GTIRB 补边那段），这里不再需要。
      auto addFlowXref = [&](uint64_t source, uint64_t target) {
        NativeXref xref;
        xref.From = source;
        xref.To = target;
        xref.Kind = NativeXrefKind::Flow;
        xref.Source = "gtirb-ddisasm-flow";
        state.addXref(std::move(xref));
      };
      auto addCallXref = [&](uint64_t source, uint64_t target) {
        NativeXref xref;
        xref.From = source;
        xref.To = target;
        xref.Kind = NativeXrefKind::Call;
        xref.Source = "gtirb-ddisasm-call";
        state.addXref(std::move(xref));
      };
      auto importBlockEdges = [&](uint64_t source,
                                  const gtirb::CodeBlock &gtirbBlock,
                                  bool attachSuccessors) {
        std::vector<uint64_t> successors;
        for (auto [successorNode, label] :
             gtirb::cfgSuccessors(cfg, &gtirbBlock)) {
          if (!label || !gtirb::CodeBlock::classof(successorNode)) {
            continue;
          }
          const auto &[conditional, direct, type] = *label;
          (void)conditional;
          (void)direct;
          const gtirb::CodeBlock *successor =
              static_cast<const gtirb::CodeBlock *>(successorNode);
          if (!successor->getAddress()) {
            continue;
          }
          uint64_t target = static_cast<uint64_t>(*successor->getAddress());
          if (type == gtirb::EdgeType::Branch ||
              type == gtirb::EdgeType::Fallthrough) {
            bool localTarget = blockStarts.count(target) != 0;
            if (attachSuccessors && localTarget) {
              successors.push_back(target);
            } else {
              addFlowXref(source, target);
            }
            ++edgeCount;
          } else if (type == gtirb::EdgeType::Call) {
            addCallXref(source, target);
          }
        }
        if (attachSuccessors) {
          std::sort(successors.begin(), successors.end());
          successors.erase(std::unique(successors.begin(), successors.end()),
                           successors.end());
          state.addBasicBlockSuccessors(function.Entry, source, successors);
        }
      };

      for (const NativeBasicBlock &block : function.Blocks) {
        auto gtirbBlock = codeBlocksByAddress.find(block.Start);
        if (gtirbBlock == codeBlocksByAddress.end()) {
          continue;
        }
        importBlockEdges(block.Start, *gtirbBlock->second,
                         /*attachSuccessors=*/true);
      }

      // GTIRB CFG can contain code-block boundaries that FunctionBlocks did not
      // list for this function.  Keep those edges as flow xrefs so the normalizer
      // can split the containing NativeBasicBlock before lowering.
      //
      // 只查本函数各块覆盖的地址区间，而不是"对每个函数扫全模块 code block 再线性
      // 判断是否落在函数里"：后者是 函数数 × 模块块数（wolfssl 上 importCfgEdges
      // 占到全程序 14.6% 采样、其中 std::set<uint64_t>::count 一项就 12%）。
      // 判定集合不变（落在某个块内、且不是块的起点），顺序仍按地址。
      std::vector<std::pair<uint64_t, const gtirb::CodeBlock *>> strayBlocks;
      for (const NativeBasicBlock &block : function.Blocks) {
        auto it = codeBlocksByAddress.lower_bound(block.Start);
        for (; it != codeBlocksByAddress.end() && it->first < block.End; ++it) {
          if (blockStarts.count(it->first) != 0) {
            continue;
          }
          strayBlocks.emplace_back(it->first, it->second);
        }
      }
      std::sort(strayBlocks.begin(), strayBlocks.end(),
                [](const auto &lhs, const auto &rhs) {
                  return lhs.first < rhs.first;
                });
      strayBlocks.erase(
          std::unique(strayBlocks.begin(), strayBlocks.end(),
                      [](const auto &lhs, const auto &rhs) {
                        return lhs.first == rhs.first;
                      }),
          strayBlocks.end());
      for (const auto &[address, gtirbBlock] : strayBlocks) {
        importBlockEdges(address, *gtirbBlock, /*attachSuccessors=*/false);
      }
    }
  }

  static uint64_t
  importSeedRanges(NativeProgramState &state,
                   const NativeRuntimeFilterOptions &runtimeFilter) {
    uint64_t imported = 0;
    for (const auto &[entry, seed] : state.functionSeeds()) {
      if (state.functionAt(entry) != nullptr ||
          seed.Confidence != NativeFunctionConfidence::High ||
          seed.RangeStart == 0 || seed.RangeEnd <= seed.RangeStart ||
          !state.isExecutableAddress(entry) ||
          !executableRangeContains(state, seed.RangeStart, seed.RangeEnd)) {
        continue;
      }
      if (runtimeFilter.SkipRuntimeFunctions &&
          isNativeRuntimeSeed(state, seed)) {
        continue;
      }

      NativeBasicBlock block;
      block.Start = seed.RangeStart;
      block.End = seed.RangeEnd;

      NativeFunction function;
      function.Entry = entry;
      function.RangeStart = seed.RangeStart;
      function.RangeEnd = seed.RangeEnd;
      function.Name = seed.PrimaryName;
      function.Blocks.push_back(std::move(block));
      function.Source = "gtirb-seed-range-fallback";
      function.IsExternallyVisible = seed.IsExternallyVisible;
      if (state.addFunction(std::move(function))) {
        ++imported;
      }
    }
    return imported;
  }
#endif
};

std::unique_ptr<NativeAnalyzer> createGtirbFunctionFactsAnalyzer(
    NativeGtirbDecodeOptions options) {
  return std::make_unique<GtirbFunctionFactsAnalyzer>(std::move(options));
}

std::unique_ptr<NativeAnalyzer> createEhFrameFdeTailSplitAnalyzer() {
  return std::make_unique<EhFrameFdeTailSplitAnalyzer>();
}

} // namespace notdec::bin2llvm
