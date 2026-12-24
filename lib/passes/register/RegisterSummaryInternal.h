#include "notdec-bin2llvm/passes/register/NativeRegisterSummary.h"

#include "core/NotDecMetadata.h"
#include "passes/register/RegisterModel.h"

#include "notdec-bin2llvm/abi/NativeAbi.h"
#include "notdec-bin2llvm/abi/NativeExternalPrototype.h"
#include "notdec-bin2llvm/intrinsics/NativeX87Intrinsic.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialRead.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialWrite.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterValueRange.h"
#include "notdec-bin2llvm/passes/stack/NativeStackAddress.h"
#include "notdec-bin2llvm/passes/vararg/NativeVarArgRewrite.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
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

struct StackSlotKey {
  llvm::Value *Base = nullptr;
  int64_t Offset = 0;

  bool operator<(const StackSlotKey &other) const {
    return std::tie(Base, Offset) < std::tie(other.Base, other.Offset);
  }

  bool operator==(const StackSlotKey &other) const {
    return Base == other.Base && Offset == other.Offset;
  }
};

struct ValueOrigin {
  llvm::GlobalVariable *Base = nullptr;
  int64_t Offset = 0;
  // 该值实际来自 Base 寄存器中的哪些位：整寄存器读是全宽，窄 partial
  // read 只带读到的位区间。入口读（MayUseEntry）按这个范围记录，避免窄值
  // 沿整寄存器扩散成全宽参数。
  llvm::APInt Mask;

  bool operator==(const ValueOrigin &other) const {
    return Base == other.Base && Offset == other.Offset && Mask == other.Mask;
  }

  bool operator!=(const ValueOrigin &other) const { return !(*this == other); }
};

struct Cell {
  llvm::APInt MayBeEntry;
  llvm::APInt MayBeDefined;
  llvm::APInt MayUseEntry;

  bool operator==(const Cell &other) const {
    return MayBeEntry == other.MayBeEntry && MayBeDefined == other.MayBeDefined &&
           MayUseEntry == other.MayUseEntry;
  }
  bool operator!=(const Cell &other) const { return !(*this == other); }
};

struct RegisterOriginBits {
  llvm::APInt Entry;
  llvm::APInt Local;
  // Local 中"最后一次写是浮点指令"的子集。XMM 槽被 movq/punpcklqdq 这类
  // 整数打包写也会变 Local，但不是浮点参数；浮点参数证据只认这个子集。
  llvm::APInt FloatLocal;
  llvm::APInt CallClobber;

  bool operator==(const RegisterOriginBits &other) const {
    return Entry == other.Entry && Local == other.Local &&
           FloatLocal == other.FloatLocal &&
           CallClobber == other.CallClobber;
  }
  bool operator!=(const RegisterOriginBits &other) const {
    return !(*this == other);
  }
};

struct State {
  bool Reachable = false;
  bool EndsInNoReturn = false;
  llvm::DenseMap<llvm::GlobalVariable *, Cell> Cells;
  llvm::DenseMap<llvm::GlobalVariable *, RegisterOriginBits> Origins;
  // 调用点前"该寄存器的当前值是把另一个寄存器的入口值整寄存器拷贝过来"
  // （`mov rdi, rsi`）。这类写已经按 LocalDefinition 记（显式准备目标
  // 寄存器），但它同时保留了入口值的透传性质：调用点推断时它可以继续算
  // "前导透传实参"，不能被当成 computed local 截断（否则
  // `mov rdi,rsi; mov rsi,rdi; call *rax` 这种交换会丢掉中间的透传实参）。
  llvm::SmallPtrSet<llvm::GlobalVariable *, 4> EntryCopies;
  // 该寄存器当前的值在本次写之后已经被"消费"过：devirtualization 形态的
  // 比较读过它（load/partial read 与函数/全局地址常量比较），或它只是一个
  // 死常量写（常量被直接折进 icmp，见 constantIsComparedAfter）。写该
  // 寄存器 / 调用 clobber 会清掉；多前驱汇合取交集。调用点推断据此把
  // "已经用掉的临时值"从实参里排除（见 localDefinitionPrefix 的尾部
  // consumed 规则）。
  llvm::SmallPtrSet<llvm::GlobalVariable *, 4> ConsumedLocals;
  // Narrow frame-local model for saved-register recognition.  It only tracks
  // fixed entry-SP offsets or notdec_stack.native alloca offsets, not arbitrary
  // memory.
  std::map<StackSlotKey, llvm::GlobalVariable *> StackSlots;
  // Caller stack-argument evidence is separate from saved-register tracking.
  // Values are intentionally coarse: the summary only needs to know whether a
  // cspec stack slot was explicitly written before a call.
  std::map<StackSlotKey, NativeRegisterCallsiteValueOrigin> StackSlotOrigins;
  // The last store that wrote each evidence slot, kept beside
  // StackSlotOrigins so callsite evidence can widen a stack vararg slot when
  // the ABI grid (4 bytes on i386) is narrower than the actual store (an
  // 8-byte fstpl double).
  struct StackSlotStoreInfo {
    uint32_t SizeBytes = 0;
    bool IsFloat = false;

    bool operator==(const StackSlotStoreInfo &other) const {
      return SizeBytes == other.SizeBytes && IsFloat == other.IsFloat;
    }
  };
  std::map<StackSlotKey, StackSlotStoreInfo> StackSlotStores;
  // entryValueOrigin 缓存的版本号。ValueOrigins 的每次实际修改都通过
  // setValueOrigin/eraseValueOrigin/retainValueOrigins 从全局单调计数器取
  // 一个新版本号；State 的拷贝/移动/赋值保持版本号不变（内容完全相同）。
  // 因此任意两个相同版本号的状态必然拥有相同的 ValueOrigins 内容，缓存
  // 不会因对象地址复用或重新赋值而读到旧结果。
  uint64_t valueOriginsVersion() const { return ValueOriginsVersion; }
  bool valueOriginsEmpty() const { return ValueOrigins.empty(); }
  const ValueOrigin *valueOriginFor(llvm::Value *value) const {
    auto it = ValueOrigins.find(value);
    return it == ValueOrigins.end() ? nullptr : &it->second;
  }
  void setValueOrigin(llvm::Value *value, ValueOrigin origin) {
    auto it = ValueOrigins.find(value);
    if (it != ValueOrigins.end() && it->second == origin) {
      return;
    }
    ValueOrigins[value] = std::move(origin);
    bumpValueOriginsVersion();
  }
  void eraseValueOrigin(llvm::Value *value) {
    if (ValueOrigins.erase(value) != 0) {
      bumpValueOriginsVersion();
    }
  }
  // joinState 的 ValueOrigins 交集（只保留 source 也有且相等的条目）。
  bool retainValueOrigins(const State &source) {
    bool changed = false;
    for (auto it = ValueOrigins.begin(); it != ValueOrigins.end();) {
      auto sourceIt = source.ValueOrigins.find(it->first);
      if (sourceIt == source.ValueOrigins.end() ||
          sourceIt->second != it->second) {
        it = ValueOrigins.erase(it);
        changed = true;
      } else {
        ++it;
      }
    }
    if (changed) {
      bumpValueOriginsVersion();
    }
    return changed;
  }
  bool operator==(const State &other) const {
    return Reachable == other.Reachable &&
           EndsInNoReturn == other.EndsInNoReturn && Cells == other.Cells &&
           Origins == other.Origins && StackSlots == other.StackSlots &&
           StackSlotOrigins == other.StackSlotOrigins &&
           StackSlotStores == other.StackSlotStores &&
           ValueOrigins == other.ValueOrigins;
  }

  bool sameSummaryLattice(const State &other) const {
    return Reachable == other.Reachable &&
           EndsInNoReturn == other.EndsInNoReturn && Cells == other.Cells;
  }

private:
  static uint64_t nextValueOriginsVersion() {
    static std::atomic<uint64_t> counter{0};
    return ++counter;
  }
  void bumpValueOriginsVersion() {
    ValueOriginsVersion = nextValueOriginsVersion();
  }
  // SSA values known to be a function-entry register plus a constant offset.
  // Offset 0 is also used for saved register values loaded back from stack.
  // 所有写/擦除必须走上面的辅助函数，保证版本号严格同步。
  std::map<llvm::Value *, ValueOrigin> ValueOrigins;
  uint64_t ValueOriginsVersion = 0;
};

struct FunctionEffect {
  llvm::DenseMap<llvm::GlobalVariable *, Cell> Registers;
  bool NoReturn = false;

  bool operator==(const FunctionEffect &other) const {
    return Registers == other.Registers && NoReturn == other.NoReturn;
  }
};

struct FunctionFlow {
  llvm::DenseMap<llvm::BasicBlock *, State> In;
  llvm::DenseMap<llvm::BasicBlock *, State> Out;
  FunctionEffect Effect;
};

struct FunctionLiveness {
  std::map<llvm::GlobalVariable *, llvm::APInt> LiveOut;
  std::map<llvm::GlobalVariable *, llvm::APInt> LiveIn;

  bool operator==(const FunctionLiveness &other) const {
    return LiveOut == other.LiveOut && LiveIn == other.LiveIn;
  }
};

struct SummaryAbiFacts {
  std::set<std::string> Inputs;
  std::map<std::string, llvm::APInt> InputMasks;
  std::vector<std::string> InputOrder;
  std::set<std::string> Outputs;
  std::map<std::string, llvm::APInt> OutputMasks;
  std::vector<std::string> OutputOrder;
  std::vector<std::string> IntegerOutputOrder;
  std::set<std::string> Unaffected;
  std::map<std::string, llvm::APInt> UnaffectedMasks;
  std::set<std::string> KilledByCall;
  std::map<std::string, llvm::APInt> KilledByCallMasks;
  std::string StackPointer;
  uint64_t StackShift = 0;
};

using RegisterLiveSet = std::map<llvm::GlobalVariable *, llvm::APInt>;

enum class RegisterOriginKind {
  Entry,
  Local,
  CallClobber,
  Mixed,
};

bool isNativeFrameSlotPointer(llvm::Value *value);

bool frameSlotPointerIsNeverLoaded(llvm::Value *pointer);

bool partialReadFeedsOnlyDeadFrameSlots(llvm::CallBase &call);

std::optional<std::pair<llvm::AllocaInst *, int64_t>>
nativeFrameOrigin(llvm::Function &function);

std::optional<StackSlotKey>
entrySlotToNativeFrameKey(llvm::Function &function,
                          const StackSlotKey &entryKey);

Cell defaultCell(llvm::GlobalVariable *global);

std::map<std::string, llvm::GlobalVariable *>
registersByName(const std::map<llvm::GlobalVariable *, RegisterUnit> &units);

unsigned registerBitWidth(const RegisterUnit &unit);

llvm::APInt fullMask(const RegisterUnit &unit);

llvm::APInt storageMaskForUnit(const NativeAbiStorage &storage,
                               const RegisterUnit &unit, uint64_t sizeBytes);

std::string maskToHex(const llvm::APInt &mask);

bool maskNonZero(const llvm::APInt &mask);

unsigned globalBitWidth(llvm::GlobalVariable *global);

bool addLive(RegisterLiveSet &liveness, llvm::GlobalVariable *global,
               llvm::APInt mask);

void killLive(RegisterLiveSet &liveness, llvm::GlobalVariable *global);

void killLive(RegisterLiveSet &liveness, llvm::GlobalVariable *global,
                 llvm::APInt mask);

llvm::APInt liveBits(const RegisterLiveSet &liveness,
                      llvm::GlobalVariable *global);

bool mergeLive(RegisterLiveSet &target, const RegisterLiveSet &source);

void mergeNamedMask(std::map<std::string, llvm::APInt> &masks,
                    const std::string &name, const llvm::APInt &mask);

llvm::APInt namedMaskOrFull(const std::map<std::string, llvm::APInt> &masks,
                            const RegisterUnit &unit);

unsigned valueBitWidth(llvm::Value *value);

llvm::APInt fullMaskForValue(llvm::Value *value);

llvm::APInt lowBitsMask(unsigned width, unsigned bits);

llvm::APInt trimmedMask(const llvm::APInt &mask, unsigned width);

// 值层 demanded bits：从函数内"可观察使用"反向传播位掩码，回答"这次读需要多少位"。
// 当前 summary 分析路径只走纯寄存器层 liveness，不消费这里的掩码。
//
// observedWrites 是寄存器层反馈（见 liveBeforeBlock 的注释）：寄存器写指令 →
// 该写之后该寄存器还会被读的位（寄存器坐标，可能为 0）。为空表示第一轮，所有
// 寄存器写按满宽作为初始观察值；非空时按观察位收窄。两层交替迭代到不动点才对齐。
std::map<llvm::Value *, llvm::APInt> computeDemandedBits(
    llvm::Function &function,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const std::map<llvm::Instruction *, llvm::APInt> *observedWrites = nullptr);

std::optional<std::pair<std::string, llvm::APInt>>
storageUnitMask(const NativeAbiStorage &storage, uint64_t sizeBytes,
                const std::map<llvm::GlobalVariable *, RegisterUnit> &units);

SummaryAbiFacts
collectSummaryAbiFacts(const llvm::Module &module,
                const std::map<llvm::GlobalVariable *, RegisterUnit> &units);

Cell &cellFor(State &state, llvm::GlobalVariable *global);

Cell cellIn(const State &state, llvm::GlobalVariable *global);

Cell cellIn(const FunctionEffect &effect, llvm::GlobalVariable *global);

bool joinCell(Cell &lhs, const Cell &rhs);

void joinMayUseEntryOnly(llvm::DenseMap<llvm::GlobalVariable *, Cell> &target,
                       const State &source);

unsigned registerBitWidth(llvm::GlobalVariable *global);

RegisterOriginBits defaultOrigin(llvm::GlobalVariable *global);

RegisterOriginBits originIn(const State &state, llvm::GlobalVariable *global);

llvm::APInt registerRangeMask(llvm::GlobalVariable *global, unsigned offsetBits,
                              unsigned sizeBits);

llvm::APInt fullRegisterMask(llvm::GlobalVariable *global);

void setRegisterOrigin(State &state, llvm::GlobalVariable *global,
                       const llvm::APInt &mask, RegisterOriginKind kind);

void setFullRegisterOrigin(State &state, llvm::GlobalVariable *global,
                           RegisterOriginKind kind);

bool hasFloatWriteMetadata(const llvm::Instruction &inst);

void recordRegisterFloatWrite(State &state, llvm::GlobalVariable *global,
                              const llvm::APInt &mask, bool isFloatWrite);

bool joinState(State &target, const State &source);

void readRegister(State &state, llvm::GlobalVariable *global,
                  const llvm::APInt &readMask);

void writeRegister(State &state, llvm::GlobalVariable *global,
                   const llvm::APInt &writeMask);

bool isX64GprName(llvm::StringRef name);

bool isX64Low32GprWrite(const NativeRegisterPartialWriteInfo &partial,
                        const RegisterUnit &unit);

void restoreRegister(State &state, llvm::GlobalVariable *global,
                     const llvm::APInt &restoreMask);

bool isKeepHighPartialStoreValue(llvm::Value *value,
                                 llvm::GlobalVariable *global);

bool isKeepHighPartialLoadUse(llvm::LoadInst &load,
                              llvm::GlobalVariable *global);

bool isIgnored(const RegisterUnit &unit,
               const NativeRegisterSummaryOptions &options);

// DF 在 ABI 边界（函数入口、调用之后）按约定必须是 0；值侧由入口/调用点直接
// 给常量，活跃性侧也据此跳过（见 RegisterEliminationModel.cpp 的实现注释）。
bool isAbiBoundaryZeroRegister(llvm::StringRef name);

class Analyzer {
public:
  Analyzer(llvm::Module &module, NativeRegisterSummaryOptions options);
  NativeRegisterSummary run();

  void buildCallGraph();

  void collectCrossBlockValues();

  std::vector<std::vector<llvm::Function *>> sccs() const;

  void runBottomUp();

  FunctionFlow solveFunction(llvm::Function &function);

  const NativeExternalCallShape *
  externalCallShape(const llvm::CallBase &call) const;

  bool isUnknownExternalCall(const llvm::CallBase &call) const;

  const NativeExternalCallShape *
  knownVarArgExternalShape(const llvm::CallBase &call) const;

  bool loadValueIsMovedAway(const llvm::LoadInst &load) const;

  bool registerValuePendingAtCall(const llvm::GlobalVariable &global,
                                  const llvm::CallBase &call) const;

  NativeRegisterCallsiteValueOrigin
  callsiteOrigin(const State &state, llvm::CallBase &call,
                 const NativeRegisterCallInputSlot &slot,
                 StackSlotKey *resolvedKey = nullptr) const;

  std::vector<NativeRegisterCallsiteSlotEvidence>
  callsiteEvidence(const State &state, llvm::CallBase &call,
                   llvm::ArrayRef<NativeRegisterCallInputSlot> slots) const;

  void recordExternalCallsite(llvm::Function &caller, llvm::CallBase &call,
                              const State &state,
                              std::vector<NativeRegisterExternalCallsite>
                                  &callsites);

  void collectExternalCallsiteEvidenceForFunction(
      llvm::Function &function, const FunctionFlow &flow,
      std::vector<NativeRegisterExternalCallsite> &callsites);

  void collectExternalCallsiteEvidence();

  State transferBlock(llvm::BasicBlock &block, State state);

  void pruneBlockLocalValueFacts(llvm::BasicBlock &block, State &state) const;

  void transferInstruction(llvm::Instruction &inst, State &state);

  llvm::GlobalVariable *stackPointerGlobal() const;

  bool canTrackSavedEntryRegister(llvm::GlobalVariable *global) const;

  bool instructionReadsRegister(const llvm::Instruction &inst,
                                const llvm::GlobalVariable &global) const;

  bool instructionWritesRegister(const llvm::Instruction &inst,
                                 const llvm::GlobalVariable &global) const;

  bool callMayReadRegister(const llvm::CallBase &call,
                           const llvm::GlobalVariable &global) const;

  bool registerValueDiesAfter(llvm::StoreInst &store,
                              const llvm::GlobalVariable &global,
                              bool ignoreCallReads = false) const;

  const std::set<StackSlotKey> &
  stackAdjustmentSlots(llvm::Function &function) const;

  std::optional<StackSlotKey>
  comparableSlotKey(llvm::Function &function,
                    const NativeStackAddress &address) const;

  bool isStackAdjustmentAccess(llvm::Instruction &inst, llvm::Value *pointer,
                               uint64_t sizeBytes, bool push) const;

  static uint64_t valueSizeInBytes(llvm::Value *value);

  void collectStackAdjustmentSlots(llvm::Function &function,
                                   std::set<StackSlotKey> &result) const;

  std::optional<ValueOrigin> entryValueOrigin(llvm::Value *value,
                                              const State &state) const;

  // 按函数缓存 nativeFrameOrigin 的结果。Analyzer 生命周期（run()）内不会
  // 增删或重命名任何 AllocaInst，因此缓存与重新扫描严格等价。
  std::optional<std::pair<llvm::AllocaInst *, int64_t>>
  frameOrigin(llvm::Function &function) const;

  std::optional<StackSlotKey>
  entrySlotToNativeFrameKey(llvm::Function &function,
                            const StackSlotKey &entryKey) const;

  RegisterOriginKind registerOriginKindForStoredValue(
      llvm::Value *value, const State &state,
      llvm::GlobalVariable *target) const;

  void markEntryValueRead(llvm::Value *value, State &state) const;

  void markInstructionEntryValueReads(llvm::Instruction &inst,
                                      State &state) const;

  NativeStackAddressAnalysis &
  stackAddressAnalysis(llvm::Function &function) const;

  std::optional<StackSlotKey>
  stackSlotKey(const NativeStackAddress &address) const;

  std::optional<StackSlotKey>
  callsiteStackSlot(llvm::CallBase &call,
                    const NativeRegisterCallInputSlot &slot) const;

  std::optional<StackSlotKey>
  fixedStackSlot(llvm::Value *pointer, llvm::Instruction &instruction) const;

  bool hasSavedEntryRegister(const State &state,
                             llvm::GlobalVariable *global) const;

  State exitStateWithSavedRegisters(const State &state) const;

  void transferCall(llvm::CallBase &call, State &state);

  void consumeCallerStackArgEvidence(State &state) const;

  void markNoReturnExit(State &state) const;

  void applyFunctionEffect(const FunctionEffect &effect, State &state);

  void applyCallInputs(State &state,
                       const std::vector<NativeRegisterCallInputSlot> &inputs);

  void applyAbiInputs(State &state);

  void applyAbiCallClobbers(State &state);

  void applyExternalCallEffect(State &state,
                               const NativeExternalCallShape &shape);

  void applyUnknownExternalCallEffect(State &state);

  void runTopDownLiveness();

  // 可观察性分析（第 9 代的第一步，只用于诊断/裁剪Demand 分析初始值）：
  // 对每个函数 × 寄存器，判断"入口值 U 是否可能被可观察地使用"。
  //
  //   usedInputs[F][U] = 函数内从可观察 sink 反向可达的 U 读
  //                    ∪ 传给内部 callee G 且 usedInputs[G][U] 成立的实参
  //
  // 可观察 sink：ret 操作数、br/switch 条件、store 到非寄存器内存、
  // 调用"没有函数体"的 callee 的实参（外部代码看不到，一律算 used）。
  // 保守规则：拿不准就算 used；地址被取/接口不可改的函数全算 used。
  //
  // 用途：`MayUseEntry` 里没有被可观察使用的位不应该成为参数，也不应该向
  // callee 要值——hexx64 的 ZMM0 128 位返回槽就是被一个死读经LiveIn放大出来的
  // （见 logs/20261119-02-abi-undefined-bits-plan.md）。
  void computeUsedInputs();
  // 诊断输出：按寄存器汇总"MayUseEntry 存在但不可观察"的函数数，以及可剪掉的
  // 调用点实参Demand 数。不动 IR，用于评估裁剪收益。
  void reportUnobservableInputs();

  // 诊断输出：寄存器写的观察位统计（observed=0 表示"写了没人读"）。只统计，
  // 不据此改 IR——"活跃位没覆盖"不等于"值没人观察"。
  void reportWriteObservations();
  std::map<llvm::Function *, std::pair<uint64_t, uint64_t>>
      WriteObservationStats;
  std::map<llvm::Function *, std::map<std::string, uint64_t>>
      DeadWritesByRegister;
  std::map<llvm::Function *, std::set<const llvm::Instruction *>>
      DeadRegisterWrites;

  // 定点结束后计算并打印"Demand从哪来"：基于最终收敛的 活跃性图与单寄存器
  // 后向归因，追踪本地读 / 外部实参 / ABI 根函数以及经 callee MayUseEntry 反向
  // 传播的边，区分真实源头与纯透传节点。
  std::vector<NativeRegisterLivenessOriginReport> computeLivenessOrigins() const;
  void reportLivenessOrigins() const;

  void initializeAbiReturnLive(FunctionLiveness &liveness) const;

  std::map<llvm::Function *, RegisterLiveSet>
  analyzeCallerLiveness(llvm::Function &function);

  // 块级寄存器后向走查。读按 IR 里的声明宽度整段记账；observedWrites 非空时额外
  // 记录每个寄存器写指令在"该写之后"仍被读的位（寄存器坐标），用于诊断死写。
  // store 记录整寄存器、partial_write 记录写入位段，未写位不算该写提供的值。
  RegisterLiveSet
  liveBeforeBlock(llvm::BasicBlock &block, RegisterLiveSet live,
                  std::map<llvm::Function *, RegisterLiveSet> &additions,
                  std::map<llvm::Instruction *, llvm::APInt> *observedWrites);

  void applyCallLiveness(
      llvm::CallBase &call, RegisterLiveSet &live,
      std::map<llvm::Function *, RegisterLiveSet> &additions);

  llvm::MDNode *registerNode(llvm::LLVMContext &context,
                             const RegisterUnit &unit) const;

  llvm::MDNode *registerSummaryNode(llvm::LLVMContext &context,
                                    llvm::GlobalVariable *global,
                                    const Cell &cell,
                                    const FunctionLiveness &liveness) const;

  void attachMetadata();

  NativeRegisterSummary buildPublicSummary() const;

private:
  llvm::Module &Module;
  NativeRegisterSummaryOptions Options;
  std::map<llvm::GlobalVariable *, RegisterUnit> Units;
  std::map<std::string, llvm::GlobalVariable *> UnitsByName;
  SummaryAbiFacts Abi;
  std::vector<llvm::Function *> Functions;
  std::map<llvm::Function *, std::set<llvm::Function *>> Calls;
  std::map<llvm::Function *, std::set<llvm::Function *>> Callers;
  // 可观察性分析结果：函数 × 寄存器的入口值是否可能被可观察地使用。
  // 注意与 Effects 里的 MayUseEntry 区分：MayUseEntry 是"入口值被读过"（定义线索），
  // 这里是"读到的值最终有没有人观察"（使用线索）。
  std::map<llvm::Function *, std::set<std::string>> UsedInputs;

  // 活跃性来源诊断：按寄存器记录"caller 在调用点把该寄存器的Demand传给 callee"的边。
  // 定点结束后用它找活跃性的源头（没有入边的函数）和纯透传节点（既不读也不写该
  // 寄存器、只是把Demand传下去的函数）。见 reportLivenessOrigins。
  std::map<std::string,
           std::map<llvm::Function *, std::set<llvm::Function *>>>
      LivenessEdges;
  std::map<std::string,
           std::map<llvm::Function *, std::set<llvm::Function *>>>
      ReturnEntryLivenessEdges;
  std::vector<NativeRegisterLivenessOriginReport> LivenessOriginReports;

  std::map<llvm::Function *, FunctionEffect> Effects;
  // 已经收敛的 SCC 成员。callMayReadRegister 用它区分"已收敛、Effects 是
  // 最终结果"和"当前 SCC 内尚未收敛、Effects 只是 identity 下界"，后者必须
  // 保守视为可能读寄存器，否则栈对齐 padding 判定会在首轮把真实 spill 槽
  // 永久缓存成 padding。
  std::set<llvm::Function *> CompletedFunctions;
  std::map<llvm::Function *, FunctionLiveness> Liveness;
  std::set<llvm::Value *> CrossBlockValues;
  // 按函数暂存调用点证据；runBottomUp 每个 SCC 收敛后立即采集并释放
  // 该 SCC 的 FunctionFlow，最后按 Functions 原顺序拼接成 ExternalCallsites。
  std::map<llvm::Function *, std::vector<NativeRegisterExternalCallsite>>
      ExternalCallsitesByFunction;
  std::vector<NativeRegisterExternalCallsite> ExternalCallsites;
  mutable std::map<llvm::Function *,
                   std::unique_ptr<NativeStackAddressAnalysis>>
      StackAddressAnalyses;
  mutable std::map<llvm::Function *, std::set<StackSlotKey>> StackAdjustmentSlots;
  mutable llvm::DenseMap<
      llvm::Function *,
      std::optional<std::pair<llvm::AllocaInst *, int64_t>>>
      FrameOriginCache;
  // entryValueOrigin 的纯缓存：只对最近一次查询的 (State*, ValueOrigins
  // 版本号) 有效；任一变化都整体失效。缓存不随 State 拷贝，State 体积不变。
  mutable llvm::DenseMap<const llvm::Value *, std::optional<ValueOrigin>>
      EntryOriginMemo;
  mutable const State *EntryOriginMemoState = nullptr;
  mutable uint64_t EntryOriginMemoVersion = 0;
  static const FunctionLiveness EmptyLiveness;
};

} // namespace notdec::bin2llvm
