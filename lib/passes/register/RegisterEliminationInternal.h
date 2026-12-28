#pragma once
#include "notdec-bin2llvm/passes/register/NativeRegisterElimination.h"

#include "core/NotDecIntrinsics.h"
#include "core/NotDecMetadata.h"
#include "passes/register/RegisterModel.h"

#include "notdec-bin2llvm/abi/NativeAbi.h"
#include "notdec-bin2llvm/abi/NativeExternalPrototype.h"
#include "notdec-bin2llvm/intrinsics/NativeX87Intrinsic.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterBoundary.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialRead.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialWrite.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterValueRange.h"
#include "notdec-bin2llvm/passes/register/NativeRegisterPreSummaryPeephole.h"
#include "notdec-bin2llvm/passes/register/NativeRegisterDemandAnalysis.h"
#include "notdec-bin2llvm/passes/register/NativeRegisterSummary.h"
#include "notdec-bin2llvm/passes/stack/NativeStackAddress.h"
#include "notdec-bin2llvm/passes/stack/NativeStackCanaryCleanup.h"
#include "notdec-bin2llvm/passes/stack/NativeStackFrame.h"
#include "notdec-bin2llvm/passes/vararg/NativeVarArgRewrite.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/Hashing.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/IR/ValueHandle.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/InstCombine/InstCombine.h"
#include "llvm/Transforms/Scalar/SimplifyCFG.h"
#include "llvm/Transforms/Utils/Local.h"

#include <algorithm>
#include <deque>
#include <functional>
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

using KnownExternalPrototype = NativeExternalPrototype;

struct SummaryRegisterFact {
  // bool 字段是 mask 的整寄存器投影；精确判断用 mask 字段。
  bool MayUseEntry = false;
  bool MayBeEntry = true;
  bool MayBeDefined = false;
  bool LiveOut = false;
  llvm::APInt MayUseEntryMask;
  // Phase 1 结构效应里的原始入口读掩码（!notdec.register.summary 的
  // may_use_entry_mask，未被值层 EntryDemanded 裁剪）。旧 summary 读取端
  // 可能不填它；空位宽表示"没有原始事实可用"，此时调用方回退到
  // MayUseEntryMask 的旧语义。Phase 2 synthesizeDemandFacts 必须保留它：
  // 判断"入口读是否从 bit 0 开始"只能看这个原始集合，不能用位级裁剪后的
  // 稀疏掩码。
  llvm::APInt RawMayUseEntryMask;
  llvm::APInt MayBeEntryMask;
  llvm::APInt MayBeDefinedMask;
  llvm::APInt LiveInMask;
  llvm::APInt LiveOutMask;
  // 返回槽里"可能还是入口值"的位（LiveOut ∩ MayBeEntry ∩ MayBeDefined）。出口
  // 要交回这些位，入口就必须有形参承载（Arch2.md 第 13 节的"双向位"）。
  llvm::APInt ReturnEntryMask;
  // 非 ABI 输出寄存器 / 浮点 ABI 输出寄存器的出口来源摘要（Phase 1 计算，
  // 写入 !notdec.register.summary 的 exit_origin_facts 字段）。HasExitOriginFacts
  // 标记这两个 bool 是否已由 rich summary 填充（区分手写/旧 metadata）。
  bool HasExitOriginFacts = false;
  bool ExitOnlyNonAbiClobberOrEntry = false;
  bool ExitOnlyNonFloatClobberOrEntry = false;
};

struct FunctionSummaryFacts {
  bool NoReturn = false;
  std::map<std::string, SummaryRegisterFact> Registers;
};

struct AbiFacts {
  std::set<std::string> Inputs;
  std::vector<std::string> InputsInOrder;
  // ABI slots keep the cspec register name and the backing lifted register
  // separate.  For x86-64 this lets XMM0_Qa be consumed as the low lane of
  // the lifted ZMM0 global without changing the register model.
  struct RegisterSlot {
    std::string UnitName;
    std::string AbiName;
    std::string MetaType;
    unsigned OffsetBits = 0;
    unsigned SizeBits = 0;
  };
  // Stack pentry copied from cspec metadata.  A single Ghidra stack pentry
  // normally describes a repeating argument area; concrete argument slots below
  // are expanded from this range, never from an architecture hardcode.
  struct StackSlot {
    std::string Space;
    std::string MetaType;
    uint64_t Offset = 0;
    uint32_t MinSize = 0;
    uint32_t MaxSize = 0;
    uint32_t Align = 0;
    size_t AbiIndex = 0;
  };
  std::vector<RegisterSlot> IntegerInputsInOrder;
  std::vector<RegisterSlot> FloatInputsInOrder;
  std::vector<StackSlot> StackInputsInOrder;
  std::set<std::string> Outputs;
  std::vector<std::string> OutputsInOrder;
  std::vector<RegisterSlot> IntegerOutputsInOrder;
  std::vector<RegisterSlot> FloatOutputsInOrder;
  std::set<std::string> InternalParamRegisters;
  std::set<std::string> InternalReturnRegisters;
  std::set<std::string> Unaffected;
  std::map<std::string, llvm::APInt> UnaffectedMasks;
  std::set<std::string> KilledByCall;
  std::string StackPointer;
  uint64_t StackShift = 0;
};

enum class CallRegisterEffect {
  Preserve,
  ReturnValue,
  Clobber,
  Unknown,
};

struct RegisterRangeKey {
  llvm::GlobalVariable *Global = nullptr;
  uint64_t BitOffset = 0;
  uint32_t BitWidth = 0;

  bool operator<(const RegisterRangeKey &other) const {
    return std::tie(Global, BitOffset, BitWidth) <
           std::tie(other.Global, other.BitOffset, other.BitWidth);
  }

  bool operator==(const RegisterRangeKey &other) const {
    return Global == other.Global && BitOffset == other.BitOffset &&
           BitWidth == other.BitWidth;
  }
};

struct RangedSSAValue {
  llvm::Value *Value = nullptr;
  RegisterRangeKey CoveredRange;
};

using BlockRangeKey = std::pair<llvm::BasicBlock *, RegisterRangeKey>;

using InstRangeKey = std::pair<llvm::Instruction *, RegisterRangeKey>;

using LiveRegisterRanges = std::set<RegisterRangeKey>;

enum class RangeEventKind { Read, Write, Clobber };

using CallRangeValueKey =
    std::tuple<llvm::Instruction *, RegisterRangeKey, std::string>;

// FunctionBuilder-local DenseMap key descriptors. They live in
// notdec::bin2llvm (never in namespace llvm) and are only passed explicitly as
// the KeyInfo template argument of the containers that need them.
struct RegisterRangeKeyDenseMapInfo {
  static RegisterRangeKey getEmptyKey() {
    return RegisterRangeKey{
        llvm::DenseMapInfo<llvm::GlobalVariable *>::getEmptyKey(),
        ~uint64_t(0), ~uint32_t(0)};
  }
  static RegisterRangeKey getTombstoneKey() {
    return RegisterRangeKey{
        llvm::DenseMapInfo<llvm::GlobalVariable *>::getTombstoneKey(),
        ~uint64_t(0) - 1, ~uint32_t(0) - 1};
  }
  static unsigned getHashValue(const RegisterRangeKey &key) {
    return llvm::hash_combine(key.Global, key.BitOffset, key.BitWidth);
  }
  static bool isEqual(const RegisterRangeKey &lhs,
                      const RegisterRangeKey &rhs) {
    return lhs == rhs;
  }
};

struct BlockRangeKeyDenseMapInfo {
  static BlockRangeKey getEmptyKey() {
    return BlockRangeKey{llvm::DenseMapInfo<llvm::BasicBlock *>::getEmptyKey(),
                         RegisterRangeKeyDenseMapInfo::getEmptyKey()};
  }
  static BlockRangeKey getTombstoneKey() {
    return BlockRangeKey{
        llvm::DenseMapInfo<llvm::BasicBlock *>::getTombstoneKey(),
        RegisterRangeKeyDenseMapInfo::getTombstoneKey()};
  }
  static unsigned getHashValue(const BlockRangeKey &key) {
    return llvm::hash_combine(
        llvm::DenseMapInfo<llvm::BasicBlock *>::getHashValue(key.first),
        RegisterRangeKeyDenseMapInfo::getHashValue(key.second));
  }
  static bool isEqual(const BlockRangeKey &lhs, const BlockRangeKey &rhs) {
    return lhs.first == rhs.first && lhs.second == rhs.second;
  }
};

struct CallRangeEvidenceKey {
  llvm::CallBase *Call = nullptr;
  RegisterRangeKey Range;

  bool operator==(const CallRangeEvidenceKey &other) const {
    return Call == other.Call && Range == other.Range;
  }
};

struct CallRangeEvidenceKeyDenseMapInfo {
  static CallRangeEvidenceKey getEmptyKey() {
    return CallRangeEvidenceKey{
        llvm::DenseMapInfo<llvm::CallBase *>::getEmptyKey(),
        RegisterRangeKeyDenseMapInfo::getEmptyKey()};
  }
  static CallRangeEvidenceKey getTombstoneKey() {
    return CallRangeEvidenceKey{
        llvm::DenseMapInfo<llvm::CallBase *>::getTombstoneKey(),
        RegisterRangeKeyDenseMapInfo::getTombstoneKey()};
  }
  static unsigned getHashValue(const CallRangeEvidenceKey &key) {
    return llvm::hash_combine(
        llvm::DenseMapInfo<llvm::CallBase *>::getHashValue(key.Call),
        RegisterRangeKeyDenseMapInfo::getHashValue(key.Range));
  }
  static bool isEqual(const CallRangeEvidenceKey &lhs,
                      const CallRangeEvidenceKey &rhs) {
    return lhs == rhs;
  }
};

struct CallRangeValueKeyDenseMapInfo {
  static CallRangeValueKey getEmptyKey() {
    return CallRangeValueKey{
        llvm::DenseMapInfo<llvm::Instruction *>::getEmptyKey(),
        RegisterRangeKeyDenseMapInfo::getEmptyKey(), std::string()};
  }
  static CallRangeValueKey getTombstoneKey() {
    return CallRangeValueKey{
        llvm::DenseMapInfo<llvm::Instruction *>::getTombstoneKey(),
        RegisterRangeKeyDenseMapInfo::getTombstoneKey(), std::string()};
  }
  static unsigned getHashValue(const CallRangeValueKey &key) {
    return llvm::hash_combine(
        llvm::DenseMapInfo<llvm::Instruction *>::getHashValue(std::get<0>(key)),
        RegisterRangeKeyDenseMapInfo::getHashValue(std::get<1>(key)),
        llvm::StringRef(std::get<2>(key)));
  }
  static bool isEqual(const CallRangeValueKey &lhs,
                      const CallRangeValueKey &rhs) {
    return std::get<0>(lhs) == std::get<0>(rhs) &&
           std::get<1>(lhs) == std::get<1>(rhs) &&
           std::get<2>(lhs) == std::get<2>(rhs);
  }
};

struct PlannedRangeLookupKey {
  llvm::GlobalVariable *Global = nullptr;
  uint64_t BitOffset = 0;
  uint32_t BitWidth = 0;

  bool operator==(const PlannedRangeLookupKey &other) const {
    return Global == other.Global && BitOffset == other.BitOffset &&
           BitWidth == other.BitWidth;
  }
};

struct PlannedRangeLookupKeyDenseMapInfo {
  static PlannedRangeLookupKey getEmptyKey() {
    return PlannedRangeLookupKey{
        llvm::DenseMapInfo<llvm::GlobalVariable *>::getEmptyKey(),
        ~uint64_t(0), ~uint32_t(0)};
  }
  static PlannedRangeLookupKey getTombstoneKey() {
    return PlannedRangeLookupKey{
        llvm::DenseMapInfo<llvm::GlobalVariable *>::getTombstoneKey(),
        ~uint64_t(0) - 1, ~uint32_t(0) - 1};
  }
  static unsigned getHashValue(const PlannedRangeLookupKey &key) {
    return llvm::hash_combine(key.Global, key.BitOffset, key.BitWidth);
  }
  static bool isEqual(const PlannedRangeLookupKey &lhs,
                      const PlannedRangeLookupKey &rhs) {
    return lhs == rhs;
  }
};

// Per-block layered range caches. Clearing a block is a single outer-map
// erase instead of scanning every range in the function.
template <typename ValueT>
using BlockRangeMap = llvm::DenseMap<
    llvm::BasicBlock *,
    llvm::SmallDenseMap<RegisterRangeKey, ValueT, 4,
                        RegisterRangeKeyDenseMapInfo>>;

using RegisterRangeSet =
    llvm::DenseSet<RegisterRangeKey, RegisterRangeKeyDenseMapInfo>;
using BlockRangeSetMap =
    llvm::DenseMap<llvm::BasicBlock *, RegisterRangeSet>;

// Thin local adapter: LLVM 22's DenseMap does not expose emplace(), while a
// few existing call sites in FunctionBuilderSignature.cpp still spell
// emplace(...). Keep those maps as DenseMaps while forwarding emplace to
// try_emplace, without touching namespace llvm.
template <typename KeyT, typename ValueT,
          typename KeyInfoT = llvm::DenseMapInfo<KeyT>>
class FunctionBuilderDenseMap
    : public llvm::DenseMap<KeyT, ValueT, KeyInfoT> {
  using Base = llvm::DenseMap<KeyT, ValueT, KeyInfoT>;

public:
  using Base::Base;
  using Base::operator=;

  template <typename KeyArgT, typename... ArgsT>
  std::pair<typename Base::iterator, bool> emplace(KeyArgT &&key,
                                                   ArgsT &&...args) {
    return this->try_emplace(std::forward<KeyArgT>(key),
                             std::forward<ArgsT>(args)...);
  }
};

// Non-owning view of a cached SmallVector; converts implicitly to std::vector
// so existing callers that still expect a value vector keep compiling.
struct PlannedRangeCoveringResult {
  llvm::ArrayRef<RegisterRangeKey> Ranges;

  bool empty() const { return Ranges.empty(); }
  size_t size() const { return Ranges.size(); }
  const RegisterRangeKey &front() const { return Ranges.front(); }
  const RegisterRangeKey &operator[](size_t index) const {
    return Ranges[index];
  }
  const RegisterRangeKey *begin() const { return Ranges.begin(); }
  const RegisterRangeKey *end() const { return Ranges.end(); }
  const RegisterRangeKey *data() const { return Ranges.data(); }

  operator llvm::ArrayRef<RegisterRangeKey>() const { return Ranges; }
  operator std::vector<RegisterRangeKey>() const {
    if (Ranges.empty()) {
      return {};
    }
    return std::vector<RegisterRangeKey>(Ranges.begin(), Ranges.end());
  }
};

namespace fb_detail {

template <typename ValueT>
inline ValueT *lookupBlockRange(BlockRangeMap<ValueT> &map,
                                const BlockRangeKey &key) {
  auto outerIt = map.find(key.first);
  if (outerIt == map.end()) {
    return nullptr;
  }
  auto innerIt = outerIt->second.find(key.second);
  if (innerIt == outerIt->second.end()) {
    return nullptr;
  }
  return &innerIt->second;
}

template <typename ValueT>
inline const ValueT *lookupBlockRange(const BlockRangeMap<ValueT> &map,
                                      const BlockRangeKey &key) {
  auto outerIt = map.find(key.first);
  if (outerIt == map.end()) {
    return nullptr;
  }
  auto innerIt = outerIt->second.find(key.second);
  if (innerIt == outerIt->second.end()) {
    return nullptr;
  }
  return &innerIt->second;
}

template <typename ValueT>
inline bool containsBlockRange(const BlockRangeMap<ValueT> &map,
                               const BlockRangeKey &key) {
  auto outerIt = map.find(key.first);
  if (outerIt == map.end()) {
    return false;
  }
  return outerIt->second.count(key.second) != 0;
}

template <typename ValueT>
inline ValueT &getOrCreateBlockRange(BlockRangeMap<ValueT> &map,
                                     const BlockRangeKey &key) {
  return map[key.first][key.second];
}

template <typename ValueT>
inline void setBlockRange(BlockRangeMap<ValueT> &map, const BlockRangeKey &key,
                          ValueT value) {
  map[key.first][key.second] = std::move(value);
}

template <typename ValueT>
inline bool eraseBlockRange(BlockRangeMap<ValueT> &map,
                            const BlockRangeKey &key) {
  auto outerIt = map.find(key.first);
  if (outerIt == map.end()) {
    return false;
  }
  bool erased = outerIt->second.erase(key.second) != 0;
  if (outerIt->second.empty()) {
    map.erase(outerIt);
  }
  return erased;
}

template <typename ValueT>
inline void clearBlockRangeGlobal(BlockRangeMap<ValueT> &map,
                                  llvm::BasicBlock &block,
                                  llvm::GlobalVariable *global) {
  auto outerIt = map.find(&block);
  if (outerIt == map.end()) {
    return;
  }
  auto &inner = outerIt->second;
  llvm::SmallVector<RegisterRangeKey, 8> toErase;
  for (const auto &entry : inner) {
    if (entry.first.Global == global) {
      toErase.push_back(entry.first);
    }
  }
  for (const RegisterRangeKey &key : toErase) {
    inner.erase(key);
  }
  if (inner.empty()) {
    map.erase(outerIt);
  }
}

template <typename ValueT>
inline void clearBlockRanges(BlockRangeMap<ValueT> &map,
                             llvm::BasicBlock &block) {
  map.erase(&block);
}

inline bool containsBlockRange(const BlockRangeSetMap &map,
                               const BlockRangeKey &key) {
  auto outerIt = map.find(key.first);
  if (outerIt == map.end()) {
    return false;
  }
  return outerIt->second.count(key.second) != 0;
}

inline bool insertBlockRange(BlockRangeSetMap &map, const BlockRangeKey &key) {
  return map[key.first].insert(key.second).second;
}

inline bool eraseBlockRange(BlockRangeSetMap &map, const BlockRangeKey &key) {
  auto outerIt = map.find(key.first);
  if (outerIt == map.end()) {
    return false;
  }
  bool erased = outerIt->second.erase(key.second);
  if (outerIt->second.empty()) {
    map.erase(outerIt);
  }
  return erased;
}

inline void clearBlockRangeGlobal(BlockRangeSetMap &map,
                                  llvm::BasicBlock &block,
                                  llvm::GlobalVariable *global) {
  auto outerIt = map.find(&block);
  if (outerIt == map.end()) {
    return;
  }
  auto &inner = outerIt->second;
  llvm::SmallVector<RegisterRangeKey, 8> toErase;
  for (const RegisterRangeKey &key : inner) {
    if (key.Global == global) {
      toErase.push_back(key);
    }
  }
  for (const RegisterRangeKey &key : toErase) {
    inner.erase(key);
  }
  if (inner.empty()) {
    map.erase(outerIt);
  }
}

inline void clearBlockRanges(BlockRangeSetMap &map,
                             llvm::BasicBlock &block) {
  map.erase(&block);
}

} // namespace fb_detail

struct CallArgStoreBinding {
  llvm::StoreInst *Store = nullptr;
  const RegisterUnit *Unit = nullptr;
  llvm::Value *RegisterValue = nullptr;
  llvm::Value *Value = nullptr;
  llvm::Type *ValueType = nullptr;
  unsigned Index = 0;
};

struct RelativeStoreGroup {
  NativeStackAddressKind Kind =
      NativeStackAddressKind::RelativeStackPointer;
  llvm::Value *Base = nullptr;
  std::map<int64_t, llvm::StoreInst *> Stores;
};

struct DemandedBitsState {
  std::map<llvm::Value *, llvm::APInt> Bits;
  std::vector<llvm::Value *> Worklist;

  static llvm::APInt fullMask(unsigned bitWidth) {
    return llvm::APInt::getAllOnes(bitWidth);
  }

  static llvm::APInt trimmedMask(const llvm::APInt &mask, unsigned bitWidth) {
    if (bitWidth == 0) {
      return llvm::APInt();
    }
    if (mask.getBitWidth() == bitWidth) {
      return mask;
    }
    if (mask.getBitWidth() < bitWidth) {
      return mask.zext(bitWidth);
    }
    return mask.trunc(bitWidth);
  }

  static unsigned bitWidthOf(const llvm::Value &value) {
    llvm::Type *type = value.getType();
    if (type == nullptr || !type->isSized()) {
      return 0;
    }
    return type->getScalarSizeInBits();
  }

  void addBits(llvm::Value *value, llvm::APInt bits) {
    if (value == nullptr || bits.isZero()) {
      return;
    }
    unsigned bitWidth = bitWidthOf(*value);
    if (bitWidth == 0) {
      return;
    }
    bits = trimmedMask(bits, bitWidth);
    if (bits.isZero()) {
      return;
    }
    auto it = Bits.find(value);
    if (it == Bits.end()) {
      Bits.emplace(value, bits);
      Worklist.push_back(value);
      return;
    }
    llvm::APInt combined = it->second | bits;
    if (combined != it->second) {
      it->second = combined;
      Worklist.push_back(value);
    }
  }

  llvm::APInt bitsOf(llvm::Value *value) const {
    if (value == nullptr) {
      return llvm::APInt();
    }
    auto it = Bits.find(value);
    if (it == Bits.end()) {
      return llvm::APInt(bitWidthOf(*value), 0);
    }
    return it->second;
  }
};

enum class NativeSignatureSlotKind {
  IntegerRegister,
  FloatRegister,
  IntegerStack,
  FloatStack,
};

struct NativeSignatureSlot {
  NativeSignatureSlotKind Kind = NativeSignatureSlotKind::IntegerRegister;
  const RegisterUnit *Unit = nullptr;
  std::string AbiName;
  std::string MetaType;
  std::string StackSpace;
  uint64_t StackOffset = 0;
  uint32_t StackSize = 0;
  uint32_t StackAlign = 0;
  unsigned OffsetBits = 0;
  unsigned SizeBits = 0;
  llvm::Type *LlvmType = nullptr;
  // True when this stack parameter has direct incoming-load evidence or was
  // propagated from a tail-call callee.  Such parameters must not be trimmed
  // only because one callsite binding prefix is short.
  bool PreserveParam = false;
};

struct SignatureShape {
  std::vector<NativeSignatureSlot> Params;
  std::vector<NativeSignatureSlot> Returns;
  bool VarArg = false;
  // Bounded varargs, such as open(path, flags[, mode]), should keep the LLVM
  // vararg type but must not pull in every ABI input register as an argument.
  // Zero means the vararg tail is unbounded.
  unsigned MaxArgs = 0;
};

struct RangeReturnHelper {
  RegisterRangeKey Range;
  llvm::CallInst *Helper = nullptr;
};

// 第一遍 builder 在 shape 还没最终确定时产生的调用后状态占位。签名重写
// 之后这些占位可能已经能由最终 shape 解析（返回槽里有这个 unit/range），
// 需要在 cleanup 把它们换成真实返回值，而不是落成寄存器读。
struct ClobberPlaceholder {
  llvm::WeakVH Placeholder;
  llvm::GlobalVariable *Global = nullptr;
  uint64_t BitOffset = 0;
  uint32_t BitWidth = 0;
};

struct SignatureRewriteState {
  std::map<llvm::Function *, SignatureShape> Shapes;
  // 局部 Range SSA 阶段填充：调用点证据需要的 ABI 输入候选槽，以及已知外部
  // 函数的调用形状（与 summary 用的是同一份 map）。builder 在局部模式下用它
  // 生成 notdec.reg.call_in 证据锚点。
  std::vector<NativeRegisterCallInputSlot> LocalEvidenceSlots;
  const NativeExternalCallShapeMap *LocalExternalShapes = nullptr;
  // 局部 SSA 阶段用 inferExternalCallShapes 得到的逐调用点精确形状（已知
  // vararg 的尾巴、未知外部的逐点实参）。只能按调用点查，不能退化成按
  // callee 名字取所有证据槽，否则未触碰的入口寄存器会被当成实参。
  const NativeExternalCallsiteShapeMap *LocalExternalCallsiteShapes = nullptr;
  // Indirect calls do not have a callee Function to hang a rewritten type on.
  // Keep their inferred type on the callsite, then rebuild the call with the
  // typed function pointer during signature rewrite.
  std::map<llvm::CallBase *, SignatureShape> IndirectCallShapes;
  // V7 single-engine: local SSA builder runs before callsite evidence inference,
  // so keep candidate call_in nodes and defer pruning to the outer engine.
  bool DeferCallsiteEvidenceInference = false;
  // Values written to a register by an instruction tagged with
  // !notdec.register.float_write.  Reused by local evidence collection so
  // integer-packed values are not mistaken for floating-point arguments.
  llvm::DenseSet<const llvm::Value *> FloatWrittenValues;
  // Per-callsite parameter evidence for indirect calls.  The evidence is
  // collected by NativeRegisterSummary from LocalDefinition / ForwardedEntry /
  // CallClobber provenance before SSA rewriting; this avoids treating every
  // ABI input register as a parameter just because it has some current SSA
  // value at the call.
  std::map<const llvm::CallBase *, std::vector<NativeRegisterCallInputSlot>>
      IndirectCallInputs;
  std::map<llvm::CallBase *, std::vector<CallArgStoreBinding>> CallArgs;
  // 纯跳板（单条 tail call + ret）→ 它转发的目标声明。必须在 builder 之前
  // 收集：builder 会把函数体改写成带 summary_clobber 占位的形态，之后再按
  // "函数体只有 call+ret"就认不出来了。
  std::map<llvm::Function *, llvm::Function *> ForwarderTargets;
  // "这个值/这条 store 是不是被调用点记录过"的模块级集合，在记录绑定时增量插入
  // （见 collectSignatureCallArgs）。原来每个函数重建一次要扫全模块 CallArgs，
  // wolfssl 上占 33% 采样；这里查询 O(1) 且不用重建。存的是原始值：本函数自己的
  // 值可能被 Replacement 改写，由 FunctionBuilder 用 LocalRecordedValues 再解析一次。
  llvm::DenseSet<llvm::Value *> CallArgRecordedValues;
  llvm::DenseSet<llvm::StoreInst *> CallArgRecordedStores;
  // 按函数名分组的绑定值：解析（resolve）用的是"当前正在构建的函数"的 Replacement 表，
  // 所以查询时要单独按解析结果比一次。用函数名分组而不是 Function*，是因为签名重写会
  // 换成新的 Function 对象（名字保持不变），清理遍按名字仍能找到同一批记录值。
  std::map<std::string, std::vector<llvm::Value *>>
      CallArgRecordedValuesByFunction;
  // 调用点每个参数槽在"调用前那一刻"的按位 SSA 值：改写阶段 bindingForIndex
  // 找不到绑定时按 (call, index) 查它，而不是造 unknown。绑定收集为了保持
  // "前缀"语义，遇到第一个读不出值的槽就停；这张表逐槽记录、不因前一个槽失败
  // 而放弃后面的槽，所以能补上断档处的值。栈槽在第二遍（栈地址稳定后）记录。
  std::map<llvm::CallBase *, std::map<unsigned, llvm::Value *>>
      CallArgRangeValues;
  std::map<llvm::CallBase *, std::map<std::string, llvm::CallInst *>>
      ReturnHelpers;
  std::map<llvm::CallBase *, std::vector<RangeReturnHelper>> RangeReturnHelpers;
  std::vector<ClobberPlaceholder> ClobberPlaceholders;
  std::map<llvm::Function *,
           std::map<llvm::ReturnInst *, std::vector<llvm::Value *>>>
      FunctionReturns;
  std::map<llvm::Value *, llvm::Value *> ValueMap;
  std::set<llvm::StoreInst *> StoresToErase;
  std::vector<NativeRegisterEliminationWarning> Warnings;
  // External prototypes come from the built-in libc table plus an optional JSON
  // overlay.  Keep one shared map so every signature decision classifies known
  // and unknown declarations the same way.
  const NativeExternalPrototypeMap *ExternalPrototypes = nullptr;
  // Known vararg tails are inferred per callsite between the two register
  // summary runs.  The declaration shape still contains fixed parameters only.
  const NativeExternalCallsiteShapeMap *ExternalCallsiteShapes = nullptr;
  // 内部 vararg 调用点的前向寄存器来源证据（由第一遍 NativeRegisterSummary
  // 收集，供 FunctionBuilder::callParamSlots 按调用点收窄尾参）。
  // SseVarArgCount 必须在任何 IR 重写之前预计算，避免后续删掉 store @RAX。
  struct InternalVarArgCallsiteInfo {
    NativeRegisterExternalCallsite Evidence;
    std::optional<unsigned> SseVarArgCount;
  };
  std::map<const llvm::CallBase *, InternalVarArgCallsiteInfo>
      InternalVarArgCallsites;
  // Calls rebuilt by SummarySSA already carry their ABI inputs as LLVM
  // operands, so the later register-store liveness pass must not treat them as
  // users of @RDI/@RSI/... globals.
  std::set<const llvm::CallBase *> RewrittenCalls;
  // 动态 SP（VLA/alloca 后 SP 不再是静态帧偏移）的可分析调用点：
  // captureCallsiteStackPointerOffsets 登记，FunctionBuilder 在这些调用点
  // 发出 notdec.register.callsite_sp 锚点固化调用瞬间的 SP SSA 值。
  llvm::DenseSet<llvm::CallBase *> DynamicSpCallsites;
};

enum class AbiConvention { External, Internal };

enum : unsigned {
  SourceReal = 1u << 0,
  SourceClobber = 1u << 1,
  SourceUnknown = 1u << 2,
};

const CallArgStoreBinding *
bindingForIndex(const std::vector<CallArgStoreBinding> &bindings,
                unsigned index);

bool sameStackSignatureSlot(const NativeSignatureSlot &lhs,
                            const NativeSignatureSlot &rhs);

const NativeExternalPrototypeMap &
externalPrototypesForState(const SignatureRewriteState &state);

const NativeExternalCallShape *
externalCallsiteShapeForCall(const SignatureRewriteState &state,
                             const llvm::CallBase &call);

void attachUnknownValueMetadata(llvm::Value *value, llvm::StringRef reason,
                                llvm::StringRef functionName = "",
                                llvm::StringRef calleeName = "",
                                llvm::StringRef registerName = "",
                                llvm::StringRef kind = "",
                                llvm::StringRef detail = "");

// ABI 未定义位的专用标注。这些位在二进制里"有值但没有任何约定"（例如 double
// 返回之后 XMM0 的高 64 位），和"我们不知道值"是两件事：
//   - 值本身仍然用 notdec.unknown.<ty> 承载（保持确定性，不用 poison/undef，
//     理由见 NotDecIntrinsics.cpp 的注释和 logs/20260927-02 计划）；
//   - 但额外挂 !notdec.abi_undefined 标记，并把 reason 记成 abi_undefined_bits，
//     指标/审计据此把它从 unknown 里分出来，不参与"建模缺口"的统计。
// 使用前提：调用点确实能从 ABI 上证明这些位不属于任何返回值（例如已知 callee
// 的返回槽只有 64 位浮点，而请求的位段整个落在槽之上）。
void attachAbiUndefinedValueMetadata(llvm::Value *value,
                                     llvm::StringRef functionName,
                                     llvm::StringRef calleeName,
                                     llvm::StringRef registerName,
                                     unsigned slotBits, unsigned unitBits,
                                     llvm::StringRef abiKind);

llvm::Value *unknownValueBefore(llvm::Instruction &insertBefore,
                                llvm::Type *type, llvm::Twine name);

llvm::Function *getOrInsertVarArgUnknownHelper(llvm::Module &module,
                                               llvm::Type *type);

void attachZeroDemandedBitsMetadata(llvm::Instruction &instruction,
                                     unsigned operandIndex,
                                     llvm::Value &original);

const KnownExternalPrototype *
knownExternalPrototype(const NativeExternalPrototypeMap &prototypes,
                       llvm::StringRef name);

bool isNotDecOpaqueUnknownName(llvm::StringRef name);

bool isKnownNoReturnExternal(const llvm::Function &function,
                             const NativeExternalPrototypeMap &prototypes);

bool isKnownExternalFunction(const llvm::Function &function,
                             const NativeExternalPrototypeMap &prototypes);

bool isUnknownExternalFunction(const llvm::Function &function,
                               const NativeExternalPrototypeMap &prototypes);

bool isKnownNoReturnCall(
    const llvm::Function &callee, const NativeExternalPrototypeMap &prototypes,
    const std::map<llvm::Function *, FunctionSummaryFacts> *facts,
    const std::set<llvm::Function *> *extraNoReturn = nullptr);

// 把"已知 noreturn 调用"之后改成 unreachable。extraNoReturn 是结构化推导出来的
// noreturn 集合（函数体没有可达的 ret），用于在 final summary 之前把 noreturn
// 沿调用图传播到不动点——否则 bits 会为死代码要返回值，截断后只剩 unknown。
// 返回值：本轮是否真的截断了东西。
bool truncateKnownNoReturnCalls(
    llvm::Module &module, const NativeExternalPrototypeMap &prototypes,
    const std::map<llvm::Function *, FunctionSummaryFacts> *facts = nullptr,
    const std::set<llvm::Function *> *extraNoReturn = nullptr);

// 传递不动点版本：每轮先截断已知外部/条件非零状态/extraNoReturn/已带
// NoReturn 属性的调用点，再把模块内无任何可达 ReturnInst 的非空内部函数
// 标记为 NoReturn，直到不再有新函数或新截断。用于在局部 SSA 之前把内部
// noreturn 沿调用图传播到不动点。
bool truncateKnownAndDerivedNoReturnCalls(
    llvm::Module &module, const NativeExternalPrototypeMap &prototypes,
    const std::map<llvm::Function *, FunctionSummaryFacts> *facts = nullptr,
    const std::set<llvm::Function *> *extraNoReturn = nullptr);

void eraseUnusedSummaryHelperDeclarations(llvm::Module &module);

uint64_t eraseDeadSummarySSAEntryReads(llvm::Module &module);

uint64_t eraseDeadSummaryCallValueHelpers(llvm::Module &module);

bool registerValueSourceIsControlled(const llvm::Function &function);

AbiConvention abiConventionFor(
    const llvm::Function &function, bool abiForAllFunctions,
    const std::set<std::string> *forcedExternal = nullptr,
    const std::set<std::string> *forcedInternal = nullptr);

bool pointerIsRegisterGlobal(const llvm::Value *value);

NativeRegisterValueSourceAudit auditRegisterValueSourcesImpl(
    llvm::Module &module, bool abiForAllFunctions,
    const std::set<std::string> *forcedExternal = nullptr,
    const std::set<std::string> *forcedInternal = nullptr);

llvm::MDNode *registerAccessNode(llvm::LLVMContext &context,
                                 const RegisterUnit &unit);

llvm::GlobalVariable *registerGlobalFromValue(
    llvm::Value *value,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units);

bool valueTypeMatchesRegisterStorage(llvm::Type *valueType,
                                     const llvm::GlobalVariable &global);

uint64_t canonicalizeRegisterPointerPhiLoads(
    llvm::Module &module,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units);

uint64_t canonicalizeX87WindowAccesses(
    llvm::Module &module,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units);

bool isAbiBoundaryZeroRegister(llvm::StringRef name);

bool isX87StackRegisterName(llvm::StringRef name);

bool isValueCarryingRegisterName(llvm::StringRef name);

void pushUnique(std::vector<std::string> &items, const std::string &item);

const RegisterUnit *
unitByName(const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
           llvm::StringRef name);

AbiFacts::RegisterSlot
abiRegisterSlot(const NativeAbiParamEntry &entry, const std::string &unitName,
                const std::map<llvm::GlobalVariable *, RegisterUnit> &units);

AbiFacts::StackSlot abiStackSlot(const NativeAbiParamEntry &entry,
                                 size_t abiIndex);

AbiFacts
collectAbiFacts(const llvm::Module &module,
                const std::map<llvm::GlobalVariable *, RegisterUnit> &units);

std::map<llvm::Function *, FunctionSummaryFacts>
summaryFactsByFunction(const NativeRegisterSummary &summary,
                       llvm::Module &module);

std::string typeSuffix(llvm::Type &type);

const RegisterUnit *
unitByName(const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
           llvm::StringRef name);

llvm::Type *llvmTypeForKnownValue(llvm::Module &module,
                                  NativeExternalPrototype::ValueType type);

bool isFloatKnownValue(NativeExternalPrototype::ValueType type);

NativeSignatureSlot integerSignatureSlot(const RegisterUnit &unit);

std::optional<NativeSignatureSlot>
integerSlotForSingleLiveRange(const RegisterUnit &unit,
                                const llvm::APInt &bits);

std::optional<NativeSignatureSlot> signatureSlotFromAbi(
    const AbiFacts::RegisterSlot &abiSlot,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    llvm::Type *llvmType, NativeSignatureSlotKind kind);

uint64_t stackSlotStep(uint32_t sizeBytes, uint32_t alignBytes);

std::optional<NativeSignatureSlot>
signatureStackSlotFromAbi(const AbiFacts::StackSlot &abiSlot,
                          unsigned stackIndex, llvm::Type *llvmType,
                          NativeSignatureSlotKind kind);

llvm::Type *slotType(const NativeSignatureSlot &slot);

llvm::Type *singleReturnType(const SignatureShape &shape);

llvm::Type *returnTypeForShape(llvm::LLVMContext &context,
                               const SignatureShape &shape);

llvm::FunctionType *functionTypeForShape(llvm::LLVMContext &context,
                                         const SignatureShape &shape);

bool isFloatAbiOutputUnit(const AbiFacts &abi, llvm::StringRef name);

const AbiFacts::RegisterSlot *floatAbiInputSlotForUnit(const AbiFacts &abi,
                                                       llvm::StringRef name);

const AbiFacts::RegisterSlot *floatAbiOutputSlotForUnit(const AbiFacts &abi,
                                                        llvm::StringRef name);

llvm::APInt fullMaskForSlot(unsigned registerBits,
                            const AbiFacts::RegisterSlot &slot);

bool liveMaskFitsSlot(const llvm::APInt &bits,
                    const AbiFacts::RegisterSlot &slot, unsigned registerBits);

llvm::Type *floatTypeForSizeBits(llvm::LLVMContext &context,
                                 unsigned sizeBits);

llvm::Type *floatTypeForSlot(llvm::LLVMContext &context,
                             const AbiFacts::RegisterSlot &slot);

std::optional<NativeSignatureSlot>
floatSlotForLiveMask(llvm::LLVMContext &context,
                   const AbiFacts::RegisterSlot &abiSlot,
                   const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
                   const llvm::APInt &bits);

const RegisterUnit *
stackPointerUnit(const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
                 const AbiFacts &abi);

std::optional<NativeSignatureSlot>
stackInputSlotForLoad(llvm::LoadInst &load,
                      const NativeStackAddressAnalysis &stackAddresses,
                      const AbiFacts &abi);

void appendInternalStackParams(
    SignatureShape &shape, llvm::Function &function,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi);

SignatureShape shapeForInternalFunction(
    llvm::Function &function,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const std::map<llvm::Function *, FunctionSummaryFacts> &summaryFacts,
    const AbiFacts &abi, AbiConvention own,
    bool allowMidRegisterParams = false);

std::optional<NativeSignatureSlot>
typedParamSlot(NativeExternalPrototype::ValueType type, unsigned &integerIndex,
               unsigned &floatIndex, unsigned &stackIndex,
               const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
               const AbiFacts &abi, llvm::Module &module);

std::optional<NativeSignatureSlot> untypedIntegerParamSlot(
    unsigned index, const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi, llvm::Module &module);

std::optional<NativeSignatureSlot>
typedReturnSlot(NativeExternalPrototype::ValueType type,
                const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
                const AbiFacts &abi, llvm::Module &module);

bool isIntegerAbiOutput(const AbiFacts &abi, llvm::StringRef name);

bool isLikelyNonReturnIntegerAbiOutput(const AbiFacts &abi,
                                       llvm::StringRef name);

std::optional<NativeSignatureSlot>
integerReturnSlotForUnit(const RegisterUnit &unit, const AbiFacts &abi);

std::optional<NativeSignatureSlot>
floatReturnSlotForUnit(const RegisterUnit &unit,
                       const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
                       const AbiFacts &abi,
                       const llvm::APInt *observedMask = nullptr);

SignatureShape shapeForKnownExternal(
    llvm::Function &function,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi, const NativeExternalPrototypeMap &prototypes);

NativeRegisterCallInputSlot callInputSlot(const NativeSignatureSlot &slot);

NativeRegisterCallInputSlot callInputSlot(const AbiFacts::RegisterSlot &slot);

NativeRegisterCallInputSlot callInputSlot(const AbiFacts::StackSlot &slot,
                                          unsigned stackIndex,
                                          llvm::Type *llvmType);

bool sameCallInputSlot(const NativeRegisterCallInputSlot &lhs,
                       const NativeRegisterCallInputSlot &rhs);

void addStackEvidenceSlots(const AbiFacts &abi, llvm::Module &module,
                           std::vector<NativeRegisterCallInputSlot> &slots,
                           unsigned startIndex, unsigned count,
                           llvm::ArrayRef<NativeRegisterCallInputSlot> fixed);

NativeExternalCallShapeMap buildExternalCallShapes(
    llvm::Module &module,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi, const NativeExternalPrototypeMap &prototypes);

std::vector<NativeRegisterCallInputSlot>
unknownExternalEvidenceSlots(const AbiFacts &abi, llvm::Module &module);

bool isLikelyX86_64SysVAbi(const AbiFacts &abi);

unsigned localDefinitionPrefix(
    llvm::ArrayRef<NativeRegisterCallsiteSlotEvidence> slots);

std::vector<NativeRegisterCallsiteSlotEvidence>
renumberedSlotsByKind(const NativeRegisterExternalCallsite &callsite,
                      bool wantFloat);

bool hasLocalDefinitionAfter(
    llvm::ArrayRef<NativeRegisterCallsiteSlotEvidence> slots, unsigned prefix);

NativeRegisterCallInputSlot
callInputSlot(const NativeRegisterCallsiteSlotEvidence &slot);

std::optional<NativeSignatureSlot>
makeSignatureSlotForCallInput(
    const NativeRegisterCallInputSlot &input,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    llvm::LLVMContext &context);

std::optional<unsigned> constantLowByteBeforeCall(
    const NativeRegisterExternalCallsite &callsite,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    llvm::StringRef registerName);

// 调用点证据分类：值是不是"本函数内定义"的（旧 summary 的 LocalDefinition）。
// 只有"原寄存器未改动的透传"才不是本地定义：Entry 边界、形参、CallOut
// 残留，以及只经 trunc/zext/bitcast 等位型转换/常量掩码传递的它们。
// load/GEP/算术/调用返回值都是本函数内新算出来的实参值。
// Phase 2（初始观察值）与 Phase 3（变参尾巴过滤）必须使用同一判据。
//
// slotGlobal 是这些值要喂进的 call_in 寄存器。跨寄存器搬运前一次调用返回值
// （CallOut(@RAX) 搬进 call_in(@R9)）是调用者显式做的本地定义，不是未改动的
// stale clobber；只有同寄存器 CallOut 残留才继续算透传。不传 slotGlobal 时
// 保持保守旧语义（所有 boundary 都不是本地定义）。
bool isNativeLocalDefinitionValue(llvm::Value *value,
                                  llvm::GlobalVariable *slotGlobal = nullptr);

NativeRegisterEliminationWarning externalInferenceWarning(llvm::StringRef callee,
                                                         llvm::StringRef detail,
                                                         llvm::StringRef reason,
                                                         unsigned uses);

NativeRegisterEliminationWarning
varArgInferenceWarning(const NativeRegisterExternalCallsite &callsite,
                       llvm::StringRef detail, llvm::StringRef reason);

llvm::StringRef originName(NativeRegisterCallsiteValueOrigin origin);

const NativeRegisterCallsiteSlotEvidence *
slotAtPrefix(llvm::ArrayRef<NativeRegisterCallsiteSlotEvidence> slots,
             unsigned prefix);

std::string slotDetail(const NativeRegisterCallsiteSlotEvidence &slot);

void warnIfStoppedAtCallClobber(
    std::vector<NativeRegisterEliminationWarning> &warnings,
    const NativeRegisterExternalCallsite &callsite,
    llvm::ArrayRef<NativeRegisterCallsiteSlotEvidence> slots, unsigned prefix,
    llvm::StringRef reason);

std::string calleeNameForWarning(const llvm::CallBase &call);

std::string slotRegisterName(const NativeSignatureSlot &slot);

NativeRegisterEliminationWarning callSlotWarning(const llvm::CallBase &call,
                                                const NativeSignatureSlot &slot,
                                                llvm::StringRef kind,
                                                llvm::StringRef reason);

NativeRegisterEliminationWarning
callRegisterWarning(const llvm::CallBase &call, llvm::StringRef registerName,
                    llvm::StringRef kind, llvm::StringRef reason);

std::string registerNameForRange(const RegisterRangeKey &range);

NativeRegisterEliminationWarning callRangeWarning(const llvm::CallBase &call,
                                                 const RegisterRangeKey &range,
                                                 llvm::StringRef kind,
                                                 llvm::StringRef reason);

NativeRegisterEliminationWarning
returnSlotWarning(const llvm::Function &function,
                  const NativeSignatureSlot &slot, llvm::StringRef reason);

NativeExternalCallsiteShapeMap inferExternalCallShapes(
    NativeExternalPrototypeMap &prototypes,
    const NativeRegisterSummary &baseSummary,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    std::vector<NativeRegisterEliminationWarning> &warnings,
    bool annotateVarArgTailInputs = false);

// Phase 1 -> Phase 3 的临时外部输入形状交接。局部 SSA 已经用
// inferExternalCallShapes 推好了未知外部 callee 的固定前缀/vararg 元数；
// 接口重建阶段不能再从 call_in 证据对同一 callee 的所有调用点取 max（那会
// 把只传 1 个参数的调用点膨胀成 14 参）。这份 metadata 只承载按声明的统一
// 固定输入槽，调用点自己的尾巴仍由精确的 call_in 证据承载。
void attachNativeExternalInputMetadata(
    llvm::Module &module,
    const std::map<std::string, NativeExternalCallShape, std::less<>>
        &shapes);

std::map<std::string, NativeExternalCallShape, std::less<>>
readNativeExternalInputMetadata(llvm::Module &module);

void removeNativeExternalInputMetadata(llvm::Module &module);

// 局部 SSA -> 接口重建的间接调用输入槽交接。按调用指令挂
// !notdec.indirect_inputs；空槽列表也要落一条（表示"这个间接调用推断为 0 参"），
// 否则接口重建阶段无法区分"没有推断结果"和"推断结果为 0 参"。
void attachNativeIndirectInputMetadata(
    llvm::Module &module,
    const std::map<const llvm::CallBase *,
                   std::vector<NativeRegisterCallInputSlot>> &inputs);

std::map<const llvm::CallBase *,
         std::vector<NativeRegisterCallInputSlot>>
readNativeIndirectInputMetadata(llvm::Module &module);

void removeNativeIndirectInputMetadata(llvm::Module &module);

// 局部 SSA -> Phase 2/3 的间接调用返回槽提示交接。metadata 存在即表示用户
// 显式写了 `returns`；空槽列表表示 `returns: []`（void 返回）。
void attachCallsiteIndirectReturnHintMetadata(
    llvm::Module &module, llvm::ArrayRef<NativeCallsiteHint> hints);

std::optional<std::vector<NativeRegisterSlotSpec>>
readCallsiteIndirectReturnHintMetadata(const llvm::CallBase &call);

void inferIndirectCallInputs(
    const NativeRegisterSummary &baseSummary,
    std::map<const llvm::CallBase *,
             std::vector<NativeRegisterCallInputSlot>> &out);

bool signatureHasReturnForRegister(const SignatureShape &shape,
                                   const RegisterUnit &unit);

void addConservativeUnknownReturnSlots(
    SignatureShape &shape, llvm::Type *oldReturnType,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi,
    const std::function<bool(llvm::StringRef)> &hasLiveReadEvidence,
    const std::function<llvm::APInt(llvm::StringRef)>
        &observedMaskForRegister = {});

void addIndirectCallsiteShapes(
    SignatureRewriteState &state,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi);

// builder 之前收集纯跳板：函数体 = 单条 tail call + ret。目标是声明（`jmp`
// 到 PLT/未知外部）或内部函数都收；链式跳板解析到最终目标，环放弃。
void collectForwarderTargets(llvm::Module &module,
                             SignatureRewriteState &state);

// 纯跳板识别：函数体 = 单条 tail call + ret。尾调用返回后直接回到跳板的调用
// 者，所以（1）目标是声明时，跳板是目标返回侧的唯一证据来源，把跳板的返回槽
// 并进目标声明；（2）跳板自己的返回槽复制目标声明的返回槽（内部目标同样适用，
// 目标自己有 summary 时就以它为准）。否则目标的调用后值没有通道，跳板的 ret
// 只能落 unknown。
void propagateForwarderReturns(
    llvm::Module &module, SignatureRewriteState &state,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    NativeRegisterEliminationSummary &summary);

// 间接尾调用的返回通道：尾调用返回后直接回到本函数的调用者，所以本函数的
// 返回槽就是这条调用的返回槽。间接调用没有 callee Function 对象，签名表按
// 调用指令指针存；把 caller 的 ABI 输出返回槽补到调用点的 shape 上，调用点
// 重写后就能把 callee 的返回值接出来，而不是落成调用后寄存器读。
void propagateIndirectTailCallReturns(
    llvm::Module &module, SignatureRewriteState &state,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi, NativeRegisterEliminationSummary &summary);

void addLiveExternalReturns(
    llvm::Module &module, SignatureRewriteState &state,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi, const NativeExternalPrototypeMap &prototypes);

bool isDirectSummaryClobberValue(const llvm::Value *value);

unsigned classifyValueSources(
    const llvm::Value *value,
    llvm::SmallPtrSetImpl<const llvm::Value *> &visiting);

unsigned classifyValueSources(const llvm::Value *value);

bool mayDependOnSummaryClobberValue(const llvm::Value *value);

unsigned
callsiteBoundArgPrefix(const std::vector<CallArgStoreBinding> &bindings);

void refineIndirectCallsiteParamShapes(SignatureRewriteState &state);

void refineInternalStackParamShapes(SignatureRewriteState &state);

void markSignatureCallArgStores(SignatureRewriteState &state,
                                NativeRegisterEliminationSummary &summary);

// 用户显式声明的寄存器槽（`returns: [{"register":...,"width":...}]` 派生的
// NativeSignatureSlot）。寄存器不存在时返回 nullopt。
std::optional<NativeSignatureSlot> explicitRegisterSlot(
    const NativeRegisterSlotSpec &spec,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    llvm::Module &module);

std::map<llvm::Function *, SignatureShape> buildInitialSignatureShapes(
    llvm::Module &module,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const std::map<llvm::Function *, FunctionSummaryFacts> &summaryFacts,
    const AbiFacts &abi, const NativeExternalPrototypeMap &prototypes,
    bool abiForAllFunctions,
    const std::set<std::string> *forcedExternal = nullptr,
    const std::set<std::string> *forcedInternal = nullptr,
    const std::map<std::string, NativeSignaturePin> *pinnedSignatures =
        nullptr,
    bool allowMidRegisterParams = false);

bool isStackSignatureSlot(const NativeSignatureSlot &slot);

bool sameStackSignatureSlot(const NativeSignatureSlot &lhs,
                            const NativeSignatureSlot &rhs);

void propagateTailCallStackParams(llvm::Module &module,
                                  SignatureRewriteState &state);

const SignatureShape *shapeForCall(const SignatureRewriteState &state,
                                   const llvm::CallBase &call);

llvm::Value *extractReturnRange(llvm::IRBuilder<> &builder,
                                const SignatureShape &shape, llvm::Value &call,
                                const RegisterRangeKey &range);

llvm::Value *buildReturnValue(llvm::IRBuilder<> &builder,
                              const SignatureShape &shape,
                              const std::vector<llvm::Value *> &values);

bool runPostRewriteInstCombine(llvm::Module &module);

// 由 Phase 2 的需求事实合成 shape 规则消费的 facts，并跑 shapeForInternalFunction。
// 命令：MayUseEntry := EntryDemanded、LiveOut := demand LiveOut、
// ReturnEntry := EntryDemanded ∩ MayBeEntry ∩ MayBeDefined。
std::map<llvm::Function *, FunctionSummaryFacts>
synthesizeDemandFacts(
    llvm::Module &module, const NativeRegisterDemandSummary &demand,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi);

std::map<llvm::Function *, SignatureShape>
buildDemandSignatureShapes(
    llvm::Module &module, const NativeRegisterDemandSummary &demand,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi, bool abiForAllFunctions = false);

void addFunctionSummary(NativeRegisterEliminationSummary &total,
                        const NativeRegisterEliminationFunctionSummary &fn);

llvm::AttributeList attributesForNewFunction(llvm::Function &oldFunction,
                                             llvm::FunctionType &newType);

void copyFunctionMetadata(llvm::Function &from, llvm::Function &to);

llvm::Function *createReplacementFunction(llvm::Function &oldFunction,
                                          llvm::FunctionType &newType);

// 函数级寄存器接口元数据：
//   !notdec.register.params  = !{!{i32 paramIndex, i32 slotKind, !"UNIT",
//                                  i32 bitOffset, i32 bitWidth}, ...}
//   !notdec.register.returns = !{!{i32 fieldIndex, i32 slotKind, !"UNIT",
//                                  i32 bitOffset, i32 bitWidth}, ...}
// slotKind 与 NativeSignatureSlotKind 一致；只登记寄存器槽，栈槽不登记。
void attachRegisterInterfaceMetadata(llvm::Function &function,
                                     const SignatureShape &shape);

// 类型级裁剪后按 keptParams/keptReturns（旧索引）重建元数据；新索引取
// 在 kept 向量里的位置。
void remapRegisterInterfaceMetadata(
    llvm::Function &oldFunction, llvm::Function &newFunction,
    llvm::ArrayRef<unsigned> keptParams,
    llvm::ArrayRef<unsigned> keptReturns);

llvm::Value *castSlotValueToRegister(llvm::IRBuilder<> &builder,
                                     llvm::Value *value,
                                     const NativeSignatureSlot &slot);

llvm::Value *buildReturnValue(llvm::IRBuilder<> &builder,
                              const SignatureShape &shape,
                              const std::vector<llvm::Value *> &values);

llvm::Value *extractReturnRegister(llvm::IRBuilder<> &builder,
                                   const SignatureShape &shape,
                                   llvm::Value &call,
                                   llvm::StringRef registerName);

llvm::Module *moduleForBuilder(llvm::IRBuilder<> &builder);

llvm::Value *createValueRangeExtract(llvm::IRBuilder<> &builder,
                                     llvm::Value *source, unsigned readWidth,
                                     uint64_t bitOffset, llvm::Twine name);

llvm::Value *createValueRangeInsert(llvm::IRBuilder<> &builder,
                                    llvm::Value *base, llvm::Value *value,
                                    unsigned writeWidth, uint64_t bitOffset,
                                    llvm::Twine name);

llvm::Value *extractReturnRange(llvm::IRBuilder<> &builder,
                                const SignatureShape &shape, llvm::Value &call,
                                const RegisterRangeKey &range);

llvm::Value *foreignArgumentReplacement(
    llvm::Function &function, llvm::Argument &argument,
    std::map<llvm::Type *, llvm::Value *> &unknownByType);

void replaceForeignArgumentsInBody(llvm::Function &function);

llvm::Value *localizeReturnValue(llvm::Function &function,
                                 llvm::ReturnInst &insertBefore,
                                 llvm::Value *value);

llvm::Value *localizeCallArgument(llvm::Function &function,
                                  llvm::Instruction &insertBefore,
                                  llvm::Value *value);

llvm::Value *castSlotValueToRegister(llvm::IRBuilder<> &builder,
                                     llvm::Value *value,
                                     const NativeSignatureSlot &slot);

llvm::CallInst *rewriteCallInst(llvm::CallBase &oldCall, llvm::Value &callee,
                                llvm::FunctionType &newType,
                                const std::vector<llvm::Value *> &args);

llvm::Value *replacementForOldCallUses(llvm::IRBuilder<> &builder,
                                       llvm::CallBase &oldCall,
                                       llvm::CallInst &newCall,
                                       const SignatureShape &shape);

llvm::Value *integerEntrySlotReplacement(llvm::Instruction &inst,
                                         llvm::LoadInst &entryLoad,
                                         const NativeSignatureSlot &slot,
                                         llvm::Argument &arg,
                                         llvm::IRBuilder<> &builder);

llvm::Value *rangeEntrySlotReplacement(llvm::Instruction &inst,
                                       const NativeSignatureSlot &slot,
                                       llvm::Argument &arg,
                                       llvm::IRBuilder<> &builder);

void rewriteInternalFunctionBody(
    llvm::Function &oldFunction, llvm::Function &newFunction,
    const SignatureShape &shape, SignatureRewriteState &state,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi);

unsigned integerBitWidthOf(llvm::Value *value);

llvm::Value *resolveValueMap(llvm::Value *value,
                             std::map<llvm::Value *, llvm::Value *> &valueMap);

bool valueMayDependOnUnknownPlaceholder(
    llvm::Value *value, llvm::SmallPtrSetImpl<llvm::Value *> &seen);

bool valueMayDependOnUnknownPlaceholder(llvm::Value *value);

bool shouldPoisonUnprovenVarArg(const CallArgStoreBinding &binding,
                                llvm::Value *value,
                                const llvm::DataLayout &layout,
                                const llvm::Instruction *context);

bool collectInsertedExtractPieces(
    llvm::Value *value, unsigned fullWidth,
    std::map<llvm::Value *, llvm::Value *> &valueMap, llvm::Value *&source,
    llvm::APInt &covered);

llvm::Value *
foldFullInsertOfExtracts(llvm::Value *value,
                         std::map<llvm::Value *, llvm::Value *> &valueMap);

void redirectAddressTakenUses(llvm::Function &oldFunction,
                              llvm::Function &newFunction);

llvm::Value *callerEntryArgumentForSlot(
    llvm::Function &caller, const SignatureShape &callerShape,
    const NativeSignatureSlot &slot, llvm::IRBuilder<> &builder);

void rewriteSignatureShapes(
    llvm::Module &module, SignatureRewriteState &state,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi, NativeRegisterEliminationSummary &summary,
    bool unprovenVarArgBareRead);

std::string metadataField(const llvm::MDNode &node, llvm::StringRef key);

uint64_t metadataUInt64Field(const llvm::MDNode &node, llvm::StringRef key);

std::string warningReasonForHelper(const llvm::CallInst &helper,
                                   llvm::StringRef kind,
                                   llvm::StringRef regName,
                                   const llvm::Function *callee);

std::vector<NativeRegisterEliminationWarning>
collectRemainingCallValueWarnings(const llvm::Module &module);

  struct RangeLossCause {
    std::string Reason;
    std::string Callee;
  };

class FunctionBuilder {
public:
  FunctionBuilder( llvm::Function &function, const std::map<llvm::GlobalVariable *, RegisterUnit> &units, const std::map<llvm::Function *, FunctionSummaryFacts> &summaryFacts, const AbiFacts &abiFacts, const NativeRegisterEliminationOptions &options, NativeRegisterEliminationFunctionSummary &summary, SignatureRewriteState &signatureState, bool localBoundary = false);

  void run();

  void removeDeadStoresAfterSignatureRewrite(bool collectReturns = true);

private:
  llvm::Function &Function;
  const std::map<llvm::GlobalVariable *, RegisterUnit> &Units;
  const std::map<llvm::Function *, FunctionSummaryFacts> &SummaryFacts;
  const AbiFacts &Abi;
  const NativeRegisterEliminationOptions &Options;
  NativeRegisterEliminationFunctionSummary &Summary;
  SignatureRewriteState &SignatureState;
  std::vector<llvm::LoadInst *> Loads;
  std::vector<llvm::WeakVH> PartialReads;
  // 本遍 rewritePartialReads()/rewriteLoads() 没能替换掉的寄存器读（bits 链会
  // 断在这些读上）。rewritePartialWrites() 用它对写侧暂缓下毒。
  llvm::DenseSet<llvm::GlobalVariable *> UnresolvedReadGlobals;
  std::vector<llvm::WeakVH> ReplacedLoads;
  std::vector<llvm::WeakVH> ReplacedPartialReads;
  std::vector<llvm::WeakVH> FoldedZeroXors;
  std::vector<llvm::WeakVH> ReturnObservationValues;
  BlockRangeMap<llvm::Value *> EntryRangeValue;
  BlockRangeMap<llvm::Value *> ExitRangeValue;
  BlockRangeMap<llvm::PHINode *> PendingRangePhi;
  llvm::DenseSet<BlockRangeKey, BlockRangeKeyDenseMapInfo> ResolvingRangeEntry;
  BlockRangeMap<RangedSSAValue> CurrentDef;
  BlockRangeSetMap UnknownCurrentDef;
  // 局部 SSA：每条 planned range 当前定义是否来自 float write。块入口状态
  // 在 builder 改写前按前驱出口交集（must）预算好，块内随 transfer 更新，
  // 用于给 call_in 直接挂 !notdec.register.float_write，避免模块级值集合
  // 把常量（例如 i64 0）泄漏到别的函数。
  BlockRangeSetMap FloatWrittenBlockEntry;
  BlockRangeSetMap FloatWrittenRanges;
  bool HasAnyFloatWrite = false;
  // 局部 SSA：每条 planned range 当前定义是否来自显式 store/partial_write
  // （用于在 V7 延后证据推断时给 call_in 保留 ExplicitCopy 事实）。
  BlockRangeSetMap ExplicitWrittenBlockEntry;
  BlockRangeSetMap ExplicitWrittenRanges;
  bool HasAnyExplicitWrite = false;
  // 局部 SSA 预扫描：调用点同一基本块内、在未遇到对 @G 的 store 前先读到
  // 被搬到其它内存位置的 load @G，该寄存器实参在旧证据分类里属于
  // ConsumedLocal；按 (call, @G) 记录供 call_in 携带 metadata。
  std::map<const llvm::CallBase *, std::set<llvm::GlobalVariable *>>
      ConsumedBeforeCall;
  llvm::DenseMap<BlockRangeKey, RangeLossCause, BlockRangeKeyDenseMapInfo>
      RangeLossCauses;
  llvm::DenseMap<llvm::BasicBlock *, llvm::Instruction *> CurrentDefPosition;
  llvm::DenseMap<llvm::Value *, llvm::Value *> Replacement;
  llvm::DenseMap<llvm::Value *, std::vector<llvm::Value *>> ReplacementSources;
  llvm::DenseSet<llvm::Value *> ZeroDemandedWalkClean;
  mutable const std::vector<llvm::Value *> *LocalRecordedValues = nullptr;
  mutable bool LocalRecordedValuesLooked = false;
  mutable bool FunctionReturnCacheDirty = true;
  mutable llvm::DenseSet<llvm::Value *> RecordedFunctionReturnValues;
  llvm::DenseSet<llvm::PHINode *> DeadPhis;
  FunctionBuilderDenseMap<RegisterRangeKey, llvm::Value *,
                          RegisterRangeKeyDenseMapInfo>
      EntryRangeInputs;
  FunctionBuilderDenseMap<llvm::Value *, RegisterRangeKey> EntryInputRanges;
  FunctionBuilderDenseMap<llvm::GlobalVariable *, llvm::LoadInst *>
      EntryRegisterLoads;
  // 局部 SSA 模式：每个寄存器最多一个整宽 notdec.reg.entry 节点，区间读从它
  // 用标准位运算切出来（见 logs/20261201-01-local-ssa-deferred-interface-plan.md）。
  FunctionBuilderDenseMap<llvm::GlobalVariable *, llvm::Value *>
      EntryBoundaryValues;
  // 局部 SSA：块内某 range 在"最后一次本地写"之后经过的调用链（按顺序）。
  // 真正的 notdec.reg.call_out 只在有人读这个 range（或出口锚点）时物化，
  // 避免每个调用点 × 每个可能被写的 range 都造边界节点（hexx64 实测 178 万条）。
  struct PendingLocalCallChain {
    llvm::Value *PreAtStart = nullptr;
    std::vector<llvm::CallBase *> Calls;
  };
  BlockRangeMap<PendingLocalCallChain> LocalCallChains;
  // 局部 SSA：函数内每个可分析调用点的唯一编号（从 1 起步）。真实 call 与
  // 它生成的 call_in/call_out 共用 !notdec.callsite / i64 常量操作数，跨块
  // 下沉后仍能精确归属。
  llvm::DenseMap<llvm::CallBase *, uint64_t> LocalCallsiteIds;
  llvm::DenseMap<uint64_t, llvm::CallBase *> LocalCallsitesById;
  uint64_t NextLocalCallsiteId = 1;
  // 同一 (call, range) 的证据锚点只生成一次：transfer 可能因为回退重放同一块。
  llvm::DenseSet<CallRangeEvidenceKey, CallRangeEvidenceKeyDenseMapInfo>
      EmittedCallEvidence;
  // 同一调用点的 callsite_sp 锚点只生成一次（transfer 回退重放时防重）。
  llvm::DenseSet<llvm::CallBase *> EmittedCallsiteSp;
  llvm::DenseMap<llvm::GlobalVariable *, std::set<uint64_t>> RangeBoundaries;
  llvm::DenseMap<llvm::GlobalVariable *,
                 llvm::SmallVector<RegisterRangeKey, 4>>
      PlannedRanges;
  // 构造时一次性缓存，避免在排序/证据生成循环内反复遍历 Function/Module。
  llvm::DenseMap<llvm::BasicBlock *, unsigned> BlockRanks;
  llvm::DenseMap<llvm::GlobalVariable *, unsigned> UnitCreationRanks;
  FunctionBuilderDenseMap<CallRangeValueKey, llvm::Value *,
                          CallRangeValueKeyDenseMapInfo>
      CallRangeValues;
  mutable llvm::DenseMap<PlannedRangeLookupKey, size_t,
                         PlannedRangeLookupKeyDenseMapInfo>
      PlannedRangeCoveringCache;
  mutable std::deque<llvm::SmallVector<RegisterRangeKey, 4>>
      PlannedRangeCoveringStorage;
  std::unique_ptr<NativeStackAddressAnalysis> StackAddresses;
  bool PostSignatureCleanup = false;
  // 局部 Range SSA（符号边界）模式：函数内寄存器读写全部 SSA 化，只在调用点
  // 保留 call_out 边界、在函数入口保留寄存器读；不做签名相关步骤。
  // 见 logs/20261201-01-local-ssa-deferred-interface-plan.md。
  bool LocalBoundary = false;
  // LocalBoundary 下用标准 LLVM 位运算展开区间拼装（而不是不透明的
  // notdec.reg.extract/insert），让 InstCombine/BDCE 能按位优化。
  bool UseStandardBitOps = false;
  std::unique_ptr<llvm::DominatorTree> LocalBoundaryDomTree;
  // 局部模式下：读在调用点之后、且 callee 可能写这个 range 时，post 值用
  // notdec.reg.call_out 表示；pre 值在调用点处按当前 range 状态解析。
  llvm::DominatorTree &localBoundaryDomTree();
  static unsigned valueBitWidth(llvm::Value *value);

  static llvm::APInt fullMaskFor(llvm::Value *value);

  bool callPreservesRegisterByAbi(const RegisterUnit &unit) const;

  static llvm::APInt maskForLowBits(unsigned bitWidth, unsigned lowBits);

  static llvm::APInt shiftedMask(const llvm::APInt &mask, unsigned shift,
                                 unsigned width);

  static llvm::APInt lshrSourceBits(const llvm::APInt &resultBits,
                                      unsigned shift, unsigned sourceWidth);

  static llvm::APInt shlSourceBits(const llvm::APInt &resultBits,
                                     unsigned shift, unsigned sourceWidth);

  static llvm::APInt partialWriteMask(unsigned fullWidth, unsigned writeWidth,
                                      uint64_t bitOffset);

  static bool isDisjointOr(const llvm::Instruction &inst);

  llvm::APInt
  demandedBits(llvm::Value *value,
               const std::map<llvm::Value *, llvm::APInt> &demandedBitMap) const;

  llvm::Value *zeroDemandedStorePoison(llvm::Type *type) const;

  llvm::Value *
  replacePartialRegisterValue(const RegisterUnit &unit, llvm::Value *oldValue,
                              llvm::Value *partialValue, unsigned writeWidth,
                              uint64_t bitOffset, llvm::Instruction *before);

  llvm::Value *insertBitsIntoInteger(llvm::Value *base, llvm::Value *value,
                                     unsigned writeWidth, uint64_t bitOffset,
                                     llvm::Instruction *before,
                                     llvm::Twine name);

  llvm::Value *extractBitsFromIntegerValue(llvm::Value *value,
                                           unsigned readWidth,
                                           uint64_t bitOffset,
                                           llvm::Instruction *before,
                                           llvm::Twine name);

  llvm::Value *extractPartialRegisterValue(const RegisterUnit &unit,
                                           llvm::Value *fullValue,
                                           unsigned readWidth,
                                           uint64_t bitOffset,
                                           llvm::Instruction *before);

  llvm::Value *extractBitsFromInteger(llvm::Value *value, unsigned readWidth,
                                      uint64_t bitOffset,
                                      llvm::Instruction *before,
                                      llvm::Twine name);

  void eraseTriviallyDeadNonPhiTree(llvm::Instruction *root);

  bool rewriteZeroDemandedStoreOperands(
      llvm::Value *value, const std::map<llvm::Value *, llvm::APInt> &demandedBitMap,
      llvm::SmallPtrSetImpl<llvm::Value *> &visiting);

  std::map<llvm::Value *, llvm::APInt> computeDemandedBitMap();
  // 本函数里"喂给调用实参"的值的依赖闭包：这些指令的操作数不能按零 bits
  // 下毒（调用实参是最高优先级的接口值，链上任何一段变成 poison 都会让整个实参
  // 退化成 unknown；hexx64 里 memmove/memset 的长度参数就是这样丢的）。
  void collectCallArgDependencies();
  llvm::DenseSet<llvm::Value *> CallArgDependencyValues;
  bool CallArgDependenciesCollected = false;

  void rewritePartialWrites();

  void eraseDeadPartialWriteCall(llvm::CallBase *call);

  void collectAccesses();

  unsigned registerBitWidth(const RegisterUnit &unit) const;

  void addRangeBoundary(llvm::GlobalVariable *global, uint64_t offset,
                        uint64_t width);

  const RegisterUnit *unitForName(llvm::StringRef name) const;

  void addRangeBoundaryForSlot(const AbiFacts::RegisterSlot &slot);

  void addRangeBoundariesForMask(llvm::GlobalVariable *global,
                                 const llvm::APInt &mask);

  void recordRangeEvent(llvm::GlobalVariable *global, uint64_t offset,
                        uint32_t width, RangeEventKind kind);

  void addAbiRangeBoundaries();

  void addSummaryLiveOutRangeBoundaries();

  void addCallParamRangeBoundaries();

  void planRegisterRanges();

  PlannedRangeCoveringResult
  plannedRangesCovering(llvm::GlobalVariable *global, uint64_t offset,
                        uint32_t width) const;

  static bool rangeContains(const RegisterRangeKey &outer,
                            const RegisterRangeKey &inner);

  static bool rangeContainsAccess(const RegisterRangeKey &range,
                                  llvm::GlobalVariable *global, uint64_t offset,
                                  uint32_t width);

  llvm::Value *materializeCoveredAccess(const RangedSSAValue &def,
                                        uint64_t readOffset, uint32_t readWidth,
                                        llvm::Instruction *before,
                                        llvm::Twine name);

  llvm::Value *tryCurrentCoveredAccess(llvm::GlobalVariable *global,
                                       uint64_t readOffset, uint32_t readWidth,
                                       llvm::Instruction *before,
                                       llvm::Twine name);

  llvm::Value *
  tryCommonExtractSourceAccess(llvm::ArrayRef<RegisterRangeKey> ranges,
                               llvm::ArrayRef<llvm::Value *> segments,
                               uint64_t readOffset, uint32_t readWidth,
                               llvm::Instruction *before, llvm::Twine name);

  bool valueDominatesUse(llvm::Value *value, llvm::Instruction *use,
                         llvm::DominatorTree &domTree) const;

  llvm::Value *assembleRangeReadIfDominating(
      llvm::ArrayRef<RegisterRangeKey> ranges, uint64_t readOffset,
      uint32_t readWidth, llvm::Instruction *before, llvm::Twine name,
      llvm::DominatorTree &domTree, bool allowUnknownSegments = false,
      bool entryFallback = false);

  llvm::Value *
  readAccessRangeIfDominating(llvm::GlobalVariable *global, uint64_t readOffset,
                              uint32_t readWidth, llvm::Instruction *before,
                              llvm::Twine name, llvm::DominatorTree &domTree,
                              bool allowUnknownSegments = false);

  llvm::Value *readFullRangeValueBefore(llvm::BasicBlock &block,
                                        const RegisterUnit &unit,
                                        llvm::Instruction *before,
                                        llvm::DominatorTree &domTree,
                                        bool allowUnknownSegments = false);

  bool hasReplacementMetadata(const llvm::Instruction &inst) const;

  void removeReplacementSource(llvm::Value *target, llvm::Value *key);

  void recordReplacement(llvm::Value *key, llvm::Value *target);

  void forgetReplacementValue(llvm::Value *value);

  void eraseInstructionFromParent(llvm::Instruction &inst);

  void rewritePartialReads();

  void rewriteLoads();

  void removeDeadPartialReads();

  void removeDeadFoldedZeroXors();

  void removeDeadEntryReads();

  void foldDuplicatePartialReadXors();

  static bool samePartialReadRange(
      const std::optional<NativeRegisterPartialReadInfo> &lhs,
      const std::optional<NativeRegisterPartialReadInfo> &rhs);

  bool hasInterveningWriteToPartialReadRange(
      llvm::CallBase &first, llvm::CallBase &second,
      const NativeRegisterPartialReadInfo &read) const;

  void removeDeadReplacedLoads();

  void invalidateRecordedValueCache() const;

  void ensureFunctionReturnValueCache() const;

  bool isRecordedCallArgStore(llvm::StoreInst *store) const;

  bool isRecordedCallArgValue(llvm::Value *value) const;

  bool isRecordedFunctionReturnValue(llvm::Value *value) const;

  void removeDeadStoresByLiveness();

  LiveRegisterRanges transferBlockLiveness(llvm::BasicBlock &block,
                                           LiveRegisterRanges live);

  void eraseDeadStoresInBlock(llvm::BasicBlock &block,
                              LiveRegisterRanges live);

  void transferStoreLiveness(llvm::StoreInst &store,
                             LiveRegisterRanges &live) const;

  void transferLoadLiveness(llvm::LoadInst &load,
                            LiveRegisterRanges &live) const;

  bool transferPartialReadLiveness(llvm::CallBase &call,
                                   LiveRegisterRanges &live) const;

  bool transferPartialWriteLiveness(llvm::CallBase &call,
                                    LiveRegisterRanges &live) const;

  void transferCallLiveness(llvm::CallBase &call,
                            LiveRegisterRanges &live) const;

  void addExitLiveRegisters(LiveRegisterRanges &live) const;

  bool rangesOverlap(const RegisterRangeKey &lhs,
                     const RegisterRangeKey &rhs) const;

  void insertMaskRanges(LiveRegisterRanges &live, llvm::GlobalVariable *global,
                        const llvm::APInt &mask) const;

  void eraseRegisterEffectRanges(LiveRegisterRanges &live,
                                 const RegisterUnit &unit) const;

  void insertGlobalRanges(LiveRegisterRanges &live,
                          llvm::GlobalVariable *global) const;

  void eraseGlobalRanges(LiveRegisterRanges &live,
                         llvm::GlobalVariable *global) const;

  void insertPartialRanges(LiveRegisterRanges &live,
                           llvm::GlobalVariable *global, uint64_t offset,
                           uint32_t width) const;

  void erasePartialRanges(LiveRegisterRanges &live,
                          llvm::GlobalVariable *global, uint64_t offset,
                          uint32_t width) const;

  bool hasLiveGlobalRange(const LiveRegisterRanges &live,
                          llvm::GlobalVariable *global) const;

  bool hasLivePartialRange(const LiveRegisterRanges &live,
                           llvm::GlobalVariable *global, uint64_t offset,
                           uint32_t width) const;

  bool hasLiveWriteRange(const LiveRegisterRanges &live,
                         const RegisterUnit &unit) const;

  const RegisterUnit *unitForRange(const RegisterRangeKey &range) const;

  llvm::IntegerType *rangeType(const RegisterRangeKey &range) const;

  llvm::Value *unknownRangeBefore(llvm::Instruction &insertBefore,
                                  const RegisterRangeKey &range,
                                  llvm::Twine suffix,
                                  llvm::StringRef callee = "");

  llvm::Value *attributedRangeUnknown(llvm::Instruction &insertBefore,
                                      const RegisterRangeKey &range,
                                      llvm::StringRef fallbackReason);

  llvm::Value *rangeTypedValueOrUnknown(llvm::Value *value,
                                        const RegisterRangeKey &range,
                                        llvm::Instruction *insertBefore,
                                        llvm::Twine suffix);

  llvm::Value *extractRangeValue(const RegisterRangeKey &range,
                                 llvm::Value *source, uint64_t sourceBitOffset,
                                 llvm::Instruction *before, llvm::Twine name);

  llvm::Instruction *
  rangeWriteInsertPoint(llvm::Instruction &writeInst,
                        llvm::Instruction *readBefore) const;

  llvm::Value *coerceStoreValueToRangeWidth(llvm::Value *value,
                                            const RegisterUnit &unit,
                                            llvm::Instruction *insertBefore);

  llvm::Value *writeSegment(llvm::Instruction &writeInst,
                            const RegisterRangeKey &range, llvm::Value *value);

  bool writeCoveredValue(llvm::Instruction &writeInst,
                         const RegisterRangeKey &coveredRange,
                         llvm::Value *value);

  bool writeAccessRange(llvm::Instruction &writeInst,
                        llvm::GlobalVariable *global, uint64_t writeOffset,
                        uint32_t writeWidth, llvm::Value *source,
                        uint64_t sourceBitOffset,
                        llvm::Instruction *insertBefore, llvm::Twine name);

  llvm::Value *currentSegment(llvm::BasicBlock &block,
                              const RegisterRangeKey &range,
                              llvm::Instruction *before);

  void clearBlockRangeDefs(llvm::BasicBlock &block,
                           llvm::GlobalVariable *global);

  void clearAllBlockRangeDefs(llvm::BasicBlock &block);

  void computeFloatWrittenBlockEntries();
  void resetFloatWrittenBlock(llvm::BasicBlock &block);
  void updateFloatWrittenRange(llvm::Instruction &writeInst,
                               llvm::GlobalVariable *global, uint64_t offset,
                               uint32_t width, bool isFloatWrite);
  bool isFloatWrittenRange(llvm::BasicBlock &block,
                           const RegisterRangeKey &range) const;
  void computeExplicitWrittenBlockEntries();
  void resetExplicitWrittenBlock(llvm::BasicBlock &block);
  void updateExplicitWrittenRange(llvm::Instruction &writeInst,
                                  llvm::GlobalVariable *global,
                                  uint64_t offset, uint32_t width,
                                  bool isExplicitWrite);
  bool isExplicitWrittenRange(llvm::BasicBlock &block,
                              const RegisterRangeKey &range) const;
  void preScanConsumedBeforeCall();

  void markBlockRangeUnknown(llvm::BasicBlock &block,
                             const RegisterRangeKey &range,
                             const RangeLossCause &cause = {});

  void inheritRangeLossCause(const BlockRangeKey &dst,
                             const BlockRangeKey &src);

  const RangeLossCause *rangeLossCause(const BlockRangeKey &key) const;

  bool transferRangeInstruction(llvm::Instruction &inst,
                                llvm::Instruction *readBefore,
                                llvm::DominatorTree *domTree = nullptr);

  // 局部 Range SSA 的调用边界：callee 可能写的 range 在调用后得到
  // notdec.reg.call_out(REG, off, pre, callsiteId) 值；callee 不写的 range 保持 pre。
  void handleLocalCallBoundary(llvm::CallBase &call);

  // 给函数内每个可分析调用点分配唯一递增编号，并挂 !notdec.callsite。
  void assignLocalCallsiteIds();
  uint64_t callsiteIdFor(llvm::CallBase &call);
  llvm::CallBase *callsiteOwner(uint64_t callsiteId) const;

  // 局部 Range SSA 的出口锚点：每个 ret 上，对"可能被改写"的 range 计算当前
  // SSA 值并生成 notdec.reg.exit(REG, off, value)；纯入口值不生成（隐式透传）。
  void emitLocalExitAnchors();

  llvm::Value *materializeLocalCallChain(llvm::BasicBlock &block,
                                         const RegisterRangeKey &range,
                                         llvm::Instruction *before);

  // 局部 SSA：在调用点前生成 notdec.reg.call_in 证据锚点（外部/间接/vararg
  // 调用），值是调用前那一刻该 range 的 SSA 值。
  void emitLocalCallEvidence(llvm::CallBase &call);
  void pruneClobberDerivedCallEvidence();

  bool isInternalArgumentChannel(llvm::CallInst &node) const;
  // call_in 证据节点对应的真实调用点：优先用 !notdec.callsite 显式绑定，
  // 否则向后扫过边界节点和实参计算指令，返回第一个普通调用。
  llvm::CallBase *evidenceCallsiteOwner(llvm::CallInst &node) const;
  // 外部函数声明的固定输入槽：callsite/声明 shape 的 Inputs 里有 Register
  // 槽完整覆盖 [bitOffset, bitOffset+bitWidth) 时，该值即使来自上一次调用
  // 的返回值也是真实实参，不能被 call_out 派生过滤删掉。
  bool isExternalFixedArgumentChannel(llvm::CallBase *owner,
                                      llvm::GlobalVariable *global,
                                      uint64_t bitOffset,
                                      uint32_t bitWidth) const;
  // 内部 vararg 调用点的固定形参通道：range 的位被 callee 的
  // MayUseEntryMask 覆盖（至少部分覆盖）时，它属于固定形参而不是 `...` 尾巴。
  // 固定通道即使值来自上一次调用返回值也必须保留；尾巴仍走 clobber 过滤。
  bool isInternalFixedArgumentRange(llvm::Function *callee,
                                    llvm::GlobalVariable *global,
                                    uint64_t bitOffset,
                                    uint32_t bitWidth) const;
  // 把每个块都前向 transfer 到终止符：读是 demand-driven 的，块尾的调用
  // （最后一次读之后）否则不会被访问，证据/边界链就会漏掉。
  void sweepLocalCallBoundaries();
  llvm::Value *localRangeValueAtCall(llvm::BasicBlock &block,
                                     const RegisterRangeKey &range,
                                     llvm::CallBase &call);
  llvm::Value *localBlockEntryValue(llvm::BasicBlock &block,
                                    const RegisterRangeKey &range);

  bool transferRangeBlockUntil(llvm::BasicBlock &block,
                               llvm::Instruction *before,
                               llvm::DominatorTree *domTree = nullptr);

  llvm::Value *readRangeBefore(llvm::BasicBlock &block,
                               const RegisterRangeKey &range,
                               llvm::Instruction *before,
                               llvm::DominatorTree &domTree);

  llvm::Value *readRangeEntry(llvm::BasicBlock &block,
                              const RegisterRangeKey &range,
                              llvm::DominatorTree &domTree);

  llvm::Value *readRangeExit(llvm::BasicBlock &block,
                             const RegisterRangeKey &range,
                             llvm::DominatorTree &domTree);

  llvm::PHINode *ensureRangePhi(llvm::BasicBlock &block,
                                const RegisterRangeKey &range);

  llvm::Value *completeRangePhi(llvm::BasicBlock &block,
                                const RegisterRangeKey &range,
                                llvm::DominatorTree &domTree);
  llvm::SmallVector<llvm::BasicBlock *, 8>
  orderedPredecessors(llvm::BasicBlock &block) const;

  llvm::Value *simplifyRangePhi(llvm::PHINode &phi,
                                const RegisterRangeKey &range);

  llvm::Value *readValueBefore(llvm::BasicBlock &block,
                               const RegisterUnit &unit,
                               llvm::Instruction *before);

  llvm::Value *readBlockLocalValueBefore(llvm::LoadInst &load,
                                         const RegisterUnit &unit);

  bool isCompletePhi(const llvm::PHINode &phi) const;

  void finalizePendingPhis();

  void eraseDeadPhis();

  llvm::Value *resolve(llvm::Value *value) const;

  llvm::GlobalVariable *stackPointerGlobal() const;

  std::pair<llvm::Argument *, const NativeSignatureSlot *>
  entryArgumentSlot(const RegisterUnit &unit) const;

  llvm::Value *entryArgument(const RegisterUnit &unit) const;

  llvm::Value *entryRangeArgument(const RegisterRangeKey &range,
                                  llvm::Instruction *insertBefore);

  llvm::MDNode *entryRangeNode(const RegisterRangeKey &range) const;

  llvm::LoadInst *entryRegisterLoad(const RegisterUnit &unit,
                                    llvm::Instruction &insertBefore);

  llvm::Value *entryPartialRead(const RegisterUnit &unit,
                                const RegisterRangeKey &range,
                                llvm::Instruction &insertBefore);

  bool shapeParamCoversRange(const RegisterRangeKey &range) const;

  bool rangeMayComeFromEntry(const RegisterRangeKey &range) const;

  llvm::Value *entryBoundaryValue(const RegisterUnit &unit);

  llvm::Value *entryRangeInput(llvm::BasicBlock &block,
                               const RegisterRangeKey &range);

  RangeLossCause unknownCallEffectCause(const llvm::CallBase &call) const;

  CallRegisterEffect callEffect(const llvm::CallBase &call,
                                const RegisterUnit &unit) const;

  bool callReadsRegister(const llvm::CallBase &call,
                         const RegisterUnit &unit) const;

  void collectSignatureCallArgs(bool stackSlotsOnly);

  const RegisterUnit *unitByName(llvm::StringRef name) const;

  std::optional<NativeSignatureSlot>
  signatureSlotForCallInput(const NativeRegisterCallInputSlot &input) const;

  void appendAbiVarArgSlots(std::vector<NativeSignatureSlot> &slots) const;
  void appendNarrowedInternalVarArgSlots(
      const SignatureRewriteState::InternalVarArgCallsiteInfo &info,
      std::vector<NativeSignatureSlot> &slots) const;

  void appendAbiStackVarArgSlots(llvm::CallBase &call,
                                 std::vector<NativeSignatureSlot> &slots);

  std::vector<NativeSignatureSlot> callParamSlots(llvm::CallBase &call,
                                                  const SignatureShape &shape);

  std::vector<CallArgStoreBinding>
  callArgStoreBindings(llvm::CallBase &call, const SignatureShape &shape,
                       bool stackSlotsOnly);

  llvm::Value *readSlotValueBefore(llvm::CallBase &call,
                                   const NativeSignatureSlot &slot,
                                   bool entryFallback = false);

  llvm::Value *readSlotValueBefore(llvm::Instruction &before,
                                   const NativeSignatureSlot &slot,
                                   llvm::Twine rangeName,
                                   bool allowUnknownSegments = false,
                                   bool entryFallback = false);

  llvm::Value *composePlannedRangeRead(llvm::GlobalVariable *global,
                                       uint64_t readOffset,
                                       uint32_t readWidth,
                                       llvm::Instruction *before,
                                       llvm::Twine name,
                                       llvm::DominatorTree &domTree,
                                       bool entryFallback = false);

  llvm::Value *readSlotRangeBefore(llvm::Instruction &before,
                                   const NativeSignatureSlot &slot,
                                   llvm::Twine name,
                                   bool allowUnknownSegments = false,
                                   bool entryFallback = false);

  llvm::Value *readStackSlotValueBefore(llvm::CallBase &call,
                                        const NativeSignatureSlot &slot);

  uint64_t stackGridStep(uint32_t alignBytes) const;

  std::optional<uint64_t>
  stackSlotIndex(const NativeSignatureSlot &slot) const;

  NativeStackAddressAnalysis &stackAddressAnalysis();

  std::optional<NativeStackAddress>
  callsiteStackAddress(llvm::CallBase &call, const NativeSignatureSlot &slot);

  llvm::StoreInst *
  scanStackStoresBeforeCall(llvm::CallBase &call,
                            const NativeSignatureSlot &slot,
                            std::vector<RelativeStoreGroup> &relativeStores);

  llvm::StoreInst *
  findNearestStackStoreBeforeCall(llvm::CallBase &call,
                                  const NativeSignatureSlot &slot);

  llvm::StoreInst *
  findNearestStackStoreInBlock(llvm::BasicBlock &block,
                               const NativeStackAddress &expected);

  llvm::Value *
  readCrossBlockStackSlotBeforeCall(
      llvm::CallBase &call, const NativeSignatureSlot &slot,
      const std::vector<RelativeStoreGroup> &relativeStores);

  llvm::StoreInst *findNearestStoreBeforeCall(llvm::CallBase &call,
                                              const RegisterUnit &unit);

  bool isEntryInputValue(llvm::Value *value);

  llvm::Value *callRangeValue(llvm::CallBase &call,
                              const RegisterRangeKey &range);

  // 没有返回通道的调用后值：落成寄存器读（寄存器值表示准则：接口值 > 寄存器读 > 占位）。
  // 返回值仍登记在调用后状态占位的键上，签名重写若最终把它收进返回槽仍能替换。
  llvm::Value *uncarriedCallBareRead(llvm::Instruction &insertBefore,
                                     const RegisterRangeKey &range,
                                     llvm::StringRef callee);

  bool signatureReturnUsesUnit(llvm::CallBase &call,
                               const RegisterUnit &unit) const;

  bool calleeNeverWritesRange(const llvm::CallBase &call,
                              const RegisterRangeKey &range) const;

  llvm::FunctionCallee callRangeValueHelper(const RegisterRangeKey &range);

  llvm::MDNode *registerNode(const RegisterUnit &unit) const;

  llvm::MDNode *callRangeValueNode(const RegisterRangeKey &range,
                                   llvm::Instruction *call) const;

  void collectFunctionReturnValues(bool recordBinding = true);

  llvm::MDNode *markerNode(llvm::StringRef value) const;

  void attachMetadata();

};

struct DeadInterfaceEliminationSummary {
  uint64_t Rounds = 0;
  uint64_t FunctionsRewritten = 0;
  uint64_t DeadReturnFieldsRemoved = 0;
  uint64_t DeadScalarReturnsRemoved = 0;
  uint64_t DeadParamsRemoved = 0;
};

struct DeadInterfaceEliminationOptions {
  bool Sound = false;
  const std::set<std::string> *ForcedExternalAbiFunctions = nullptr;
  const std::set<std::string> *ForcedInternalAbiFunctions = nullptr;
  const std::set<std::string> *PinnedFunctionNames = nullptr;
  unsigned MaxRounds = 8;
};

DeadInterfaceEliminationSummary runDeadInterfaceElimination(
    llvm::Module &module, const DeadInterfaceEliminationOptions &options,
    const std::function<void(llvm::Module &)> &simplifyCallback);

struct LocalSsaEffectSummaryOptions {
  std::set<std::string> IgnoredRegisters;
  const NativeExternalPrototypeMap *Prototypes = nullptr;
  // 非空时只索引/求解这些目标函数（V7 单引擎内部 vararg 固定前缀只需要
  // vararg callee 及其直接内部 callee）。
  const std::set<llvm::Function *> *TargetFunctions = nullptr;
  // 为 true 时忽略内部 vararg 调用点上尚未裁剪的候选 call_in，避免它们
  // 污染固定前缀的 MayUseEntry。
  bool IgnoreInternalVarArgCallIns = false;
  // 为 true 时只求解 Abi.Inputs 里的寄存器（跳过 flags、callee-saved、
  // RAX、ZMM8..ZMM15），用于只需固定 ABI 输入前缀的 vararg 事实。
  bool AbiInputsOnly = false;
};
std::map<llvm::Function *, FunctionSummaryFacts>
computeLocalSsaEffectSummary(
    llvm::Module &module,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi,
    const LocalSsaEffectSummaryOptions &options);
void attachLocalSsaEffectSummaryMetadata(
    llvm::Module &module,
    const std::map<llvm::Function *, FunctionSummaryFacts> &facts,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi,
    const std::set<std::string> &ignoredRegisters);

// 用单调 SCC 不动点填充非 ABI 输出寄存器 / 浮点 ABI 输出寄存器的出口来源
// 摘要：ExitOnlyNonAbiClobberOrEntry 表示该寄存器的全部 exit 值只来自入口值
// 或非 ABI 外部 clobber；ExitOnlyNonFloatClobberOrEntry 表示浮点 ABI 输出
// 寄存器的全部 exit 值只来自入口值或已知非浮点外部 clobber。
void populateLocalSsaExitOriginFacts(
    llvm::Module &module,
    std::map<llvm::Function *, FunctionSummaryFacts> &facts,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi,
    const NativeExternalPrototypeMap *prototypes,
    const std::set<std::string> &ignoredRegisters);

std::map<llvm::Function *, FunctionSummaryFacts>
computeQuickRegisterPreScan(
    llvm::Module &module,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi,
    const std::set<std::string> &ignoredRegisters,
    const NativeExternalCallShapeMap &externalShapes);

struct LocalSsaCallsiteEvidenceOptions {
  std::set<std::string> IgnoredRegisters;
  const NativeExternalCallShapeMap *ExternalShapes = nullptr;
  const std::vector<NativeRegisterCallInputSlot> *EvidenceSlots = nullptr;
  // 可选：记录局部 SSA 构建前由 !notdec.register.float_write 写出的值集合（或 call_in 上的 metadata）
  const llvm::DenseSet<const llvm::Value *> *FloatWrittenValues = nullptr;
};

std::vector<NativeRegisterExternalCallsite>
collectLocalSsaExternalCallsiteEvidence(
    llvm::Module &module,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi,
    const LocalSsaCallsiteEvidenceOptions &options);

// 删除某个特殊调用点（未知外部 / 已知 vararg / 间接调用 / 内部 vararg）上
// 未被最终选中输入槽集合保留的多余候选 call_in 节点。
uint64_t pruneUnselectedLocalCallIns(
    llvm::Module &module,
    const std::map<const llvm::CallBase *,
                   std::vector<NativeRegisterCallInputSlot>> &selectedSlots,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units);

} // namespace notdec::bin2llvm
