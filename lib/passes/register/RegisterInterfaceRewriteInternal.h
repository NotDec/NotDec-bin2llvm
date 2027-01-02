#pragma once

#include "notdec-bin2llvm/passes/register/NativeRegisterInterfaceRewrite.h"

#include "CalleeSavedSaveAnalysis.h"
#include "RegisterEliminationInternal.h"

#include "notdec-bin2llvm/intrinsics/NativeRegisterBoundary.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialRead.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialWrite.h"
#include "notdec-bin2llvm/passes/register/NativeRegisterDemandAnalysis.h"
#include "notdec-bin2llvm/passes/stack/NativeFrameUtils.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/ValueHandle.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/InstCombine/InstCombine.h"
#include "llvm/Transforms/Scalar/BDCE.h"
#include "llvm/Transforms/Scalar/SimplifyCFG.h"
#include "llvm/Transforms/IPO/StripDeadPrototypes.h"
#include "llvm/Transforms/Utils/Local.h"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace notdec::bin2llvm {

namespace interface_rewrite_detail {

using FrameStoreRange =
    std::pair<llvm::StoreInst *, std::pair<int64_t, uint64_t>>;
using FrameStoresByBlock =
    std::map<const llvm::BasicBlock *, std::vector<FrameStoreRange>>;

// 被尾调用栈实参消费的入口栈槽 store 及其消费字节区间（相对调用点 SP）。
struct ConsumedTailStackStore {
  llvm::StoreInst *Store = nullptr;
  int64_t Begin = 0;
  int64_t End = 0;
};

bool integerFrameOffset(llvm::Value *value, const llvm::AllocaInst *alloca,
                        int64_t &offset);
bool constantAllocaOffset(llvm::Value *pointer, const llvm::AllocaInst *alloca,
                          int64_t &offset);

std::map<std::string, std::map<std::string, llvm::APInt>>
collectPreservedCalleeSavedRegisters(const AbiFacts &abi,
                                     const NativeRegisterDemandSummary &demand,
                                     bool sound = false);

bool storeRangeContainsEscapedPointer(
    const std::pair<int64_t, uint64_t> &range,
    llvm::ArrayRef<int64_t> escapedPtrOffsets);

bool isClosedCycleValueTransferInstruction(const llvm::Instruction *inst);

bool collectFrameLoadReachingStores(
    llvm::LoadInst &load, int64_t loadOffset, uint64_t loadSize,
    llvm::AllocaInst *frame, const FrameStoresByBlock &stores,
    llvm::SmallVectorImpl<llvm::StoreInst *> &outReachingStores);

uint64_t eraseDeadNativeFrameSaves(
    llvm::Module &module,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const std::map<std::string, std::map<std::string, llvm::APInt>>
        &preservedCalleeSaved);

void runInterfaceSimplification(llvm::Module &module);
void removeCallsiteStackPointerOffsetMetadata(llvm::Module &module);
void removeCallsiteVarArgHintMetadata(llvm::Module &module);

const NativeCallsiteHint *findCallsiteHint(
    const llvm::CallBase &call,
    llvm::ArrayRef<NativeCallsiteHint> hints);
void warnUnmatchedCallsiteHints(llvm::Module &module,
                                llvm::ArrayRef<NativeCallsiteHint> hints);

struct CallsiteVarArgHintCounts {
  int64_t Int = -1;
  int64_t Float = -1;
};

std::optional<CallsiteVarArgHintCounts>
readCallsiteVarArgHint(const llvm::CallBase &call);

} // namespace interface_rewrite_detail

class InterfaceRewriter {
public:
  InterfaceRewriter(llvm::Module &module,
                    const NativeRegisterInterfaceRewriteOptions &options);

  NativeRegisterInterfaceRewriteSummary run();

private:
  struct UnitLookup {
    llvm::GlobalVariable *Global = nullptr;
    const RegisterUnit *Unit = nullptr;
  };
  struct BitSource {
    llvm::Value *Bits = nullptr;
    uint64_t Begin = 0;
    unsigned Width = 0;
  };
  struct StackSlotAccess {
    llvm::Instruction *Inst = nullptr;
    uint64_t Offset = 0;
    uint64_t Size = 0;
    bool IsStore = false;
  };

  // findCallsiteHint 依赖被调函数名；createReplacementFunctions() 会把旧
  // callee 的名字移交给新函数（takeName），之后 snapshot 单独跑 Phase 3 时
  // callee->getName() 已经为空。因此在改名之前先把 CallBase* -> hint 缓存。
  std::map<const llvm::CallBase *, const NativeCallsiteHint *>
      CallsiteHintsByCall;
  // 改写删除旧调用前按原 CallBase* 缓存的 preserved 位掩码（寄存器坐标）。
  std::map<const llvm::CallBase *,
           std::map<llvm::GlobalVariable *, llvm::APInt>>
      CallsitePreservedMasks;

  void cacheCallsiteHints();
  void cacheCallsitePreservedMasks();

  const RegisterUnit *unitForName(llvm::StringRef name) const;

  void loadPrototypes();

  bool buildSlotsFromSpecs(llvm::ArrayRef<NativeRegisterSlotSpec> specs,
                           std::vector<NativeSignatureSlot> &slots);

  void applyForcedAbiAndPinnedShapes();

  void gatherExternalShapes();

  unsigned abiInputIndex(llvm::GlobalVariable *global, bool &isFloat) const;

  llvm::GlobalVariable *unitForGlobalName(llvm::StringRef name) const;

  const NativeRegisterDemandCallsiteFacts *
  demandFactsForCall(const llvm::CallBase *call) const;

  llvm::APInt callOutObservedMask(const llvm::CallInst *node,
                                  unsigned width) const;

  std::set<std::string>
  observedExternalReturns(llvm::ArrayRef<const llvm::CallBase *> calls) const;

  std::map<std::string, llvm::APInt>
  observedExternalReturnMasks(
      llvm::ArrayRef<const llvm::CallBase *> calls) const;

  bool buildShapeFromMetadata(const NativeExternalCallShape &meta,
                              SignatureShape &shape) const;

  SignatureShape inferShapeFromCallEvidence(
      llvm::ArrayRef<const llvm::CallBase *> calls);

  void appendObservedExternalReturns(
      llvm::Function &callee, llvm::ArrayRef<const llvm::CallBase *> calls,
      SignatureShape &shape);

  void inferUnknownExternalShapes();

  void gatherIndirectCallsiteShapes();

  static unsigned AbiSlotSizeBits(const AbiFacts::RegisterSlot &slot,
                                  unsigned registerBits);

  bool unitIsAbiOutput(llvm::GlobalVariable *global, bool isFloat) const;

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

  llvm::CallBase *
  resolveCallsiteOwner(llvm::CallInst &node,
                       const NativeRegisterBoundaryInfo &info);

  void indexCallsiteBindings();

  void gatherDemandAndShapes();

  void reportShapes();

  bool isSkipped(llvm::Function &function) const;

  bool hasAddressTakenUses(const llvm::Function &function) const;

  void createReplacementFunctions();

  llvm::Value *bitsOf(llvm::IRBuilder<> &builder, llvm::Value *value,
                      unsigned width);

  llvm::Value *bitsToSlot(llvm::IRBuilder<> &builder, llvm::Value *bits,
                          const NativeSignatureSlot &slot);

  llvm::Value *extractBits(llvm::IRBuilder<> &builder, llvm::Value *value,
                           uint64_t bitOffset, unsigned width,
                           llvm::Twine name);

  llvm::Value *assembleBits(llvm::IRBuilder<> &builder,
                            llvm::ArrayRef<std::tuple<llvm::Value *, unsigned, unsigned>> parts,
                            unsigned width, llvm::Value *fallback,
                            llvm::Twine name, std::set<unsigned> *coveredOut);

  llvm::Value *assembleRange(
      llvm::IRBuilder<> &builder, llvm::GlobalVariable *global, uint64_t begin,
      unsigned width, llvm::ArrayRef<BitSource> sources, bool readGaps,
      llvm::Twine name, const llvm::APInt *gapMask = nullptr);

  std::vector<BitSource> paramSources(llvm::Function &function,
                                      const SignatureShape &shape,
                                      llvm::GlobalVariable *global,
                                      llvm::IRBuilder<> &builder);

  llvm::Value *buildEntryValue(llvm::Function &function,
                               const SignatureShape &shape,
                               const NativeRegisterBoundaryInfo &info,
                               llvm::IRBuilder<> &builder);

  llvm::Value *registerRead(llvm::IRBuilder<> &builder,
                            llvm::GlobalVariable *global, uint64_t bitOffset,
                            unsigned width, llvm::StringRef name);

  void registerWrite(llvm::IRBuilder<> &builder, llvm::GlobalVariable *global,
                     uint64_t bitOffset, unsigned width, llvm::Value *value,
                     llvm::StringRef name);

  std::vector<llvm::CallInst *> callInsBefore(llvm::Instruction *call);

  std::vector<llvm::CallInst *> callOutsAfter(llvm::Instruction *call);

  bool callInScopedToCall(llvm::CallInst &node, llvm::CallBase &call);

  NativeStackAddressAnalysis *stackAnalysis(llvm::Function &function);

  std::optional<int64_t>
  callsiteStackPointerOffset(llvm::CallBase &call) const;

  std::optional<std::pair<llvm::AllocaInst *, int64_t>>
  callerFrameSlotForStackSlot(llvm::CallBase &call,
                              const NativeSignatureSlot &slot);

  llvm::StoreInst *findStackStoreBefore(llvm::CallBase &call,
                                        int64_t frameOffset, uint64_t size,
                                        uint64_t *outRelativeBytes = nullptr,
                                        llvm::AllocaInst *expectedFrame = nullptr);

  std::optional<int64_t> resolveDynamicSpAddress(
      llvm::Value *pointer, llvm::Value *spRoot, int64_t spConst,
      const llvm::DataLayout &layout);

  llvm::StoreInst *findDynamicStackStoreBefore(llvm::CallBase &call,
                                               llvm::Value *spValue,
                                               int64_t delta,
                                               uint64_t size);

  bool canLoadDynamicStackSlotBefore(llvm::CallBase &call,
                                     llvm::Value *spValue, int64_t delta,
                                     uint64_t size);

  bool canLoadStackSlotFromFrameBefore(
      llvm::CallBase &call, int64_t frameOffset, uint64_t size,
      llvm::AllocaInst *&outFrame, llvm::AllocaInst *expectedFrame = nullptr);

  bool stackValueFitsSlot(llvm::Value *value,
                          const NativeSignatureSlot &slot);

  llvm::Value *coerceStackValue(llvm::IRBuilder<> &builder, llvm::Value *value,
                                llvm::Type *target, llvm::Twine name);

  llvm::StoreInst *stackStoreForSlot(llvm::CallBase &call,
                                     const NativeSignatureSlot &slot,
                                     int64_t &frameOffset, uint64_t &size,
                                     uint64_t *outRelativeBytes = nullptr,
                                     llvm::AllocaInst **outFrame = nullptr);

  bool dynamicSpForSlot(llvm::CallBase &call, const NativeSignatureSlot &slot,
                        llvm::Value *&spValue, int64_t &delta,
                        uint64_t &size);

  llvm::Value *extractStackSlotValue(llvm::IRBuilder<> &builder,
                                     llvm::Value *argument,
                                     uint64_t relativeBytes,
                                     llvm::Type *accessType,
                                     llvm::StringRef name);

  bool canReadStackSlotBefore(llvm::CallBase &call,
                              const NativeSignatureSlot &slot);

  llvm::Value *buildStackArgForSlot(
      llvm::IRBuilder<> &builder, const NativeSignatureSlot &slot,
      llvm::CallBase &call,
      llvm::SmallVectorImpl<interface_rewrite_detail::ConsumedTailStackStore>
          *consumedStores = nullptr);

  llvm::Value *buildArgForSlot(
      llvm::IRBuilder<> &builder, llvm::ArrayRef<llvm::CallInst *> callIns,
      const NativeSignatureSlot &slot, llvm::CallBase *targetCall,
      llvm::SmallVectorImpl<interface_rewrite_detail::ConsumedTailStackStore>
          *consumedStores = nullptr);

  // 100% sound 护栏：判断被尾调用栈实参消费的入口栈槽 store 是否可删除。
  bool canEraseTailOutgoingStackStore(llvm::StoreInst &store,
                                      llvm::Instruction *rewrittenCall,
                                      llvm::Function &function,
                                      llvm::ArrayRef<
                                          std::pair<int64_t, int64_t>>
                                          consumedRanges);

  bool entryBoundaryNeedsRegisterRead(llvm::Function &function,
                                      llvm::GlobalVariable *global);

  llvm::GlobalVariable *
  registerGlobalReferencedBy(llvm::Value *value) const;

  void collectInternalActiveCalleeGlobalReads();

  bool internalActiveCalleeReadsGlobalAtEntry(
      llvm::Function &callee, llvm::GlobalVariable *global) const;

  void refineInternalStackParams();

  void rewriteInternalCalls();

  bool registerConsumedByFixedSlot(llvm::GlobalVariable *global,
                                   const SignatureShape &shape) const;

  void appendVarArgTails(llvm::IRBuilder<> &builder,
                         llvm::ArrayRef<llvm::CallInst *> callIns,
                         llvm::ArrayRef<llvm::CallInst *> callOuts,
                         llvm::CallBase *call, llvm::Function *calleeBody,
                         const SignatureShape &shape, bool externalCallee,
                         std::vector<llvm::Value *> &args);

  void rewriteInternalCall(llvm::CallBase &call);

  void rewriteIndirectCalls();

  void rewriteIndirectCall(llvm::CallBase &call);

  void rewriteCallOuts(llvm::Function *callee, const SignatureShape &shape,
                       llvm::Instruction *newCall, bool externalCallee,
                       llvm::ArrayRef<llvm::CallInst *> outs,
                       const std::map<llvm::GlobalVariable *, llvm::APInt>
                           *preservedMasks = nullptr);

  llvm::Value *extractSlotResult(llvm::IRBuilder<> &builder,
                                 const SignatureShape &shape,
                                 llvm::Instruction *call, unsigned index);

  std::string unitName(llvm::GlobalVariable *global) const;

  bool valueIsSameRegisterEntryRead(llvm::Value *value,
                                    llvm::GlobalVariable *global) const;

  void rewriteBodies();

  void rewriteStackParamLoads(llvm::Function &function,
                             const SignatureShape &shape);

  void rewriteBody(llvm::Function &function);

  void rewriteReturns(llvm::Function &function, const SignatureShape *shape,
                      llvm::ArrayRef<llvm::CallInst *> exits);

  void finalize();

  llvm::Module &Module;
  NativeRegisterInterfaceRewriteOptions Options;
  bool Win64Abi = false;
  std::map<llvm::GlobalVariable *, RegisterUnit> Units;
  AbiFacts Abi;
  std::map<llvm::GlobalVariable *, unsigned> Widths;
  NativeRegisterDemandSummary Demand;
  std::map<const llvm::CallBase *,
           const NativeRegisterDemandCallsiteFacts *>
      CallsiteDemand;
  // 局部 SSA 交接的逐间接调用输入槽（空列表 = 推断为 0 参）。
  std::map<const llvm::CallBase *,
           std::vector<NativeRegisterCallInputSlot>>
      IndirectCallInputs;
  // 间接调用点的类型化 shape（参数来自上面的输入槽，返回来自 Demand / 尾调用
  // 继承）。间接调用没有 Function 对象，只能按调用指令指针保存。
  std::map<llvm::CallBase *, SignatureShape> IndirectCallShapes;
  std::map<llvm::Function *,
           std::map<std::string, const NativeRegisterDemandRegisterFacts *>>
      FactIndex;
  // 函数对象被类型化替换后按名字仍能找到同一份 facts（见 rewriteCallOuts）。
  std::map<std::string,
           std::map<std::string, const NativeRegisterDemandRegisterFacts *>>
      FactIndexByName;
  std::map<llvm::Function *, SignatureShape> Shapes;
  NativeExternalPrototypeMap Prototypes;
  // Phase 1 交接的未知外部固定输入前缀。只按声明使用；调用点尾巴仍来自
  // 精确的 call_in 证据。
  std::map<std::string, NativeExternalCallShape, std::less<>>
      InferredExternalDeclShapes;
  std::map<llvm::Function *, SignatureShape> ExternalShapes;
  std::map<std::pair<llvm::Function *, uint64_t>,
           std::vector<llvm::CallBase *>>
      CallsiteById;
  std::map<llvm::Function *, std::unique_ptr<llvm::DominatorTree>>
      DominatorTrees;
  std::map<llvm::Function *,
           std::unique_ptr<NativeStackAddressAnalysis>>
      StackAnalyses;
  std::map<llvm::CallBase *, std::vector<llvm::CallInst *>> CallInsByOwner;
  std::map<llvm::CallBase *, std::vector<llvm::CallInst *>> CallOutsByOwner;
  // 动态 SP 调用点归属：owner 调用 -> 其 callsite_sp 锚点（indexCallsiteBindings
  // 按 callsiteId 建立，与 call_in 同规则）。
  llvm::DenseMap<llvm::CallBase *, llvm::CallInst *> CallsiteSpByOwner;
  // 重建后的 Function 对象 → shape（旧对象在 Shapes 里；类型没变的函数直接复用）。
  std::map<llvm::Function *, const SignatureShape *> ActiveShapes;
  // rewriteInternalCalls() 改写前收集的每个 active callee 的入口寄存器全局读。
  // 用于让调用点判定与模块函数顺序无关，避免把改写嵌套调用时插入的临时
  // clobber_read 误当成 callee 的入口读。
  std::map<llvm::Function *, std::set<llvm::GlobalVariable *>>
      InternalActiveCalleeEntryGlobals;
  std::map<llvm::Function *, llvm::Function *> NewFunctions;
  NativeRegisterInterfaceRewriteSummary Summary;
};

} // namespace notdec::bin2llvm
