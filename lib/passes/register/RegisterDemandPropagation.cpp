#include "RegisterDemandInternal.h"

#include <type_traits>

namespace notdec::bin2llvm {

using namespace demand_detail;

namespace demand_detail {

bool hasPinnedParams(const NativeRegisterDemandOptions &Options,
                     llvm::StringRef Name) {
  auto PinIt = Options.PinnedSignatures.find(Name.str());
  return PinIt != Options.PinnedSignatures.end() &&
         PinIt->second.Params.has_value();
}

bool hasPinnedReturns(const NativeRegisterDemandOptions &Options,
                      llvm::StringRef Name) {
  auto PinIt = Options.PinnedSignatures.find(Name.str());
  return PinIt != Options.PinnedSignatures.end() &&
         PinIt->second.Returns.has_value();
}

} // namespace demand_detail

namespace {

// 把 zext / 无截断 shl(常量移位) / or / 零常量拼装出的整数表达式拆成
// 叶子位段。要求位段非空、不超过 4 段、两两不交，且每段都落在
// [baseOffset, baseOffset+totalWidth) 的相对区间内（递归中以绝对偏移计）。
template <typename Piece>
bool decomposeBitAssemblyImpl(llvm::Value *v, unsigned baseOffset,
                              unsigned totalWidth,
                              llvm::SmallVectorImpl<Piece> &pieces) {
  pieces.clear();
  if (v == nullptr || totalWidth == 0) {
    return false;
  }
  std::function<bool(llvm::Value *, unsigned, unsigned)> rec =
      [&](llvm::Value *value, unsigned offset, unsigned depth) -> bool {
    if (value == nullptr || depth > 16 || pieces.size() > 4) {
      return false;
    }
    if (auto *constant = llvm::dyn_cast<llvm::ConstantInt>(value)) {
      if (constant->isZero()) {
        return true;
      }
      unsigned width = valueBitWidth(value);
      if (width == 0 || offset + width > totalWidth) {
        return false;
      }
      pieces.push_back(Piece{value, offset, width});
      return true;
    }
    if (auto *zext = llvm::dyn_cast<llvm::ZExtInst>(value)) {
      return rec(zext->getOperand(0), offset, depth + 1);
    }
    if (auto *trunc = llvm::dyn_cast<llvm::TruncInst>(value)) {
      llvm::Value *src = trunc->getOperand(0);
      unsigned width = valueBitWidth(trunc);
      if (src == nullptr || width == 0 || offset + width > totalWidth ||
          llvm::isa<llvm::ConstantInt>(src)) {
        return false;
      }
      pieces.push_back(Piece{src, offset, width});
      return true;
    }
    if (auto *inst = llvm::dyn_cast<llvm::Instruction>(value)) {
      if (inst->getOpcode() == llvm::Instruction::Shl) {
        auto *shiftConst =
            llvm::dyn_cast<llvm::ConstantInt>(inst->getOperand(1));
        if (shiftConst == nullptr) {
          return false;
        }
        uint64_t amount64 = shiftConst->getLimitedValue();
        if (amount64 > totalWidth) {
          return false;
        }
        unsigned shift = static_cast<unsigned>(amount64);
        llvm::Value *lhs = inst->getOperand(0);
        unsigned effectiveWidth = valueBitWidth(lhs);
        if (auto *lhsZExt = llvm::dyn_cast<llvm::ZExtInst>(lhs)) {
          effectiveWidth = valueBitWidth(lhsZExt->getOperand(0));
        }
        if (effectiveWidth == 0 ||
            offset + shift + effectiveWidth > totalWidth) {
          return false;
        }
        // 无截断：有效位必须落在 shl 结果宽度内（lhs 为 zext 时按其
        // 源操作数宽度计），且落在 [0, totalWidth) 内。非 zext 的 lhs
        // 结果宽度等于 lhs 宽度，故只接受 shift==0 的平凡情形。
        if (shift + effectiveWidth > valueBitWidth(value)) {
          return false;
        }
        return rec(lhs, offset + shift, depth + 1);
      }
      if (inst->getOpcode() == llvm::Instruction::Or) {
        return rec(inst->getOperand(0), offset, depth + 1) &&
               rec(inst->getOperand(1), offset, depth + 1);
      }
    }
    unsigned width = valueBitWidth(value);
    if (width == 0 || offset + width > totalWidth) {
      return false;
    }
    pieces.push_back(Piece{value, offset, width});
    return true;
  };
  if (!rec(v, baseOffset, 0) || pieces.empty() || pieces.size() > 4) {
    pieces.clear();
    return false;
  }
  llvm::SmallVector<Piece, 4> sorted(pieces.begin(), pieces.end());
  std::sort(sorted.begin(), sorted.end(),
            [](const Piece &a, const Piece &b) {
              return a.BitOffset < b.BitOffset;
            });
  for (unsigned i = 1; i < sorted.size(); ++i) {
    if (sorted[i].BitOffset <
        sorted[i - 1].BitOffset + sorted[i - 1].BitWidth) {
      pieces.clear();
      return false;
    }
  }
  return true;
}

llvm::Value *guardPieceIncomingValueImpl(llvm::PHINode *piecePhi,
                                         llvm::PHINode *phi, unsigned index) {
  if (piecePhi == phi) {
    return phi->getIncomingValue(index);
  }
  if (piecePhi->getNumIncomingValues() == phi->getNumIncomingValues()) {
    bool same = true;
    for (unsigned i = 0; i < phi->getNumIncomingValues(); ++i) {
      if (piecePhi->getIncomingBlock(i) != phi->getIncomingBlock(i)) {
        same = false;
        break;
      }
    }
    if (same) {
      return piecePhi->getIncomingValue(index);
    }
  }
  return piecePhi->getIncomingValueForBlock(phi->getIncomingBlock(index));
}

// 在 predBB -> phiBlock 边上证明 v 恒等于某个常量：predBB 终结符的
// icmp eq/ne 蕴含 v == K，或 switch 的唯一 case K 命中 phiBlock。
std::optional<llvm::APInt>
provenConstantOnPhiEdgeImpl(llvm::Value *v, llvm::BasicBlock *predBB,
                            llvm::BasicBlock *phiBlock) {
  if (v == nullptr || predBB == nullptr ||
      predBB->getTerminator() == nullptr) {
    return std::nullopt;
  }
  unsigned width = valueBitWidth(v);
  if (width == 0) {
    return std::nullopt;
  }
  llvm::Instruction *term = predBB->getTerminator();
  if (auto *branch = llvm::dyn_cast<llvm::BranchInst>(term)) {
    if (!branch->isConditional() ||
        branch->getSuccessor(0) == branch->getSuccessor(1)) {
      return std::nullopt;
    }
    unsigned succIdx = 0;
    if (branch->getSuccessor(0) == phiBlock) {
      succIdx = 0;
    } else if (branch->getSuccessor(1) == phiBlock) {
      succIdx = 1;
    } else {
      return std::nullopt;
    }
    auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(branch->getCondition());
    if (cmp == nullptr ||
        (cmp->getPredicate() != llvm::ICmpInst::ICMP_EQ &&
         cmp->getPredicate() != llvm::ICmpInst::ICMP_NE)) {
      return std::nullopt;
    }
    llvm::ConstantInt *constant = nullptr;
    llvm::Value *expr = nullptr;
    if (auto *c0 = llvm::dyn_cast<llvm::ConstantInt>(cmp->getOperand(0))) {
      constant = c0;
      expr = cmp->getOperand(1);
    } else if (auto *c1 =
                   llvm::dyn_cast<llvm::ConstantInt>(cmp->getOperand(1))) {
      constant = c1;
      expr = cmp->getOperand(0);
    } else {
      return std::nullopt;
    }
    if (expr != v) {
      return std::nullopt;
    }
    bool isEq = (cmp->getPredicate() == llvm::ICmpInst::ICMP_EQ) ==
                (succIdx == 0);
    if (!isEq) {
      return std::nullopt;
    }
    return constant->getValue().zextOrTrunc(width);
  }
  if (auto *switchInst = llvm::dyn_cast<llvm::SwitchInst>(term)) {
    if (switchInst->getCondition() != v ||
        phiBlock == switchInst->getDefaultDest()) {
      return std::nullopt;
    }
    std::optional<llvm::APInt> found;
    unsigned hits = 0;
    for (auto caseHandle : switchInst->cases()) {
      if (caseHandle.getCaseSuccessor() == phiBlock) {
        ++hits;
        found = caseHandle.getCaseValue()->getValue();
      }
    }
    if (hits != 1 || !found.has_value()) {
      return std::nullopt;
    }
    return found->zextOrTrunc(width);
  }
  return std::nullopt;
}

// 纯只读单边矛盾判定：phi 的第 incomingIdx 条入边是否与 guard 矛盾。
// 保留方式 A（逐 piece 常量/边证明）与方式 B（前驱整式位拼装）全部逻辑。
template <typename Guard>
bool phiIncomingContradictsGuard(llvm::PHINode *phi, unsigned incomingIdx,
                                 const Guard &guard) {
  if (phi == nullptr || incomingIdx >= phi->getNumIncomingValues()) {
    return false;
  }
  using PiecesType = std::remove_cv_t<
      std::remove_reference_t<decltype(guard.Pieces)>>;
  using Piece = typename PiecesType::value_type;
  llvm::BasicBlock *phiBlock = phi->getParent();
  llvm::BasicBlock *predBB = phi->getIncomingBlock(incomingIdx);
  // 方式 A：逐 piece 求值（常量入边，或前驱终结符蕴含的常量）。
  {
    bool allKnown = !guard.Pieces.empty();
    llvm::APInt assembled(guard.Width, 0);
    for (const Piece &piece : guard.Pieces) {
      auto *piecePhi = llvm::cast<llvm::PHINode>(piece.Val);
      llvm::Value *pieceIncoming =
          guardPieceIncomingValueImpl(piecePhi, phi, incomingIdx);
      std::optional<llvm::APInt> known;
      if (auto *constant = llvm::dyn_cast<llvm::ConstantInt>(pieceIncoming)) {
        known = constant->getValue().zextOrTrunc(piece.BitWidth);
      } else if (std::optional<llvm::APInt> proven =
                     provenConstantOnPhiEdgeImpl(pieceIncoming, predBB,
                                                 phiBlock)) {
        known = proven->zextOrTrunc(piece.BitWidth);
      }
      if (!known.has_value()) {
        allKnown = false;
        break;
      }
      assembled |= known->zextOrTrunc(guard.Width).shl(piece.BitOffset);
    }
    if (allKnown &&
        ((guard.IsEq && assembled != guard.Const) ||
         (!guard.IsEq && assembled == guard.Const))) {
      return true;
    }
  }
  // 方式 B：前驱终结符的整式位拼装与本边 piece 入边完全一致时比较。
  if (predBB != nullptr && predBB->getTerminator() != nullptr) {
    if (auto *branch =
            llvm::dyn_cast<llvm::BranchInst>(predBB->getTerminator())) {
      if (branch->isConditional() &&
          branch->getSuccessor(0) != branch->getSuccessor(1)) {
        unsigned succIdx = 0;
        bool onEdge = false;
        if (branch->getSuccessor(0) == phiBlock) {
          succIdx = 0;
          onEdge = true;
        } else if (branch->getSuccessor(1) == phiBlock) {
          succIdx = 1;
          onEdge = true;
        }
        auto *cmp =
            onEdge ? llvm::dyn_cast<llvm::ICmpInst>(branch->getCondition())
                   : nullptr;
        if (cmp != nullptr &&
            (cmp->getPredicate() == llvm::ICmpInst::ICMP_EQ ||
             cmp->getPredicate() == llvm::ICmpInst::ICMP_NE)) {
          llvm::ConstantInt *constant = nullptr;
          llvm::Value *predExpr = nullptr;
          if (auto *c0 =
                  llvm::dyn_cast<llvm::ConstantInt>(cmp->getOperand(0))) {
            constant = c0;
            predExpr = cmp->getOperand(1);
          } else if (auto *c1 = llvm::dyn_cast<llvm::ConstantInt>(
                         cmp->getOperand(1))) {
            constant = c1;
            predExpr = cmp->getOperand(0);
          }
          if (constant != nullptr && predExpr != nullptr &&
              valueBitWidth(predExpr) == guard.Width) {
            llvm::SmallVector<Piece, 4> predPieces;
            if (decomposeBitAssemblyImpl(predExpr, 0, guard.Width,
                                         predPieces)) {
              llvm::SmallVector<Piece, 4> edgePieces;
              bool possible = true;
              for (const Piece &piece : guard.Pieces) {
                auto *piecePhi = llvm::cast<llvm::PHINode>(piece.Val);
                llvm::Value *pieceIncoming =
                    guardPieceIncomingValueImpl(piecePhi, phi, incomingIdx);
                if (auto *constantIncoming =
                        llvm::dyn_cast<llvm::ConstantInt>(pieceIncoming)) {
                  if (!constantIncoming->isZero()) {
                    possible = false;
                    break;
                  }
                  continue;
                }
                edgePieces.push_back(
                    Piece{pieceIncoming, piece.BitOffset, piece.BitWidth});
              }
              if (possible && edgePieces.size() == predPieces.size()) {
                auto lessPiece = [](const Piece &a, const Piece &b) {
                  if (a.BitOffset != b.BitOffset) {
                    return a.BitOffset < b.BitOffset;
                  }
                  if (a.BitWidth != b.BitWidth) {
                    return a.BitWidth < b.BitWidth;
                  }
                  return reinterpret_cast<uintptr_t>(a.Val) <
                         reinterpret_cast<uintptr_t>(b.Val);
                };
                std::sort(edgePieces.begin(), edgePieces.end(), lessPiece);
                std::sort(predPieces.begin(), predPieces.end(), lessPiece);
                bool matches = true;
                for (unsigned k = 0; k < edgePieces.size(); ++k) {
                  if (edgePieces[k].Val != predPieces[k].Val ||
                      edgePieces[k].BitOffset != predPieces[k].BitOffset ||
                      edgePieces[k].BitWidth != predPieces[k].BitWidth) {
                    matches = false;
                    break;
                  }
                }
                if (matches) {
                  bool predIsEq =
                      (cmp->getPredicate() == llvm::ICmpInst::ICMP_EQ) ==
                      (succIdx == 0);
                  llvm::APInt pC =
                      constant->getValue().zextOrTrunc(guard.Width);
                  if ((predIsEq && guard.IsEq && pC != guard.Const) ||
                      (predIsEq && !guard.IsEq && pC == guard.Const) ||
                      (!predIsEq && guard.IsEq && pC == guard.Const)) {
                    return true;
                  }
                }
              }
            }
          }
        }
      }
    }
  }
  return false;
}

} // namespace

DemandAnalyzer::DemandAnalyzer(llvm::Module &module, const NativeRegisterDemandOptions &options)
    : Module(module), Options(options), Units(collectRegisterUnits(module)),
      Abi(collectAbiFacts(module, Units)),
      Facts(readRegisterSummaryFacts(module)) {
  if (std::optional<NativeAbiSpec> abi = readNativeAbiMetadata(Module)) {
    Win64Abi = isX86_64Win64Abi(*abi);
  }
  Ignored = options.IgnoredRegisters;
  if (!Abi.StackPointer.empty()) {
    Ignored.insert(Abi.StackPointer);
  }
  for (auto &[global, unit] : Units) {
    (void)global;
    Widths.emplace(unit.Global, unitWidth(unit));
  }
  if (!Abi.StackPointer.empty()) {
    StackPointer =
        findNativeStackPointerGlobal(Module, Abi.StackPointer);
  }
  // 外部原型：默认内置表 + JSON + 内联覆盖（内联优先级最高）。Phase 2
  // 必须看到与 Phase 1/3 完全相同的原型集合。
  OwnedPrototypes = defaultNativeExternalPrototypes();
  if (!Options.ExternalPrototypesJsonPath.empty()) {
    std::string errorMessage;
    std::optional<NativeExternalPrototypeMap> loaded =
        loadNativeExternalPrototypesJson(Options.ExternalPrototypesJsonPath,
                                         errorMessage);
    if (loaded) {
      for (auto &[name, prototype] : *loaded) {
        OwnedPrototypes[name] = std::move(prototype);
      }
    } else {
      llvm::errs() << "warning: register-demand-analysis failed to load "
                      "external prototypes: "
                   << errorMessage << '\n';
    }
  }
  for (const auto &[name, prototype] : Options.ExternalPrototypes) {
    OwnedPrototypes[name] = prototype;
  }
  Prototypes = &OwnedPrototypes;
  // 手写单测 IR / 旧 .bc 快照的 !notdec.register.summary 可能没有出口来源
  // 事实字段：现场在内存里用同一套单调不动点补齐（不改写 IR metadata）。
  bool missingExitOriginFacts = false;
  for (llvm::Function &function : Module) {
    if (function.isDeclaration()) {
      continue;
    }
    auto factsIt = Facts.find(&function);
    if (factsIt == Facts.end()) {
      missingExitOriginFacts = true;
      break;
    }
    for (auto &[name, fact] : factsIt->second.Registers) {
      if (Options.IgnoredRegisters.count(name) != 0) {
        continue;
      }
      bool applicable =
          (Abi.InternalReturnRegisters.count(name) == 0 &&
           Abi.Outputs.count(name) == 0) ||
          isFloatAbiOutputUnit(Abi, name) ||
          isSecondaryIntegerAbiOutputUnit(Abi, name);
      if (applicable && !fact.HasExitOriginFacts) {
        missingExitOriginFacts = true;
        break;
      }
    }
    if (missingExitOriginFacts) {
      break;
    }
  }
  if (missingExitOriginFacts) {
    populateLocalSsaExitOriginFacts(Module, Facts, Units, Abi, Prototypes,
                                    Options.IgnoredRegisters,
                                    Options.CallsiteHints,
                                    &Options.FunctionPreserves,
                                    &Options.PinnedSignatures);
  }
  // Phase 1 的未知外部固定前缀 / 间接调用逐点输入槽。外部 vararg 的
  // 初始观察条件必须和 Phase 3 的 appendVarArgTails 使用同一份 shape。
  InferredExternalShapes = readNativeExternalInputMetadata(Module);
  IndirectCallInputs = readNativeIndirectInputMetadata(Module);
  index();
  collectIndirectCallReturnHints();
  collectCallPreservesHints();
  indexFrameAccesses();
}

NativeRegisterDemandSummary DemandAnalyzer::run() {
  countInstructions(beforeInstructionCount, beforeMetadataCount);
  initializeObservations();
  const uint64_t maxDemandSteps = std::max<uint64_t>(
      2000000ULL, static_cast<uint64_t>(Module.size()) * 8192ULL);
  uint64_t demandSteps = 0;
  while (!Worklist.empty()) {
    if (++demandSteps > maxDemandSteps) {
      llvm::errs()
          << "warning: register-demand-analysis exceeded worklist step "
             "limit ("
          << maxDemandSteps << "); stopping with partial facts\n";
      break;
    }
    llvm::Value *value = Worklist.front();
    Worklist.pop_front();
    InWorklist.erase(value);
    auto it = Demand.find(value);
    if (it == Demand.end()) {
      continue;
    }
    llvm::APInt bits = it->second;
    llvm::APInt hardBits;
    auto hardIt = HardDemand.find(value);
    if (hardIt != HardDemand.end()) {
      hardBits = hardIt->second;
    }
    bool processed = false;
    if (hardBits.getBitWidth() != 0 && hardBits == bits) {
      processed = processValue(value, bits, /*hard=*/true);
    } else if (hardBits.getBitWidth() == 0 || hardBits.isZero()) {
      processed = processValue(value, bits, /*hard=*/false);
    } else {
      processValue(value, bits, /*hard=*/false);
      processed = processValue(value, hardBits, /*hard=*/true);
    }
    if (processed) {
      ++DemandedValuesSeen;
    }
  }
  countInstructions(afterInstructionCount, afterMetadataCount);
  return buildSummary();
}

bool DemandAnalyzer::isCallsiteCandidate(const llvm::CallBase &call,
                         uint64_t callsiteId) const {
  return isAnalyzableCall(call) &&
         getNativeRegisterCallsiteId(call) == callsiteId;
}

llvm::CallBase *DemandAnalyzer::callsiteForwardInBlock(llvm::CallInst &node,
                                       uint64_t callsiteId) {
  for (llvm::Instruction *cursor = node.getNextNode(); cursor != nullptr;
       cursor = cursor->getNextNode()) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(cursor);
    if (call != nullptr && isCallsiteCandidate(*call, callsiteId)) {
      return call;
    }
  }
  return nullptr;
}

llvm::CallBase *DemandAnalyzer::callsiteBackwardInBlock(llvm::CallInst &node,
                                        uint64_t callsiteId) {
  for (llvm::Instruction *cursor = node.getPrevNode(); cursor != nullptr;
       cursor = cursor->getPrevNode()) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(cursor);
    if (call != nullptr && isCallsiteCandidate(*call, callsiteId)) {
      return call;
    }
  }
  return nullptr;
}

llvm::DominatorTree &DemandAnalyzer::dominatorTree(llvm::Function &function) {
  auto it = Dominators.find(&function);
  if (it == Dominators.end()) {
    it = Dominators
             .emplace(&function,
                      std::make_unique<llvm::DominatorTree>(function))
             .first;
  }
  return *it->second;
}

// 同一次 SimplifyCFG 块克隆会留下多个同 id 调用。call_out 被搬到后继块时，
// 只有支配它的那条调用才是来源；同 id 候选不唯一时保守地不绑定。
llvm::CallBase *
DemandAnalyzer::uniqueDominatingCallsite(llvm::CallInst &node,
                         llvm::ArrayRef<llvm::CallBase *> candidates) {
  llvm::Function *function = node.getFunction();
  if (function == nullptr) {
    return nullptr;
  }
  llvm::DominatorTree &dominator = dominatorTree(*function);
  llvm::CallBase *found = nullptr;
  for (llvm::CallBase *candidate : candidates) {
    if (candidate == nullptr || !dominator.dominates(candidate, &node)) {
      continue;
    }
    if (found != nullptr) {
      return nullptr;
    }
    found = candidate;
  }
  return found;
}

llvm::CallBase *DemandAnalyzer::ownerOf(llvm::CallInst &node,
                        const NativeRegisterBoundaryInfo &info) {
  if (info.CallsiteId != 0 && node.getFunction() != nullptr) {
    auto it = CallsiteById.find({node.getFunction(), info.CallsiteId});
    if (it != CallsiteById.end() && !it->second.empty()) {
      llvm::ArrayRef<llvm::CallBase *> candidates = it->second;
      if (candidates.size() == 1) {
        return candidates.front();
      }
      // 同一 id 出现在多个块（SimplifyCFG 块克隆）。call_in 是
      // inaccessibleMemOnly(ReadWrite) 锚点，不会跨块、跨调用移动，所以
      // 本块内向后第一条同 id 的可分析调用就是它的所属调用。
      if (info.Kind == NativeRegisterBoundaryKind::CallIn) {
        if (llvm::CallBase *owner =
                callsiteForwardInBlock(node, info.CallsiteId)) {
          return owner;
        }
        return nullptr;
      }
      // call_out 在本块内先向前找；被下沉到后继块时再用支配关系定位。
      if (info.Kind == NativeRegisterBoundaryKind::CallOut) {
        if (llvm::CallBase *owner =
                callsiteBackwardInBlock(node, info.CallsiteId)) {
          return owner;
        }
        return uniqueDominatingCallsite(node, candidates);
      }
      return nullptr;
    }
  }
  // 兼容没有 callsiteId 的手写/旧 IR：退回相邻指令扫描。
  return owningCall(node, info.Kind);
}

void DemandAnalyzer::index() {
  // 第一遍：按 !notdec.callsite 建 (Function*, id) -> 真实 call 索引，
  // 同时顺手建立 Callers（两者都只依赖可分析 call 本身，顺序与原独立
  // 遍历一致）。第二遍再把 call_in/call_out 与 callsite_sp 归属挂上：
  // 这要求第一遍的 CallsiteById 已完整，且两个归属表互不依赖。
  for (llvm::Function &function : Module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr || !isAnalyzableCall(*call)) {
        continue;
      }
      uint64_t callsiteId = getNativeRegisterCallsiteId(*call);
      if (callsiteId != 0) {
        // 同一个 id 可能有多个调用：SimplifyCFG 会克隆含调用的基本块，
        // 克隆体保留相同的 !notdec.callsite。用 vector 保留全部候选，
        // 归属时再按基本块/支配关系解析。
        CallsiteById[{&function, callsiteId}].push_back(call);
      }
      llvm::Function *callee = call->getCalledFunction();
      if (callee != nullptr && !callee->isDeclaration()) {
        Callers[callee].push_back(call);
      }
    }
  }
  for (llvm::Function &function : Module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (call == nullptr) {
        continue;
      }
      std::optional<NativeRegisterBoundaryInfo> info =
          parseNativeRegisterBoundary(*call);
      if (info) {
        switch (info->Kind) {
        case NativeRegisterBoundaryKind::Exit:
          ExitNodes[&function].push_back(call);
          break;
        case NativeRegisterBoundaryKind::CallIn: {
          llvm::CallBase *owner = ownerOf(*call, *info);
          if (owner != nullptr) {
            CallIns[owner][RegisterRangeKey{info->Global, info->BitOffset,
                                            info->BitWidth}] = call;
          }
          break;
        }
        case NativeRegisterBoundaryKind::CallOut: {
          llvm::CallBase *owner = ownerOf(*call, *info);
          if (owner != nullptr) {
            RegisterRangeKey key{info->Global, info->BitOffset,
                                 info->BitWidth};
            CallOuts[owner][key] = call;
            CallOutsByKey[owner][key].push_back(call);
            ++CallOutEdgeCount;
          }
          break;
        }
        case NativeRegisterBoundaryKind::Entry:
          break;
        }
      }
      // 动态 SP 锚点归属：与 call_in 同规则——按 callsiteId 查候选，单个
      // 直接取，多个在同块内向前找第一条同 id 可分析调用。
      std::optional<std::pair<llvm::Value *, uint64_t>> spInfo =
          parseNativeCallsiteSp(*call);
      if (!spInfo) {
        continue;
      }
      llvm::CallBase *owner = nullptr;
      if (spInfo->second != 0 && call->getFunction() != nullptr) {
        auto it = CallsiteById.find({call->getFunction(), spInfo->second});
        if (it != CallsiteById.end() && !it->second.empty()) {
          if (it->second.size() == 1) {
            owner = it->second.front();
          } else {
            owner = callsiteForwardInBlock(*call, spInfo->second);
          }
        }
      }
      if (owner == nullptr && spInfo->second == 0) {
        // 无编号锚点（兼容手写 IR）：同块向后第一条可分析调用即归属。
        for (llvm::Instruction *cursor = call->getNextNode();
             cursor != nullptr; cursor = cursor->getNextNode()) {
          auto *candidate = llvm::dyn_cast<llvm::CallBase>(cursor);
          if (candidate != nullptr && isAnalyzableCall(*candidate)) {
            owner = candidate;
            break;
          }
        }
      }
      if (owner != nullptr) {
        CallsiteSpByOwner[owner] = call;
      }
    }
  }
}

void DemandAnalyzer::countInstructions(uint64_t &instructions, uint64_t &metadata) {
  instructions = 0;
  metadata = 0;
  for (llvm::Function &function : Module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::BasicBlock &block : function) {
      instructions += block.size();
    }
  }
  for (llvm::NamedMDNode &named : Module.named_metadata()) {
    (void)named;
    ++metadata;
  }
}

void DemandAnalyzer::enqueue(llvm::Value *value, const llvm::APInt &bits, bool hard) {
  if (value == nullptr || bits.getBitWidth() == 0 || bits.isZero()) {
    return;
  }
  unsigned width = valueBitWidth(value);
  if (width == 0) {
    return;
  }
  llvm::APInt trimmed = bits.zextOrTrunc(width);
  if (trimmed.isZero()) {
    return;
  }
  bool changed = false;
  auto [it, inserted] = Demand.try_emplace(value, llvm::APInt(width, 0));
  llvm::APInt merged = it->second | trimmed;
  if (inserted || merged != it->second) {
    it->second = std::move(merged);
    changed = true;
  }
  bool hardChanged = false;
  if (hard) {
    auto [hardIt, hardInserted] =
        HardDemand.try_emplace(value, llvm::APInt(width, 0));
    llvm::APInt hardMerged = hardIt->second | trimmed;
    if (hardInserted || hardMerged != hardIt->second) {
      hardIt->second = std::move(hardMerged);
      hardChanged = true;
    }
  }
  if ((changed || hardChanged) && InWorklist.insert(value).second) {
    Worklist.push_back(value);
  }
}

// 把 zext / 无截断 shl(常量移位) / or / 零常量拼装出的整数表达式拆成
// 叶子位段。要求位段非空、不超过 4 段、两两不交，且每段都落在
// [baseOffset, baseOffset+totalWidth) 的相对区间内（递归中以绝对偏移计）。
bool DemandAnalyzer::decomposeBitAssembly(llvm::Value *v, unsigned baseOffset,
                          unsigned totalWidth,
                          llvm::SmallVectorImpl<BitPiece> &pieces) {
  return decomposeBitAssemblyImpl(v, baseOffset, totalWidth, pieces);
}

// 从条件分支的一条出边提取守卫谓词：直接 i1 PHI 条件，或
// icmp eq/ne <由 phiBlock 内 PHI 位拼装的 expr>, C。
bool DemandAnalyzer::extractPhiGuard(llvm::BranchInst *condBr, unsigned succIdx,
                     llvm::BasicBlock *phiBlock, PhiGuardPredicate &out) {
  if (condBr == nullptr || !condBr->isConditional() || succIdx > 1 ||
      condBr->getSuccessor(0) == condBr->getSuccessor(1)) {
    return false;
  }
  bool expected = succIdx == 0;
  llvm::Value *condition = condBr->getCondition();
  if (auto *condPhi = llvm::dyn_cast<llvm::PHINode>(condition)) {
    if (condPhi->getParent() != phiBlock ||
        !condPhi->getType()->isIntegerTy(1)) {
      return false;
    }
    out.Pieces.clear();
    out.Pieces.push_back(BitPiece{condPhi, 0, 1});
    out.Width = 1;
    out.Const = llvm::APInt(1, expected ? 1 : 0);
    out.IsEq = true;
    return true;
  }
  auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(condition);
  if (cmp == nullptr ||
      (cmp->getPredicate() != llvm::ICmpInst::ICMP_EQ &&
       cmp->getPredicate() != llvm::ICmpInst::ICMP_NE)) {
    return false;
  }
  llvm::ConstantInt *constant = nullptr;
  llvm::Value *expr = nullptr;
  if (auto *c0 = llvm::dyn_cast<llvm::ConstantInt>(cmp->getOperand(0))) {
    constant = c0;
    expr = cmp->getOperand(1);
  } else if (auto *c1 =
                 llvm::dyn_cast<llvm::ConstantInt>(cmp->getOperand(1))) {
    constant = c1;
    expr = cmp->getOperand(0);
  } else {
    return false;
  }
  if (!expr->getType()->isIntegerTy()) {
    return false;
  }
  unsigned width = expr->getType()->getIntegerBitWidth();
  if (width == 0) {
    return false;
  }
  // 剥离最多 4 层同宽常量双射算术：模 2^W 的 +K/-K/^K 都是双射，
  // 与 nsw/nuw 无关，因此 icmp eq/ne 下变换前后精确等价。
  llvm::APInt targetConst = constant->getValue().zextOrTrunc(width);
  for (unsigned depth = 0; depth < 4; ++depth) {
    auto *binOp = llvm::dyn_cast<llvm::BinaryOperator>(expr);
    if (binOp == nullptr) {
      break;
    }
    unsigned opcode = binOp->getOpcode();
    llvm::Value *lhs = binOp->getOperand(0);
    llvm::Value *rhs = binOp->getOperand(1);
    auto *lhsConst = llvm::dyn_cast<llvm::ConstantInt>(lhs);
    auto *rhsConst = llvm::dyn_cast<llvm::ConstantInt>(rhs);
    bool lhsMatchesWidth =
        lhsConst != nullptr && lhsConst->getValue().getBitWidth() == width;
    bool rhsMatchesWidth =
        rhsConst != nullptr && rhsConst->getValue().getBitWidth() == width;
    if (opcode == llvm::Instruction::Add) {
      if (rhsMatchesWidth) {
        targetConst -= rhsConst->getValue();
        expr = lhs;
        continue;
      }
      if (lhsMatchesWidth) {
        targetConst -= lhsConst->getValue();
        expr = rhs;
        continue;
      }
      break;
    }
    if (opcode == llvm::Instruction::Sub) {
      if (rhsMatchesWidth) {
        targetConst += rhsConst->getValue();
        expr = lhs;
        continue;
      }
      if (lhsMatchesWidth) {
        targetConst = lhsConst->getValue() - targetConst;
        expr = rhs;
        continue;
      }
      break;
    }
    if (opcode == llvm::Instruction::Xor) {
      if (rhsMatchesWidth) {
        targetConst ^= rhsConst->getValue();
        expr = lhs;
        continue;
      }
      if (lhsMatchesWidth) {
        targetConst ^= lhsConst->getValue();
        expr = rhs;
        continue;
      }
      break;
    }
    break;
  }
  llvm::SmallVector<BitPiece, 4> pieces;
  if (!decomposeBitAssembly(expr, 0, width, pieces)) {
    return false;
  }
  for (const BitPiece &piece : pieces) {
    auto *piecePhi = llvm::dyn_cast<llvm::PHINode>(piece.Val);
    if (piecePhi == nullptr || piecePhi->getParent() != phiBlock) {
      return false;
    }
  }
  out.Pieces = pieces;
  out.Width = width;
  out.Const = targetConst;
  out.IsEq =
      (cmp->getPredicate() == llvm::ICmpInst::ICMP_EQ) == expected;
  return true;
}

// piece PHI 与目标 PHI 的入边块是否可逐边对应：下标一致，或目标 PHI
// 入边块唯一且全部出现在 piece PHI 中。
bool DemandAnalyzer::guardPieceMatchesPhi(llvm::PHINode *piecePhi, llvm::PHINode *phi) {
  if (piecePhi == nullptr || phi == nullptr) {
    return false;
  }
  if (piecePhi == phi) {
    return true;
  }
  if (piecePhi->getParent() != phi->getParent()) {
    return false;
  }
  unsigned num = phi->getNumIncomingValues();
  if (piecePhi->getNumIncomingValues() == num) {
    bool same = true;
    for (unsigned i = 0; i < num; ++i) {
      if (piecePhi->getIncomingBlock(i) != phi->getIncomingBlock(i)) {
        same = false;
        break;
      }
    }
    if (same) {
      return true;
    }
  }
  for (unsigned i = 0; i < num; ++i) {
    for (unsigned j = i + 1; j < num; ++j) {
      if (phi->getIncomingBlock(i) == phi->getIncomingBlock(j)) {
        return false;
      }
    }
  }
  for (unsigned i = 0; i < num; ++i) {
    bool present = false;
    for (unsigned j = 0; j < piecePhi->getNumIncomingValues(); ++j) {
      if (piecePhi->getIncomingBlock(j) == phi->getIncomingBlock(i)) {
        present = true;
        break;
      }
    }
    if (!present) {
      return false;
    }
  }
  return true;
}

llvm::Value *DemandAnalyzer::guardPieceIncomingValue(llvm::PHINode *piecePhi,
                                     llvm::PHINode *phi, unsigned index) {
  return guardPieceIncomingValueImpl(piecePhi, phi, index);
}

// 在 predBB -> phiBlock 边上证明 v 恒等于某个常量：predBB 终结符的
// icmp eq/ne 蕴含 v == K，或 switch 的唯一 case K 命中 phiBlock。
std::optional<llvm::APInt> DemandAnalyzer::provenConstantOnPhiEdge(llvm::Value *v,
                                                   llvm::BasicBlock *predBB,
                                                   llvm::BasicBlock *phiBlock) {
  return provenConstantOnPhiEdgeImpl(v, predBB, phiBlock);
}

// 用 guard 剪枝 phi 的入边：与 guard 矛盾的入边被剪掉；同步自环边（phi
// 与每个 guard piece 都自环）暂不取舍，仅当至少剪掉一条非自环边时才
// 生效，此时只对 kept 入边 enqueue 并直接返回，绝不污染 phi 本身。
bool DemandAnalyzer::tryPrunePhiWithGuard(llvm::PHINode *phi, const llvm::APInt &bits,
                          const PhiGuardPredicate &guard, bool hard) {
  llvm::SmallVector<llvm::Value *, 4> kept;
  bool pruned = false;
  for (unsigned i = 0; i < phi->getNumIncomingValues(); ++i) {
    llvm::Value *incoming = phi->getIncomingValue(i);
    bool syncSelfLoop = incoming == phi;
    if (syncSelfLoop) {
      for (const BitPiece &piece : guard.Pieces) {
        auto *piecePhi = llvm::cast<llvm::PHINode>(piece.Val);
        if (guardPieceIncomingValue(piecePhi, phi, i) != piecePhi) {
          syncSelfLoop = false;
          break;
        }
      }
    }
    if (syncSelfLoop) {
      continue;
    }
    if (phiIncomingContradictsGuard(phi, i, guard)) {
      pruned = true;
      continue;
    }
    kept.push_back(incoming);
  }
  if (pruned) {
    for (llvm::Value *incoming : kept) {
      enqueue(incoming, bits, hard);
    }
    return true;
  }
  return false;
}

// 配对 PHI 守卫剪枝统一入口：phiEdgeSuccBB 非空表示 operand 来自某个
// PHI 入边，useBB 是该入边的 predBB，phiEdgeSuccBB 是 PHI 块；为空表示
// operand 被 useBB 内的普通指令使用。未命中时退回 enqueue 保守语义。
void DemandAnalyzer::enqueueAtUseSite(llvm::BasicBlock *useBB,
                      llvm::BasicBlock *phiEdgeSuccBB, llvm::Value *operand,
                      const llvm::APInt &bits, bool hard) {
  auto *phi =
      operand != nullptr ? llvm::dyn_cast<llvm::PHINode>(operand) : nullptr;
  if (phi == nullptr || phi->getNumIncomingValues() < 2 ||
      useBB == nullptr) {
    enqueue(operand, bits, hard);
    return;
  }
  llvm::BasicBlock *phiBlock = phi->getParent();
  llvm::Function *function =
      phiBlock != nullptr ? phiBlock->getParent() : nullptr;
  if (phiBlock == nullptr || function == nullptr ||
      useBB->getParent() != function) {
    enqueue(operand, bits, hard);
    return;
  }
  unsigned width = valueBitWidth(phi);
  if (width == 0) {
    enqueue(operand, bits, hard);
    return;
  }
llvm::APInt trimmed = bits.zextOrTrunc(width);
auto demandIt = Demand.find(phi);
bool alreadyDemanded =
    demandIt != Demand.end() && (demandIt->second & trimmed) == trimmed;
if (alreadyDemanded && hard) {
  auto hardIt = HardDemand.find(phi);
  alreadyDemanded =
      hardIt != HardDemand.end() &&
      (hardIt->second & trimmed) == trimmed;
}
if (alreadyDemanded) {
  enqueue(operand, bits, hard);
  return;
}
  llvm::DominatorTree &tree = dominatorTree(*function);
  if (!tree.isReachableFromEntry(phiBlock) ||
      !tree.isReachableFromEntry(useBB) ||
      !tree.dominates(phiBlock, useBB)) {
    enqueue(operand, bits, hard);
    return;
  }
  auto tryGuard = [&](llvm::BranchInst *condBr, unsigned succIdx) -> bool {
    PhiGuardPredicate guard;
    if (!extractPhiGuard(condBr, succIdx, phiBlock, guard)) {
      return false;
    }
    for (const BitPiece &piece : guard.Pieces) {
      auto *piecePhi = llvm::dyn_cast<llvm::PHINode>(piece.Val);
      if (piecePhi == nullptr || !guardPieceMatchesPhi(piecePhi, phi)) {
        return false;
      }
    }
    return tryPrunePhiWithGuard(phi, bits, guard, hard);
  };
  // PHI 入边：先看 predBB 自身终结符是否直接以 phiEdgeSuccBB 为出边。
  if (phiEdgeSuccBB != nullptr && phiEdgeSuccBB != phiBlock &&
      useBB->getTerminator() != nullptr) {
    if (auto *condBr =
            llvm::dyn_cast<llvm::BranchInst>(useBB->getTerminator())) {
      if (condBr->isConditional() &&
          condBr->getSuccessor(0) != condBr->getSuccessor(1)) {
        for (unsigned succIdx = 0; succIdx < 2; ++succIdx) {
          if (condBr->getSuccessor(succIdx) == phiEdgeSuccBB &&
              tryGuard(condBr, succIdx)) {
            return;
          }
        }
      }
    }
  }
  // 沿支配树从 useBB 向上遍历到 phiBlock，寻找支配 useBB 的守卫出边。
  const llvm::DomTreeNode *node = tree.getNode(useBB);
  for (unsigned depth = 0; depth < 32 && node != nullptr; ++depth) {
    if (node->getBlock() == phiBlock) {
      break;
    }
    const llvm::DomTreeNode *idomNode = node->getIDom();
    if (idomNode == nullptr) {
      break;
    }
    llvm::BasicBlock *brBlock = idomNode->getBlock();
    llvm::BasicBlock *target = node->getBlock();
    if (target != phiBlock && brBlock != nullptr &&
        brBlock->getTerminator() != nullptr) {
      if (auto *condBr =
              llvm::dyn_cast<llvm::BranchInst>(brBlock->getTerminator())) {
        if (condBr->isConditional() &&
            condBr->getSuccessor(0) != condBr->getSuccessor(1)) {
          unsigned succIdx = 0;
          bool onEdge = false;
          if (condBr->getSuccessor(0) == target) {
            succIdx = 0;
            onEdge = true;
          } else if (condBr->getSuccessor(1) == target) {
            succIdx = 1;
            onEdge = true;
          }
          if (onEdge &&
              tree.dominates(llvm::BasicBlockEdge(brBlock, target),
                              useBB) &&
              tryGuard(condBr, succIdx)) {
            return;
          }
        }
      }
    }
    node = idomNode;
  }
  // 多前驱全覆盖检查：当 useBB 的全部可达前驱边都带有与同一 phi 入边
  // 矛盾的守卫时，剪掉该不可达入边。要求单 idom 支配边循环未命中、
  // 无 PHI 入边上下文且使用点不在 phi 块内。
  if (phiEdgeSuccBB == nullptr && useBB != phiBlock) {
    llvm::SmallVector<llvm::BasicBlock *, 8> reachablePreds;
    llvm::SmallPtrSet<llvm::BasicBlock *, 8> seenPreds;
    for (llvm::BasicBlock *pred : llvm::predecessors(useBB)) {
      if (pred == nullptr || !tree.isReachableFromEntry(pred)) {
        continue;
      }
      if (seenPreds.insert(pred).second) {
        reachablePreds.push_back(pred);
      }
    }
    if (reachablePreds.size() >= 2 && reachablePreds.size() <= 8) {
      llvm::SmallVector<PhiGuardPredicate, 8> predGuards;
      bool allGuarded = true;
      for (llvm::BasicBlock *pred : reachablePreds) {
        if (pred == phiBlock || pred == useBB ||
            !tree.dominates(phiBlock, pred) ||
            pred->getTerminator() == nullptr) {
          allGuarded = false;
          break;
        }
        auto *condBr =
            llvm::dyn_cast<llvm::BranchInst>(pred->getTerminator());
        if (condBr == nullptr || !condBr->isConditional() ||
            condBr->getSuccessor(0) == condBr->getSuccessor(1)) {
          allGuarded = false;
          break;
        }
        unsigned succIdx = 0;
        bool onEdge = false;
        if (condBr->getSuccessor(0) == useBB) {
          succIdx = 0;
          onEdge = true;
        } else if (condBr->getSuccessor(1) == useBB) {
          succIdx = 1;
          onEdge = true;
        }
        if (!onEdge) {
          allGuarded = false;
          break;
        }
        PhiGuardPredicate predGuard;
        if (!extractPhiGuard(condBr, succIdx, phiBlock, predGuard)) {
          allGuarded = false;
          break;
        }
        bool piecesMatch = true;
        for (const BitPiece &piece : predGuard.Pieces) {
          auto *piecePhi = llvm::dyn_cast<llvm::PHINode>(piece.Val);
          if (piecePhi == nullptr ||
              !guardPieceMatchesPhi(piecePhi, phi)) {
            piecesMatch = false;
            break;
          }
        }
        if (!piecesMatch) {
          allGuarded = false;
          break;
        }
        predGuards.push_back(std::move(predGuard));
      }
      if (allGuarded && !predGuards.empty()) {
        llvm::SmallVector<llvm::Value *, 4> kept;
        bool pruned = false;
        for (unsigned i = 0; i < phi->getNumIncomingValues(); ++i) {
          llvm::Value *incoming = phi->getIncomingValue(i);
          bool syncSelfLoop = incoming == phi;
          if (syncSelfLoop) {
            for (const PhiGuardPredicate &predGuard : predGuards) {
              for (const BitPiece &piece : predGuard.Pieces) {
                auto *piecePhi = llvm::cast<llvm::PHINode>(piece.Val);
                if (guardPieceIncomingValue(piecePhi, phi, i) != piecePhi) {
                  syncSelfLoop = false;
                  break;
                }
              }
              if (!syncSelfLoop) {
                break;
              }
            }
          }
          if (syncSelfLoop) {
            continue;
          }
          bool contradictsAll = true;
          for (const PhiGuardPredicate &predGuard : predGuards) {
            if (!phiIncomingContradictsGuard(phi, i, predGuard)) {
              contradictsAll = false;
              break;
            }
          }
          if (contradictsAll) {
            pruned = true;
            continue;
          }
          kept.push_back(incoming);
        }
        if (pruned) {
          for (llvm::Value *incoming : kept) {
            enqueue(incoming, bits, hard);
          }
          return;
        }
      }
    }
  }
  enqueue(operand, bits, hard);
}

void DemandAnalyzer::enqueueAtUser(llvm::Instruction &user, llvm::Value *operand,
                   const llvm::APInt &bits, bool hard) {
  if (user.getParent() != nullptr) {
    enqueueAtUseSite(user.getParent(), nullptr, operand, bits, hard);
    return;
  }
  enqueue(operand, bits, hard);
}

void DemandAnalyzer::enqueueAtPhiEdge(llvm::PHINode *phi, unsigned incomingIndex,
                      const llvm::APInt &bits, bool hard) {
  if (phi == nullptr || incomingIndex >= phi->getNumIncomingValues()) {
    return;
  }
  enqueueAtUseSite(phi->getIncomingBlock(incomingIndex), phi->getParent(),
                   phi->getIncomingValue(incomingIndex), bits, hard);
}

llvm::APInt DemandAnalyzer::demandOf(llvm::Value *value) const {
  auto it = Demand.find(value);
  return it == Demand.end() ? llvm::APInt() : it->second;
}

// 用户按函数钉死的接口：Returns 精确决定 LiveOut（空列表 = void），
// Params 精确决定入口被观察位并驱动直接调用点的 call_in。
void DemandAnalyzer::initializePinnedSignature(llvm::Function &function,
                               const NativeSignaturePin &pin) {
  if (pin.Returns.has_value()) {
    for (const NativeRegisterSlotSpec &spec : *pin.Returns) {
      std::optional<NativeSignatureSlot> slot =
          explicitRegisterSlot(spec, Units, Module);
      if (!slot || slot->Unit == nullptr) {
        continue;
      }
      llvm::GlobalVariable *global = slot->Unit->Global;
      auto widthIt = Widths.find(global);
      if (widthIt == Widths.end()) {
        continue;
      }
      addLiveOut(&function, global,
                 rangeMask(widthIt->second, slot->OffsetBits, slot->SizeBits),
                 /*incomingHard=*/true);
    }
  }
  if (pin.Params.has_value()) {
    for (const NativeRegisterSlotSpec &spec : *pin.Params) {
      std::optional<NativeSignatureSlot> slot =
          explicitRegisterSlot(spec, Units, Module);
      if (!slot || slot->Unit == nullptr) {
        continue;
      }
      llvm::GlobalVariable *global = slot->Unit->Global;
      auto widthIt = Widths.find(global);
      if (widthIt == Widths.end()) {
        continue;
      }
      // 用户钉死的形参必须原样进入 EntryDemanded，不受 MayUseEntry 裁剪。
      addEntryDemanded(&function, global,
                       rangeMask(widthIt->second, slot->OffsetBits,
                                 slot->SizeBits),
                       /*closedReturnEntry=*/true,
                       /*explicitInterfaceUse=*/false,
                       /*incomingHard=*/true);
    }
  }
}

// 变参调用点的固定形参集合：已知外部原型取声明 shape；内部函数取结构
// 效应事实推出的 shape。只用于区分"固定形参"与"变参尾巴"。
std::set<llvm::GlobalVariable *>
DemandAnalyzer::fixedParamUnitsForCallee(llvm::Function *callee) {
  std::set<llvm::GlobalVariable *> fixed;
  if (callee == nullptr) {
    return fixed;
  }
  SignatureShape shape;
  if (callee->isDeclaration()) {
    // 外部声明的固定形参集合与 Phase 3 同源：已知原型取原型 shape，
    // 未知外部取 Phase 1 交接的 !notdec.external_inputs（可能推成变参）。
    // 只看 Prototypes 会把推断变参调用点的固定参数误算进尾巴序号，
    // 导致逐调用点 vararg hint 过滤错位。
    shape = externalShapeForCall(*callee);
  } else if (Facts.count(callee) != 0) {
    shape = shapeForInternalFunction(*callee, Units, Facts, Abi,
                                     AbiConvention::Internal,
                                     /*allowMidRegisterParams=*/false);
  }
  for (const NativeSignatureSlot &slot : shape.Params) {
    if (slot.Unit != nullptr) {
      fixed.insert(slot.Unit->Global);
    }
  }
  return fixed;
}

// 寄存器在变参尾巴里的序号：跳过固定形参已占用的 ABI 输入寄存器后，
// 该寄存器在整数/浮点输入序列中的 0 基位置。
std::optional<unsigned>
DemandAnalyzer::varArgTailIndex(llvm::GlobalVariable *global, bool &isFloat,
                const std::set<llvm::GlobalVariable *> &fixed) const {
  isFloat = false;
  unsigned tailIndex = 0;
  for (const AbiFacts::RegisterSlot &slot : Abi.IntegerInputsInOrder) {
    llvm::GlobalVariable *candidate = nullptr;
    for (auto &[unitGlobal, unit] : Units) {
      if (unit.Name == slot.UnitName) {
        candidate = unitGlobal;
        break;
      }
    }
    if (candidate == nullptr || fixed.count(candidate) != 0) {
      continue;
    }
    if (candidate == global) {
      isFloat = false;
      return tailIndex;
    }
    ++tailIndex;
  }
  tailIndex = 0;
  for (const AbiFacts::RegisterSlot &slot : Abi.FloatInputsInOrder) {
    llvm::GlobalVariable *candidate = nullptr;
    for (auto &[unitGlobal, unit] : Units) {
      if (unit.Name == slot.UnitName) {
        candidate = unitGlobal;
        break;
      }
    }
    if (candidate == nullptr || fixed.count(candidate) != 0) {
      continue;
    }
    if (candidate == global) {
      isFloat = true;
      return tailIndex;
    }
    ++tailIndex;
  }
  return std::nullopt;
}

// 外部声明在 Phase 2 的输入形状：与 Phase 3 的 gatherExternalShapes 保持
// 一致——已知原型优先；否则用 Phase 1 交接的 !notdec.external_inputs。
SignatureShape DemandAnalyzer::externalShapeForCall(llvm::Function &callee) {
  SignatureShape shape;
  if (Prototypes != nullptr &&
      lookupNativeExternalPrototype(*Prototypes, callee.getName()) !=
          nullptr) {
    return shapeForKnownExternal(callee, Units, Abi, *Prototypes);
  }
  auto it = InferredExternalShapes.find(callee.getName());
  if (it == InferredExternalShapes.end()) {
    return shape;
  }
  const NativeExternalCallShape &meta = it->second;
  shape.VarArg = meta.VarArg;
  shape.MaxArgs = meta.MaxArgs;
  for (const NativeRegisterCallInputSlot &input : meta.Inputs) {
    std::optional<NativeSignatureSlot> slot =
        makeSignatureSlotForCallInput(input, Units, Module.getContext());
    if (!slot) {
      return SignatureShape{};
    }
    shape.Params.push_back(*slot);
  }
  return shape;
}

bool DemandAnalyzer::shapeConsumesGlobal(const SignatureShape &shape,
                         llvm::GlobalVariable *global) const {
  for (const NativeSignatureSlot &slot : shape.Params) {
    if (slot.Unit != nullptr && slot.Unit->Global == global) {
      return true;
    }
  }
  return false;
}

// 已知外部声明的固定参数槽可能比 call_in 位段窄（例如 memset 第 2 个
// 参数是 I8 槽 [0:8)，但 Phase 1 发出的是 [0:64) 的 call_in）。只观察
// 槽位与 call_in 位段交集对应的位，避免把槽位之外的高位拉进使用闭包和
// 入口活跃性。
llvm::APInt
DemandAnalyzer::externalFixedSlotObservedMask(const NativeRegisterBoundaryInfo &boundary,
                              const SignatureShape &shape) const {
  if (boundary.BitWidth == 0) {
    return llvm::APInt(1, 0);
  }
  llvm::APInt observed(boundary.BitWidth, 0);
  const uint64_t callBegin = boundary.BitOffset;
  const uint64_t callEnd = callBegin + boundary.BitWidth;
  for (const NativeSignatureSlot &slot : shape.Params) {
    if (slot.Unit == nullptr || slot.Unit->Global != boundary.Global ||
        slot.SizeBits == 0) {
      continue;
    }
    const uint64_t slotBegin = slot.OffsetBits;
    const uint64_t slotEnd = slotBegin + slot.SizeBits;
    const uint64_t low = std::max(slotBegin, callBegin);
    const uint64_t high = std::min(slotEnd, callEnd);
    if (low >= high) {
      continue;
    }
    observed |= rangeMask(boundary.BitWidth, low - callBegin,
                          static_cast<unsigned>(high - low));
  }
  return observed;
}

bool DemandAnalyzer::indirectInputsConsumeGlobal(
    const std::vector<NativeRegisterCallInputSlot> &inputs,
    llvm::GlobalVariable *global) const {
  std::string name = unitNameForGlobal(global);
  for (const NativeRegisterCallInputSlot &input : inputs) {
    if (input.Kind == NativeRegisterCallInputSlotKind::Register &&
        input.UnitName == name) {
      return true;
    }
  }
  return false;
}

// 间接调用点的显式 returns（Options.CallsiteHints 优先，其次 Phase 1
// 固化的 metadata）。空 returns 列表记录为空 Masks，表示所有寄存器都不是
// 返回值（void 调用），不能落回 ABI 输出槽。
void DemandAnalyzer::collectIndirectCallReturnHints() {
  for (llvm::Function &function : Module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr || call->getCalledFunction() != nullptr) {
        continue;
      }
      std::optional<std::vector<NativeRegisterSlotSpec>> specs;
      if (!Options.CallsiteHints.empty()) {
        const NativeCallsiteHint *hint =
            findCallsiteHint(*call, Options.CallsiteHints);
        if (hint != nullptr && hint->Indirect &&
            hint->Returns.has_value()) {
          specs = *hint->Returns;
        }
      }
      if (!specs) {
        specs = readCallsiteIndirectReturnHintMetadata(*call);
      }
      if (!specs) {
        continue;
      }
      IndirectCallReturnHint info;
      bool valid = true;
      for (const NativeRegisterSlotSpec &spec : *specs) {
        std::optional<NativeSignatureSlot> slot =
            explicitRegisterSlot(spec, Units, Module);
        if (!slot || slot->Unit == nullptr) {
          valid = false;
          break;
        }
        llvm::GlobalVariable *global = slot->Unit->Global;
        auto widthIt = Widths.find(global);
        if (widthIt == Widths.end() || widthIt->second == 0) {
          valid = false;
          break;
        }
        llvm::APInt mask =
            rangeMask(widthIt->second, slot->OffsetBits, slot->SizeBits);
        auto it = info.Masks.find(global);
        if (it == info.Masks.end()) {
          info.Masks.emplace(global, mask);
        } else {
          it->second |= mask;
        }
      }
      if (!valid) {
        info.Masks.clear();
      }
      IndirectCallReturnHints[call] = std::move(info);
    }
  }
}

std::optional<llvm::APInt>
DemandAnalyzer::indirectCallHintReturnMask(const llvm::CallBase *call,
                           llvm::GlobalVariable *global,
                           unsigned width) const {
  if (call == nullptr || call->getCalledFunction() != nullptr ||
      global == nullptr) {
    return std::nullopt;
  }
  auto it = IndirectCallReturnHints.find(call);
  if (it == IndirectCallReturnHints.end()) {
    return std::nullopt;
  }
  auto maskIt = it->second.Masks.find(global);
  if (maskIt == it->second.Masks.end()) {
    return llvm::APInt(width, 0);
  }
  return normalize(maskIt->second, width);
}

void DemandAnalyzer::collectCallPreservesHints() {
  CallPreservesHints.clear();
  for (llvm::Function &function : Module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr) {
        continue;
      }
      llvm::Function *callee = call->getCalledFunction();
      const bool opaque =
          callee != nullptr ? callee->isDeclaration() : !call->isInlineAsm();
      if (!opaque) {
        continue;
      }
      for (const auto &[global, unit] : Units) {
        (void)unit;
        auto widthIt = Widths.find(global);
        if (widthIt == Widths.end() || widthIt->second == 0) {
          continue;
        }
        llvm::APInt mask = resolveCallsitePreservedMask(
            call, global, widthIt->second, Units, Abi,
            Options.CallsiteHints, Options.FunctionPreserves, Module,
            Prototypes, &Options.PinnedSignatures);
        if (!mask.isZero()) {
          CallPreservesHints[call][global] = std::move(mask);
        }
      }
    }
  }
}

llvm::APInt DemandAnalyzer::callPreservedMask(
    const llvm::CallBase *call, llvm::GlobalVariable *global,
    unsigned width) const {
  if (width == 0) {
    return llvm::APInt();
  }
  llvm::APInt zero(width, 0);
  if (call == nullptr || global == nullptr) {
    return zero;
  }
  auto callIt = CallPreservesHints.find(call);
  if (callIt == CallPreservesHints.end()) {
    return zero;
  }
  auto maskIt = callIt->second.find(global);
  if (maskIt == callIt->second.end()) {
    return zero;
  }
  return normalize(maskIt->second, width);
}

llvm::APInt DemandAnalyzer::explicitCallReturnMask(
    const llvm::CallBase *call, llvm::GlobalVariable *global,
    unsigned width) const {
  if (width == 0) {
    return llvm::APInt();
  }
  llvm::APInt mask(width, 0);
  if (call == nullptr || global == nullptr) {
    return mask;
  }
  auto addSpecs = [&](llvm::ArrayRef<NativeRegisterSlotSpec> specs) {
    for (const NativeRegisterSlotSpec &spec : specs) {
      std::optional<NativeSignatureSlot> slot =
          explicitRegisterSlot(spec, Units, Module);
      if (!slot || slot->Unit == nullptr ||
          slot->Unit->Global != global) {
        continue;
      }
      mask |= rangeMask(width, slot->OffsetBits, slot->SizeBits);
    }
  };
  if (!Options.CallsiteHints.empty()) {
    if (const NativeCallsiteHint *hint =
            findCallsiteHint(*call, Options.CallsiteHints)) {
      if (hint->Returns.has_value()) {
        addSpecs(*hint->Returns);
      }
    }
  }
  if (std::optional<std::vector<NativeRegisterSlotSpec>> metadataReturns =
          readCallsiteIndirectReturnHintMetadata(*call)) {
    addSpecs(*metadataReturns);
  }
  llvm::Function *callee = call->getCalledFunction();
  if (callee != nullptr) {
    auto pinIt = Options.PinnedSignatures.find(callee->getName().str());
    if (pinIt != Options.PinnedSignatures.end() &&
        pinIt->second.Returns.has_value()) {
      addSpecs(*pinIt->second.Returns);
    }
    if (Prototypes != nullptr) {
      if (const NativeExternalPrototype *prototype =
              lookupNativeExternalPrototype(*Prototypes,
                                            callee->getName())) {
        mask |= explicitPrototypeReturnMask(*prototype, global, width, Units,
                                            Abi, Module);
      }
    }
  }
  return mask;
}

void DemandAnalyzer::initializeObservations() {
  for (llvm::Function &function : Module) {
    if (function.isDeclaration()) {
      continue;
    }
    auto pinIt = Options.PinnedSignatures.find(function.getName().str());
    if (pinIt != Options.PinnedSignatures.end()) {
      initializePinnedSignature(function, pinIt->second);
    }
    const bool hasPinnedReturn =
        pinIt != Options.PinnedSignatures.end() &&
        pinIt->second.Returns.has_value();
    if (!hasPinnedReturn && Callers.count(&function) == 0) {
      initializeAbiReturnLive(function);
    }
    if (!hasPinnedReturn && Options.Sound) {
      initializeCarrierFirst(function);
    }
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      if (auto *ret = llvm::dyn_cast<llvm::ReturnInst>(&inst)) {
        if (ret->getReturnValue() != nullptr) {
          enqueueAtUser(*ret, ret->getReturnValue(),
                        fullMaskFor(ret->getReturnValue()),
                        /*hard=*/true);
        }
        continue;
      }
      if (auto *branch = llvm::dyn_cast<llvm::BranchInst>(&inst)) {
        if (branch->isConditional()) {
          enqueueAtUser(*branch, branch->getCondition(),
                        fullMaskFor(branch->getCondition()),
                        /*hard=*/true);
        }
        continue;
      }
      if (auto *switchInst = llvm::dyn_cast<llvm::SwitchInst>(&inst)) {
        llvm::Value *condition = switchInst->getCondition();
        enqueueAtUser(*switchInst, condition, fullMaskFor(condition),
                      /*hard=*/true);
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
            store->getPointerOperand()->stripPointerCasts());
        if (global != nullptr && Units.count(global) != 0) {
          continue;
        }
        // 未逃逸 notdec_stack.native 帧槽 store 不是初始观察值：只有同帧
        // 被观察 load 或调用点的传出栈实参槽才通过使用闭包传播它的 value。
        if (NonEscapingFrameStores.count(store) != 0) {
          continue;
        }
        // 帧因其他局部缓冲区逃逸时，顶部已证保留的 callee-saved 序言保存
        // 仍不是观察点：它的值不会被任何 load/ptrtoint 使用观察到。
        if (isProvenCalleeSavedFrameStore(*store)) {
          continue;
        }
        if (isSafeLowLocalFrameStore(*store)) {
          continue;
        }
        initializeAddressChain(store->getPointerOperand(), /*hard=*/true);
        enqueueAtUser(*store, store->getValueOperand(),
                      fullMaskFor(store->getValueOperand()),
                      /*hard=*/true);
        continue;
      }
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
            load->getPointerOperand()->stripPointerCasts());
        if (global != nullptr && Units.count(global) != 0) {
          // 残留的寄存器读（x87/未解析）：边界读，不再往上传。
          continue;
        }
        initializeAddressChain(load->getPointerOperand(), /*hard=*/true);
        continue;
      }
      auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (call == nullptr) {
        continue;
      }
      if (std::optional<NativeRegisterPartialWriteInfo> partial =
              parseNativeRegisterPartialWrite(*call)) {
        enqueue(partial->Value, fullMaskFor(partial->Value),
                /*hard=*/true);
        continue;
      }
      if (parseNativeRegisterPartialRead(*call)) {
        continue;
      }
      std::optional<NativeRegisterBoundaryInfo> boundary =
          parseNativeRegisterBoundary(*call);
      if (boundary) {
        if (boundary->Kind == NativeRegisterBoundaryKind::CallIn) {
          llvm::CallBase *owner = ownerOf(*call, *boundary);
          llvm::Function *callee =
              owner != nullptr ? owner->getCalledFunction() : nullptr;
          bool calleeHasFacts =
              callee != nullptr && !callee->isDeclaration() &&
              Facts.count(callee) != 0;
          // 逐调用点变参个数：不属于固定形参的 call_in 是 `...` 尾巴。
          // 用户只声明了前 N 个尾巴时，序号 >= N 的多余寄存器不作为初始
          // 观察值，避免把调用点没传的寄存器值拉进使用闭包。
          if (owner != nullptr) {
            std::optional<CallsiteVarArgHintCounts> counts =
                readCallsiteVarArgHint(*owner);
            if (counts) {
              std::set<llvm::GlobalVariable *> fixed =
                  fixedParamUnitsForCallee(callee);
              bool isFloat = false;
              std::optional<unsigned> tailIndex =
                  varArgTailIndex(boundary->Global, isFloat, fixed);
              if (tailIndex) {
                const int64_t index = static_cast<int64_t>(*tailIndex);
                if ((!isFloat && counts->Int >= 0 && index >= counts->Int) ||
                    (isFloat && counts->Float >= 0 &&
                     index >= counts->Float)) {
                  continue;
                }
              }
            }
          }
          if (calleeHasFacts) {
            // 内部 vararg 调用点：固定形参通道由 EntryDemanded 反向驱动；
            // 但传给 `...` 尾巴的 call_in 不属于 callee 的入口固定形参，
            // 必须作为初始观察值保留，否则 caller 为变参准备的计算链会被
            // 误判为死值。判据用原始结构效应 RawMayUseEntryMask（未发生
            // 位级裁剪）：range 的位不完全被覆盖就是尾巴。
            bool internalVarArgTail = false;
            if (isNativeVarArgFunction(*callee)) {
              unsigned width = 0;
              auto unitIt = Units.find(boundary->Global);
              if (unitIt != Units.end()) {
                auto widthIt = Widths.find(unitIt->second.Global);
                if (widthIt != Widths.end()) {
                  width = widthIt->second;
                }
              }
              llvm::APInt covered;
              auto fnIt = Facts.find(callee);
              if (fnIt != Facts.end()) {
                auto regIt =
                    fnIt->second.Registers.find(unitNameForGlobal(
                        boundary->Global));
                if (regIt != fnIt->second.Registers.end()) {
                  const llvm::APInt &raw =
                      regIt->second.RawMayUseEntryMask.getBitWidth() != 0
                          ? regIt->second.RawMayUseEntryMask
                          : regIt->second.MayUseEntryMask;
                  covered = normalize(raw, width);
                }
              }
              llvm::APInt range =
                  rangeMask(width, boundary->BitOffset, boundary->BitWidth);
              internalVarArgTail =
                  range.isZero() || (covered & range) != range;
            }
            // 固定槽不在这里观察：它的入口被观察位由 EntryDemanded 反向
            // 驱动（见 addEntryDemanded）。
            if (!internalVarArgTail) {
              continue;
            }
            bool isFloat = false;
            if (!varArgTailIndex(boundary->Global, isFloat, {})) {
              continue;
            }
            // Win64 变参浮点实参同步在 GP 槽传递，va_list 只读 GP home area。
            if (isFloat && Win64Abi) {
              continue;
            }
            // 与 Phase 3 appendVarArgTails 对齐：非本地定义值只有调用者
            // 自己就是 vararg 或该寄存器是调用者固定形参时才转下去。此时
            // caller 的 EntryDemanded 还没算出来，先延迟；等该寄存器满足
            // 固定形参覆盖条件时再由 addEntryDemanded 唤醒。
            if (!isNativeLocalDefinitionValue(boundary->Value,
                                             boundary->Global) &&
                !isNativeVarArgFunction(function)) {
              unsigned width = valueBitWidth(boundary->Value);
              auto widthIt = Widths.find(boundary->Global);
              if (widthIt != Widths.end()) {
                width = widthIt->second;
              }
              llvm::APInt demanded(width, 0);
              auto fnIt = EntryDemanded.find(&function);
              if (fnIt != EntryDemanded.end()) {
                auto regIt = fnIt->second.find(boundary->Global);
                if (regIt != fnIt->second.end()) {
                  demanded = regIt->second;
                }
              }
              bool covered = false;
              if (Options.Sound) {
                covered = !demanded.isZero();
              } else {
                covered =
                    !(demanded & 1).isZero() ||
                    (!demanded.isZero() &&
                     entrySlotAllowsSparseHighBitParam(
                         &function, boundary->Global,
                         factFor(&function, boundary->Global)));
              }
              if (!covered) {
                DeferredInternalVarArgCallIns[&function][boundary->Global]
                    .push_back(boundary->Value);
                continue;
              }
            }
            enqueue(boundary->Value, fullMaskFor(boundary->Value),
                    /*hard=*/false);
          } else if (callee == nullptr) {
            // 间接调用：Phase 1 已经按逐点证据推好了输入槽集合。有该
            // 调用点的 metadata 时只观察其中列出的槽；没有 metadata 的
            // 手写 IR 保持保守行为。
            if (owner != nullptr) {
              auto inputsIt = IndirectCallInputs.find(owner);
              if (inputsIt != IndirectCallInputs.end() &&
                  !indirectInputsConsumeGlobal(inputsIt->second,
                                               boundary->Global)) {
                continue;
              }
            }
            enqueue(boundary->Value, fullMaskFor(boundary->Value),
                    /*hard=*/false);
          } else if (callee->isDeclaration()) {
            SignatureShape shape = externalShapeForCall(*callee);
            if (shape.Params.empty() && !shape.VarArg) {
              // 缺失 metadata（例如裸手写单测）：保留原有保守观察。
              enqueue(boundary->Value, fullMaskFor(boundary->Value),
                      /*hard=*/false);
              demandCrossRegisterEntryVarArgTail(&function, boundary->Value,
                                                 boundary->Global);
              continue;
            }
            if (shapeConsumesGlobal(shape, boundary->Global)) {
              llvm::APInt observed =
                  externalFixedSlotObservedMask(*boundary, shape);
              if (!observed.isZero()) {
                const bool knownPrototype =
                    Prototypes != nullptr &&
                    lookupNativeExternalPrototype(
                        *Prototypes, callee->getName()) != nullptr;
                enqueue(boundary->Value, observed,
                        /*hard=*/knownPrototype);
              }
              continue;
            }
            if (!shape.VarArg) {
              continue;
            }
            // 外部 vararg 尾巴：与 appendVarArgTails 完全一致，只接受
            // 本调用点真正写过的值；未触碰的 entry 不是实参证据。
            // Phase 1 已按逐调用点证据接受并标记的尾巴槽（入口值经
            // callee-saved 转发后本地 SSA 就是同寄存器 entry）必须放行，
            // 不能再被查不到来源证据的 isNativeLocalDefinitionValue 误删。
            const bool phase1AcceptedTail =
                call->getMetadata("notdec.vararg_forwarded_entry") != nullptr;
            bool isFloat = false;
            if (!varArgTailIndex(boundary->Global, isFloat, {}) ||
                (!phase1AcceptedTail &&
                 !isNativeLocalDefinitionValue(boundary->Value,
                                               boundary->Global))) {
              continue;
            }
            // Win64 变参浮点实参同步在 GP 槽传递，跳过 Float 尾巴。
            if (isFloat && Win64Abi) {
              continue;
            }
            enqueue(boundary->Value, fullMaskFor(boundary->Value),
                    /*hard=*/false);
            demandCrossRegisterEntryVarArgTail(&function, boundary->Value,
                                               boundary->Global);
          } else {
            // 内部 callee 但缺结构效应事实：保持原有保守观察。
            enqueue(boundary->Value, fullMaskFor(boundary->Value),
                    /*hard=*/false);
          }
        }
        continue;
      }
      if (!isAnalyzableCall(*call)) {
        // 有副作用的 void LLVM mem intrinsic（memcpy/memset/memmove 家族）：
        // 执行本身可观察，dst/src/len（memset 的 value/len）必须作为初始
        // 观察值入队，指针参数再经地址链拉入整数派生。其余非可分析调用
        // （辅助标记、结果无人观察的纯值 intrinsic）不在此处入队：纯值
        // intrinsic 的操作数由 processValue 在结果被观察时反向传播。
        llvm::Function *callee = call->getCalledFunction();
        bool isMemIntrinsic =
            callee != nullptr && callee->isIntrinsic() &&
            (callee->getName().starts_with("llvm.memcpy") ||
             callee->getName().starts_with("llvm.memset") ||
             callee->getName().starts_with("llvm.memmove"));
        // notdec.sysreg.write.* 写入线程级浮点控制/状态寄存器，也是可观察
        // 副作用：其值实参必须进入初始观察值，否则把入口寄存器写入
        // fpcr/fpsr/MXCSR 的函数会丢掉入口形参。
        bool isSysRegWrite =
            callee != nullptr &&
            isNativeSysRegWriteIntrinsicName(callee->getName());
        if (isMemIntrinsic || isSysRegWrite) {
          for (llvm::Value *arg : call->args()) {
            if (llvm::isa<llvm::MetadataAsValue>(arg)) {
              continue;
            }
            enqueueAtUser(*call, arg, fullMaskFor(arg), /*hard=*/true);
            if (arg->getType()->isPointerTy()) {
              initializeAddressChain(arg, /*hard=*/true);
            }
          }
        }
        continue;
      }
      initializeOutgoingStackArguments(*call, /*hard=*/true);
      for (llvm::Value *arg : call->args()) {
        enqueueAtUser(*call, arg, fullMaskFor(arg), /*hard=*/true);
      }
      // 间接调用的目标操作数同样是调用点必须观察的值：目标来自入口寄存器
      // 时，它必须进入该寄存器的入口活跃性并成为函数指针形参。
      if (call->getCalledFunction() == nullptr ||
          !llvm::isa<llvm::Function>(
              call->getCalledOperand()->stripPointerCasts())) {
        initializeAddressChain(call->getCalledOperand(), /*hard=*/true);
      }
    }
  }
}

void DemandAnalyzer::initializeAddressChain(llvm::Value *value, bool hard) {
  llvm::SmallVector<llvm::Value *, 8> worklist{value};
  llvm::SmallPtrSet<llvm::Value *, 8> seen;
  unsigned budget = 32;
  while (!worklist.empty() && budget-- != 0) {
    llvm::Value *current = worklist.pop_back_val();
    if (current == nullptr || !seen.insert(current).second) {
      continue;
    }
    llvm::Value *stripped = current->stripPointerCasts();
    if (stripped->getType()->isIntegerTy()) {
      enqueue(stripped, fullMaskFor(stripped), hard);
      continue;
    }
    if (!stripped->getType()->isPointerTy()) {
      continue;
    }
    auto *user = llvm::dyn_cast<llvm::User>(stripped);
    if (user == nullptr) {
      continue;
    }
    for (llvm::Value *operand : user->operand_values()) {
      worklist.push_back(operand);
    }
  }
}

bool DemandAnalyzer::initializePrimaryIntegerAbiReturnLive(
    llvm::Function &function) {
  if (Abi.IntegerOutputsInOrder.empty()) {
    return false;
  }
  const AbiFacts::RegisterSlot &slot = Abi.IntegerOutputsInOrder.front();
  llvm::GlobalVariable *global = nullptr;
  for (auto &[candidate, unit] : Units) {
    if (unit.Name == slot.UnitName) {
      global = candidate;
      break;
    }
  }
  if (global == nullptr) {
    return false;
  }
  unsigned width = Widths[global];
  bool narrowHighBits = false;
  if (!Options.Sound && Abi.Inputs.count(slot.UnitName) == 0 &&
      !isNativeVarArgFunction(function)) {
    // 无调用者的根函数不一定是返回值函数：析构 / `_M_erase` 这类 void
    // 函数可能在一条正常 ret 路径上从未写过返回寄存器。结构效应事实里
    // “入口值低字节可以原样到达出口、且从未被读”说明该路径存在，此时不
    // 能注入 ABI 返回槽的出口活跃性。
    if (const SummaryRegisterFact *fact = factFor(&function, global)) {
      if (normalize(fact->MayBeDefinedMask, width).isZero()) {
        return false;
      }
      llvm::APInt rawUse = normalize(
          fact->RawMayUseEntryMask.getBitWidth() != 0
              ? fact->RawMayUseEntryMask
              : fact->MayUseEntryMask,
          width);
      llvm::APInt mayEntry = normalize(fact->MayBeEntryMask, width);
      llvm::APInt lowByte =
          llvm::APInt::getLowBitsSet(width, std::min(width, 8u));
      if (width >= 8 && (rawUse & lowByte).isZero()) {
        if ((mayEntry & lowByte) == lowByte) {
          return false;
        }
      }
      // 判据 A：低 8 位已定值（入口低字节不可能是出口值），但入口
      // [8:32) 的未初始化垃圾可能原样到达出口。典型是 `setcc al; ...;
      // ret` 这类 bool 返回，只应注入低 8 位的返回活跃性。放宽到低字节
      // rawUse 判空后，还必须保守验证低字节出口不依赖 primary 入口，
      // 避免 add/shift 把入口高位带入低字节时误收窄（Add 负例护栏）。
      if (width >= 32 && (rawUse & lowByte).isZero()) {
        llvm::APInt upperTo32 = rangeMask(width, 8, 24);
        if ((mayEntry & lowByte).isZero() &&
            !(mayEntry & upperTo32).isZero() &&
            !exitLowByteMayReachWitnessEntry(function, global, &function,
                                             global)) {
          narrowHighBits = true;
        }
      }
    }
    // 出口值全部来自已知 void 外部调用的 clobber 或未写入的入口值：
    // 该根函数没有真正的返回值，不能注入 ABI 返回槽的出口活跃性。
    std::set<const llvm::Function *> visitedFunctions;
    if (exitRegisterHasOnlyVoidOrEntrySources(function, global,
                                              visitedFunctions)) {
      return false;
    }
    // 只要任意一条正常出口路径的低 8 位明确只来自已知 void/noreturn
    // 调用的 clobber，就说明该根函数没有真正的返回值。
    std::set<const llvm::Function *> anyVoidVisitedFunctions;
    if (exitRegisterHasAnyKnownVoidClobberPath(
            function, global, anyVoidVisitedFunctions)) {
      return false;
    }
    // 判据 B：出口 [8:32) 暴露的是已证保留 callee-saved 寄存器的入口
    // 高位垃圾（典型 `setcc bl; mov eax, ebx; ret`），低 8 位本身不是
    // 来自该入口。不能把高位垃圾当成返回值观察。
    if (!narrowHighBits && width >= 32) {
      std::set<const llvm::Function *> upperVisitedFunctions;
      if (exitUpperBitsReachPreservedCalleeSavedEntry(
              function, global, upperVisitedFunctions)) {
        narrowHighBits = true;
      } else if (const SummaryRegisterFact *fact =
                     factFor(&function, global)) {
        // 判据 B 扩展：高位来自调用后非主整型输出寄存器（如 RDX）的
        // call_out clobber，而低 8 位已本地定值、入口低字节不可能到达
        // 出口。典型 `call; setg dl; mov eax, edx; ret` 的 bool 返回。
        llvm::APInt lowByte =
            llvm::APInt::getLowBitsSet(width, std::min(width, 8u));
        llvm::APInt mayEntry = normalize(fact->MayBeEntryMask, width);
        std::set<const llvm::Function *> nonPrimaryVisitedFunctions;
        if ((mayEntry & lowByte).isZero() &&
            exitUpperBitsReachNonPrimaryIntegerCallClobber(
                function, global, nonPrimaryVisitedFunctions)) {
          narrowHighBits = true;
        }
      }
    }
    // 判据 C：低 8 位出口完全本地定值、与自身入口位级无关，而出口
    // [8:32) 确实被某个具有未初始化高位入口的寄存器（含根函数自身
    // primary 作为 witnessReg 的特例）污染。典型 `setcc al; setcc dl;
    // and/or eax, edx; ret`：32 位合并把入口未初始化高位带进出口，但
    // 返回值只有低 8 位。判据 A、B 都不覆盖这种情况。
    if (!narrowHighBits && width >= 32) {
      if (const SummaryRegisterFact *fact = factFor(&function, global)) {
        llvm::APInt rawUse = normalize(
            fact->RawMayUseEntryMask.getBitWidth() != 0
                ? fact->RawMayUseEntryMask
                : fact->MayUseEntryMask,
            width);
        llvm::APInt mayEntry = normalize(fact->MayBeEntryMask, width);
        llvm::APInt lowByte =
            llvm::APInt::getLowBitsSet(width, std::min(width, 8u));
        if ((mayEntry & lowByte).isZero() &&
            (rawUse & lowByte).isZero() &&
            exitUpperBitsReachUninitializedEntryWithoutLowByte(function,
                                                              global)) {
          narrowHighBits = true;
        }
      }
    }
    // 判据 D（void callee clobber）：根函数自身入口低字节不可能到达出口，
    // 而出口 [8:32) 到达已证 void 返回 callee 的 call_out(@primary)
    // clobber。典型根函数调用 void helper 后直接写低字节 bool 并返回，
    // 高位只是 void callee 改写过的垃圾，不能当成返回值观察。
    if (!narrowHighBits && width >= 32) {
      if (const SummaryRegisterFact *fact = factFor(&function, global)) {
        llvm::APInt mayEntry = normalize(fact->MayBeEntryMask, width);
        llvm::APInt lowByte =
            llvm::APInt::getLowBitsSet(width, std::min(width, 8u));
        if ((mayEntry & lowByte).isZero() &&
            exitUpperBitsReachVoidCalleeClobberWithoutLowByte(function,
                                                              global)) {
          narrowHighBits = true;
        }
      }
    }
  }
  llvm::APInt mask(width, 0);
  if (slot.SizeBits != 0) {
    mask = rangeMask(width, slot.OffsetBits, slot.SizeBits);
  }
  if (mask.isZero()) {
    mask = llvm::APInt::getAllOnes(width);
  }
  if (narrowHighBits) {
    mask = llvm::APInt::getLowBitsSet(width, std::min(width, 8u));
  }
  addLiveOut(&function, global, mask, /*incomingHard=*/true);
  return true;
}

void DemandAnalyzer::initializeAbiReturnLive(llvm::Function &function) {
  bool integerInitialized = false;
  if (!Abi.IntegerOutputsInOrder.empty()) {
    integerInitialized = initializePrimaryIntegerAbiReturnLive(function);
  }
  // 互斥回退：只有主整型返回没有被注入活跃性（整型输出为空或整型返回被
  // 抑制），且非 sound / 非变参根函数，才尝试主浮点 ABI 返回。
  if (!integerInitialized && !Options.Sound &&
      !isNativeVarArgFunction(function)) {
    initializePrimaryFloatAbiReturnLive(function);
  }
}

void DemandAnalyzer::initializeCarrierFirst(llvm::Function &function) {
  auto factsIt = Facts.find(&function);
  if (factsIt == Facts.end()) {
    return;
  }
  for (auto &[global, unit] : Units) {
    if (Ignored.count(unit.Name) != 0 || isSegmentBaseUnit(unit.Name) ||
        Widths[global] > 64) {
      // sound 模式不为 ZMM 这类宽向量初始化 carrier（否则 hexx64 会爆）。
      continue;
    }
    auto regIt = factsIt->second.Registers.find(unit.Name);
    if (regIt == factsIt->second.Registers.end()) {
      continue;
    }
    llvm::APInt defined =
        normalize(regIt->second.MayBeDefinedMask, Widths[global]);
    if (!defined.isZero()) {
      addLiveOut(&function, global, defined, /*incomingHard=*/true);
    }
  }
}

// ReturnEntry 单边并入 EntryDemanded 前的边界闭合判据。callee 入口形参
// 要的位必须在每个内部调用点都有 call_in 通道答得出来；边界两侧不闭合的
// 位只能留在函数体内的寄存器读/返回槽，不能反向扩入口形参。
llvm::APInt DemandAnalyzer::closedReturnEntryBits(llvm::Function *function,
                                  llvm::GlobalVariable *global,
                                  const SummaryRegisterFact &fact,
                                  const llvm::APInt &bits) {
  unsigned width = Widths.at(global);
  llvm::APInt wanted = normalize(bits, width);
  // Phase 1 的原始结构效应入口读为零：emitLocalCallEvidence 从未给任何
  // 调用点建过该寄存器的 call_in。典型是"一条分支写、一条分支不写"的
  // 返回槽：体内从未读过入口值，返回透传位只是隐式的，不能造入口形参。
  if (wanted.isZero() ||
      normalize(fact.MayUseEntryMask, width).isZero()) {
    return llvm::APInt(width, 0);
  }
  auto callersIt = Callers.find(function);
  if (callersIt == Callers.end()) {
    // 没有内部调用点（顶层/导出函数）：没有需要闭合的调用点侧。
    return wanted;
  }
  for (llvm::CallBase *call : callersIt->second) {
    llvm::APInt covered(width, 0);
    auto insIt = CallIns.find(call);
    if (insIt != CallIns.end()) {
      for (auto &[range, node] : insIt->second) {
        (void)node;
        if (range.Global == global) {
          covered |= rangeMask(width, range.BitOffset, range.BitWidth);
        }
      }
    }
    // 逐位收口：某个调用点答不出的位不单边强扩。原始入口读非零时，
    // call_in range 可能比入口读更宽（低位被读、高位是 ReturnEntry），
    // 只要该 range 在调用点存在覆盖，高位也可以经 ReturnEntry 闭合。
    wanted &= covered;
    if (wanted.isZero()) {
      return wanted;
    }
  }
  return wanted;
}

llvm::APInt DemandAnalyzer::abiOutputMask(llvm::GlobalVariable *global) const {
  unsigned width = Widths.at(global);
  llvm::APInt mask(width, 0);
  auto addSlot = [&](const AbiFacts::RegisterSlot &slot) {
    for (auto &[candidate, unit] : Units) {
      if (candidate != global || unit.Name != slot.UnitName) {
        continue;
      }
      if (slot.SizeBits != 0) {
        mask |= rangeMask(width, slot.OffsetBits, slot.SizeBits);
      }
      return;
    }
  };
  for (const AbiFacts::RegisterSlot &slot : Abi.IntegerOutputsInOrder) {
    addSlot(slot);
  }
  for (const AbiFacts::RegisterSlot &slot : Abi.FloatOutputsInOrder) {
    addSlot(slot);
  }
  return mask;
}

void DemandAnalyzer::addLiveOut(llvm::Function *function, llvm::GlobalVariable *global,
                const llvm::APInt &bits, bool incomingHard) {
  unsigned width = Widths.at(global);
  llvm::APInt wanted = normalize(bits, width);
  if (wanted.isZero()) {
    return;
  }
  llvm::APInt &stored = LiveOut[function][global];
  if (stored.getBitWidth() != width) {
    stored = llvm::APInt(width, 0);
  }
  llvm::APInt delta = wanted & ~stored;
  const bool allowHardExit =
      incomingHard &&
      (Options.Sound ||
       hasPinnedReturns(Options, function->getName()) ||
       Abi.InternalReturnRegisters.count(unitNameForGlobal(global)) != 0 ||
       !abiOutputMask(global).isZero());
  llvm::APInt hardDelta(width, 0);
  llvm::APInt *hardStoredPtr = nullptr;
  if (allowHardExit) {
    llvm::APInt &hardStored = HardLiveOut[function][global];
    if (hardStored.getBitWidth() != width) {
      hardStored = llvm::APInt(width, 0);
    }
    hardDelta = wanted & ~hardStored;
    hardStoredPtr = &hardStored;
  }
  if (delta.isZero() && hardDelta.isZero()) {
    return;
  }
  stored |= delta;
  if (hardStoredPtr != nullptr) {
    *hardStoredPtr |= hardDelta;
  }
  llvm::APInt covered(width, 0);
  auto exitsIt = ExitNodes.find(function);
  if (exitsIt != ExitNodes.end()) {
    for (llvm::CallInst *node : exitsIt->second) {
      std::optional<NativeRegisterBoundaryInfo> info =
          parseNativeRegisterBoundary(*node);
      if (!info || info->Global != global) {
        continue;
      }
      llvm::APInt nodeMask =
          rangeMask(width, info->BitOffset, info->BitWidth);
      covered |= nodeMask;
      llvm::APInt softWant = (delta & ~hardDelta) & nodeMask;
      if (!softWant.isZero()) {
        enqueue(info->Value,
                softWant.lshr(info->BitOffset)
                    .zextOrTrunc(info->BitWidth),
                /*hard=*/false);
      }
      llvm::APInt hardWant = hardDelta & nodeMask;
      if (!hardWant.isZero()) {
        enqueue(info->Value,
                hardWant.lshr(info->BitOffset)
                    .zextOrTrunc(info->BitWidth),
                /*hard=*/true);
      }
    }
  }
  llvm::APInt uncovered = delta & ~covered;
  if (!uncovered.isZero()) {
    BoundaryRead[function][global] |= uncovered;
  }
  // 返回槽里"可能还是入口值"的位要反向喂回入口（ReturnEntry 闭合）：
  // LiveOut ∩ MayBeEntry ∩ MayBeDefined 的增量就是需要形参承载的位。
  // 但只允许并入边界两侧真正闭合的位：原始入口读为零（Phase 1 没有给
  // 任何调用点建 call_in）时一位都不并入；原始入口读非零时，还要逐位
  // 确认每个内部调用点都有 call_in 覆盖。
  if (!delta.isZero()) {
    if (const SummaryRegisterFact *fact = factFor(function, global)) {
      llvm::APInt canBeEntry =
          normalize(fact->MayBeEntryMask, width) &
          normalize(fact->MayBeDefinedMask, width);
      llvm::APInt returnEntry = closedReturnEntryBits(
          function, global, *fact, stored & canBeEntry);
      if (!returnEntry.isZero()) {
        addEntryDemanded(function, global, returnEntry,
                         /*closedReturnEntry=*/true,
                         /*explicitInterfaceUse=*/false,
                         /*incomingHard=*/false);
      }
    }
  }
}

// call_in 的值是否（传递地）依赖调用者自身对同一寄存器的入口值。
// done 记录本次查询中已完整探索且未找到入口依赖的值，避免 PHI 网上
// 的兄弟分支重复展开。
bool DemandAnalyzer::valueDependsOnOwnEntry(llvm::Value *value,
                            llvm::GlobalVariable *global, unsigned depth,
                            std::set<const llvm::Value *> &visiting,
                            std::set<const llvm::Value *> &done) {
  if (value == nullptr || depth > 16 || done.count(value) != 0) {
    return false;
  }
  if (!visiting.insert(value).second) {
    return false;
  }
  struct EraseOnReturn {
    std::set<const llvm::Value *> &Visited;
    const llvm::Value *Key;
    ~EraseOnReturn() { Visited.erase(Key); }
  } eraseOnReturn{visiting, value};

  bool depends = false;
  if (auto *call = llvm::dyn_cast<llvm::CallInst>(value)) {
    std::optional<NativeRegisterBoundaryInfo> info =
        parseNativeRegisterBoundary(*call);
    if (info && info->Global == global) {
      if (info->Kind == NativeRegisterBoundaryKind::Entry) {
        depends = true;
      } else if ((info->Kind == NativeRegisterBoundaryKind::CallIn ||
                  info->Kind == NativeRegisterBoundaryKind::CallOut) &&
                 info->Value != nullptr) {
        // CallOut 同样追踪 pre-call 值：对 Abi.Unaffected 寄存器，中间
        // 调用不定义该寄存器，其 call_out 值仍透传调用前的值（可能即
        // 本函数入口值）。只认 CallIn 会把这类链误判为本地闭合。
        depends = valueDependsOnOwnEntry(info->Value, global, depth + 1,
                                         visiting, done);
      }
    }
  } else if (auto *load = llvm::dyn_cast<llvm::LoadInst>(value)) {
    depends = load->getPointerOperand()->stripPointerCasts() == global;
  } else if (auto *inst = llvm::dyn_cast<llvm::Instruction>(value)) {
    for (llvm::Value *operand : inst->operand_values()) {
      if (!llvm::isa<llvm::Constant>(operand) &&
          valueDependsOnOwnEntry(operand, global, depth + 1, visiting,
                                 done)) {
        depends = true;
        break;
      }
    }
  }
  if (!depends) {
    done.insert(value);
  }
  return depends;
}

// 防放大闭合护栏（仅 !Sound 时由调用方启用）：沿 Callers 做带记忆化 DFS，
// 判断把当前函数的 Abi.Unaffected 入口需求提升为 EntryDemanded 后，是否
// 会被透传到一个无法承接它的 External 调用者。若当前函数本身是
// External，或任一调用点的 call_in 对该寄存器依赖调用者入口（或缺少
// call_in 覆盖），且该依赖链能到达 External 调用者，则返回 true。链在
// 某个 call_in 值完全由本地 SSA 值组成的调用者处闭合时停止。
// 无非自递归内部调用者的 fn（根函数 / 间接调用回调，如 @llvm.used 中
// 的 qsort 比较器）同样返回 true：外部/间接调用点不可能为它改签名传
// Abi.Unaffected 寄存器。
bool DemandAnalyzer::unaffectedParamReachesUnclosableExternal(
    llvm::Function *function, llvm::GlobalVariable *global) {
  if (function == nullptr || global == nullptr) {
    return false;
  }
  std::pair<llvm::Function *, llvm::GlobalVariable *> cacheKey{function,
                                                                global};
  auto cacheIt = UnaffectedExternalCache.find(cacheKey);
  if (cacheIt != UnaffectedExternalCache.end()) {
    return cacheIt->second;
  }
  auto conventionOf = [this](llvm::Function *fn) {
    return abiConventionFor(*fn, /*abiForAllFunctions=*/false,
                            &Options.ForcedExternalAbiFunctions,
                            &Options.ForcedInternalAbiFunctions);
  };
  bool result = conventionOf(function) == AbiConvention::External;
  if (!result) {
    std::map<llvm::Function *, bool> memo;
    std::set<llvm::Function *> visiting;
    std::function<bool(llvm::Function *)> dfs =
        [&](llvm::Function *fn) -> bool {
      auto memoIt = memo.find(fn);
      if (memoIt != memo.end()) {
        return memoIt->second;
      }
      if (!visiting.insert(fn).second) {
        // 递归环回边：不单独构成 External 证据，外层调用点仍会判定。
        return false;
      }
      bool reaches = false;
      bool sawNonSelfCaller = false;
      auto callersIt = Callers.find(fn);
      if (callersIt != Callers.end()) {
        for (llvm::CallBase *call : callersIt->second) {
          llvm::Function *caller = call->getFunction();
          if (caller == nullptr || caller == fn) {
            continue;
          }
          sawNonSelfCaller = true;
          bool hasCallIn = false;
          bool dependsOnCallerEntry = false;
          auto insIt = CallIns.find(call);
          if (insIt != CallIns.end()) {
            for (auto &[range, node] : insIt->second) {
              if (range.Global != global) {
                continue;
              }
              hasCallIn = true;
              std::optional<NativeRegisterBoundaryInfo> info =
                  parseNativeRegisterBoundary(*node);
              llvm::Value *value = info ? info->Value : nullptr;
              std::set<const llvm::Value *> visiting;
              std::set<const llvm::Value *> done;
              if (value != nullptr &&
                  valueDependsOnOwnEntry(value, global, /*depth=*/0,
                                         visiting, done)) {
                dependsOnCallerEntry = true;
                break;
              }
            }
          }
          // 缺 call_in 覆盖，或 call_in 值依赖调用者自身入口值时继续
          // 向上 DFS；call_in 值完全由调用者本地 SSA 值组成时在此闭合。
          // 注意不能用 MayBeDefinedMask 判闭合：Unaffected 寄存器的该
          // 掩码恒为 0（summary 按 ABI 保证抑制），会误拒所有链路。
          if (!hasCallIn) {
            dependsOnCallerEntry = true;
          }
          if (!dependsOnCallerEntry) {
            continue;
          }
          if (conventionOf(caller) == AbiConvention::External ||
              dfs(caller)) {
            reaches = true;
            break;
          }
        }
      }
      if (callersIt == Callers.end() || !sawNonSelfCaller) {
        // 无内部直接调用者的根函数 / 间接调用回调：没有内部调用点
        // 可以为它补传 Abi.Unaffected 实参，视为不可闭合。
        reaches = true;
      }
      visiting.erase(fn);
      memo[fn] = reaches;
      return reaches;
    };
    result = dfs(function);
  }
  UnaffectedExternalCache[cacheKey] = result;
  return result;
}

// ABI 入口是否从 bit 0 开始读取。Phase 1 原始结构效应
// RawMayUseEntryMask 是未被值层裁剪的入口读集合：真正的入口参数槽
// （如 RSI/R10 上执行 `and %esi, 0x80000`）入口读从 bit 0 起算，原始
// 掩码必含 bit 0；而先写低位再读高位的真中段访问（如 RDI 上先写 AL
// 再读 EAX，或仅 offset > 0 的入口）原始掩码不含 bit 0。该判据与
// RegisterSignatureSlots 的 rawStartsAtZero 判据一致，保证边界两侧对
// “是否建形参”的判断不会分叉。
bool DemandAnalyzer::entryReadStartsAtBitZero(
    llvm::GlobalVariable *global,
    const SummaryRegisterFact *fact) const {
  if (global == nullptr || fact == nullptr) {
    return false;
  }
  auto widthIt = Widths.find(global);
  if (widthIt == Widths.end()) {
    return false;
  }
  unsigned width = widthIt->second;
  const llvm::APInt &raw =
      fact->RawMayUseEntryMask.getBitWidth() != 0
          ? fact->RawMayUseEntryMask
          : fact->MayUseEntryMask;
  llvm::APInt rawMask = normalize(raw, width);
  return !rawMask.isZero() && rawMask[0];
}

// 该寄存器能否作为 function 的入口参数槽承载稀疏高位需求。判据与
// RegisterSignatureSlots.cpp 的 shapeForInternalFunction 建形参条件一致：
//   - ST0/ST1 是 x87 窗口内的调用点垃圾值，不能因
//     InternalReturnRegisters 中有 ST0 而成为入口形参；
//   - 遵守 ABI（External）的函数只接受 cspec 标注的 Abi.Inputs；
//   - 接口可改（Internal）的函数接受 InternalParamRegisters、
//     InternalReturnRegisters 或 isValueCarryingRegisterName（浮点槽也在
//     InternalParamRegisters/InternalReturnRegisters 中）；
//   - 原始结构效应入口读必须从 bit 0 开始，保证 R12[8:32) 与先写 AL
//     再读 EAX 等真正的中段访问仍被拒绝。
bool DemandAnalyzer::entrySlotAllowsSparseHighBitParam(
    llvm::Function *function, llvm::GlobalVariable *global,
    const SummaryRegisterFact *fact) const {
  if (function == nullptr || global == nullptr) {
    return false;
  }
  std::string name = unitNameForGlobal(global);
  if (name.empty() || name == "ST0" || name == "ST1") {
    return false;
  }
  AbiConvention own = abiConventionFor(
      *function, /*abiForAllFunctions=*/false,
      &Options.ForcedExternalAbiFunctions,
      &Options.ForcedInternalAbiFunctions);
  if (own == AbiConvention::External) {
    if (Abi.Inputs.count(name) == 0) {
      return false;
    }
  } else if (Abi.InternalParamRegisters.count(name) == 0 &&
             Abi.InternalReturnRegisters.count(name) == 0 &&
             !isValueCarryingRegisterName(name)) {
    return false;
  }
  return entryReadStartsAtBitZero(global, fact);
}

void DemandAnalyzer::addEntryDemanded(llvm::Function *function, llvm::GlobalVariable *global,
                      const llvm::APInt &bits,
                      bool closedReturnEntry,
                      bool explicitInterfaceUse,
                      bool incomingHard) {
  unsigned width = Widths.at(global);
  llvm::APInt wanted = normalize(bits, width);
  if (wanted.isZero()) {
    return;
  }
  // 入口被观察位有两类来源：
  // - 普通入口读：由 Entry 边界节点/实际使用传播过来，只放行原始结构
  //   效应 MayUseEntryMask 里确实被读过的位。MayUseEntry 是前向 effect
  //   分析在原 IR 上算出来的入口读集合，它把 callee-saved 的保存/恢复
  //   （存到栈槽再读回）识别成存储值、不算语义读；局部 SSA 把保存写变回
  //   普通 store 后这些位会重新看起来像"被观察"，必须过滤掉，否则接口里
  //   凭空多出 RBX/RBP/R12-R15 形参。
  // - ReturnEntry 返回透传位：由 addLiveOut 按"原始入口读非零 + 每个内部
  //   调用点都有 call_in 覆盖"逐位闭合后传入，closedReturnEntry=true。
  //   这些位可以超出 MayUseEntryMask 的位级范围（低位被读、高位透传），
  //   但必须已经通过边界两侧闭合验证。
  // - 跨寄存器 Entry 变参尾参：值图显式把另一寄存器的入口值搬进外部 vararg
  //   尾槽时，传进来的位本身就是接口依赖；explicitInterfaceUse=true 不再用
  //   MayUseEntryMask 裁剪（Phase 1 结构效应可能只记录中段/漏掉转发边），
  //   但仍按自然 ABI 宽度从 bit 0 包络后再写 EntryDemanded。
  {
    llvm::APInt &observed = EntryObserved[function][global];
    if (observed.getBitWidth() != width) {
      observed = llvm::APInt(width, 0);
    }
    observed |= wanted;
  }
  const SummaryRegisterFact *fact = factFor(function, global);
  if (fact != nullptr && !closedReturnEntry && !explicitInterfaceUse) {
    // 普通入口读只放行原始结构效应里确实被读过的位。局部 SSA 会给返回槽
    // 的"未写路径"造入口节点（%R.entry），这些位 MayUseEntryMask=0；
    // 若拿 live & canBeEntry 兜底，就会把没有 call_in 通道的返回透传位
    // 从 Entry 节点单边拉成形参。已经在 addLiveOut 里按调用点 call_in
    // 覆盖闭合验证过的 ReturnEntry 位走 closedReturnEntry，不受此限。
    llvm::APInt allowed = normalize(fact->MayUseEntryMask, width);
    wanted &= allowed;
    if (wanted.isZero()) {
      return;
    }
  }
  // 防放大闭合护栏：非 Sound 模式下，Abi.Unaffected 入口需求若沿
  // 调用链到达无法承接的 External 调用者，拒绝提升为 EntryDemanded
  // （EntryObserved 已在上面如实记录）。留在单点内部读，绝不向多个
  // External 调用者放大。closedReturnEntry 已逐调用点闭合验证，不受此限。
  if (!Options.Sound && !closedReturnEntry && function != nullptr &&
      Abi.Unaffected.count(unitNameForGlobal(global)) != 0 &&
      unaffectedParamReachesUnclosableExternal(function, global)) {
    return;
  }
  llvm::APInt &stored = EntryDemanded[function][global];
  if (stored.getBitWidth() != width) {
    stored = llvm::APInt(width, 0);
  }
  llvm::APInt delta = wanted & ~stored;
  const bool allowHardCallIn =
      incomingHard &&
      (Options.Sound ||
       hasPinnedParams(Options, function->getName()) ||
       (!closedReturnEntry &&
        Abi.Inputs.count(unitNameForGlobal(global)) != 0));
  llvm::APInt hardDelta(width, 0);
  llvm::APInt *hardStoredPtr = nullptr;
  if (allowHardCallIn) {
    llvm::APInt &hardStored = HardEntryDemanded[function][global];
    if (hardStored.getBitWidth() != width) {
      hardStored = llvm::APInt(width, 0);
    }
    hardDelta = wanted & ~hardStored;
    hardStoredPtr = &hardStored;
  }
  if (delta.isZero() && hardDelta.isZero()) {
    return;
  }
  bool hadLowBit = !(stored & 1).isZero();
  stored |= delta;
  if (hardStoredPtr != nullptr) {
    *hardStoredPtr |= hardDelta;
  }
  bool hasLowBit = !(stored & 1).isZero();
  // 默认（非 sound）模式按 Arch2.md §10.1 的槽位起点约束：入口形参掩码
  // 必须覆盖 bit 0 才会建形参。中段起点（例如 R12[8:32)）只是寄存器内部
  // 的使用位，不是调用者需要在 call_in 上承载的入口形参；把它反向传播
  // 到 caller 会经循环 PHI 拉活 caller 的返回槽，形成正反馈环。
  // EntryObserved 已在上面如实记录，这里只门控向 CallIns 的反向传播。
  // 例外：该寄存器能作为 function 的入口参数槽（按 Phase 3 的
  // convention 规则，见 entrySlotAllowsSparseHighBitParam）且原始入口读
  // 从 bit 0 开始时（如 RSI/R10 上 `and %esi, 0x80000` 只观察 bit 19），
  // 稀疏高位只是真实形参的位级投影，允许其正常传播到 caller call_in；
  // RegisterSignatureSlots 会经 naturalAbiEnvelope 把它收口成从 bit 0 起
  // 的自然宽度形参槽（如 i32）。ST0/ST1、不可作为入口参数槽的寄存器
  // （如遵守 ABI 函数的非输入寄存器）与真正的 offset > 0 中段入口读仍
  // 保持原有门控不变。
  if (!Options.Sound && !hasLowBit) {
    if (!entrySlotAllowsSparseHighBitParam(function, global, fact)) {
      return;
    }
  }
  // 内部 vararg 尾巴里不是本地定义值的透传槽，初始化时因为 caller 还没有
  // 该寄存器的固定入口形参而被延迟观察。现在该寄存器已满足固定形参覆盖
  // 条件（bit 0 已进入形参掩码，或稀疏高位经同一
  // entrySlotAllowsSparseHighBitParam 判定会由 Phase 3 建形参），这些
  // call_in 必须重新进入观察集合。
  auto deferredFnIt = DeferredInternalVarArgCallIns.find(function);
  if (deferredFnIt != DeferredInternalVarArgCallIns.end()) {
    auto deferredIt = deferredFnIt->second.find(global);
    if (deferredIt != deferredFnIt->second.end()) {
      for (llvm::Value *value : deferredIt->second) {
        enqueue(value, fullMaskFor(value), /*hard=*/false);
      }
      deferredFnIt->second.erase(deferredIt);
    }
  }
  llvm::APInt propagate = delta;
  // bit 0 是后来才被真正需要时，之前被门控掉的中段位必须一次性补传：
  // 用当前完整的 EntryDemanded（= 有效形参掩码）重新传播，而不是只传
  // 本次新增的 bit 0。
  if (!Options.Sound && !hadLowBit && hasLowBit) {
    propagate = stored;
  }
  // Hard 与 Soft 分开补传：先前以 Soft 进过 EntryDemanded 的位，后来
  // 真正收到 Hard 观察时 delta 为 0 但 hardDelta 非 0，仍要沿 Hard
  // 通道增量补发，不能因为 delta 为空而丢掉这次硬度提升。
  propagate |= hardDelta;
  llvm::APInt hardPropagate(width, 0);
  if (allowHardCallIn && hardStoredPtr != nullptr) {
    hardPropagate = *hardStoredPtr & propagate;
  }
  auto callersIt = Callers.find(function);
  if (callersIt == Callers.end()) {
    return;
  }
  for (llvm::CallBase *call : callersIt->second) {
    llvm::APInt remaining = propagate;
    auto insIt = CallIns.find(call);
    if (insIt != CallIns.end()) {
      for (auto &[range, node] : insIt->second) {
        if (range.Global != global) {
          continue;
        }
        llvm::APInt nodeMask =
            rangeMask(width, range.BitOffset, range.BitWidth);
        llvm::APInt want = remaining & nodeMask;
        if (want.isZero()) {
          continue;
        }
        llvm::APInt wantHard = hardPropagate & nodeMask;
        llvm::APInt wantSoft = want & ~wantHard;
        if (!wantSoft.isZero()) {
          enqueue(
              node->getArgOperand(2),
              wantSoft.lshr(range.BitOffset).zextOrTrunc(range.BitWidth),
              /*hard=*/false);
        }
        if (!wantHard.isZero()) {
          enqueue(
              node->getArgOperand(2),
              wantHard.lshr(range.BitOffset).zextOrTrunc(range.BitWidth),
              /*hard=*/true);
        }
        remaining &= ~nodeMask;
      }
    }
    if (!remaining.isZero()) {
      ++MissingEntryChannelBits;
      CallsiteFacts[call].MissingEntry[
          unitNameForGlobal(global)] |= remaining;
      if (Options.PrintSummary) {
        llvm::errs() << "demand analysis: missing call_in channel fn="
                     << function->getName() << " reg="
                     << unitNameForGlobal(global) << " bits=0x";
        llvm::SmallVector<char, 32> text;
        remaining.toStringUnsigned(text, 16);
        llvm::errs() << llvm::StringRef(text.data(), text.size()) << "\n";
      }
    }
  }
}

// 把 value 的被观察位沿 cast/freeze/phi/select/常量位运算（与 Phase 3
// appendVarArgTails 接受的跨寄存器 Entry 尾巴同源）传到唯一的 Entry 边界，
// 合并成源寄存器的位坐标掩码。任一分支追不到 Entry 或来源寄存器不一致时
// 返回 false；位运算把被观察位掩成 0 时仍返回 true（sourceBits 为空）。
bool DemandAnalyzer::traceCrossRegisterEntryTailValue(
    llvm::Value *value, const llvm::APInt &demandedBits,
    llvm::GlobalVariable *slotGlobal, llvm::GlobalVariable *&source,
    llvm::APInt &sourceBits, std::set<llvm::Value *> &active) {
  if (value == nullptr || !active.insert(value).second) {
    return false;
  }
  struct EraseOnExit {
    std::set<llvm::Value *> &Active;
    llvm::Value *Key;
    ~EraseOnExit() { Active.erase(Key); }
  } eraseOnExit{active, value};

  unsigned width = valueBitWidth(value);
  if (width == 0) {
    return false;
  }
  llvm::APInt bits = normalize(demandedBits, width);
  if (auto *call = llvm::dyn_cast<llvm::CallBase>(value)) {
    std::optional<NativeRegisterBoundaryInfo> info =
        parseNativeRegisterBoundary(*call);
    if (!info || info->Kind != NativeRegisterBoundaryKind::Entry ||
        info->Global == nullptr || info->Global == slotGlobal) {
      return false;
    }
    if (source != nullptr && source != info->Global) {
      return false;
    }
    auto widthIt = Widths.find(info->Global);
    if (widthIt == Widths.end() || widthIt->second == 0) {
      return false;
    }
    source = info->Global;
    unsigned regWidth = widthIt->second;
    llvm::APInt placed = bits.zextOrTrunc(regWidth);
    if (info->BitOffset != 0) {
      placed = placed.shl(info->BitOffset);
    }
    sourceBits |= placed.zextOrTrunc(regWidth);
    return true;
  }
  if (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
    llvm::Value *operand = cast->getOperand(0);
    llvm::APInt operandBits = bits;
    switch (cast->getOpcode()) {
    case llvm::Instruction::Trunc:
    case llvm::Instruction::BitCast:
    case llvm::Instruction::ZExt:
      break;
    case llvm::Instruction::SExt: {
      unsigned srcWidth = valueBitWidth(operand);
      if (srcWidth == 0) {
        return false;
      }
      operandBits = bits.zextOrTrunc(srcWidth);
      llvm::APInt high =
          bits & ~llvm::APInt::getLowBitsSet(bits.getBitWidth(), srcWidth);
      if (!high.isZero()) {
        operandBits |= llvm::APInt::getSignMask(srcWidth);
      }
      break;
    }
    default:
      return false;
    }
    return traceCrossRegisterEntryTailValue(operand, operandBits, slotGlobal,
                                            source, sourceBits, active);
  }
  if (auto *freeze = llvm::dyn_cast<llvm::FreezeInst>(value)) {
    return traceCrossRegisterEntryTailValue(freeze->getOperand(0), bits,
                                            slotGlobal, source, sourceBits,
                                            active);
  }
  if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
    for (llvm::Value *incoming : phi->incoming_values()) {
      if (!traceCrossRegisterEntryTailValue(incoming, bits, slotGlobal,
                                            source, sourceBits, active)) {
        return false;
      }
    }
    return true;
  }
  if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
    return traceCrossRegisterEntryTailValue(
               select->getTrueValue(), bits, slotGlobal, source, sourceBits,
               active) &&
           traceCrossRegisterEntryTailValue(
               select->getFalseValue(), bits, slotGlobal, source, sourceBits,
               active);
  }
  if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
    llvm::Value *constantOperand = nullptr;
    if (llvm::isa<llvm::Constant>(binary->getOperand(0))) {
      constantOperand = binary->getOperand(0);
    } else if (llvm::isa<llvm::Constant>(binary->getOperand(1))) {
      constantOperand = binary->getOperand(1);
    }
    if (constantOperand == nullptr) {
      return false;
    }
    llvm::Value *other =
        constantOperand == binary->getOperand(0) ? binary->getOperand(1)
                                                 : binary->getOperand(0);
    if (llvm::isa<llvm::Constant>(other)) {
      return false;
    }
    llvm::APInt operandBits = bits;
    switch (binary->getOpcode()) {
    case llvm::Instruction::And:
      if (auto *constant =
              llvm::dyn_cast<llvm::ConstantInt>(constantOperand)) {
        operandBits = bits & normalize(constant->getValue(), width);
      }
      break;
    case llvm::Instruction::Or:
    case llvm::Instruction::Xor:
      break;
    case llvm::Instruction::LShr:
      if (auto *shift =
              llvm::dyn_cast<llvm::ConstantInt>(constantOperand)) {
        unsigned amount = static_cast<unsigned>(shift->getLimitedValue());
        unsigned srcWidth = valueBitWidth(other);
        if (srcWidth == 0 || amount >= srcWidth) {
          return false;
        }
        operandBits = bits.shl(amount).zextOrTrunc(srcWidth);
      }
      break;
    case llvm::Instruction::Shl:
      if (auto *shift =
              llvm::dyn_cast<llvm::ConstantInt>(constantOperand)) {
        unsigned amount = static_cast<unsigned>(shift->getLimitedValue());
        if (amount >= bits.getBitWidth()) {
          return false;
        }
        operandBits = bits.lshr(amount);
      }
      break;
    case llvm::Instruction::AShr:
      operandBits = fullMaskFor(other);
      break;
    default:
      return false;
    }
    return traceCrossRegisterEntryTailValue(other, operandBits, slotGlobal,
                                            source, sourceBits, active);
  }
  return false;
}

// 外部 vararg 尾巴里的跨寄存器 Entry 值：把值图上的源寄存器依赖按自然
// ABI 宽度（从 bit 0 包络）显式并入 EntryDemanded，并借现有双向不动点
// 反传给所有 caller。这样入口形参槽与调用点 call_in 需求都由 Phase 2
// 统一闭合，不再需要 Phase 3 事后修改 shape.Params。
void DemandAnalyzer::demandCrossRegisterEntryVarArgTail(llvm::Function *function,
                                        llvm::Value *value,
                                        llvm::GlobalVariable *slotGlobal) {
  if (function == nullptr || value == nullptr || slotGlobal == nullptr) {
    return;
  }
  llvm::GlobalVariable *source = nullptr;
  llvm::APInt sourceBits;
  std::set<llvm::Value *> active;
  if (!traceCrossRegisterEntryTailValue(value, fullMaskFor(value),
                                        slotGlobal, source, sourceBits,
                                        active)) {
    return;
  }
  if (source == nullptr || source == slotGlobal) {
    return;
  }
  auto widthIt = Widths.find(source);
  if (widthIt == Widths.end() || widthIt->second == 0) {
    return;
  }
  unsigned regWidth = widthIt->second;
  unsigned activeBits = normalize(sourceBits, regWidth).getActiveBits();
  unsigned envelopeWidth =
      naturalAbiEnvelopeWidth(activeBits, regWidth);
  if (envelopeWidth == 0) {
    return;
  }
  llvm::APInt envelope =
      llvm::APInt::getLowBitsSet(regWidth, envelopeWidth);
  addEntryDemanded(function, source, envelope,
                   /*closedReturnEntry=*/false,
                   /*explicitInterfaceUse=*/true,
                   /*incomingHard=*/false);
}

void DemandAnalyzer::processCallOut(llvm::CallInst *node,
                    const NativeRegisterBoundaryInfo &info,
                    const llvm::APInt &bits, bool hard) {
  llvm::Function *caller = node->getFunction();
  unsigned width = Widths.at(info.Global);
  llvm::APInt nodeMask = rangeMask(width, info.BitOffset, info.BitWidth);
  // 统一换到寄存器坐标再和 MayBeDefined / ABI 输出掩码求交。
  // 先扩到寄存器宽度再移位：bits 只有 node 宽度，直接 shl 会把位丢掉。
  llvm::APInt wanted =
      bits.zextOrTrunc(width).shl(info.BitOffset) & nodeMask;
  if (wanted.isZero()) {
    return;
  }
  llvm::APInt &nodeObserved = CallOutObserved[node];
  if (nodeObserved.getBitWidth() != info.BitWidth) {
    nodeObserved = llvm::APInt(info.BitWidth, 0);
  }
  nodeObserved |= bits.zextOrTrunc(info.BitWidth);
  llvm::CallBase *owner = ownerOf(*node, info);
  llvm::Function *callee =
      owner != nullptr ? owner->getCalledFunction() : nullptr;
  const SummaryRegisterFact *calleeFact =
      callee != nullptr ? factFor(callee, info.Global) : nullptr;
  if (callee != nullptr && !callee->isDeclaration() &&
      Facts.count(callee) != 0) {
    llvm::APInt defined(width, 0);
    if (calleeFact != nullptr) {
      defined = normalize(calleeFact->MayBeDefinedMask, width) & nodeMask;
    }
    llvm::APInt writeBits = wanted & defined;
    if (!writeBits.isZero()) {
      const std::string calleeUnitName = unitNameForGlobal(info.Global);
      llvm::APInt hardWriteBits(width, 0);
      auto hardIt = HardDemand.find(node);
      if (hardIt != HardDemand.end()) {
        llvm::APInt hardWanted =
            hardIt->second.zextOrTrunc(width).shl(info.BitOffset) & nodeMask;
        hardWriteBits = writeBits & hardWanted;
      }
      llvm::APInt softOnlyWriteBits = writeBits & ~hardWriteBits;
      llvm::APInt mayEntry =
          calleeFact != nullptr
              ? normalize(calleeFact->MayBeEntryMask, width)
              : llvm::APInt::getAllOnes(width);
      // 与 RegisterSignatureSlots.cpp shapeForInternalFunction 保持同一
      // 返回槽边界：External 约定函数只允许 ABI Outputs /
      // InternalReturnRegisters（含 Unaffected/ST0）作返回槽；非 ABI
      // caller-saved 位在 Phase 3 会被 shape 丢弃，因此 Phase 2 不得把
      // 它们注入 External callee 的 LiveOut，否则会观察其 exit anchor 并
      // 经 processCallOut 反向污染内部 callee 的 LiveOut/Returns。
      const bool calleeIsAbiExternal =
          abiConventionFor(*callee, /*abiForAllFunctions=*/false,
                           &Options.ForcedExternalAbiFunctions,
                           &Options.ForcedInternalAbiFunctions) ==
          AbiConvention::External;
      auto calleePinIt =
          Options.PinnedSignatures.find(callee->getName().str());
      const bool calleeHasPinnedReturns =
          calleePinIt != Options.PinnedSignatures.end() &&
          calleePinIt->second.Returns.has_value();
      const bool nonAbiExternalReturn =
          !Options.Sound &&
          calleeIsAbiExternal &&
          !calleeHasPinnedReturns &&
          Abi.InternalReturnRegisters.count(calleeUnitName) == 0;
      const bool isTier2NonAbiReturn =
          !Options.Sound &&
          !calleeIsAbiExternal &&
          !calleeHasPinnedReturns &&
          Abi.InternalReturnRegisters.count(calleeUnitName) == 0 &&
          abiOutputMask(info.Global).isZero();
      if (calleeHasPinnedReturns) {
        llvm::APInt pinnedMask(width, 0);
        for (const NativeRegisterSlotSpec &spec :
             *calleePinIt->second.Returns) {
          std::optional<NativeSignatureSlot> slot =
              explicitRegisterSlot(spec, Units, Module);
          if (!slot || slot->Unit == nullptr ||
              slot->Unit->Global != info.Global) {
            continue;
          }
          pinnedMask |=
              rangeMask(width, slot->OffsetBits, slot->SizeBits);
        }
        llvm::APInt allowedHard = hardWriteBits & pinnedMask;
        llvm::APInt allowedSoft = softOnlyWriteBits & pinnedMask;
        if (!allowedHard.isZero()) {
          addLiveOut(callee, info.Global, allowedHard,
                     /*incomingHard=*/true);
        }
        if (!allowedSoft.isZero()) {
          addLiveOut(callee, info.Global, allowedSoft,
                     /*incomingHard=*/false);
        }
        llvm::APInt acceptedPinned = allowedHard | allowedSoft;
        if (!acceptedPinned.isZero()) {
          auto boundaryIt = BoundaryRead.find(caller);
          if (boundaryIt != BoundaryRead.end()) {
            auto regIt = boundaryIt->second.find(info.Global);
            if (regIt != boundaryIt->second.end() &&
                regIt->second.getBitWidth() == width) {
              regIt->second &= ~acceptedPinned;
            }
          }
        }
        llvm::APInt blockedPinned = writeBits & ~acceptedPinned;
        if (!blockedPinned.isZero()) {
          BoundaryRead[caller][info.Global] |= blockedPinned;
        }
      } else if (isTier2NonAbiReturn) {
        // Tier 2 非 ABI 返回槽准入：只有调用点存在 Hard 语义观察、callee
        // 对这些位是本地 Must-Def、且出口不是纯非 ABI clobber/入口来源时，
        // 才允许注入 callee LiveOut；其余位落 caller 边界读，绝不跨函数
        // 污染或沿 exit 链式传播。
        llvm::APInt allowedTier2 = hardWriteBits & ~mayEntry;
        if (!allowedTier2.isZero() && calleeFact != nullptr &&
            calleeFact->ExitOnlyNonAbiClobberOrEntry) {
          allowedTier2.clearAllBits();
        }
        if (!allowedTier2.isZero()) {
          addLiveOut(callee, info.Global, allowedTier2,
                     /*incomingHard=*/false);
          auto boundaryIt = BoundaryRead.find(caller);
          if (boundaryIt != BoundaryRead.end()) {
            auto regIt = boundaryIt->second.find(info.Global);
            if (regIt != boundaryIt->second.end() &&
                regIt->second.getBitWidth() == width) {
              regIt->second &= ~allowedTier2;
            }
          }
        }
        llvm::APInt blockedBits = writeBits & ~allowedTier2;
        if (!blockedBits.isZero()) {
          BoundaryRead[caller][info.Global] |= blockedBits;
        }
      } else if (nonAbiExternalReturn) {
        BoundaryRead[caller][info.Global] |= writeBits;
      } else if (!Options.Sound &&
                 !calleeHasPinnedReturns &&
                 isFloatAbiOutputUnit(Abi, calleeUnitName)) {
        if (calleeFact != nullptr &&
            calleeFact->ExitOnlyNonFloatClobberOrEntry) {
          // 浮点 ABI 输出槽护栏 A：callee 出口只来自入口/已知非浮点
          // 外部 clobber，整段拦截为 caller 边界读，绝不为纯整数函数
          // 伪造浮点返回槽（包括 caller 的 Hard 观察）。
          BoundaryRead[caller][info.Global] |= writeBits;
        } else {
          llvm::APInt allowedSoftFloat =
              softOnlyWriteBits & ~mayEntry;
          llvm::APInt blockedSoftFloat =
              softOnlyWriteBits & mayEntry;
          if (!hardWriteBits.isZero()) {
            addLiveOut(callee, info.Global, hardWriteBits,
                       /*incomingHard=*/true);
          }
          if (!allowedSoftFloat.isZero()) {
            addLiveOut(callee, info.Global, allowedSoftFloat,
                       /*incomingHard=*/false);
          }
          if (!blockedSoftFloat.isZero()) {
            BoundaryRead[caller][info.Global] |= blockedSoftFloat;
          }
          llvm::APInt accepted = hardWriteBits | allowedSoftFloat;
          if (!accepted.isZero()) {
            auto boundaryIt = BoundaryRead.find(caller);
            if (boundaryIt != BoundaryRead.end()) {
              auto regIt = boundaryIt->second.find(info.Global);
              if (regIt != boundaryIt->second.end() &&
                  regIt->second.getBitWidth() == width) {
                regIt->second &= ~accepted;
              }
            }
          }
        }
      } else if (!Options.Sound &&
                 !calleeHasPinnedReturns &&
                 isSecondaryIntegerAbiOutputUnit(Abi, calleeUnitName)) {
        if (calleeFact != nullptr &&
            calleeFact->ExitOnlySecondaryIntClobberOrEntry) {
          // 次级整数 ABI 输出槽护栏 A：callee 出口只来自入口/已知不返回
          // 次级整数槽的外部 clobber，整段拦截为 caller 边界读，绝不给
          // 纯 clobber/入口透传函数伪造 {i64,i64}/{i32,i32} 返回。
          BoundaryRead[caller][info.Global] |= writeBits;
        } else {
          llvm::APInt allowedSoftSecondary = softOnlyWriteBits & ~mayEntry;
          llvm::APInt blockedSoftSecondary = softOnlyWriteBits & mayEntry;
          if (!hardWriteBits.isZero()) {
            addLiveOut(callee, info.Global, hardWriteBits,
                       /*incomingHard=*/true);
          }
          if (!allowedSoftSecondary.isZero()) {
            addLiveOut(callee, info.Global, allowedSoftSecondary,
                       /*incomingHard=*/false);
          }
          if (!blockedSoftSecondary.isZero()) {
            BoundaryRead[caller][info.Global] |= blockedSoftSecondary;
          }
          llvm::APInt accepted = hardWriteBits | allowedSoftSecondary;
          if (!accepted.isZero()) {
            auto boundaryIt = BoundaryRead.find(caller);
            if (boundaryIt != BoundaryRead.end()) {
              auto regIt = boundaryIt->second.find(info.Global);
              if (regIt != boundaryIt->second.end() &&
                  regIt->second.getBitWidth() == width) {
                regIt->second &= ~accepted;
              }
            }
          }
        }
      } else {
        // 整数 ABI 输出 / Unaffected / Sound / Pinned：Hard 与 Soft 分开
        // 传递，Soft 观察不会被洗白成 Hard 出口活跃性。
        if (!hardWriteBits.isZero()) {
          addLiveOut(callee, info.Global, hardWriteBits,
                     /*incomingHard=*/true);
        }
        if (!softOnlyWriteBits.isZero()) {
          addLiveOut(callee, info.Global, softOnlyWriteBits,
                     /*incomingHard=*/false);
        }
      }
    }
    llvm::APInt throughBits = wanted & ~defined;
    if (!throughBits.isZero()) {
      enqueue(
          info.Value,
          throughBits.lshr(info.BitOffset).zextOrTrunc(info.BitWidth),
          hard);
    }
    return;
  }
  // 外部 / 间接 / 缺事实：ABI 输出位由调用返回值承载，其余落边界读。
  llvm::APInt preservedMask =
      callPreservedMask(owner, info.Global, width) & nodeMask;
  if (owner != nullptr) {
    preservedMask &=
        ~explicitCallReturnMask(owner, info.Global, width);
  }
  if (!preservedMask.isZero()) {
    llvm::APInt throughBits = wanted & preservedMask;
    if (!throughBits.isZero()) {
      enqueue(info.Value,
              throughBits.lshr(info.BitOffset).zextOrTrunc(info.BitWidth),
              hard);
    }
  }
  llvm::APInt remaining = wanted & ~preservedMask;
  llvm::APInt outputMask = abiOutputMask(info.Global) & nodeMask;
  if (callee == nullptr && owner != nullptr) {
    if (std::optional<llvm::APInt> hintMask =
            indirectCallHintReturnMask(owner, info.Global, width)) {
      // 用户显式给出了该间接调用点的返回槽：未列出的位（含 returns: []
      // 的 void 情形）不是返回值，落回 boundary read/clobber。
      outputMask &= *hintMask;
    }
  }
  llvm::APInt outBits = remaining & outputMask;
  if (!outBits.isZero()) {
    llvm::APInt &functionReturn = ExternalReturn[caller][info.Global];
    if (functionReturn.getBitWidth() != width) {
      functionReturn = llvm::APInt(width, 0);
    }
    functionReturn |= outBits;
    if (owner != nullptr) {
      llvm::APInt &callsiteReturn =
          CallsiteFacts[owner].ExternalReturn[unitNameForGlobal(
              info.Global)];
      if (callsiteReturn.getBitWidth() != width) {
        callsiteReturn = llvm::APInt(width, 0);
      }
      callsiteReturn |= outBits;
    }
  }
  llvm::APInt rest = remaining & ~outputMask;
  if (!rest.isZero()) {
    BoundaryRead[caller][info.Global] |= rest;
  }
}

bool DemandAnalyzer::processValue(llvm::Value *value, const llvm::APInt &bits, bool hard) {
  if (auto *call = llvm::dyn_cast<llvm::CallInst>(value)) {
    std::optional<NativeRegisterBoundaryInfo> info =
        parseNativeRegisterBoundary(*call);
    if (info) {
      switch (info->Kind) {
      case NativeRegisterBoundaryKind::Entry:
        if (llvm::Function *function = call->getFunction()) {
          if (shouldContainConditionalNonAbiEntry(*function, *call, *info)) {
            // 阻断进入 EntryDemanded（不建形参、不向 caller 传播 call_in），
            // 但仍如实记录 EntryObserved：Phase 3 只对这里请求过的位落
            // 局部寄存器读，不能因 EntryObserved 为零把入口边界折成 0。
            unsigned regWidth = Widths.at(info->Global);
            llvm::APInt wanted =
                bits.zextOrTrunc(regWidth).shl(info->BitOffset);
            llvm::APInt &observed = EntryObserved[function][info->Global];
            if (observed.getBitWidth() != regWidth) {
              observed = llvm::APInt(regWidth, 0);
            }
            observed |= wanted;
            return true;
          }
          unsigned regWidth = Widths.at(info->Global);
          addEntryDemanded(
              function, info->Global,
              bits.zextOrTrunc(regWidth).shl(info->BitOffset),
              /*closedReturnEntry=*/false,
              /*explicitInterfaceUse=*/false,
              /*incomingHard=*/hard);
        }
        return true;
      case NativeRegisterBoundaryKind::CallIn:
        enqueue(info->Value, bits, hard);
        return true;
      case NativeRegisterBoundaryKind::CallOut:
        processCallOut(call, *info, bits, hard);
        return true;
      case NativeRegisterBoundaryKind::Exit:
        enqueue(info->Value, bits, hard);
        return true;
      }
    }
    if (std::optional<NativeRegisterPartialWriteInfo> partial =
            parseNativeRegisterPartialWrite(*call)) {
      enqueue(partial->Value, bits, hard);
      return true;
    }
    if (parseNativeRegisterPartialRead(*call)) {
      return true;
    }
    if (!isAnalyzableCall(*call)) {
      // notdec.register.* / notdec.unknown.* 等辅助标记（边界与 partial
      // 已在上方处理）：其参数不是寄存器需求，绝不入队。产生值的 LLVM
      // intrinsic（llvm.fshl/llvm.ctlz/llvm.bswap 等纯值计算）与产生值
      // 的 x87 intrinsic 虽不是 ABI 调用点，结果被观察时其操作数同样被
      // 观察，必须按满宽传播被观察位，否则入口值会被误判零需求并使整
      // 函数折叠（如 raw_hasher 的 llvm.fshl.i64）。
      llvm::Function *callee = call->getCalledFunction();
      bool producesValue = !call->getType()->isVoidTy();
      bool isValueIntrinsic =
          callee != nullptr &&
          (callee->isIntrinsic() ||
           isNativeX87IntrinsicName(callee->getName()));
      if (producesValue && isValueIntrinsic) {
        for (llvm::Value *arg : call->args()) {
          if (llvm::isa<llvm::MetadataAsValue>(arg)) {
            continue;
          }
          enqueueAtUser(*call, arg, fullMaskFor(arg), hard);
        }
      }
      return true;
    }
    for (llvm::Value *arg : call->args()) {
      enqueue(arg, fullMaskFor(arg), hard);
    }
    return true;
  }
  auto *inst = llvm::dyn_cast<llvm::Instruction>(value);
  if (inst == nullptr) {
    return false;
  }
  transferInstruction(*inst, bits, hard);
  return true;
}

void DemandAnalyzer::transferInstruction(llvm::Instruction &inst, const llvm::APInt &bits,
                         bool hard) {
  auto enqueueOperand = [&](unsigned index, const llvm::APInt &operandBits) {
    if (index < inst.getNumOperands()) {
      enqueueAtUser(inst, inst.getOperand(index), operandBits, hard);
    }
  };
  switch (inst.getOpcode()) {
  case llvm::Instruction::Trunc:
  case llvm::Instruction::BitCast:
  case llvm::Instruction::Freeze:
    enqueueOperand(0, bits);
    return;
  case llvm::Instruction::ZExt:
    enqueueOperand(0, bits);
    return;
  case llvm::Instruction::SExt: {
    unsigned srcWidth = valueBitWidth(inst.getOperand(0));
    llvm::APInt sourceBits = bits.zextOrTrunc(srcWidth);
    llvm::APInt high = bits & ~llvm::APInt::getLowBitsSet(
                                  bits.getBitWidth(), srcWidth);
    if (!high.isZero() && srcWidth != 0) {
      sourceBits |= llvm::APInt::getSignMask(srcWidth);
    }
    enqueueOperand(0, sourceBits);
    return;
  }
  case llvm::Instruction::PHI: {
    auto *phiNode = llvm::cast<llvm::PHINode>(&inst);
    for (unsigned i = 0; i < phiNode->getNumIncomingValues(); ++i) {
      enqueueAtPhiEdge(phiNode, i, bits, hard);
    }
    return;
  }
  case llvm::Instruction::Select:
    // 条件本身被观察（决定选哪个值），按 1 位、再走 icmp 的传播。
    enqueueOperand(0, llvm::APInt::getAllOnes(1));
    enqueueOperand(1, bits);
    enqueueOperand(2, bits);
    return;
  case llvm::Instruction::ICmp:
  case llvm::Instruction::FCmp:
    enqueueOperand(0, fullMaskFor(inst.getOperand(0)));
    enqueueOperand(1, fullMaskFor(inst.getOperand(1)));
    return;
  case llvm::Instruction::And:
    if (auto *constant =
            llvm::dyn_cast<llvm::ConstantInt>(inst.getOperand(0))) {
      enqueueOperand(1, bits & constant->getValue());
    } else if (auto *constant =
                   llvm::dyn_cast<llvm::ConstantInt>(inst.getOperand(1))) {
      enqueueOperand(0, bits & constant->getValue());
    } else {
      enqueueOperand(0, bits);
      enqueueOperand(1, bits);
    }
    return;
  case llvm::Instruction::Or:
  case llvm::Instruction::Xor:
    if (inst.getOpcode() == llvm::Instruction::Xor &&
        inst.getOperand(0) == inst.getOperand(1)) {
      return;
    }
    enqueueOperand(0, bits);
    enqueueOperand(1, bits);
    return;
  case llvm::Instruction::LShr:
    if (auto *shift =
            llvm::dyn_cast<llvm::ConstantInt>(inst.getOperand(1))) {
      unsigned amount = static_cast<unsigned>(shift->getLimitedValue());
      unsigned srcWidth = valueBitWidth(inst.getOperand(0));
      if (amount < srcWidth) {
        enqueueOperand(0, bits.shl(amount).zextOrTrunc(srcWidth));
      }
      return;
    }
    enqueueOperand(0, fullMaskFor(inst.getOperand(0)));
    enqueueOperand(1, fullMaskFor(inst.getOperand(1)));
    return;
  case llvm::Instruction::Shl:
    if (auto *shift =
            llvm::dyn_cast<llvm::ConstantInt>(inst.getOperand(1))) {
      unsigned amount = static_cast<unsigned>(shift->getLimitedValue());
      if (amount < bits.getBitWidth()) {
        enqueueOperand(0, bits.lshr(amount));
      }
      return;
    }
    enqueueOperand(0, fullMaskFor(inst.getOperand(0)));
    enqueueOperand(1, fullMaskFor(inst.getOperand(1)));
    return;
  case llvm::Instruction::AShr:
    enqueueOperand(0, fullMaskFor(inst.getOperand(0)));
    return;
  case llvm::Instruction::UDiv:
  case llvm::Instruction::SDiv:
  case llvm::Instruction::URem:
  case llvm::Instruction::SRem:
    enqueueOperand(0, fullMaskFor(inst.getOperand(0)));
    enqueueOperand(1, fullMaskFor(inst.getOperand(1)));
    return;
  case llvm::Instruction::Load: {
    auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
        inst.getOperand(0)->stripPointerCasts());
    if (global != nullptr && Units.count(global) != 0) {
      return;
    }
    if (observeFrameLoad(llvm::cast<llvm::LoadInst>(inst), bits, hard)) {
      return;
    }
    initializeAddressChain(inst.getOperand(0), hard);
    return;
  }
  case llvm::Instruction::GetElementPtr:
  case llvm::Instruction::IntToPtr:
  case llvm::Instruction::PtrToInt:
  case llvm::Instruction::AddrSpaceCast:
    initializeAddressChain(&inst, hard);
    return;
  case llvm::Instruction::InsertValue:
  case llvm::Instruction::ExtractValue:
  case llvm::Instruction::InsertElement:
  case llvm::Instruction::ExtractElement:
  case llvm::Instruction::ShuffleVector:
    for (llvm::Value *operand : inst.operand_values()) {
      enqueue(operand, fullMaskFor(operand), hard);
    }
    return;
  case llvm::Instruction::Add:
  case llvm::Instruction::Sub: {
    // 低位进位会一路影响最高被观察位：即使只观察结果的 bit 12..63
    // （例如 `(x + 4095) & -4096`），bit 0..11 的进位也决定这些高位。
    // 因此 Add/Sub 的任一操作数都要从 bit 0 连续观察到结果最高位。
    if (bits.isZero()) {
      return;
    }
    llvm::APInt operandBits = llvm::APInt::getLowBitsSet(
        bits.getBitWidth(), bits.getActiveBits());
    enqueueOperand(0, operandBits);
    enqueueOperand(1, operandBits);
    return;
  }
  case llvm::Instruction::Mul: {
    // 常量乘数的尾随零位会让结果低 tz 位恒为零：只观察结果的 bit
    // [0, active) 时，该操作数只需从 bit 0 观察到 active - tz
    // （例如 `(x >> 8) * -256` 只观察 x 的 bit 8..31）。
    if (bits.isZero()) {
      return;
    }
    unsigned width = bits.getBitWidth();
    unsigned active = bits.getActiveBits();
    for (unsigned index = 0; index < 2; ++index) {
      auto *otherConst = llvm::dyn_cast<llvm::ConstantInt>(
          inst.getOperand(1 - index));
      if (otherConst != nullptr) {
        if (otherConst->isZero()) {
          continue;
        }
        unsigned trailingZeros = otherConst->getValue().countr_zero();
        if (active > trailingZeros) {
          enqueueOperand(index,
                         llvm::APInt::getLowBitsSet(
                             width, active - trailingZeros));
        }
        continue;
      }
      enqueueOperand(index, llvm::APInt::getLowBitsSet(width, active));
    }
    return;
  }
  default:
    // 没有逐位映射的指令：操作数按满宽保守地进入被观察位。
    for (llvm::Value *operand : inst.operand_values()) {
      enqueueAtUser(inst, operand, fullMaskFor(operand), hard);
    }
    return;
  }
}

void DemandAnalyzer::buildShapes(NativeRegisterDemandSummary &summary) {
  // IR 在分析期只读：构造时已解析的 Phase 1 事实直接原地合成为 demand
  // shape 事实，避免再次读取/解析 Module metadata 与整表拷贝。
  synthesizeDemandFactsInPlace(Facts, Module, summary, Units);
  std::map<llvm::Function *, SignatureShape> shapes =
      buildDemandSignatureShapesFromFacts(Module, Facts, Units, Abi,
                                          /*abiForAllFunctions=*/false);
  for (auto &[function, shape] : shapes) {
    NativeRegisterDemandShapeFacts out;
    AbiConvention own = abiConventionFor(*function, false);
    out.FunctionName =
        (own == AbiConvention::Internal ? "" : "ext:") +
        function->getName().str();
    out.VarArg = shape.VarArg;
    for (const NativeSignatureSlot &slot : shape.Params) {
      ++out.Params;
      if (slot.Unit != nullptr) {
        out.ParamWidths[slot.Unit->Name] +=
            static_cast<int64_t>(slot.SizeBits);
      }
    }
    for (const NativeSignatureSlot &slot : shape.Returns) {
      ++out.Returns;
      if (slot.Unit != nullptr) {
        out.ReturnWidths[slot.Unit->Name] +=
            static_cast<int64_t>(slot.SizeBits);
      }
    }
    summary.Shapes.push_back(std::move(out));
  }
}

NativeRegisterDemandSummary DemandAnalyzer::buildSummary() {
  NativeRegisterDemandSummary summary;
  for (auto &[global, unit] : Units) {
    (void)global;
    (void)unit;
  }
  for (llvm::Function &function : Module) {
    if (function.isDeclaration()) {
      continue;
    }
    NativeRegisterDemandFunctionFacts out;
    out.FunctionName = function.getName().str();
    auto factsIt = Facts.find(&function);
    out.NoReturn = factsIt != Facts.end() && factsIt->second.NoReturn;
    for (const RegisterUnit *unitPtr : unitsInCreationOrder(Module, Units)) {
      const RegisterUnit &unit = *unitPtr;
      if (Ignored.count(unit.Name) != 0 || isSegmentBaseUnit(unit.Name)) {
        continue;
      }
      unsigned width = Widths[unit.Global];
      if (width == 0) {
        continue;
      }
      NativeRegisterDemandRegisterFacts reg;
      reg.Name = unit.Name;
      reg.MayBeDefined = llvm::APInt(width, 0);
      reg.MayBeEntry = llvm::APInt::getAllOnes(width);
      reg.MayUseEntry = llvm::APInt(width, 0);
      if (factsIt != Facts.end()) {
        auto factIt = factsIt->second.Registers.find(unit.Name);
        if (factIt != factsIt->second.Registers.end()) {
          reg.MayBeDefined = normalize(factIt->second.MayBeDefinedMask, width);
          reg.MayBeEntry = normalize(factIt->second.MayBeEntryMask, width);
          reg.MayUseEntry = normalize(factIt->second.MayUseEntryMask, width);
        }
      }
      reg.EntryDemanded = normalize(entryMask(&function, unit.Global), width);
      reg.EntryObserved =
          normalize(observedMask(&function, unit.Global), width);
      reg.LiveOut = normalize(liveMask(&function, unit.Global), width);
      reg.ReturnEntry = reg.EntryDemanded & reg.MayBeEntry & reg.MayBeDefined;
      reg.BoundaryRead = normalize(boundaryMask(&function, unit.Global), width);
      reg.ExternalReturn = normalize(externalMask(&function, unit.Global), width);
      summary.ExternalBoundaryReadBits +=
          static_cast<uint64_t>(reg.BoundaryRead.popcount());
      out.Registers.emplace(unit.Name, std::move(reg));
    }
    summary.Functions.push_back(std::move(out));
  }
  for (auto &[call, facts] : CallsiteFacts) {
    NativeRegisterDemandCallsiteFacts out;
    out.Call = call;
    out.CalleeName =
        call->getCalledFunction() != nullptr
            ? call->getCalledFunction()->getName().str()
            : std::string("<indirect>");
    out.ExternalReturn = std::move(facts.ExternalReturn);
    out.MissingEntry = std::move(facts.MissingEntry);
    summary.Callsites.push_back(std::move(out));
  }
  buildShapes(summary);
  summary.DemandedValues = DemandedValuesSeen;
  summary.CallOutEdges = CallOutEdgeCount;
  summary.MissingEntryChannelBits = MissingEntryChannelBits;
  summary.IrUnchanged = beforeInstructionCount == afterInstructionCount &&
                        beforeMetadataCount == afterMetadataCount;
  summary.CallOutObserved = std::move(CallOutObserved);
  return summary;
}

std::string DemandAnalyzer::unitNameForGlobal(llvm::GlobalVariable *global) const {
  for (auto &[candidate, unit] : Units) {
    if (candidate == global) {
      return unit.Name;
    }
  }
  return {};
}

llvm::APInt DemandAnalyzer::observedMask(llvm::Function *function,
                         llvm::GlobalVariable *global) const {
  auto fnIt = EntryObserved.find(function);
  if (fnIt == EntryObserved.end()) {
    return llvm::APInt();
  }
  auto regIt = fnIt->second.find(global);
  return regIt == fnIt->second.end() ? llvm::APInt() : regIt->second;
}

llvm::APInt DemandAnalyzer::entryMask(llvm::Function *function,
                      llvm::GlobalVariable *global) const {
  auto fnIt = EntryDemanded.find(function);
  if (fnIt == EntryDemanded.end()) {
    return llvm::APInt();
  }
  auto it = fnIt->second.find(global);
  return it == fnIt->second.end() ? llvm::APInt() : it->second;
}

llvm::APInt DemandAnalyzer::liveMask(llvm::Function *function,
                     llvm::GlobalVariable *global) const {
  auto fnIt = LiveOut.find(function);
  if (fnIt == LiveOut.end()) {
    return llvm::APInt();
  }
  auto it = fnIt->second.find(global);
  return it == fnIt->second.end() ? llvm::APInt() : it->second;
}

llvm::APInt DemandAnalyzer::boundaryMask(llvm::Function *function,
                         llvm::GlobalVariable *global) const {
  auto fnIt = BoundaryRead.find(function);
  if (fnIt == BoundaryRead.end()) {
    return llvm::APInt();
  }
  auto it = fnIt->second.find(global);
  return it == fnIt->second.end() ? llvm::APInt() : it->second;
}

llvm::APInt DemandAnalyzer::externalMask(llvm::Function *function,
                         llvm::GlobalVariable *global) const {
  auto fnIt = ExternalReturn.find(function);
  if (fnIt == ExternalReturn.end()) {
    return llvm::APInt();
  }
  auto it = fnIt->second.find(global);
  return it == fnIt->second.end() ? llvm::APInt() : it->second;
}

} // namespace notdec::bin2llvm
