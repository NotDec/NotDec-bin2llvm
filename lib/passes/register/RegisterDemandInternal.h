#pragma once

#include "notdec-bin2llvm/passes/register/NativeRegisterDemandAnalysis.h"

#include "CalleeSavedSaveAnalysis.h"
#include "RegisterEliminationInternal.h"

#include "notdec-bin2llvm/intrinsics/NativeRegisterBoundary.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialRead.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialWrite.h"
#include "notdec-bin2llvm/intrinsics/NativeSysRegIntrinsic.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallBitVector.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"

#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Utils/Local.h"
#include <cstdlib>

#include <algorithm>
#include <deque>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <set>
#include <string>

#include <cstdint>
#include <optional>
#include <utility>
#include <vector>

namespace notdec::bin2llvm {

namespace demand_detail {

unsigned valueBitWidth(llvm::Value *value);
llvm::APInt fullMaskFor(llvm::Value *value);
llvm::APInt parseHexMask(llvm::StringRef text);
unsigned unitWidth(const RegisterUnit &unit);
llvm::APInt rangeMask(unsigned width, uint64_t offset, unsigned partWidth);
llvm::APInt normalize(const llvm::APInt &mask, unsigned width);
unsigned naturalAbiEnvelopeWidth(unsigned activeBits, unsigned registerBits);
bool hasPinnedParams(const NativeRegisterDemandOptions &Options,
                     llvm::StringRef Name);
bool hasPinnedReturns(const NativeRegisterDemandOptions &Options,
                      llvm::StringRef Name);
bool nativeFrameEscapes(llvm::AllocaInst &frame);
// 逃逸帧安全低区：沿与 nativeFrameEscapes 一致的派生链追踪每个值相对
// frame 的唯一常量字节偏移。逃逸点全部有精确常量偏移、且最小逃逸偏移
// 大于 0 时，低于该下界的槽位不可能被逃逸对象正向访问，可按局部槽处理。
using FrameEscapeInfo = NativeFrameEscapeInfo;
FrameEscapeInfo computeFrameEscapeInfo(llvm::AllocaInst &frame,
                                       const llvm::DataLayout &DL);
bool nativeFrameObjectEscapes(llvm::Function &function);
// 判断帧槽 load 是否只流向尾声 notdec.reg.exit(@preservedGlobal) 恢复边界：
// 严格要求 load 非 volatile、非 atomic、非 use_empty()，且全部用户链只经过
// 纯值传输节点（PHI/BitCast/ZExt/Trunc/Freeze）并至少命中一条匹配
// (@preservedGlobal, Value) 的 Exit 边界；其它任何使用或无 Exit 链都视为
// 语义读者。死 load 豁免由调用方在调用本函数前显式处理。
bool loadOnlyFeedsPreservedExit(llvm::LoadInst &load,
                                const llvm::GlobalVariable *preservedGlobal);
// 从 load 指针开始有界只读回溯，穿透 cast/GEP/PHI/Select/Freeze/整数位宽
// 转换与整数地址算术，收集所有可达的 AllocaInst（上限 64 节点，worklist +
// visited）。返回 false 表示节点预算耗尽，调用方必须对函数内全部已知帧
// alloca 保守标记未解析 load（fail-closed）。
bool collectDerivedFrameAllocas(const llvm::Value *ptr,
                                llvm::SmallVectorImpl<llvm::AllocaInst *> &out);
std::map<llvm::Function *, FunctionSummaryFacts>
readRegisterSummaryFacts(llvm::Module &module);
llvm::CallBase *owningCall(llvm::CallInst &node,
                           NativeRegisterBoundaryKind kind);
struct CallsiteVarArgHintCounts {
  int64_t Int = -1;
  int64_t Float = -1;
};

std::optional<CallsiteVarArgHintCounts>
readCallsiteVarArgHint(const llvm::CallBase &call);
const NativeCallsiteHint *
findCallsiteHint(const llvm::CallBase &call,
                 llvm::ArrayRef<NativeCallsiteHint> hints);

} // namespace demand_detail

struct PreservedCalleeSavedGlobalCacheKey {
  llvm::Value *Value = nullptr;
  llvm::Function *Function = nullptr;
  llvm::AllocaInst *Frame = nullptr;
  bool AllowLowByteUsed = false;

  bool operator==(const PreservedCalleeSavedGlobalCacheKey &other) const {
    return Value == other.Value && Function == other.Function &&
           Frame == other.Frame && AllowLowByteUsed == other.AllowLowByteUsed;
  }
};

struct PreservedCalleeSavedGlobalCacheKeyInfo
    : llvm::DenseMapInfo<PreservedCalleeSavedGlobalCacheKey> {
  using Key = PreservedCalleeSavedGlobalCacheKey;

  static Key getEmptyKey() {
    return {llvm::DenseMapInfo<llvm::Value *>::getEmptyKey(), nullptr, nullptr,
            false};
  }

  static Key getTombstoneKey() {
    return {llvm::DenseMapInfo<llvm::Value *>::getTombstoneKey(), nullptr,
            nullptr, false};
  }

  static unsigned getHashValue(const Key &key) {
    auto mix = [](uintptr_t value) {
      value ^= value >> 33;
      value *= 0xff51afd7ed558ccdULL;
      value ^= value >> 33;
      value *= 0xc4ceb9fe1a85ec53ULL;
      value ^= value >> 33;
      return value;
    };
    uintptr_t hash = mix(reinterpret_cast<uintptr_t>(key.Value));
    hash ^= mix(reinterpret_cast<uintptr_t>(key.Function)) +
            0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2);
    hash ^= mix(reinterpret_cast<uintptr_t>(key.Frame)) +
            0x9e3779b97f4a7c15ULL + (hash << 6) + (hash >> 2);
    if (key.AllowLowByteUsed) {
      hash ^= 0x517cc1b727220a95ULL;
    }
    return static_cast<unsigned>(hash ^ (hash >> 32));
  }

  static bool isEqual(const Key &left, const Key &right) {
    return left == right;
  }
};

void synthesizeDemandFactsInPlace(
    std::map<llvm::Function *, FunctionSummaryFacts> &facts,
    llvm::Module &module, const NativeRegisterDemandSummary &demand,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units);

std::map<llvm::Function *, SignatureShape> buildDemandSignatureShapesFromFacts(
    llvm::Module &module,
    const std::map<llvm::Function *, FunctionSummaryFacts> &facts,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi, bool abiForAllFunctions);

class DemandAnalyzer {
public:
  DemandAnalyzer(llvm::Module &module,
                 const NativeRegisterDemandOptions &options);
  NativeRegisterDemandSummary run();

private:
  struct PendingCall {
    llvm::CallBase *Call = nullptr;
    NativeRegisterBoundaryInfo Info;
  };

  struct FrameStore {
    llvm::StoreInst *Store = nullptr;
    llvm::AllocaInst *Base = nullptr;
    int64_t Offset = 0;
    uint64_t Size = 0;
  };

  struct IndexedPtrToIntUse {
    int64_t Offset = 0;
    bool ImmediateEscape = false;
    llvm::SmallVector<llvm::Instruction *, 8> ActualUses;
  };

  struct IndexedLoadAccess {
    int64_t Offset = 0;
    uint64_t Size = 0;
    llvm::LoadInst *Load = nullptr;
  };

  struct FrameAccessIndex {
    llvm::SmallVector<IndexedPtrToIntUse, 8> PtrToInts;
    llvm::SmallVector<IndexedLoadAccess, 8> Loads;
    bool HasUnresolvedLoad = false;
  };

  struct BlockReachability {
    llvm::SmallBitVector Forward;
    llvm::SmallBitVector Backward;
  };

  struct FunctionBlockReachability {
    bool Initialized = false;
    unsigned BlockCount = 0;
    llvm::DenseMap<const llvm::BasicBlock *, unsigned> BlockIds;
    llvm::DenseMap<const llvm::BasicBlock *, BlockReachability> ByAnchor;
  };

  // 配对 PHI 守卫：守卫表达式被拆成互不重叠的位段，每段来自 phiBlock 内的
  // 一个 PHI；沿某条已证明的出边，位拼装值必须与 (Const, IsEq) 相容。
  struct BitPiece {
    llvm::Value *Val = nullptr;
    unsigned BitOffset = 0;
    unsigned BitWidth = 0;
  };

  struct PhiGuardPredicate {
    llvm::SmallVector<BitPiece, 4> Pieces;
    unsigned Width = 0;
    llvm::APInt Const;
    bool IsEq = true;
  };

  struct IndirectCallReturnHint {
    std::map<llvm::GlobalVariable *, llvm::APInt> Masks;
  };

  enum class ExitBitsTraversalMode {
    StrictCollectUninitializedUpper,
    ConservativeReachWitnessEntry,
    StrictReachVoidCalleeClobber,
    ConservativeReachVoidOrPrimaryEntry,
  };

  struct ExitBitsWorkItem {
    llvm::Value *Value = nullptr;
    llvm::APInt Mask;
    llvm::Function *Owner = nullptr;
    unsigned Depth = 0;
    std::vector<llvm::Function *> CallStack;
  };

  struct ScalarFloatReturnTraceResult {
    bool SawPositive = false;
    bool SawUnconsumedPositive = false;
    bool AllPositive32 = true;
    bool HasPositive64 = false;
  };

  bool isCallsiteCandidate(const llvm::CallBase &call,
                           uint64_t callsiteId) const;
  llvm::CallBase *callsiteForwardInBlock(llvm::CallInst &node,
                                         uint64_t callsiteId);
  llvm::CallBase *callsiteBackwardInBlock(llvm::CallInst &node,
                                          uint64_t callsiteId);
  llvm::DominatorTree &dominatorTree(llvm::Function &function);
  llvm::CallBase *
  uniqueDominatingCallsite(llvm::CallInst &node,
                           llvm::ArrayRef<llvm::CallBase *> candidates);
  llvm::CallBase *ownerOf(llvm::CallInst &node,
                          const NativeRegisterBoundaryInfo &info);
  void index();
  NativeStackAddressAnalysis *stackAnalysis(llvm::Function &function);
  std::optional<NativeStackAddress> frameAddress(llvm::Instruction &instruction,
                                                 llvm::Value *pointer);
  std::optional<NativeStackAddress>
  nonEscapingFrameAddress(llvm::Instruction &instruction, llvm::Value *pointer);
  void collectPtrToIntActualUses(llvm::PtrToIntInst &ptrToInt,
                                 IndexedPtrToIntUse &entry);
  void
  indexPtrToIntAccess(llvm::PtrToIntInst &ptrToInt,
                      llvm::SmallPtrSetImpl<llvm::AllocaInst *> &touchedBases);
  void indexLoadAccess(llvm::LoadInst &load,
                       llvm::SmallPtrSetImpl<llvm::AllocaInst *> &touchedBases);
  void sortPtrToIntAccessIndexes(
      const llvm::SmallPtrSetImpl<llvm::AllocaInst *> &touchedBases);
  void ensureFrameAccessIndex(llvm::Function &function);
  FunctionBlockReachability &
  functionBlockReachability(llvm::Function &function);
  const BlockReachability &
  anchorBlockReachability(FunctionBlockReachability &info,
                          llvm::BasicBlock *anchorBlock);
  bool frameSlotHasPtrToIntEscape(llvm::Function &function,
                                  llvm::AllocaInst *base, int64_t offset,
                                  uint64_t size,
                                  const llvm::Instruction *anchor = nullptr);
  bool frameSlotHasOverlappingLoad(llvm::Function &function,
                                   llvm::AllocaInst *base, int64_t offset,
                                   uint64_t size);
  bool frameSlotHasOverlappingSemanticLoad(
      llvm::Function &function, llvm::AllocaInst *base, int64_t offset,
      uint64_t size, const llvm::GlobalVariable *preservedGlobal);
  llvm::GlobalVariable *
  provenPreservedCalleeSavedGlobal(llvm::Value *value, llvm::Function &function,
                                   llvm::AllocaInst *frame,
                                   bool allowLowByteUsed = false);
  llvm::GlobalVariable *computeProvenPreservedCalleeSavedGlobal(
      llvm::Value *value, llvm::Function &function, llvm::AllocaInst *frame,
      bool allowLowByteUsed);
  bool entryStackSlotHasEscape(llvm::Function &function,
                               const NativeStackAddressAnalysis &analysis,
                               int64_t offset, uint64_t size);
  bool isProvenCalleeSavedFrameStore(llvm::StoreInst &store);
  bool computeIsProvenCalleeSavedFrameStore(llvm::StoreInst &store);
  bool isSafeLowLocalFrameStore(llvm::StoreInst &store);
  void indexFrameStoresForBase(llvm::AllocaInst *base);
  void indexFrameAccesses();
  bool frameStoreOverlaps(const FrameStore &candidate, int64_t offset,
                          uint64_t size) const;
  bool frameStoreCovers(const FrameStore &candidate, int64_t offset,
                        uint64_t size) const;
  bool
  collectReachingFrameStores(llvm::Instruction &before, llvm::AllocaInst *base,
                             int64_t offset, uint64_t size,
                             llvm::SmallVectorImpl<llvm::StoreInst *> &out);
  std::optional<llvm::APInt>
  projectFrameLoadDemandBits(llvm::LoadInst &load, const llvm::APInt &loadBits,
                             llvm::StoreInst &store, llvm::AllocaInst *base,
                             int64_t loadOffset, uint64_t loadSize);
  bool observeFrameLoad(llvm::LoadInst &load, const llvm::APInt &bits,
                        bool hard);
  std::optional<int64_t> callsiteStackPointerOffset(llvm::CallBase &call) const;
  std::optional<int64_t>
  callerFrameOffsetForStackSlot(llvm::CallBase &call,
                                const NativeSignatureSlot &slot);
  llvm::ArrayRef<NativeSignatureSlot> outgoingStackSlots(llvm::CallBase &call);
  std::optional<int64_t>
  resolveDynamicSpAddress(llvm::Value *pointer, llvm::Value *spRoot,
                          int64_t spConst, const llvm::DataLayout &layout);
  void collectDynamicStackStoresBefore(
      llvm::CallBase &call, llvm::Value *spValue, int64_t delta, uint64_t size,
      llvm::SmallVectorImpl<llvm::StoreInst *> &out);
  bool resolveAlignedFrameSlot(llvm::CallBase &call,
                               const NativeSignatureSlot &slot,
                               llvm::AllocaInst *&frame, int64_t &frameSize,
                               int64_t &frameOffset, uint64_t &size);
  void collectAlignedFrameStoresBefore(
      llvm::CallBase &call, llvm::AllocaInst *frame, int64_t offset,
      uint64_t size, llvm::SmallVectorImpl<llvm::StoreInst *> &out);
  uint64_t firstVarArgOverflowStackOffset(llvm::CallBase &call);
  bool isInternalVarArgCallee(llvm::Function *callee);
  void initializeInternalVarArgOverflowArguments(llvm::CallBase &call,
                                                 bool hard);
  void initializeOutgoingStackArguments(llvm::CallBase &call, bool hard);
  void countInstructions(uint64_t &instructions, uint64_t &metadata);
  void enqueue(llvm::Value *value, const llvm::APInt &bits, bool hard);
  bool decomposeBitAssembly(llvm::Value *v, unsigned baseOffset,
                            unsigned totalWidth,
                            llvm::SmallVectorImpl<BitPiece> &pieces);
  bool extractPhiGuard(llvm::BranchInst *condBr, unsigned succIdx,
                       llvm::BasicBlock *phiBlock, PhiGuardPredicate &out);
  bool guardPieceMatchesPhi(llvm::PHINode *piecePhi, llvm::PHINode *phi);
  llvm::Value *guardPieceIncomingValue(llvm::PHINode *piecePhi,
                                       llvm::PHINode *phi, unsigned index);
  std::optional<llvm::APInt>
  provenConstantOnPhiEdge(llvm::Value *v, llvm::BasicBlock *predBB,
                          llvm::BasicBlock *phiBlock);
  bool tryPrunePhiWithGuard(llvm::PHINode *phi, const llvm::APInt &bits,
                            const PhiGuardPredicate &guard, bool hard);
  void enqueueAtUseSite(llvm::BasicBlock *useBB,
                        llvm::BasicBlock *phiEdgeSuccBB, llvm::Value *operand,
                        const llvm::APInt &bits, bool hard);
  void enqueueAtUser(llvm::Instruction &user, llvm::Value *operand,
                     const llvm::APInt &bits, bool hard);
  void enqueueAtPhiEdge(llvm::PHINode *phi, unsigned incomingIndex,
                        const llvm::APInt &bits, bool hard);
  llvm::APInt demandOf(llvm::Value *value) const;
  void initializePinnedSignature(llvm::Function &function,
                                 const NativeSignaturePin &pin);
  std::set<llvm::GlobalVariable *>
  fixedParamUnitsForCallee(llvm::Function *callee);
  std::optional<unsigned>
  varArgTailIndex(llvm::GlobalVariable *global, bool &isFloat,
                  const std::set<llvm::GlobalVariable *> &fixed) const;
  SignatureShape externalShapeForCall(llvm::Function &callee);
  bool shapeConsumesGlobal(const SignatureShape &shape,
                           llvm::GlobalVariable *global) const;
  llvm::APInt
  externalFixedSlotObservedMask(const NativeRegisterBoundaryInfo &boundary,
                                const SignatureShape &shape) const;
  bool indirectInputsConsumeGlobal(
      const std::vector<NativeRegisterCallInputSlot> &inputs,
      llvm::GlobalVariable *global) const;
  void collectIndirectCallReturnHints();
  void collectCallPreservesHints();
  std::optional<llvm::APInt>
  indirectCallHintReturnMask(const llvm::CallBase *call,
                             llvm::GlobalVariable *global,
                             unsigned width) const;
  llvm::APInt callPreservedMask(const llvm::CallBase *call,
                                llvm::GlobalVariable *global,
                                unsigned width) const;
  llvm::APInt explicitCallReturnMask(const llvm::CallBase *call,
                                     llvm::GlobalVariable *global,
                                     unsigned width) const;
  void initializeObservations();
  void initializeAddressChain(llvm::Value *value, bool hard);
  void initializeAbiReturnLive(llvm::Function &function);
  bool initializePrimaryIntegerAbiReturnLive(llvm::Function &function);
  void initializePrimaryFloatAbiReturnLive(llvm::Function &function);
  bool scalarFloatLeafIsConsumed(llvm::Value *leaf);
  bool traceScalarFloatReturnValue(
      llvm::Value *value, llvm::Function &owner,
      llvm::GlobalVariable *global, unsigned depth,
      std::set<const llvm::Value *> &visitedValues,
      std::set<const llvm::Function *> &visitedFunctions,
      ScalarFloatReturnTraceResult &result);
  bool functionExitsSatisfyScalarFloatReturn(
      llvm::Function &function, llvm::GlobalVariable *global, unsigned depth,
      std::set<const llvm::Function *> &visitedFunctions,
      ScalarFloatReturnTraceResult &result);
  bool valueHighBitsProvablyZero(llvm::Value *value, unsigned startBit,
                                 unsigned endBit,
                                 std::set<const llvm::Value *> &visited,
                                 unsigned depth = 0) const;
  void initializeCarrierFirst(llvm::Function &function);
  const SummaryRegisterFact *factFor(llvm::Function *function,
                                     llvm::GlobalVariable *global) const;
  bool isPreservedCalleeSavedEntry(const NativeRegisterBoundaryInfo &boundary,
                                   llvm::Function &owner,
                                   bool requireUpperBits);
  bool valueLowByteDefinitelyZero(llvm::Value *value,
                                  std::set<const llvm::Value *> &visited,
                                  unsigned depth = 0);
  bool exitFunctionUpperBitsReachPreservedCalleeSavedEntry(
      llvm::Function &function, llvm::GlobalVariable *global, unsigned depth,
      std::set<const llvm::Function *> &visitedFunctions);
  bool exitValueReachesPreservedCalleeSavedEntry(
      llvm::Value *value, llvm::Function &owner, llvm::GlobalVariable *global,
      unsigned depth, std::set<const llvm::Value *> &visitedValues,
      std::set<const llvm::Function *> &visitedFunctions);
  bool exitFunctionLowByteReachesPreservedCalleeSavedEntry(
      llvm::Function &function, llvm::GlobalVariable *global, unsigned depth,
      std::set<const llvm::Function *> &visitedFunctions);
  bool exitValueLowByteReachesPreservedCalleeSavedEntry(
      llvm::Value *value, llvm::Function &owner, llvm::GlobalVariable *global,
      unsigned depth, std::set<const llvm::Value *> &visitedValues,
      std::set<const llvm::Function *> &visitedFunctions);
  bool exitUpperBitsReachPreservedCalleeSavedEntry(
      llvm::Function &function, llvm::GlobalVariable *global,
      std::set<const llvm::Function *> &visitedFunctions);
  bool isNonPrimaryIntegerOutput(llvm::GlobalVariable *global,
                                 llvm::GlobalVariable *primary) const;
  bool callMayClobberRegisterUpper(llvm::CallBase &call,
                                   llvm::GlobalVariable *global);
  bool exitValueReachesNonPrimaryIntegerCallOut(
      llvm::Value *value, llvm::Function &owner, llvm::GlobalVariable *primary,
      unsigned depth, std::set<const llvm::Value *> &visitedValues);
  bool exitValueLowByteReachesNonPrimaryBoundary(
      llvm::Value *value, llvm::Function &owner, llvm::GlobalVariable *primary,
      unsigned depth, std::set<const llvm::Value *> &visitedValues);
  bool isUninitializedUpperEntryRegister(llvm::Function &owner,
                                         llvm::GlobalVariable *reg,
                                         llvm::GlobalVariable *primary) const;
  bool isProvenVoidReturnCallee(llvm::Function *callee,
                                llvm::GlobalVariable *primary);
  bool traverseExitValueBits(
      ExitBitsTraversalMode mode, llvm::GlobalVariable *primary,
      llvm::Function *witnessFunction, llvm::GlobalVariable *witnessRegister,
      llvm::SmallVector<ExitBitsWorkItem, 32> &worklist,
      std::set<std::pair<llvm::Function *, llvm::GlobalVariable *>> &witnesses,
      bool &foundVoidCalleeClobber);
  void
  appendExitBitsWorkItems(llvm::Function &function,
                          llvm::GlobalVariable *primary,
                          const llvm::APInt &registerMask,
                          llvm::SmallVector<ExitBitsWorkItem, 32> &worklist);
  bool exitLowByteMayReachWitnessEntry(llvm::Function &function,
                                       llvm::GlobalVariable *primary,
                                       llvm::Function *witnessFunction,
                                       llvm::GlobalVariable *witnessRegister);
  bool exitUpperBitsReachUninitializedEntryWithoutLowByte(
      llvm::Function &function, llvm::GlobalVariable *primary);
  bool exitUpperBitsReachVoidCalleeClobberWithoutLowByte(
      llvm::Function &function, llvm::GlobalVariable *primary);
  bool exitUpperBitsReachNonPrimaryIntegerCallClobber(
      llvm::Function &function, llvm::GlobalVariable *global,
      std::set<const llvm::Function *> &visitedFunctions);
  bool exitValueHasAnyKnownVoidClobber(
      llvm::Value *value, llvm::Function &function,
      llvm::GlobalVariable *global,
      std::set<const llvm::Value *> &visitedValues,
      std::set<const llvm::Function *> &visitedFunctions, unsigned depth = 0);
  bool exitRegisterHasAnyKnownVoidClobberPath(
      llvm::Function &function, llvm::GlobalVariable *global,
      std::set<const llvm::Function *> &visitedFunctions, unsigned depth = 0);
  bool exitValueIsVoidOrEntrySource(
      llvm::Value *value, llvm::Function &function,
      llvm::GlobalVariable *global,
      std::set<const llvm::Value *> &visitedValues,
      std::set<const llvm::Function *> &visitedFunctions);
  bool exitRegisterHasOnlyVoidOrEntrySources(
      llvm::Function &function, llvm::GlobalVariable *global,
      std::set<const llvm::Function *> &visitedFunctions);
  llvm::APInt closedReturnEntryBits(llvm::Function *function,
                                    llvm::GlobalVariable *global,
                                    const SummaryRegisterFact &fact,
                                    const llvm::APInt &bits);
  llvm::APInt abiOutputMask(llvm::GlobalVariable *global) const;
  void addLiveOut(llvm::Function *function, llvm::GlobalVariable *global,
                  const llvm::APInt &bits, bool incomingHard = true);
  bool valueDependsOnOwnEntry(llvm::Value *value, llvm::GlobalVariable *global,
                              unsigned depth,
                              std::set<const llvm::Value *> &visiting,
                              std::set<const llvm::Value *> &done);
  bool unaffectedParamReachesUnclosableExternal(llvm::Function *function,
                                                llvm::GlobalVariable *global);
  bool entryReadStartsAtBitZero(llvm::GlobalVariable *global,
                                const SummaryRegisterFact *fact) const;
  bool entrySlotAllowsSparseHighBitParam(llvm::Function *function,
                                         llvm::GlobalVariable *global,
                                         const SummaryRegisterFact *fact) const;
  void addEntryDemanded(llvm::Function *function, llvm::GlobalVariable *global,
                        const llvm::APInt &bits, bool closedReturnEntry = false,
                        bool explicitInterfaceUse = false,
                        bool incomingHard = true);
  bool traceCrossRegisterEntryTailValue(llvm::Value *value,
                                        const llvm::APInt &demandedBits,
                                        llvm::GlobalVariable *slotGlobal,
                                        llvm::GlobalVariable *&source,
                                        llvm::APInt &sourceBits,
                                        std::set<llvm::Value *> &active);
  void demandCrossRegisterEntryVarArgTail(llvm::Function *function,
                                          llvm::Value *value,
                                          llvm::GlobalVariable *slotGlobal);
  void processCallOut(llvm::CallInst *node,
                      const NativeRegisterBoundaryInfo &info,
                      const llvm::APInt &bits, bool hard);
  bool
  shouldContainConditionalNonAbiEntry(llvm::Function &function,
                                      llvm::CallInst &entryNode,
                                      const NativeRegisterBoundaryInfo &info);
  bool processValue(llvm::Value *value, const llvm::APInt &bits, bool hard);
  void transferInstruction(llvm::Instruction &inst, const llvm::APInt &bits,
                           bool hard);
  void buildShapes(NativeRegisterDemandSummary &summary);
  NativeRegisterDemandSummary buildSummary();
  std::string unitNameForGlobal(llvm::GlobalVariable *global) const;
  llvm::APInt observedMask(llvm::Function *function,
                           llvm::GlobalVariable *global) const;
  llvm::APInt entryMask(llvm::Function *function,
                        llvm::GlobalVariable *global) const;
  llvm::APInt liveMask(llvm::Function *function,
                       llvm::GlobalVariable *global) const;
  llvm::APInt boundaryMask(llvm::Function *function,
                           llvm::GlobalVariable *global) const;
  llvm::APInt externalMask(llvm::Function *function,
                           llvm::GlobalVariable *global) const;

  llvm::Module &Module;
  NativeRegisterDemandOptions Options;
  bool Win64Abi = false;
  llvm::GlobalVariable *StackPointer = nullptr;
  NativeExternalPrototypeMap OwnedPrototypes;
  const NativeExternalPrototypeMap *Prototypes = nullptr;
  // Phase 1 交接的外部声明输入形状 / 间接调用逐点输入槽。
  NativeExternalCallShapeMap InferredExternalShapes;
  std::map<const llvm::CallBase *, std::vector<NativeRegisterCallInputSlot>>
      IndirectCallInputs;
  std::map<const llvm::CallBase *, IndirectCallReturnHint>
      IndirectCallReturnHints;
  // 不透明调用点的 preserved 位掩码（寄存器坐标），预先合并 hints、
  // FunctionPreserves 与 Phase 1 metadata，并扣除显式返回掩码。
  std::map<const llvm::CallBase *,
           std::map<llvm::GlobalVariable *, llvm::APInt>>
      CallPreservesHints;
  // 内部 vararg 尾巴里暂时不能确认是否为固定形参的 call_in：等该函数该寄存器
  // 的 EntryDemanded 满足固定形参覆盖条件（bit 0，或经
  // entrySlotAllowsSparseHighBitParam 允许的稀疏高位）再唤醒。
  std::map<llvm::Function *,
           std::map<llvm::GlobalVariable *, std::vector<llvm::Value *>>>
      DeferredInternalVarArgCallIns;
  std::map<llvm::Function *, std::unique_ptr<NativeStackAddressAnalysis>>
      StackAnalyses;
  std::set<llvm::AllocaInst *> NonEscapingFrames;
  std::map<llvm::AllocaInst *, int64_t> SafeLowFrameBounds;
  std::map<llvm::AllocaInst *, std::vector<FrameStore>> FrameStores;
  std::map<llvm::AllocaInst *,
           std::map<llvm::BasicBlock *, std::vector<FrameStore>>>
      FrameStoresByBlock;
  std::map<llvm::Function *, std::vector<llvm::AllocaInst *>> FrameBases;
  // 分析期 IR 只读：帧访问索引（ptrtoint 使用点已按 kMaxDepth/kMaxNodes
  // 预算预解析，load 含未解析偏移保守标记）、按块编号的 CFG 双向可达性
  // 位图以及 callee-saved 证明结果都可安全复用。
  std::map<llvm::AllocaInst *, FrameAccessIndex> FrameAccessIndexes;
  std::set<llvm::Function *> FrameAccessIndexedFunctions;
  std::map<llvm::Function *, FunctionBlockReachability> BlockReachabilities;
  llvm::DenseSet<const llvm::StoreInst *> NonEscapingFrameStores;
  llvm::DenseMap<llvm::StoreInst *, bool> ProvenCalleeSavedFrameStoreCache;
  llvm::DenseMap<PreservedCalleeSavedGlobalCacheKey, llvm::GlobalVariable *,
                 PreservedCalleeSavedGlobalCacheKeyInfo>
      ProvenPreservedCalleeSavedGlobalCache;
  std::map<llvm::Function *, std::vector<NativeSignatureSlot>>
      CalleeStackParams;
  // 间接调用保留下来的有效栈实参槽缓存；与 CalleeStackParams 一样按调用点
  // 首次查询时构造并复用。
  std::map<const llvm::CallBase *, std::vector<NativeSignatureSlot>>
      IndirectCallStackParams;
  std::map<llvm::GlobalVariable *, RegisterUnit> Units;
  AbiFacts Abi;
  std::map<llvm::Function *, FunctionSummaryFacts> Facts;
  std::set<std::string> Ignored;
  std::map<llvm::GlobalVariable *, unsigned> Widths;
  std::map<llvm::Function *, std::vector<llvm::CallInst *>> ExitNodes;
  std::map<std::pair<llvm::Function *, uint64_t>, std::vector<llvm::CallBase *>>
      CallsiteById;
  std::map<llvm::Function *, std::unique_ptr<llvm::DominatorTree>> Dominators;
  std::map<llvm::CallBase *, std::map<RegisterRangeKey, llvm::CallInst *>>
      CallIns;
  std::map<llvm::CallBase *, std::map<RegisterRangeKey, llvm::CallInst *>>
      CallOuts;
  // 同一 (owner, range key) 在局部 SSA 中可能发出多个等价 call_out（例如
  // 一份进 exit、另一份 store 到 RAM）；单值 CallOuts 会按 IR 顺序覆盖丢
  // 较早节点，消费判定必须查这份多值索引。
  std::map<llvm::CallBase *,
           std::map<RegisterRangeKey,
                    llvm::SmallVector<llvm::CallInst *, 2>>>
      CallOutsByKey;
  // 动态 SP 调用点归属：owner 调用 -> 其 callsite_sp 锚点（index 按
  // callsiteId 建立，与 CallIns 的归属规则一致）。
  llvm::DenseMap<llvm::CallBase *, llvm::CallInst *> CallsiteSpByOwner;
  std::map<llvm::Function *, std::vector<llvm::CallBase *>> Callers;
  llvm::DenseMap<llvm::Value *, llvm::APInt> Demand;
  llvm::DenseMap<llvm::Value *, llvm::APInt> HardDemand;
  std::deque<llvm::Value *> Worklist;
  llvm::DenseSet<llvm::Value *> InWorklist;
  std::map<llvm::Function *, std::map<llvm::GlobalVariable *, llvm::APInt>>
      LiveOut;
  std::map<llvm::Function *, std::map<llvm::GlobalVariable *, llvm::APInt>>
      HardLiveOut;
  std::map<llvm::Function *, std::map<llvm::GlobalVariable *, llvm::APInt>>
      EntryDemanded;
  std::map<llvm::Function *, std::map<llvm::GlobalVariable *, llvm::APInt>>
      HardEntryDemanded;
  // addEntryDemanded 在 MayUseEntry 过滤之前请求过的位。
  std::map<llvm::Function *, std::map<llvm::GlobalVariable *, llvm::APInt>>
      EntryObserved;
  // unaffectedParamReachesUnclosableExternal 的静态结果缓存（Callers/
  // CallIns 在一次分析内不变）。
  std::map<std::pair<llvm::Function *, llvm::GlobalVariable *>, bool>
      UnaffectedExternalCache;
  std::map<llvm::Function *, std::map<llvm::GlobalVariable *, llvm::APInt>>
      BoundaryRead;
  std::map<llvm::Function *, std::map<llvm::GlobalVariable *, llvm::APInt>>
      ExternalReturn;
  std::map<llvm::CallBase *, NativeRegisterDemandCallsiteFacts> CallsiteFacts;
  std::map<const llvm::CallInst *, llvm::APInt> CallOutObserved;
  // shouldContainConditionalNonAbiEntry 的 per-entry-node 结果缓存（IR 在
  // 分析期只读，同一次分析内结果不变）。
  llvm::DenseMap<const llvm::CallInst *, bool> ConditionalNonAbiEntryCache;
  uint64_t DemandedValuesSeen = 0;
  uint64_t CallOutEdgeCount = 0;
  uint64_t MissingEntryChannelBits = 0;
  uint64_t beforeInstructionCount = 0;
  uint64_t beforeMetadataCount = 0;
  uint64_t afterInstructionCount = 0;
  uint64_t afterMetadataCount = 0;
};

} // namespace notdec::bin2llvm
