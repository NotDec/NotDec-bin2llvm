#include "notdec-bin2llvm/passes/register/NativeInterfacePruning.h"
#include "notdec-bin2llvm/passes/register/RegisterReadProvenance.h"

#include "RegisterEliminationInternal.h"
#include "core/NotDecIntrinsics.h"
#include "notdec-bin2llvm/intrinsics/NativeSysRegIntrinsic.h"
#include "passes/register/RegisterModel.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalValue.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Metadata.h"
#include "llvm/Transforms/Utils/ValueMapper.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <deque>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace notdec::bin2llvm {

namespace {

bool hasExternalAbiConvention(const llvm::Function &function) {
  llvm::MDNode *metadata = function.getMetadata("notdec.abi");
  if (metadata == nullptr) {
    return false;
  }
  for (const llvm::MDOperand &operand : metadata->operands()) {
    auto *text = llvm::dyn_cast_or_null<llvm::MDString>(operand.get());
    if (text != nullptr && text->getString() == "conventions=external") {
      return true;
    }
  }
  return false;
}

bool isRegisterGlobalPointer(const llvm::Value *value) {
  if (value == nullptr || !value->getType()->isPointerTy()) {
    return false;
  }
  const llvm::Value *underlying = llvm::getUnderlyingObject(value);
  auto *global = llvm::dyn_cast_or_null<llvm::GlobalVariable>(
      const_cast<llvm::Value *>(underlying));
  return global != nullptr && global->getMetadata("notdec.register") != nullptr;
}

bool isBareRegisterRead(const llvm::Instruction &instruction) {
  if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
    return isRegisterGlobalPointer(load->getPointerOperand());
  }
  auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
  if (call == nullptr || call->arg_size() == 0) {
    return false;
  }
  llvm::Function *callee = call->getCalledFunction();
  if (callee == nullptr ||
      !callee->getName().starts_with("notdec.partial_read.")) {
    return false;
  }
  return isRegisterGlobalPointer(call->getArgOperand(0));
}

bool isBareRegisterReadValue(const llvm::Value *value) {
  auto *instruction = llvm::dyn_cast_or_null<llvm::Instruction>(value);
  return instruction != nullptr && isBareRegisterRead(*instruction);
}

unsigned returnFieldCount(const llvm::Function &function) {
  llvm::Type *type = function.getReturnType();
  if (type->isVoidTy()) {
    return 0;
  }
  if (auto *structType = llvm::dyn_cast<llvm::StructType>(type)) {
    return structType->getNumElements();
  }
  return 1;
}

const llvm::AllocaInst *localAllocaOf(const llvm::Value *pointer,
                                      const llvm::Function &function) {
  if (pointer == nullptr || !pointer->getType()->isPointerTy()) {
    return nullptr;
  }
  const llvm::Value *underlying = llvm::getUnderlyingObject(pointer);
  const auto *alloca =
      llvm::dyn_cast_or_null<llvm::AllocaInst>(underlying);
  if (alloca == nullptr || alloca->getFunction() != &function) {
    return nullptr;
  }
  return alloca;
}

constexpr llvm::StringLiteral FrameKeepName =
    "notdec.register.native_frame.keep";

bool isFrameKeepCall(const llvm::User *user) {
  const auto *call = llvm::dyn_cast_or_null<llvm::CallBase>(user);
  if (call == nullptr) {
    return false;
  }
  const llvm::Function *callee = call->getCalledFunction();
  return callee != nullptr && callee->getName() == FrameKeepName;
}

std::string registerGlobalNameOf(const llvm::Value *pointer) {
  if (pointer == nullptr) {
    return std::string();
  }
  const auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
      llvm::getUnderlyingObject(pointer));
  if (global == nullptr || global->getMetadata("notdec.register") == nullptr) {
    return std::string();
  }
  return global->getName().str();
}

// value 是否被当指针用（会被解引用、参与地址算术，或作为实参交给别的函数）。
// 只用来判断"来源不明的栈寄存器读"有没有可能别名到本函数自己的栈帧。
bool valueFeedsPointerUse(const llvm::Value *value,
                          llvm::SmallPtrSetImpl<const llvm::Value *> &seen,
                          unsigned depth = 0) {
  if (value == nullptr || depth > 8 || !seen.insert(value).second) {
    return false;
  }
  for (const llvm::User *user : value->users()) {
    const auto *instruction = llvm::dyn_cast<llvm::Instruction>(user);
    if (instruction == nullptr) {
      continue;
    }
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(instruction)) {
      if (load->getPointerOperand()->stripPointerCasts() == value) {
        return true;
      }
      continue;
    }
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(instruction)) {
      // 只写进内存不算"当指针用"：帧槽里存的是值，不是地址别名。
      if (store->getPointerOperand()->stripPointerCasts() == value) {
        return true;
      }
      continue;
    }
    if (llvm::isa<llvm::GetElementPtrInst>(instruction) ||
        llvm::isa<llvm::CastInst>(instruction) ||
        llvm::isa<llvm::PHINode>(instruction) ||
        llvm::isa<llvm::SelectInst>(instruction) ||
        llvm::isa<llvm::BinaryOperator>(instruction)) {
      if (valueFeedsPointerUse(instruction, seen, depth + 1)) {
        return true;
      }
      continue;
    }
    if (llvm::isa<llvm::CallBase>(instruction)) {
      return true;
    }
  }
  return false;
}

// 帧地址从未离开本函数时，唯一还可能"从外面读到这个帧"的途径是来源不明的
// 指针：notdec.unknown 之类的占位值，或者还没被帧改写吸收的 @RSP/@RBP 读。
// 有这类来源时 keep 仍然按逃逸处理（保守）。
bool functionHasOpaqueFrameAliasSource(const llvm::Function &function) {
  for (const llvm::Instruction &instruction : llvm::instructions(function)) {
    if (const auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
      const llvm::Function *callee = call->getCalledFunction();
      if (callee == nullptr) {
        continue;
      }
      llvm::StringRef name = callee->getName();
      if (name.starts_with("notdec.unknown") ||
          name.starts_with("notdec.vararg_unknown") ||
          name.starts_with("notdec.register.summary_clobber")) {
        return true;
      }
      continue;
    }
    const auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction);
    if (load == nullptr) {
      continue;
    }
    llvm::StringRef registerName =
        llvm::StringRef(registerGlobalNameOf(load->getPointerOperand()));
    if (registerName != "RSP" && registerName != "RBP" &&
        registerName != "sp" && registerName != "x29") {
      continue;
    }
    llvm::SmallPtrSet<const llvm::Value *, 16> seen;
    if (valueFeedsPointerUse(load, seen)) {
      return true;
    }
  }
  return false;
}

// 本地 alloca 是否逃逸。逃逸的 alloca 的 store 是 sink；不逃逸的只当函数内
// 数据流处理（store 通过后续 useful load 反向标记）。
//
// `notdec.register.native_frame.keep` 本身不算逃逸：它是 NativeStackFrameRewrite
// 加的保护标记，用来防止 InstCombine 把"看起来只写不读"的栈帧整个删掉。到
// interface-pruning 时（final-cleanup + InstCombine+BDCE 之后）帧的读写都已经
// 物化成显式的 load/store，如果帧地址从来没有离开过函数，标记就只剩占位作用，
// 这时按 offset 敏感的死 store 消除才有机会把尾调用内联留下的 pop/push 链剪掉。
bool allocaEscapes(const llvm::AllocaInst &alloca) {
  bool sawFrameKeep = false;
  llvm::SmallVector<const llvm::Value *, 8> worklist{&alloca};
  llvm::SmallPtrSet<const llvm::Value *, 16> seen;
  while (!worklist.empty()) {
    const llvm::Value *value = worklist.pop_back_val();
    if (!seen.insert(value).second) {
      continue;
    }
    for (const llvm::User *user : value->users()) {
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(user)) {
        if (load->getPointerOperand() == value) {
          continue;
        }
        return true;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(user)) {
        if (store->getPointerOperand() == value) {
          continue;
        }
        return true;
      }
      if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(user)) {
        worklist.push_back(gep);
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::BitCastInst>(user)) {
        worklist.push_back(cast);
        continue;
      }
      if (auto *intrinsic = llvm::dyn_cast<llvm::IntrinsicInst>(user)) {
        if (intrinsic->isLifetimeStartOrEnd()) {
          continue;
        }
        return true;
      }
      if (isFrameKeepCall(user)) {
        sawFrameKeep = true;
        continue;
      }
      return true;
    }
  }
  if (sawFrameKeep) {
    return functionHasOpaqueFrameAliasSource(*alloca.getFunction());
  }
  return false;
}

struct AllocaByteRange {
  int64_t Start = 0;
  int64_t End = 0;
};

std::optional<AllocaByteRange> constantAllocaAccessRange(
    const llvm::DataLayout &dataLayout, const llvm::Value *pointer,
    llvm::Type *accessType, const llvm::AllocaInst &alloca) {
  if (pointer == nullptr || accessType == nullptr || !accessType->isSized()) {
    return std::nullopt;
  }
  const llvm::TypeSize storeSize = dataLayout.getTypeStoreSize(accessType);
  if (storeSize.isScalable()) {
    return std::nullopt;
  }
  const uint64_t sizeBytes = storeSize.getFixedValue();
  if (sizeBytes == 0) {
    return std::nullopt;
  }
  llvm::APInt offset(dataLayout.getIndexTypeSizeInBits(pointer->getType()), 0);
  const llvm::Value *base = pointer->stripAndAccumulateConstantOffsets(
      dataLayout, offset, /*AllowNonInbounds=*/true);
  if (base != &alloca || !offset.isSignedIntN(64)) {
    return std::nullopt;
  }
  const int64_t start = offset.getSExtValue();
  if (sizeBytes > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) ||
      start > std::numeric_limits<int64_t>::max() -
                  static_cast<int64_t>(sizeBytes)) {
    return std::nullopt;
  }
  return AllocaByteRange{start, start + static_cast<int64_t>(sizeBytes)};
}

bool allocaRangesOverlap(const std::optional<AllocaByteRange> &lhs,
                         const std::optional<AllocaByteRange> &rhs) {
  if (!lhs || !rhs) {
    return true;
  }
  return lhs->Start < rhs->End && rhs->Start < lhs->End;
}

bool storeIsObservableSink(const llvm::StoreInst &store) {
  if (store.isVolatile() || store.isAtomic()) {
    return true;
  }
  const llvm::Value *pointer = store.getPointerOperand();
  if (isRegisterGlobalPointer(pointer)) {
    return false;
  }
  const llvm::AllocaInst *alloca =
      localAllocaOf(pointer, *store.getFunction());
  if (alloca != nullptr && !allocaEscapes(*alloca)) {
    return false;
  }
  return true;
}

bool isExternalCall(const llvm::CallBase &call,
                    const std::map<llvm::Function *, bool> &external) {
  if (isNotDecRegisterHelperCall(call)) {
    return false;
  }
  llvm::Function *callee = call.getCalledFunction();
  if (callee == nullptr) {
    return true;
  }
  if (callee->isIntrinsic()) {
    return false;
  }
  if (callee->isDeclaration()) {
    return true;
  }
  auto it = external.find(callee);
  return it != external.end() && it->second;
}

bool isNotDecValueHelper(llvm::StringRef name) {
  return name.starts_with("notdec.unknown") ||
         name.starts_with("notdec.register.summary_clobber") ||
         name.starts_with("notdec.vararg_unknown");
}

} // namespace

bool isInterfacePruningExternallyVisible(
    const llvm::Function &function) {
  if (function.isDeclaration()) {
    return true;
  }
  return !function.hasLocalLinkage() || function.hasAddressTaken() ||
         hasExternalAbiConvention(function);
}

namespace {

std::optional<uint64_t> mdUInt(llvm::MDNode *entry, unsigned index) {
  if (entry == nullptr || entry->getNumOperands() <= index) {
    return std::nullopt;
  }
  auto *constant =
      llvm::dyn_cast<llvm::ConstantAsMetadata>(entry->getOperand(index));
  if (constant == nullptr) {
    return std::nullopt;
  }
  auto *integer = llvm::dyn_cast<llvm::ConstantInt>(constant->getValue());
  if (integer == nullptr) {
    return std::nullopt;
  }
  return integer->getZExtValue();
}

struct TraceNode {
  enum class Kind : uint8_t { None, Sink, Value, Param, Return };
  Kind NodeKind = Kind::None;
  const void *Ptr = nullptr;
  unsigned Index = 0;

  bool operator<(const TraceNode &other) const {
    return std::tie(NodeKind, Ptr, Index) <
           std::tie(other.NodeKind, other.Ptr, other.Index);
  }
  bool operator==(const TraceNode &other) const {
    return NodeKind == other.NodeKind && Ptr == other.Ptr &&
           Index == other.Index;
  }

  static TraceNode sink(unsigned id) {
    return TraceNode{Kind::Sink, nullptr, id};
  }
  static TraceNode value(const llvm::Value *v) {
    return TraceNode{Kind::Value, v, 0};
  }
  static TraceNode param(const llvm::Function *f, unsigned idx) {
    return TraceNode{Kind::Param, f, idx};
  }
  static TraceNode ret(const llvm::Function *f, unsigned idx) {
    return TraceNode{Kind::Return, f, idx};
  }
};

struct TraceEdge {
  TraceNode Parent;
  const char *Reason = "";
};

std::string summarizeTraceValue(const llvm::Value *value) {
  if (value == nullptr) {
    return "<null>";
  }
  if (auto *arg = llvm::dyn_cast<llvm::Argument>(value)) {
    return arg->getParent()->getName().str() + ":arg" +
           std::to_string(arg->getArgNo());
  }
  if (auto *inst = llvm::dyn_cast<llvm::Instruction>(value)) {
    std::string out = inst->getFunction()->getName().str() + ":";
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(inst)) {
      if (llvm::Function *callee = call->getCalledFunction()) {
        out += "call@" + callee->getName().str();
      } else {
        out += "indirect_call";
      }
    } else {
      out += inst->getOpcodeName();
    }
    if (inst->hasName()) {
      out += "(" + inst->getName().str() + ")";
    }
    return out;
  }
  return value->hasName() ? value->getName().str() : "<val>";
}

class Justifier {
public:
  Justifier(llvm::Module &module,
            const NativeInterfacePruningOptions &options)
      : Module(module), Options(options) {
    const char *trace = ::getenv("NOTDEC_JUSTIFY_TRACE");
    TraceEnabled = trace != nullptr && trace[0] != '\0';
    build();
  }

  NativeInterfacePruningResult run();

private:
  struct ScopedOrigin {
    Justifier &Owner;
    TraceNode PrevNode;
    const char *PrevReason;
    ScopedOrigin(Justifier &owner, TraceNode node, const char *reason)
        : Owner(owner), PrevNode(owner.CurrentOrigin),
          PrevReason(owner.CurrentEdgeReason) {
      if (owner.TraceEnabled) {
        owner.CurrentOrigin = node;
        owner.CurrentEdgeReason = reason;
      }
    }
    ~ScopedOrigin() {
      if (Owner.TraceEnabled) {
        Owner.CurrentOrigin = PrevNode;
        Owner.CurrentEdgeReason = PrevReason;
      }
    }
  };

  TraceNode makeSinkNode(std::string label) {
    if (!TraceEnabled) {
      return TraceNode{};
    }
    unsigned id = static_cast<unsigned>(TraceSinks.size());
    TraceSinks.push_back(std::move(label));
    return TraceNode::sink(id);
  }

  void recordTraceEdge(const TraceNode &child) {
    if (!TraceEnabled || CurrentOrigin.NodeKind == TraceNode::Kind::None) {
      return;
    }
    TraceParents.emplace(child, TraceEdge{CurrentOrigin, CurrentEdgeReason});
  }

  std::string formatTraceNode(const TraceNode &node) const {
    switch (node.NodeKind) {
    case TraceNode::Kind::None:
      return "<none>";
    case TraceNode::Kind::Sink:
      return node.Index < TraceSinks.size() ? TraceSinks[node.Index] : "<sink>";
    case TraceNode::Kind::Value:
      return summarizeTraceValue(static_cast<const llvm::Value *>(node.Ptr));
    case TraceNode::Kind::Param:
      return "param:" +
             static_cast<const llvm::Function *>(node.Ptr)->getName().str() +
             "[" + std::to_string(node.Index) + "]";
    case TraceNode::Kind::Return:
      return "ret:" +
             static_cast<const llvm::Function *>(node.Ptr)->getName().str() +
             "[" + std::to_string(node.Index) + "]";
    }
    return "<unknown>";
  }

  std::string formatAnchorPath(TraceNode node, unsigned maxHops = 12) const {
    std::string out = formatTraceNode(node);
    std::set<TraceNode> visited{node};
    for (unsigned hop = 0; hop < maxHops; ++hop) {
      auto it = TraceParents.find(node);
      if (it == TraceParents.end()) {
        break;
      }
      const TraceEdge &edge = it->second;
      out += " <-(";
      out += edge.Reason;
      out += ")- ";
      out += formatTraceNode(edge.Parent);
      if (edge.Parent.NodeKind == TraceNode::Kind::Sink) {
        return out;
      }
      if (!visited.insert(edge.Parent).second) {
        out += " <cycle>";
        return out;
      }
      node = edge.Parent;
    }
    if (TraceParents.count(node) != 0) {
      // 继续走到根 sink，把最终锚点名补在末尾。
      TraceNode cur = node;
      std::set<TraceNode> tailVisited = visited;
      unsigned extra = 0;
      while (true) {
        auto it = TraceParents.find(cur);
        if (it == TraceParents.end()) {
          break;
        }
        cur = it->second.Parent;
        ++extra;
        if (cur.NodeKind == TraceNode::Kind::Sink) {
          out += " ...(" + std::to_string(extra) + " hops)-> " +
                 formatTraceNode(cur);
          break;
        }
        if (!tailVisited.insert(cur).second) {
          break;
        }
      }
    }
    return out;
  }

  void build();
  void initializeSinkSet();
  void drainWorklist();
  void processValue(llvm::Value *value);
  void processInstruction(llvm::Instruction &instruction);
  void processCallResult(llvm::CallBase &call);
  void markValue(llvm::Value *value);
  void markParam(llvm::Function *function, unsigned index);
  void markReturn(llvm::Function *function, unsigned index);
  void markReturnField(llvm::Value *value, unsigned index);
  // 顶层字段敏感：把 aggregate 的第 index 个顶层字段沿
  // insertvalue/phi/select/call 传播；不把整个 aggregate 标 useful。
  void markAggregateField(llvm::Value *value, unsigned index);
  void markAllInsertedValues(llvm::Value *value);
  void markAggregateStores(llvm::AllocaInst &alloca,
                           const std::optional<AllocaByteRange> &loadRange);
  bool isExternal(const llvm::Function &function) const;

  llvm::Module &Module;
  const NativeInterfacePruningOptions &Options;
  bool TraceEnabled = false;
  TraceNode CurrentOrigin;
  const char *CurrentEdgeReason = "";
  std::vector<std::string> TraceSinks;
  std::map<TraceNode, TraceEdge> TraceParents;
  std::map<llvm::Function *, bool> External;
  std::map<llvm::Function *, unsigned> ReturnFields;
  // 外部可见定义只有 ABI 输出槽可观察；发明字段不是外部 sink。
  std::set<std::string> AbiOutputs;
  std::map<llvm::Function *, std::set<unsigned>> FixedReturnSinks;
  std::map<llvm::Function *, std::vector<llvm::CallBase *>> CallSites;
  std::map<llvm::Function *, std::set<unsigned>> UsefulParams;
  std::map<llvm::Function *, std::set<unsigned>> UsefulReturns;
  llvm::DenseSet<llvm::Value *> UsefulValues;
  std::set<llvm::Function *> UnusedVarArgFunctions;
  std::deque<llvm::Value *> Worklist;
};

void Justifier::build() {
  RegisterUnitMap units = collectRegisterUnits(Module);
  AbiFacts abi = collectAbiFacts(Module, units);
  for (const AbiFacts::RegisterSlot &slot : abi.IntegerOutputsInOrder) {
    AbiOutputs.insert(slot.UnitName);
  }
  for (const AbiFacts::RegisterSlot &slot : abi.FloatOutputsInOrder) {
    AbiOutputs.insert(slot.UnitName);
  }
  for (llvm::Function &function : Module) {
    if (function.isDeclaration()) {
      continue;
    }
    bool external = isInterfacePruningExternallyVisible(function);
    const bool pinned =
        Options.PinnedFunctions != nullptr &&
        Options.PinnedFunctions->count(function.getName().str()) != 0;
    if (!external && pinned) {
      external = true;
    }
    External[&function] = external;
    ReturnFields[&function] = returnFieldCount(function);
    if (!external && !hasExternalAbiConvention(function) &&
        function.isVarArg() &&
        classifyVarArgFunction(function).Kind ==
            VarArgConsumptionKind::Unused) {
      UnusedVarArgFunctions.insert(&function);
    }
    if (!pinned && (function.hasAddressTaken() ||
                    function.getMetadata("notdec.register.thunk") != nullptr)) {
      // 地址被取：间接 call 的 callee 解析不出来，字段无法传播，保守整块当
      // sink（initializeSinkSet 的 fallback 会 mark 所有字段）。
      continue;
    }
    if (!function.hasLocalLinkage() || hasExternalAbiConvention(function) ||
        pinned) {
      std::set<unsigned> sinks;
      llvm::MDNode *metadata = function.getMetadata("notdec.register.returns");
      const unsigned fields = returnFieldCount(function);
      if (metadata == nullptr || AbiOutputs.empty()) {
        // 没有接口 metadata 时退回保守：所有字段都可能是 ABI 输出。
        for (unsigned index = 0; index < fields; ++index) {
          sinks.insert(index);
        }
      } else {
        for (const llvm::MDOperand &operand : metadata->operands()) {
          auto *entry = llvm::dyn_cast<llvm::MDNode>(operand.get());
          if (entry == nullptr || entry->getNumOperands() < 5) {
            continue;
          }
          auto index = mdUInt(entry, 0);
          auto *unitName = llvm::dyn_cast<llvm::MDString>(entry->getOperand(2));
          if (!index || unitName == nullptr) {
            continue;
          }
          if (AbiOutputs.count(unitName->getString().str()) != 0) {
            sinks.insert(static_cast<unsigned>(*index));
          }
        }
      }
      FixedReturnSinks[&function] = std::move(sinks);
    }
  }
  for (llvm::Function &function : Module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::BasicBlock &block : function) {
      for (llvm::Instruction &instruction : block) {
        auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
        if (call == nullptr) {
          continue;
        }
        llvm::Function *callee = call->getCalledFunction();
        if (callee != nullptr && !callee->isDeclaration() &&
            External.count(callee) != 0) {
          CallSites[callee].push_back(call);
        }
      }
    }
  }
}

bool Justifier::isExternal(const llvm::Function &function) const {
  auto it = External.find(const_cast<llvm::Function *>(&function));
  return it != External.end() && it->second;
}

void Justifier::markValue(llvm::Value *value) {
  if (value == nullptr || llvm::isa<llvm::Constant>(value) ||
      llvm::isa<llvm::GlobalValue>(value) ||
      llvm::isa<llvm::BasicBlock>(value) ||
      llvm::isa<llvm::MetadataAsValue>(value)) {
    return;
  }
  if (!UsefulValues.insert(value).second) {
    return;
  }
  recordTraceEdge(TraceNode::value(value));
  Worklist.push_back(value);
}

void Justifier::markParam(llvm::Function *function, unsigned index) {
  if (function == nullptr || function->isDeclaration() ||
      index >= function->arg_size()) {
    return;
  }
  if (!UsefulParams[function].insert(index).second) {
    return;
  }
  TraceNode paramNode = TraceNode::param(function, index);
  recordTraceEdge(paramNode);
  ScopedOrigin scope(*this, paramNode, "param");
  markValue(function->getArg(index));
  auto it = CallSites.find(function);
  if (it == CallSites.end()) {
    return;
  }
  ScopedOrigin argScope(*this, paramNode, "call_arg");
  for (llvm::CallBase *call : it->second) {
    if (index < call->arg_size()) {
      markValue(call->getArgOperand(index));
    }
  }
}

void Justifier::markReturn(llvm::Function *function, unsigned index) {
  if (function == nullptr || function->isDeclaration() ||
      index >= returnFieldCount(*function)) {
    return;
  }
  if (!UsefulReturns[function].insert(index).second) {
    return;
  }
  TraceNode retNode = TraceNode::ret(function, index);
  recordTraceEdge(retNode);
  ScopedOrigin scope(*this, retNode, "ret_field");
  for (llvm::BasicBlock &block : *function) {
    auto *ret = llvm::dyn_cast<llvm::ReturnInst>(block.getTerminator());
    if (ret == nullptr || ret->getReturnValue() == nullptr) {
      continue;
    }
    markReturnField(ret->getReturnValue(), index);
  }
}

void Justifier::markReturnField(llvm::Value *value, unsigned index) {
  llvm::SmallVector<llvm::Value *, 8> worklist{value};
  llvm::SmallPtrSet<llvm::Value *, 16> seen;
  while (!worklist.empty()) {
    llvm::Value *current = worklist.pop_back_val();
    if (current == nullptr || !seen.insert(current).second) {
      continue;
    }
    if (llvm::isa<llvm::UndefValue>(current) ||
        llvm::isa<llvm::Constant>(current)) {
      continue;
    }
    if (auto *insert = llvm::dyn_cast<llvm::InsertValueInst>(current)) {
      llvm::ArrayRef<unsigned> indices = insert->getIndices();
      if (!indices.empty() && indices.front() == index) {
        markValue(insert->getInsertedValueOperand());
      } else {
        worklist.push_back(insert->getAggregateOperand());
      }
      continue;
    }
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(current)) {
      for (llvm::Value *incoming : phi->incoming_values()) {
        worklist.push_back(incoming);
      }
      continue;
    }
    if (auto *select = llvm::dyn_cast<llvm::SelectInst>(current)) {
      markValue(select->getCondition());
      worklist.push_back(select->getTrueValue());
      worklist.push_back(select->getFalseValue());
      continue;
    }
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(current)) {
      llvm::Function *callee = call->getCalledFunction();
      if (callee != nullptr && !callee->isDeclaration() &&
          !isNotDecRegisterHelperCall(*call)) {
        markReturn(callee, index);
      } else {
        markValue(current);
      }
      continue;
    }
    markValue(current);
  }
}

void Justifier::markAggregateField(llvm::Value *value, unsigned index) {
  llvm::SmallVector<llvm::Value *, 8> worklist{value};
  llvm::SmallPtrSet<llvm::Value *, 16> seen;
  while (!worklist.empty()) {
    llvm::Value *current = worklist.pop_back_val();
    if (current == nullptr || !seen.insert(current).second) {
      continue;
    }
    if (llvm::isa<llvm::UndefValue>(current) ||
        llvm::isa<llvm::Constant>(current)) {
      continue;
    }
    if (auto *insert = llvm::dyn_cast<llvm::InsertValueInst>(current)) {
      llvm::ArrayRef<unsigned> indices = insert->getIndices();
      if (!indices.empty() && indices.front() == index) {
        markValue(insert->getInsertedValueOperand());
      } else {
        worklist.push_back(insert->getAggregateOperand());
      }
      continue;
    }
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(current)) {
      for (llvm::Value *incoming : phi->incoming_values()) {
        worklist.push_back(incoming);
      }
      continue;
    }
    if (auto *select = llvm::dyn_cast<llvm::SelectInst>(current)) {
      markValue(select->getCondition());
      worklist.push_back(select->getTrueValue());
      worklist.push_back(select->getFalseValue());
      continue;
    }
    if (auto *extract = llvm::dyn_cast<llvm::ExtractValueInst>(current)) {
      llvm::ArrayRef<unsigned> indices = extract->getIndices();
      if (indices.size() == 1 && indices.front() == index) {
        worklist.push_back(extract->getAggregateOperand());
      } else {
        markValue(current);
      }
      continue;
    }
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(current)) {
      llvm::Function *callee = call->getCalledFunction();
      if (callee != nullptr && !callee->isDeclaration() &&
          !isNotDecRegisterHelperCall(*call)) {
        markReturn(callee, index);
      } else {
        markValue(current);
      }
      continue;
    }
    // load/argument/其它不透明 aggregate：保守整块。
    markValue(current);
  }
}

void Justifier::markAllInsertedValues(llvm::Value *value) {
  llvm::SmallVector<llvm::Value *, 8> worklist{value};
  llvm::SmallPtrSet<llvm::Value *, 16> seen;
  while (!worklist.empty()) {
    llvm::Value *current = worklist.pop_back_val();
    if (current == nullptr || !seen.insert(current).second) {
      continue;
    }
    if (auto *insert = llvm::dyn_cast<llvm::InsertValueInst>(current)) {
      markValue(insert->getInsertedValueOperand());
      worklist.push_back(insert->getAggregateOperand());
      continue;
    }
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(current)) {
      for (llvm::Value *incoming : phi->incoming_values()) {
        worklist.push_back(incoming);
      }
      continue;
    }
    if (auto *select = llvm::dyn_cast<llvm::SelectInst>(current)) {
      markValue(select->getCondition());
      worklist.push_back(select->getTrueValue());
      worklist.push_back(select->getFalseValue());
      continue;
    }
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(current)) {
      llvm::Function *callee = call->getCalledFunction();
      if (callee != nullptr && !callee->isDeclaration() &&
          !isNotDecRegisterHelperCall(*call)) {
        for (unsigned index = 0; index < returnFieldCount(*callee); ++index) {
          markReturn(callee, index);
        }
      }
      continue;
    }
  }
}

void Justifier::markAggregateStores(
    llvm::AllocaInst &alloca,
    const std::optional<AllocaByteRange> &loadRange) {
  // 通过派生指针（GEP/bitcast/addrspacecast）找 store：按常量偏移区间过滤，
  // 避免同一帧 alloca 上互不重叠的栈槽互相点亮；非常量偏移保守全标。
  const llvm::DataLayout &dataLayout = Module.getDataLayout();
  llvm::SmallVector<const llvm::Value *, 8> worklist{&alloca};
  llvm::SmallPtrSet<const llvm::Value *, 16> seen;
  while (!worklist.empty()) {
    const llvm::Value *value = worklist.pop_back_val();
    if (!seen.insert(value).second) {
      continue;
    }
    for (const llvm::User *user : value->users()) {
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(user)) {
        if (llvm::getUnderlyingObject(store->getPointerOperand()) == &alloca) {
          std::optional<AllocaByteRange> storeRange =
              constantAllocaAccessRange(dataLayout, store->getPointerOperand(),
                                        store->getValueOperand()->getType(),
                                        alloca);
          if (allocaRangesOverlap(loadRange, storeRange)) {
            auto *mutableStore = const_cast<llvm::StoreInst *>(store);
            // 把命中的本地 store 本身也记进 UsefulValues，供 materializer
            // 直接复用偏移敏感判定，避免两边口径不一致。
            UsefulValues.insert(mutableStore);
            recordTraceEdge(TraceNode::value(mutableStore));
            ScopedOrigin storeScope(*this, TraceNode::value(mutableStore),
                                    "alloca_store");
            markValue(mutableStore->getValueOperand());
            markValue(mutableStore->getPointerOperand());
          }
        }
        continue;
      }
      if (llvm::isa<llvm::GetElementPtrInst>(user) ||
          llvm::isa<llvm::BitCastInst>(user) ||
          llvm::isa<llvm::AddrSpaceCastInst>(user)) {
        worklist.push_back(user);
      }
    }
  }
}

void Justifier::processValue(llvm::Value *value) {
  ScopedOrigin scope(*this, TraceNode::value(value), "use");
  if (auto *argument = llvm::dyn_cast<llvm::Argument>(value)) {
    markParam(argument->getParent(), argument->getArgNo());
    return;
  }
  if (auto *instruction = llvm::dyn_cast<llvm::Instruction>(value)) {
    processInstruction(*instruction);
  }
}

void Justifier::processCallResult(llvm::CallBase &call) {
  if (call.getType()->isVoidTy()) {
    return;
  }
  llvm::Function *callee = call.getCalledFunction();
  if (callee != nullptr && isNotDecRegisterHelperCall(call)) {
    llvm::StringRef name = callee->getName();
    if (name.starts_with("notdec.partial_read.") ||
        isNotDecValueHelper(name)) {
      return;
    }
    for (unsigned index = 0; index < call.arg_size(); ++index) {
      markValue(call.getArgOperand(index));
    }
    return;
  }
  if (callee == nullptr || callee->isDeclaration() || isExternal(*callee)) {
    for (unsigned index = 0; index < call.arg_size(); ++index) {
      markValue(call.getArgOperand(index));
    }
    return;
  }
  // 内部 callee 的整个返回值被使用：所有返回字段都有用。
  for (unsigned index = 0; index < returnFieldCount(*callee); ++index) {
    markReturn(callee, index);
  }
}

void Justifier::processInstruction(llvm::Instruction &instruction) {
  if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
    markValue(load->getPointerOperand());
    const llvm::Value *underlying =
        llvm::getUnderlyingObject(load->getPointerOperand());
    if (auto *alloca = llvm::dyn_cast_or_null<llvm::AllocaInst>(
            const_cast<llvm::Value *>(underlying))) {
      if (alloca->getFunction() == load->getFunction()) {
        std::optional<AllocaByteRange> loadRange = constantAllocaAccessRange(
            Module.getDataLayout(), load->getPointerOperand(), load->getType(),
            *alloca);
        ScopedOrigin loadScope(*this, TraceNode::value(load), "alloca_load");
        markAggregateStores(*alloca, loadRange);
      }
    }
    return;
  }
  if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
    markValue(store->getValueOperand());
    markValue(store->getPointerOperand());
    return;
  }
  if (auto *phi = llvm::dyn_cast<llvm::PHINode>(&instruction)) {
    for (llvm::Value *incoming : phi->incoming_values()) {
      markValue(incoming);
    }
    return;
  }
  if (auto *select = llvm::dyn_cast<llvm::SelectInst>(&instruction)) {
    markValue(select->getCondition());
    markValue(select->getTrueValue());
    markValue(select->getFalseValue());
    return;
  }
  if (auto *extract = llvm::dyn_cast<llvm::ExtractValueInst>(&instruction)) {
    llvm::Value *aggregate = extract->getAggregateOperand();
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(aggregate)) {
      llvm::Function *callee = call->getCalledFunction();
      if (callee != nullptr && !callee->isDeclaration() &&
          !isNotDecRegisterHelperCall(*call) && !isExternal(*callee)) {
        if (extract->getNumIndices() == 1) {
          markReturn(callee, extract->getIndices().front());
        } else {
          for (unsigned index = 0; index < returnFieldCount(*callee);
               ++index) {
            markReturn(callee, index);
          }
        }
        return;
      }
    }
    // 顶层字段敏感：phi/select/insertvalue 只传播被 extract 的那个顶层字段，
    // 不再把整个 aggregate 标 useful（否则一个 R8 读会点亮 11 个字段）。
    if (extract->getNumIndices() == 1) {
      markAggregateField(aggregate, extract->getIndices().front());
    } else {
      markValue(aggregate);
    }
    return;
  }
  if (auto *insert = llvm::dyn_cast<llvm::InsertValueInst>(&instruction)) {
    bool isContainer = true;
    for (llvm::User *user : insert->users()) {
      if (!llvm::isa<llvm::InsertValueInst>(user) &&
          !llvm::isa<llvm::ReturnInst>(user)) {
        isContainer = false;
        break;
      }
    }
    if (isContainer) {
      return;
    }
    markAllInsertedValues(insert);
    return;
  }
  if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(&instruction)) {
    markValue(gep->getPointerOperand());
    for (llvm::Value *index : gep->indices()) {
      markValue(index);
    }
    return;
  }
  if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
    processCallResult(*call);
    return;
  }
  if (llvm::isa<llvm::AllocaInst>(&instruction)) {
    return;
  }
  for (llvm::Value *operand : instruction.operands()) {
    markValue(operand);
  }
}

void Justifier::initializeSinkSet() {
  for (llvm::Function &function : Module) {
    if (function.isDeclaration() || !isExternal(function)) {
      continue;
    }
    auto fixedIt = FixedReturnSinks.find(&function);
    if (fixedIt != FixedReturnSinks.end()) {
      for (unsigned index : fixedIt->second) {
        ScopedOrigin scope(
            *this,
            makeSinkNode("abi_return:" + function.getName().str() + "[" +
                         std::to_string(index) + "]"),
            "sink");
        markReturn(&function, index);
      }
      continue;
    }
    for (unsigned index = 0; index < returnFieldCount(function); ++index) {
      ScopedOrigin scope(
          *this,
          makeSinkNode("external_return:" + function.getName().str() + "[" +
                       std::to_string(index) + "]"),
          "sink");
      markReturn(&function, index);
    }
  }
  for (llvm::Function &function : Module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::BasicBlock &block : function) {
      for (llvm::Instruction &instruction : block) {
        if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
          if (storeIsObservableSink(*store)) {
            ScopedOrigin scope(
                *this, makeSinkNode("store:" + function.getName().str()),
                "sink");
            markValue(store->getValueOperand());
            markValue(store->getPointerOperand());
          }
          continue;
        }
        if (auto *branch = llvm::dyn_cast<llvm::BranchInst>(&instruction)) {
          if (branch->isConditional()) {
            ScopedOrigin scope(
                *this, makeSinkNode("branch:" + function.getName().str()),
                "sink");
            markValue(branch->getCondition());
          }
          continue;
        }
        if (auto *switchInst =
                llvm::dyn_cast<llvm::SwitchInst>(&instruction)) {
          ScopedOrigin scope(
              *this, makeSinkNode("switch:" + function.getName().str()),
              "sink");
          markValue(switchInst->getCondition());
          continue;
        }
        if (auto *resume = llvm::dyn_cast<llvm::ResumeInst>(&instruction)) {
          ScopedOrigin scope(
              *this, makeSinkNode("resume:" + function.getName().str()),
              "sink");
          markValue(resume->getValue());
          continue;
        }
        if (auto *indirectbr =
                llvm::dyn_cast<llvm::IndirectBrInst>(&instruction)) {
          ScopedOrigin scope(
              *this, makeSinkNode("indirectbr:" + function.getName().str()),
              "sink");
          markValue(indirectbr->getAddress());
          continue;
        }
        if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
          // 非 volatile/atomic 的 load 只在结果被需要时处理指针；带副作用
          // 的 load 本身是观察点（若读本地 alloca，对应槽的 store 也要保留）。
          if (load->isVolatile() || load->isAtomic()) {
            ScopedOrigin scope(
                *this, makeSinkNode("volatile_load:" + function.getName().str()),
                "sink");
            markValue(load);
          }
          continue;
        }
        if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
          llvm::Function *callee = call->getCalledFunction();
          if (callee != nullptr && !callee->isDeclaration() &&
              callee->isVarArg() &&
              !isNotDecRegisterHelperCall(*call) &&
              UnusedVarArgFunctions.count(callee) == 0) {
            // 内部 vararg callee 的尾参没有命名形参，消费是动态的；按 ABI 边界
            // 当根处理（函数体重建时也要原样保留这些尾参）。
            ScopedOrigin scope(
                *this,
                makeSinkNode("vararg_tail:" + function.getName().str() + "->" +
                             callee->getName().str()),
                "sink");
            for (unsigned index = callee->arg_size();
                 index < call->arg_size(); ++index) {
              markValue(call->getArgOperand(index));
            }
          }
          // 内部 vararg callee 的**固定**形参同样一个都不会被裁（vararg 形参表
          // 是 ABI 的一部分，裁了调用点就没法按原型传参），而调用点重建时是按
          // callee 的 kept params 原样取实参的。所以这些实参也是根：否则会出现
          // "callee 形参保留、caller 实参被裁"的不一致，materializer 直接报
          // dropped argument。
          if (callee != nullptr && !callee->isDeclaration() &&
              callee->isVarArg() && !isNotDecRegisterHelperCall(*call) &&
              External.count(callee) != 0 &&
              UnusedVarArgFunctions.count(callee) == 0) {
            ScopedOrigin scope(
                *this,
                makeSinkNode("vararg_fixed:" + function.getName().str() + "->" +
                             callee->getName().str()),
                "sink");
            for (unsigned index = 0; index < callee->arg_size(); ++index) {
              if (index < call->arg_size()) {
                markValue(call->getArgOperand(index));
              }
            }
          }
          if (llvm::isa<llvm::CallBrInst>(call)) {
            // callbr（inline asm 等）：callee 语义不可分析，所有实参都当根。
            ScopedOrigin scope(
                *this, makeSinkNode("callbr:" + function.getName().str()),
                "sink");
            for (unsigned index = 0; index < call->arg_size(); ++index) {
              markValue(call->getArgOperand(index));
            }
            markValue(call->getCalledOperand());
            continue;
          }
          if (callee != nullptr &&
              isNativeSysRegWriteIntrinsicName(callee->getName())) {
            // sysreg.write 属于 notdec 寄存器 helper，不走外部调用 sink 分支；
            // 显式把它的所有非 metadata 实参列为接口裁剪的根，避免启用
            // interface-pruning 时把喂给写寄存器的形参裁掉。
            ScopedOrigin scope(
                *this,
                makeSinkNode("sysreg_write:" + function.getName().str() +
                             "->" + callee->getName().str()),
                "sink");
            for (unsigned index = 0; index < call->arg_size(); ++index) {
              llvm::Value *argument = call->getArgOperand(index);
              if (argument == nullptr ||
                  argument->getType()->isMetadataTy()) {
                continue;
              }
              markValue(argument);
            }
            continue;
          }
          if (isExternalCall(*call, External)) {
            std::string sinkLabel =
                call->isIndirectCall()
                    ? ("indirect_call:" + function.getName().str())
                    : ("external_call:" + function.getName().str() + "->" +
                       (callee != nullptr ? callee->getName().str() : "<null>"));
            ScopedOrigin scope(*this, makeSinkNode(std::move(sinkLabel)),
                               "sink");
            for (unsigned index = 0; index < call->arg_size(); ++index) {
              markValue(call->getArgOperand(index));
            }
            if (call->isIndirectCall()) {
              markValue(call->getCalledOperand());
            }
            continue;
          }
          auto *intrinsic = llvm::dyn_cast<llvm::IntrinsicInst>(call);
          if (intrinsic != nullptr && intrinsic->mayWriteToMemory()) {
            ScopedOrigin scope(
                *this,
                makeSinkNode("mem_intrinsic:" + function.getName().str() +
                             "->" + intrinsic->getCalledFunction()->getName().str()),
                "sink");
            for (unsigned index = 0; index < call->arg_size(); ++index) {
              markValue(call->getArgOperand(index));
            }
          }
        }
      }
    }
  }
}

void Justifier::drainWorklist() {
  while (!Worklist.empty()) {
    llvm::Value *value = Worklist.front();
    Worklist.pop_front();
    processValue(value);
  }
}

NativeInterfacePruningResult Justifier::run() {
  NativeInterfacePruningResult result;
  initializeSinkSet();
  drainWorklist();

  uint64_t usefulInstructionValues = 0;
  for (llvm::Function &function : Module) {
    if (function.isDeclaration()) {
      continue;
    }
    ++result.Summary.Functions;
    result.Summary.Params += function.arg_size();
    result.Summary.ReturnFields += returnFieldCount(function);
    for (llvm::Instruction &instruction : llvm::instructions(function)) {
      if (!instruction.getType()->isVoidTy()) {
        ++result.Summary.Values;
      }
      if (UsefulValues.count(&instruction) != 0) {
        ++usefulInstructionValues;
      }
      if (isBareRegisterRead(instruction)) {
        ++result.Summary.RegisterReads;
        const bool useful = UsefulValues.count(&instruction) != 0;
        if (useful) {
          ++result.Summary.UsefulRegisterReads;
        } else {
          ++result.Summary.DeadRegisterReads;
        }
        std::vector<std::string> &examples =
            useful ? result.UsefulRegisterReadExamples
                   : result.DeadRegisterReadExamples;
        if (examples.size() < 5) {
          std::string text;
          llvm::raw_string_ostream stream(text);
          instruction.print(stream);
          stream.flush();
          examples.push_back(function.getName().str() + ": " + text);
        }
      }
    }
  }
  for (llvm::Function *fn : UnusedVarArgFunctions) {
    result.PrunedVarArgTails.insert(fn->getName().str());
  }
  result.Summary.UsefulValues = usefulInstructionValues;

  std::vector<std::tuple<uint64_t, std::string, uint64_t, uint64_t, uint64_t>>
      examples;
  for (llvm::Function &function : Module) {
    if (function.isDeclaration()) {
      continue;
    }
    const std::string name = function.getName().str();
    const bool pinned =
        isExternal(function) || hasExternalAbiConvention(function) ||
        (Options.PinnedFunctions != nullptr &&
         Options.PinnedFunctions->count(name) != 0);
    std::vector<unsigned> unusedParams;
    std::vector<unsigned> droppedReturns;
    if (!pinned) {
      auto paramsIt = UsefulParams.find(&function);
      const bool varArg = function.isVarArg();
      for (unsigned index = 0; index < function.arg_size(); ++index) {
        const bool useful = paramsIt != UsefulParams.end() &&
                            paramsIt->second.count(index) != 0;
        if (!useful && !varArg) {
          unusedParams.push_back(index);
        }
      }
      auto returnsIt = UsefulReturns.find(&function);
      for (unsigned index = 0; index < returnFieldCount(function); ++index) {
        const bool useful = returnsIt != UsefulReturns.end() &&
                            returnsIt->second.count(index) != 0;
        if (!useful) {
          droppedReturns.push_back(index);
        }
      }
    }
    result.Summary.UsefulParams +=
        UsefulParams.count(&function) == 0
            ? 0
            : static_cast<uint64_t>(UsefulParams[&function].size());
    result.Summary.UsefulReturnFields +=
        UsefulReturns.count(&function) == 0
            ? 0
            : static_cast<uint64_t>(UsefulReturns[&function].size());
    result.Summary.UnusedParams += unusedParams.size();
    result.Summary.DroppedReturnFields += droppedReturns.size();
    std::vector<unsigned> keptParams;
    for (unsigned index = 0; index < function.arg_size(); ++index) {
      if (std::find(unusedParams.begin(), unusedParams.end(), index) ==
          unusedParams.end()) {
        keptParams.push_back(index);
      }
    }
    std::vector<unsigned> keptReturns;
    for (unsigned index = 0; index < returnFieldCount(function); ++index) {
      if (std::find(droppedReturns.begin(), droppedReturns.end(), index) ==
          droppedReturns.end()) {
        keptReturns.push_back(index);
      }
    }
    result.KeptParams[name] = std::move(keptParams);
    result.KeptReturns[name] = std::move(keptReturns);
    if (!unusedParams.empty()) {
      result.UnusedParams[name] = std::move(unusedParams);
    }
    if (!droppedReturns.empty()) {
      result.DroppedReturns[name] = std::move(droppedReturns);
    }
    const uint64_t weight =
        (result.UnusedParams.count(name) == 0
             ? 0
             : result.UnusedParams[name].size()) +
        (result.DroppedReturns.count(name) == 0
             ? 0
             : result.DroppedReturns[name].size());
    if (weight != 0) {
      examples.emplace_back(weight, name,
                            result.UnusedParams.count(name) == 0
                                ? 0
                                : result.UnusedParams[name].size(),
                            result.DroppedReturns.count(name) == 0
                                ? 0
                                : result.DroppedReturns[name].size(),
                            function.arg_size());
    }
  }
  std::sort(examples.begin(), examples.end(),
            [](const auto &lhs, const auto &rhs) {
              if (std::get<0>(lhs) != std::get<0>(rhs)) {
                return std::get<0>(lhs) > std::get<0>(rhs);
              }
              return std::get<1>(lhs) < std::get<1>(rhs);
            });
  const size_t exampleLimit = std::min<size_t>(examples.size(), 8);
  for (size_t index = 0; index < exampleLimit; ++index) {
    const auto &[weight, name, droppedParams, droppedReturns, params] =
        examples[index];
    (void)weight;
    result.Examples.push_back(
        name + "(params=" + std::to_string(params) +
        ",unused_params=" + std::to_string(droppedParams) +
        ",dropped_returns=" + std::to_string(droppedReturns) + ")");
  }
  if (const char *trace = ::getenv("NOTDEC_JUSTIFY_TRACE")) {
    llvm::SmallVector<llvm::StringRef, 8> names;
    llvm::StringRef(trace).split(names, ',');
    for (llvm::StringRef name : names) {
      if (name.empty()) {
        continue;
      }
      auto functionIt = std::find_if(
          Module.begin(), Module.end(), [&](const llvm::Function &function) {
            return function.getName() == name;
          });
      if (functionIt == Module.end()) {
        result.Examples.push_back("trace " + name.str() + ": <missing>");
        continue;
      }
      llvm::Function &function = *functionIt;
      std::string info = "trace " + name.str() +
                         " external=" +
                         (isExternal(function) ? "true" : "false") +
                         " return_fields=" +
                         std::to_string(returnFieldCount(function)) +
                         " useful_returns=" +
                         std::to_string(UsefulReturns[&function].size()) +
                         " dropped_returns=" +
                         std::to_string(result.DroppedReturns.count(
                                            name.str())
                                            ? result.DroppedReturns[name.str()]
                                                  .size()
                                            : 0) +
                         " params=" + std::to_string(function.arg_size()) +
                         " useful_params=" +
                         std::to_string(UsefulParams[&function].size()) +
                         " unused_params=" +
                         std::to_string(result.UnusedParams.count(name.str())
                                            ? result.UnusedParams[name.str()]
                                                  .size()
                                            : 0);
      result.Examples.push_back(std::move(info));
      if (TraceEnabled) {
        llvm::errs() << "[justify-trace] " << function.getName()
                     << " external=" << (isExternal(function) ? "true" : "false")
                     << " return_fields=" << returnFieldCount(function)
                     << " params=" << function.arg_size() << "\n";
        for (unsigned idx : UsefulReturns[&function]) {
          llvm::errs() << "  anchor "
                       << formatAnchorPath(TraceNode::ret(&function, idx))
                       << "\n";
        }
        for (unsigned idx : UsefulParams[&function]) {
          llvm::errs() << "  anchor "
                       << formatAnchorPath(TraceNode::param(&function, idx))
                       << "\n";
        }
        unsigned regReadsShown = 0;
        for (llvm::Instruction &inst : llvm::instructions(function)) {
          if (!isBareRegisterRead(inst) || UsefulValues.count(&inst) == 0) {
            continue;
          }
          if (regReadsShown >= 8) {
            llvm::errs() << "  ... (more useful register reads omitted)\n";
            break;
          }
          llvm::errs() << "  reg_read "
                       << formatAnchorPath(TraceNode::value(&inst)) << "\n";
          ++regReadsShown;
        }
      }
    }
  }
  for (llvm::Value *value : UsefulValues) {
    result.UsefulValues.insert(value);
  }
  return result;
}

} // namespace

NativeInterfacePruningResult analyzeNativeInterface(
    llvm::Module &module,
    const NativeInterfacePruningOptions &options) {
  Justifier justifier(module, options);
  return justifier.run();
}




namespace {

struct MaterializeFunction {
  llvm::Function *Old = nullptr;
  llvm::Function *New = nullptr;
  std::vector<unsigned> KeptParams;
  std::vector<unsigned> KeptReturns;
};

class FunctionMaterializer {
public:
  FunctionMaterializer(
      llvm::Module &module, const NativeInterfacePruningResult &result,
      MaterializeFunction &info,
      const std::map<llvm::Function *, llvm::Function *> &newFunctions,
      const std::map<llvm::Function *, std::vector<unsigned>> &keptParamsOf,
      const std::map<llvm::Function *, std::vector<unsigned>> &keptReturnsOf,
      const std::set<llvm::Function *> &prunedVarArgTailsOf)
      : Module(module), Result(result), Info(info), NewFunctions(newFunctions),
        KeptParamsOf(keptParamsOf), KeptReturnsOf(keptReturnsOf),
        PrunedVarArgTailsOf(prunedVarArgTailsOf) {}

  void run();

private:
  llvm::Module &Module;
  const NativeInterfacePruningResult &Result;
  MaterializeFunction &Info;
  const std::map<llvm::Function *, llvm::Function *> &NewFunctions;
  const std::map<llvm::Function *, std::vector<unsigned>> &KeptParamsOf;
  const std::map<llvm::Function *, std::vector<unsigned>> &KeptReturnsOf;
  const std::set<llvm::Function *> &PrunedVarArgTailsOf;
  std::map<const llvm::BasicBlock *, llvm::BasicBlock *> Blocks;
  llvm::ValueToValueMapTy VMap;
  std::map<const llvm::Instruction *, unsigned> OldOrder;
  std::map<const llvm::BasicBlock *, std::map<unsigned, llvm::Instruction *>>
      BlockClones;
  std::map<std::pair<const llvm::Value *, unsigned>, llvm::Value *>
      FieldValues;

  bool shouldClone(const llvm::Instruction &instruction) const;
  llvm::Value *materializeValue(llvm::Value *value, const llvm::BasicBlock *currentOld,
                      llvm::Instruction *insertBefore);
  llvm::Value *materializeField(llvm::Value *value, unsigned field,
                           llvm::BasicBlock *insertBlock,
                           llvm::Instruction *insertBefore);
  llvm::Instruction *clonePlain(llvm::Instruction &instruction,
                                llvm::Instruction *insertBefore);
  llvm::CallBase *cloneCall(llvm::CallBase &call,
                            llvm::Instruction *insertBefore);
  llvm::Value *cloneExtract(llvm::ExtractValueInst &extract,
                            llvm::Instruction *insertBefore);
  llvm::PHINode *clonePhi(llvm::PHINode &phi);
  void cloneTerminator(llvm::Instruction &terminator,
                       const llvm::BasicBlock &oldBlock);
  void materializeMissingOperands();
  void remapClonedOperands();
  void remapInstructionMetadata();
  llvm::Function *mapCallee(llvm::Function *oldCallee) const;
  llvm::Value *insertValue(llvm::Value *created, llvm::BasicBlock *block,
                           llvm::Instruction *insertBefore);
  void insertCloned(llvm::Instruction *clone, const llvm::Instruction &oldInst,
                    llvm::BasicBlock *block,
                    llvm::Instruction *insertBefore);
};

llvm::Value *FunctionMaterializer::insertValue(llvm::Value *created,
                                               llvm::BasicBlock *block,
                                               llvm::Instruction *insertBefore) {
  auto *instruction = llvm::cast<llvm::Instruction>(created);
  // insertBefore 可能属于另一块（逐字段填充 phi 入边时会带着前驱的终结符往
  // 下传）。跨块时按 block 自己的位置收尾，否则会把指令插进错误的块，
  // 造成"Instruction does not dominate all uses"。
  if (insertBefore != nullptr && insertBefore->getParent() != block) {
    insertBefore = nullptr;
  }
  if (insertBefore != nullptr) {
    instruction->insertBefore(insertBefore);
  } else if (llvm::Instruction *terminator = block->getTerminator()) {
    instruction->insertBefore(terminator);
  } else {
    instruction->insertInto(block, block->end());
  }
  return created;
}

void FunctionMaterializer::insertCloned(
    llvm::Instruction *clone, const llvm::Instruction &oldInst,
    llvm::BasicBlock *block, llvm::Instruction *insertBefore) {
  // 克隆一律按"旧指令在旧块里的相对顺序"落位。不能用 insertBefore：
  // 逐字段填充 phi 入边 / ret 时会带着插入点做 DFS 式按需克隆，同一个块里的
  // 多条克隆会被依次塞到插入点前面，块内顺序变成 DFS 序（被依赖的定义可能
  // 排在用它之后），导致 "Instruction does not dominate all uses"。
  // 按旧顺序号落位既保持块内支配关系，也保证被拉进来的定义仍在本块原位。
  unsigned index = OldOrder.at(&oldInst);
  (void)insertBefore;
  auto &clones = BlockClones[block];
  auto next = clones.upper_bound(index);
  if (llvm::isa<llvm::PHINode>(clone)) {
    // PHI 必须永远排在基本块顶部（任何非 PHI 指令之前），防止 Pass B/C 里
    // insertValue 合成的非 PHI 指令把按需克隆的旧 PHI 顶到非 PHI 后面。
    if (next != clones.end() && llvm::isa<llvm::PHINode>(next->second)) {
      clone->insertBefore(next->second);
    } else if (llvm::Instruction *firstNonPhi = block->getFirstNonPHI()) {
      clone->insertBefore(firstNonPhi);
    } else {
      clone->insertInto(block, block->end());
    }
  } else if (next != clones.end()) {
    clone->insertBefore(next->second);
  } else if (llvm::Instruction *terminator = block->getTerminator()) {
    clone->insertBefore(terminator);
  } else {
    clone->insertInto(block, block->end());
  }
  BlockClones[block][index] = clone;
}

bool FunctionMaterializer::shouldClone(
    const llvm::Instruction &instruction) const {
  if (instruction.isTerminator()) {
    return false;
  }
  if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
    if (auto *callee = call->getCalledFunction()) {
      llvm::StringRef name = callee->getName();
      // 帧保护标记跟着帧一起活着：帧已经没有任何活使用者时，标记也该丢，
      // 否则 materializeMissingOperands 会按需把一个死掉的大 alloca 拉回来。
      if (name == "notdec.register.native_frame.keep") {
        return call->arg_size() != 0 &&
               Result.UsefulValues.count(call->getArgOperand(0)) != 0;
      }
      const bool deadHelper =
          name.starts_with("notdec.unknown.") ||
          name.starts_with("notdec.vararg_unknown") ||
          name.starts_with("notdec.register.summary_clobber") ||
          name.starts_with("notdec.partial_read.") ||
          name.starts_with("notdec.partial_write.") ||
          name.starts_with("notdec.reg.extract.") ||
          name.starts_with("notdec.reg.insert.") ||
          name.starts_with("notdec.register.summary_");
      if (deadHelper && Result.UsefulValues.count(call) == 0) {
        return false;
      }
    }
    return true;
  }
  if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
    if (storeIsObservableSink(*store)) {
      return true;
    }
    const llvm::Value *underlying =
        llvm::getUnderlyingObject(store->getPointerOperand());
    auto *alloca = llvm::dyn_cast_or_null<llvm::AllocaInst>(
        const_cast<llvm::Value *>(underlying));
    if (alloca == nullptr || alloca->getFunction() != store->getFunction()) {
      return true;
    }
    // 非逃逸本地栈槽的 store 是否需要保留，已由 Justifier 的偏移敏感
    // markAggregateStores 统一记录在 UsefulValues 中。
    return Result.UsefulValues.count(store) != 0;
  }
  if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
    return load->isVolatile() || load->isAtomic() ||
           Result.UsefulValues.count(&instruction) != 0;
  }
  if (llvm::isa<llvm::FenceInst>(instruction)) {
    return true;
  }
  if (llvm::isa<llvm::PHINode>(instruction) ||
      llvm::isa<llvm::SelectInst>(instruction)) {
    // 整块使用的 phi/select 由主循环克隆；只被 extract 的走 materializeField
    // 逐字段函数体重建（它们不在 UsefulValues 里）。
    return Result.UsefulValues.count(&instruction) != 0;
  }
  return Result.UsefulValues.count(&instruction) != 0;
}

llvm::Function *FunctionMaterializer::mapCallee(
    llvm::Function *oldCallee) const {
  if (oldCallee == nullptr) {
    return nullptr;
  }
  auto it = NewFunctions.find(oldCallee);
  return it == NewFunctions.end() ? oldCallee : it->second;
}

llvm::PHINode *FunctionMaterializer::clonePhi(llvm::PHINode &phi) {
  auto it = VMap.find(&phi);
  if (it != VMap.end()) {
    return llvm::cast<llvm::PHINode>(it->second);
  }
  llvm::BasicBlock *block = Blocks.at(phi.getParent());
  auto *newPhi = llvm::cast<llvm::PHINode>(phi.clone());
  insertCloned(newPhi, phi, block, block->getFirstNonPHI());
  VMap[&phi] = newPhi;
  return newPhi;
}

llvm::Value *FunctionMaterializer::cloneExtract(
    llvm::ExtractValueInst &extract, llvm::Instruction *insertBefore) {
  auto it = VMap.find(&extract);
  if (it != VMap.end()) {
    return it->second;
  }
  llvm::Value *aggregate = extract.getAggregateOperand();
  llvm::BasicBlock *insertBlock = Blocks.at(extract.getParent());
  if (llvm::isa<llvm::PHINode>(aggregate) ||
      llvm::isa<llvm::SelectInst>(aggregate) ||
      llvm::isa<llvm::InsertValueInst>(aggregate)) {
    unsigned oldIndex = extract.getNumIndices() == 1
                            ? extract.getIndices().front()
                            : 0;
    if (extract.getNumIndices() != 1) {
      llvm::report_fatal_error(
          "interface materialization: multi-index extract");
    }
    llvm::Value *field =
        materializeField(aggregate, oldIndex, insertBlock, insertBefore);
    VMap[&extract] = field;
    return field;
  }
  if (auto *call = llvm::dyn_cast<llvm::CallBase>(aggregate)) {
    llvm::Function *callee = call->getCalledFunction();
    if (callee != nullptr && !callee->isDeclaration() &&
        NewFunctions.count(callee) != 0 &&
        KeptReturnsOf.count(callee) != 0) {
      const auto &keptReturns = KeptReturnsOf.at(callee);
      unsigned oldIndex = extract.getNumIndices() == 1
                              ? extract.getIndices().front()
                              : 0;
      auto position =
          std::find(keptReturns.begin(), keptReturns.end(), oldIndex);
      if (position == keptReturns.end()) {
        llvm::errs() << "materialize: dropped field needed: fn="
                     << extract.getFunction()->getName()
                     << " callee=" << (callee ? callee->getName() : "<null>")
                     << " index=" << oldIndex << " kept=[";
        for (unsigned kept : keptReturns) {
          llvm::errs() << kept << ",";
        }
        llvm::errs() << "] call=" << *call << "\n";
        llvm::report_fatal_error(
            "interface materialization: needed dropped return field");
      }
      llvm::Value *newCall = materializeValue(call, extract.getParent(), insertBefore);
      if (keptReturns.size() == 1) {
        VMap[&extract] = newCall;
        return newCall;
      }
      auto *newExtract = llvm::ExtractValueInst::Create(
          newCall,
          {static_cast<unsigned>(
              std::distance(keptReturns.begin(), position))},
          extract.getName() + ".m");
      insertCloned(newExtract, extract, insertBlock, insertBefore);
      newExtract->copyMetadata(extract);
      newExtract->setDebugLoc(extract.getDebugLoc());
      VMap[&extract] = newExtract;
      return newExtract;
    }
  }
  llvm::Value *newAggregate =
      materializeValue(aggregate, extract.getParent(), insertBefore);
  auto *newExtract = llvm::ExtractValueInst::Create(
      newAggregate, extract.getIndices(), extract.getName() + ".m");
  insertCloned(newExtract, extract, insertBlock, insertBefore);
  newExtract->copyMetadata(extract);
  newExtract->setDebugLoc(extract.getDebugLoc());
  VMap[&extract] = newExtract;
  return newExtract;
}

llvm::CallBase *FunctionMaterializer::cloneCall(
    llvm::CallBase &call, llvm::Instruction *insertBefore) {
  auto it = VMap.find(&call);
  if (it != VMap.end()) {
    return llvm::cast<llvm::CallBase>(it->second);
  }
  llvm::Function *oldCallee = call.getCalledFunction();
  llvm::Function *newCallee = nullptr;
  llvm::SmallVector<llvm::Value *, 8> arguments;
  const bool internal =
      oldCallee != nullptr && !oldCallee->isDeclaration() &&
      NewFunctions.count(oldCallee) != 0;
  if (internal) {
    newCallee = NewFunctions.at(oldCallee);
    const auto &keptParams = KeptParamsOf.at(oldCallee);
    for (unsigned index : keptParams) {
      arguments.push_back(call.getArgOperand(index));
    }
    if (oldCallee->isVarArg() &&
        PrunedVarArgTailsOf.count(oldCallee) == 0) {
      for (unsigned index = oldCallee->arg_size(); index < call.arg_size();
           ++index) {
        arguments.push_back(call.getArgOperand(index));
      }
    }
  } else {
    for (unsigned index = 0; index < call.arg_size(); ++index) {
      arguments.push_back(call.getArgOperand(index));
    }
  }
  llvm::BasicBlock *insertBlock = Blocks.at(call.getParent());
  llvm::Value *calledOperand = call.getCalledOperand();
  llvm::CallBase *newCall = nullptr;
  if (llvm::isa<llvm::CallBrInst>(call)) {
    llvm::report_fatal_error(
        "interface materialization: callbr is not supported yet");
  }
  if (auto *invoke = llvm::dyn_cast<llvm::InvokeInst>(&call)) {
    llvm::BasicBlock *normal = Blocks.at(invoke->getNormalDest());
    llvm::BasicBlock *unwind = Blocks.at(invoke->getUnwindDest());
    if (newCallee != nullptr) {
      newCall = llvm::InvokeInst::Create(newCallee, normal, unwind, arguments);
    } else {
      newCall = llvm::InvokeInst::Create(call.getFunctionType(),
                                         calledOperand, normal, unwind,
                                         arguments);
    }
  } else if (newCallee != nullptr) {
    newCall = llvm::CallInst::Create(newCallee, arguments);
  } else {
    newCall = llvm::CallInst::Create(call.getFunctionType(), calledOperand,
                                     arguments);
  }
  insertCloned(newCall, call, insertBlock, insertBefore);
  newCall->setCallingConv(call.getCallingConv());
  if (auto *oldCallInst = llvm::dyn_cast<llvm::CallInst>(&call)) {
    if (auto *newCallInst = llvm::dyn_cast<llvm::CallInst>(newCall)) {
      newCallInst->setTailCallKind(oldCallInst->getTailCallKind());
    }
  }
  llvm::AttributeList oldAttrs = call.getAttributes();
  if (internal) {
    const auto &keptParams = KeptParamsOf.at(oldCallee);
    llvm::SmallVector<llvm::AttributeSet, 8> paramAttrs;
    for (unsigned index : keptParams) {
      paramAttrs.push_back(oldAttrs.getParamAttrs(index));
    }
    if (!oldCallee->isVarArg() ||
        PrunedVarArgTailsOf.count(oldCallee) == 0) {
      for (unsigned index = oldCallee->arg_size(); index < call.arg_size();
           ++index) {
        paramAttrs.push_back(oldAttrs.getParamAttrs(index));
      }
    }
    newCall->setAttributes(llvm::AttributeList::get(
        Module.getContext(), oldAttrs.getFnAttrs(), oldAttrs.getRetAttrs(),
        paramAttrs));
  } else {
    newCall->setAttributes(oldAttrs);
  }
  newCall->copyMetadata(call);
  newCall->setDebugLoc(call.getDebugLoc());
  VMap[&call] = newCall;
  return newCall;
}

llvm::Instruction *FunctionMaterializer::clonePlain(
    llvm::Instruction &instruction, llvm::Instruction *insertBefore) {
  auto it = VMap.find(&instruction);
  if (it != VMap.end()) {
    return llvm::cast<llvm::Instruction>(it->second);
  }
  llvm::Instruction *clone = instruction.clone();
  VMap[&instruction] = clone;
  insertCloned(clone, instruction, Blocks.at(instruction.getParent()),
               insertBefore);
  return clone;
}

llvm::Value *FunctionMaterializer::materializeValue(
    llvm::Value *value, const llvm::BasicBlock *currentOld,
    llvm::Instruction *insertBefore) {
  if (value == nullptr) {
    return nullptr;
  }
  if (llvm::isa<llvm::Constant>(value) || llvm::isa<llvm::GlobalValue>(value) ||
      llvm::isa<llvm::BasicBlock>(value) ||
      llvm::isa<llvm::MetadataAsValue>(value)) {
    return value;
  }
  auto it = VMap.find(value);
  if (it != VMap.end()) {
    return it->second;
  }
  if (auto *argument = llvm::dyn_cast<llvm::Argument>(value)) {
    llvm::errs() << "materialize: needed dropped argument: fn="
                 << Info.New->getName() << " arg=" << argument->getArgNo()
                 << " argfn=" << argument->getParent()->getName()
                 << " kept=[";
    for (unsigned kept : Info.KeptParams) {
      llvm::errs() << kept << ",";
    }
    llvm::errs() << "] value=" << *argument << " users:";
    for (const llvm::User *user : argument->users()) {
      if (const auto *userInst = llvm::dyn_cast<llvm::Instruction>(user)) {
        llvm::errs() << " [" << userInst->getOpcodeName()
                     << " useful=" << (Result.UsefulValues.count(userInst) != 0)
                     << " in " << userInst->getFunction()->getName() << "]";
      } else {
        llvm::errs() << " [?]";
      }
    }
    llvm::errs() << "\n";
    llvm::report_fatal_error(
        "interface materialization: needed a dropped argument");
  }
  auto *instruction = llvm::dyn_cast<llvm::Instruction>(value);
  if (instruction == nullptr) {
    return value;
  }
  llvm::Instruction *before = insertBefore;
  if (instruction->getParent() != currentOld) {
    before = nullptr;
  }
  if (auto *phi = llvm::dyn_cast<llvm::PHINode>(instruction)) {
    return clonePhi(*phi);
  }
  if (auto *extract = llvm::dyn_cast<llvm::ExtractValueInst>(instruction)) {
    return cloneExtract(*extract, before);
  }
  if (auto *call = llvm::dyn_cast<llvm::CallBase>(instruction)) {
    return cloneCall(*call, before);
  }
  return clonePlain(*instruction, before);
}

llvm::Value *FunctionMaterializer::materializeField(
    llvm::Value *value, unsigned field, llvm::BasicBlock *insertBlock,
    llvm::Instruction *insertBefore) {
  if (value == nullptr) {
    return nullptr;
  }
  llvm::Value *base = value;
  while (auto *insert = llvm::dyn_cast<llvm::InsertValueInst>(base)) {
    if (insert->getNumIndices() == 1 && insert->getIndices().front() == field) {
      return materializeValue(insert->getInsertedValueOperand(),
                    insert->getParent(), insertBefore);
    }
    base = insert->getAggregateOperand();
  }
  auto key = std::make_pair(base, field);
  if (!base->getType()->isStructTy()) {
    // 标量返回：唯一的“字段 0”就是值本身，不能对 i64 做 extractvalue。
    llvm::Value *scalar =
        materializeValue(base, llvm::dyn_cast<llvm::Instruction>(base) == nullptr
                         ? nullptr
                         : llvm::cast<llvm::Instruction>(base)->getParent(),
               insertBefore);
    FieldValues[key] = scalar;
    return scalar;
  }
  if (auto *phi = llvm::dyn_cast<llvm::PHINode>(base)) {
    auto cacheIt = FieldValues.find(key);
    if (cacheIt != FieldValues.end()) {
      return cacheIt->second;
    }
    llvm::BasicBlock *phiBlock = Blocks.at(phi->getParent());
    auto *newPhi = llvm::PHINode::Create(
        llvm::cast<llvm::StructType>(phi->getType())->getElementType(field),
        phi->getNumIncomingValues(), phi->getName() + ".f" +
                                         std::to_string(field));
    insertValue(newPhi, phiBlock, phiBlock->getFirstNonPHI());
    FieldValues[key] = newPhi;
    for (unsigned index = 0; index < phi->getNumIncomingValues(); ++index) {
      llvm::BasicBlock *oldPred = phi->getIncomingBlock(index);
      llvm::BasicBlock *newPred = Blocks.at(oldPred);
      llvm::Value *incoming =
          materializeField(phi->getIncomingValue(index), field, newPred,
                      newPred->getTerminator());
      newPhi->addIncoming(incoming, newPred);
    }
    return newPhi;
  }
  if (auto *select = llvm::dyn_cast<llvm::SelectInst>(base)) {
    auto cacheIt = FieldValues.find(key);
    if (cacheIt != FieldValues.end()) {
      return cacheIt->second;
    }
    llvm::Value *condition =
        materializeValue(select->getCondition(), select->getParent(), insertBefore);
    llvm::Value *trueValue =
        materializeField(select->getTrueValue(), field, insertBlock, insertBefore);
    llvm::Value *falseValue =
        materializeField(select->getFalseValue(), field, insertBlock, insertBefore);
    auto *newSelect = llvm::SelectInst::Create(
        condition, trueValue, falseValue,
        select->getName() + ".f" + std::to_string(field));
    insertValue(newSelect, insertBlock, insertBefore);
    FieldValues[key] = newSelect;
    return newSelect;
  }
  if (auto *call = llvm::dyn_cast<llvm::CallBase>(base)) {
    llvm::Function *callee = call->getCalledFunction();
    if (callee != nullptr && !callee->isDeclaration() &&
        NewFunctions.count(callee) != 0 &&
        KeptReturnsOf.count(callee) != 0) {
      const auto &keptReturns = KeptReturnsOf.at(callee);
      auto position = std::find(keptReturns.begin(), keptReturns.end(), field);
      if (position == keptReturns.end()) {
        llvm::errs() << "materialize: dropped field needed (field): fn="
                     << call->getFunction()->getName() << " callee="
                     << (callee ? callee->getName() : "<null>")
                     << " index=" << field << " kept=[";
        for (unsigned kept : keptReturns) {
          llvm::errs() << kept << ",";
        }
        llvm::errs() << "] call=" << *call << "\n";
        llvm::report_fatal_error(
            "interface materialization: needed dropped return field");
      }
      llvm::Value *newCall = materializeValue(call, call->getParent(), insertBefore);
      if (keptReturns.size() == 1) {
        return newCall;
      }
      // 不跨块缓存：extract 必须插在真正使用它的块里（phi 的每个前驱边）。
      auto *newExtract = llvm::ExtractValueInst::Create(
          newCall,
          {static_cast<unsigned>(
              std::distance(keptReturns.begin(), position))},
          "iface.field");
      insertValue(newExtract, insertBlock, insertBefore);
      return newExtract;
    }
  }
  const llvm::BasicBlock *baseOldBlock = nullptr;
  if (auto *baseInst = llvm::dyn_cast<llvm::Instruction>(base)) {
    baseOldBlock = baseInst->getParent();
  }
  llvm::Value *aggregate = materializeValue(base, baseOldBlock, insertBefore);
  auto *newExtract = llvm::ExtractValueInst::Create(aggregate, {field},
                                                    "iface.field");
  insertValue(newExtract, insertBlock, insertBefore);
  return newExtract;
}

void FunctionMaterializer::cloneTerminator(
    llvm::Instruction &terminator, const llvm::BasicBlock &oldBlock) {
  llvm::BasicBlock *newBlock = Blocks.at(&oldBlock);
  if (auto *ret = llvm::dyn_cast<llvm::ReturnInst>(&terminator)) {
    llvm::SmallVector<llvm::Value *, 8> fields;
    for (unsigned field : Info.KeptReturns) {
      fields.push_back(materializeField(ret->getReturnValue(), field, newBlock,
                                   nullptr));
    }
    llvm::IRBuilder<> builder(newBlock);
    llvm::Instruction *newRet = nullptr;
    if (Info.KeptReturns.empty()) {
      newRet = builder.CreateRetVoid();
    } else if (Info.KeptReturns.size() == 1) {
      newRet = builder.CreateRet(fields.front());
    } else {
      llvm::Value *aggregate =
          llvm::Constant::getNullValue(Info.New->getReturnType());
      for (size_t index = 0; index < fields.size(); ++index) {
        aggregate = builder.CreateInsertValue(
            aggregate, fields[index], {static_cast<unsigned>(index)},
            "iface.ret");
      }
      newRet = builder.CreateRet(aggregate);
    }
    newRet->copyMetadata(terminator);
    newRet->setDebugLoc(terminator.getDebugLoc());
    return;
  }
  if (auto *invoke = llvm::dyn_cast<llvm::InvokeInst>(&terminator)) {
    cloneCall(*invoke, nullptr);
    return;
  }
  if (auto *callbr = llvm::dyn_cast<llvm::CallBrInst>(&terminator)) {
    (void)callbr;
    llvm::report_fatal_error(
        "interface materialization: callbr is not supported yet");
  }
  if (auto *branch = llvm::dyn_cast<llvm::BranchInst>(&terminator)) {
    llvm::IRBuilder<> builder(newBlock);
    llvm::Instruction *newBranch = nullptr;
    if (branch->isUnconditional()) {
      newBranch = builder.CreateBr(Blocks.at(branch->getSuccessor(0)));
    } else {
      llvm::Value *condition = branch->getCondition();
      newBranch = builder.CreateCondBr(condition,
                                       Blocks.at(branch->getSuccessor(0)),
                                       Blocks.at(branch->getSuccessor(1)));
    }
    newBranch->copyMetadata(terminator);
    newBranch->setDebugLoc(terminator.getDebugLoc());
    return;
  }
  if (auto *switchInst = llvm::dyn_cast<llvm::SwitchInst>(&terminator)) {
    llvm::Value *condition = switchInst->getCondition();
    llvm::IRBuilder<> builder(newBlock);
    auto *newSwitch = builder.CreateSwitch(condition,
                                           Blocks.at(switchInst->getDefaultDest()),
                                           switchInst->getNumCases());
    for (auto &caseEntry : switchInst->cases()) {
      newSwitch->addCase(caseEntry.getCaseValue(),
                         Blocks.at(caseEntry.getCaseSuccessor()));
    }
    newSwitch->copyMetadata(terminator);
    newSwitch->setDebugLoc(terminator.getDebugLoc());
    return;
  }
  if (auto *indirect = llvm::dyn_cast<llvm::IndirectBrInst>(&terminator)) {
    llvm::Value *address = indirect->getAddress();
    llvm::IRBuilder<> builder(newBlock);
    auto *newBr = builder.CreateIndirectBr(address, indirect->getNumDestinations());
    for (unsigned index = 0; index < indirect->getNumDestinations(); ++index) {
      newBr->addDestination(Blocks.at(indirect->getDestination(index)));
    }
    newBr->copyMetadata(terminator);
    newBr->setDebugLoc(terminator.getDebugLoc());
    return;
  }
  if (auto *resume = llvm::dyn_cast<llvm::ResumeInst>(&terminator)) {
    llvm::Value *value = resume->getValue();
    llvm::IRBuilder<> builder(newBlock);
    auto *newResume = builder.CreateResume(value);
    newResume->copyMetadata(terminator);
    newResume->setDebugLoc(terminator.getDebugLoc());
    return;
  }
  if (llvm::isa<llvm::UnreachableInst>(&terminator)) {
    llvm::IRBuilder<> builder(newBlock);
    auto *newUnreachable = builder.CreateUnreachable();
    newUnreachable->copyMetadata(terminator);
    newUnreachable->setDebugLoc(terminator.getDebugLoc());
    return;
  }
  llvm::report_fatal_error("interface materialization: unsupported terminator");
}

void FunctionMaterializer::run() {
  llvm::Function *old = Info.Old;
  llvm::Function *newFunction = Info.New;
  for (size_t index = 0; index < Info.KeptParams.size(); ++index) {
    VMap[old->getArg(Info.KeptParams[index])] =
        newFunction->getArg(index);
  }
  for (const auto &entry : NewFunctions) {
    VMap[entry.first] = entry.second;
  }
  VMap[old] = newFunction;
  unsigned oldIndex = 0;
  for (llvm::BasicBlock &oldBlock : *old) {
    for (llvm::Instruction &instruction : oldBlock) {
      OldOrder[&instruction] = oldIndex++;
    }
  }
  for (llvm::BasicBlock &oldBlock : *old) {
    llvm::BasicBlock *newBlock =
        llvm::BasicBlock::Create(Module.getContext(), oldBlock.getName(),
                                 newFunction);
    Blocks[&oldBlock] = newBlock;
    VMap[&oldBlock] = newBlock;
    if (oldBlock.hasAddressTaken()) {
      VMap[llvm::BlockAddress::get(
          const_cast<llvm::Function *>(old),
          const_cast<llvm::BasicBlock *>(&oldBlock))] =
          llvm::BlockAddress::get(newFunction, newBlock);
    }
  }
  // Pass A：按需克隆指令（LLVM CloneBasicBlock 风格：先保留旧操作数，
  // 最后统一 RemapInstruction）。
  for (llvm::BasicBlock &oldBlock : *old) {
    for (llvm::Instruction &instruction : oldBlock) {
      if (instruction.isTerminator()) {
        continue;
      }
      if (!shouldClone(instruction)) {
        continue;
      }
      materializeValue(&instruction, &oldBlock, nullptr);
    }
  }
  // Pass B：克隆 terminator（包括 ret；ret 的字段来源在 materializeField 里生成）。
  for (llvm::BasicBlock &oldBlock : *old) {
    cloneTerminator(*oldBlock.getTerminator(), oldBlock);
  }
  // Pass C：一次性重映射所有操作数（对应 CloneFunctionBodyInto 的第二遍）。
  materializeMissingOperands();
  remapClonedOperands();
  remapInstructionMetadata();
}

namespace {

llvm::Metadata *remapMetadata(
    llvm::Metadata *md, const llvm::ValueToValueMapTy &valueMap,
    std::map<const llvm::Metadata *, llvm::Metadata *> &cache,
    llvm::SmallPtrSetImpl<const llvm::MDNode *> &active) {
  if (md == nullptr) {
    return nullptr;
  }
  auto cacheIt = cache.find(md);
  if (cacheIt != cache.end()) {
    return cacheIt->second;
  }
  if (auto *valueMd = llvm::dyn_cast<llvm::ValueAsMetadata>(md)) {
    llvm::Value *value = valueMd->getValue();
    auto it = valueMap.find(value);
    if (it != valueMap.end()) {
      llvm::Metadata *result = llvm::ValueAsMetadata::get(it->second);
      cache[md] = result;
      return result;
    }
    if (llvm::isa<llvm::Constant>(value) ||
        llvm::isa<llvm::GlobalValue>(value)) {
      cache[md] = md;
      return md;
    }
    // 死值不再存在于新函数里；用同类型 undef 占位，避免旧函数删除后
    // metadata 里留下悬空引用。
    llvm::Metadata *result = llvm::ValueAsMetadata::get(
        llvm::UndefValue::get(value->getType()));
    cache[md] = result;
    return result;
  }
  auto *tuple = llvm::dyn_cast<llvm::MDTuple>(md);
  if (tuple == nullptr) {
    cache[md] = md;
    return md;
  }
  if (!active.insert(tuple).second) {
    return tuple;
  }
  llvm::SmallVector<llvm::Metadata *, 4> operands;
  bool changed = false;
  for (const llvm::MDOperand &operand : tuple->operands()) {
    llvm::Metadata *mapped =
        remapMetadata(operand.get(), valueMap, cache, active);
    operands.push_back(mapped);
    changed |= mapped != operand.get();
  }
  active.erase(tuple);
  if (!changed) {
    cache[md] = tuple;
    return tuple;
  }
  llvm::MDNode *result =
      tuple->isDistinct()
          ? llvm::MDTuple::getDistinct(tuple->getContext(), operands)
          : llvm::MDTuple::get(tuple->getContext(), operands);
  cache[md] = result;
  return result;
}

} // namespace

void FunctionMaterializer::materializeMissingOperands() {
  // 闭包一般已经覆盖所有 live 操作数；个别情况（例如逐字段按需新出现的
  // 来源）在这里按需补克隆，循环到不动点，然后统一 RemapInstruction。
  bool changed = true;
  while (changed) {
    changed = false;
    for (llvm::BasicBlock &block : *Info.New) {
      for (llvm::Instruction &instruction : block) {
        for (llvm::Value *operand : instruction.operands()) {
          if (auto *argument = llvm::dyn_cast<llvm::Argument>(operand)) {
            if (argument->getParent() == Info.Old &&
                VMap.count(argument) == 0) {
              std::string text;
              llvm::raw_string_ostream stream(text);
              instruction.print(stream);
              stream.flush();
              llvm::errs() << "materialize: dropped argument fn="
                           << Info.Old->getName()
                           << " arg=" << argument->getArgNo()
                           << " newfn=" << Info.New->getName() << "\n  user: "
                           << text << "\n";
              llvm::report_fatal_error(
                  "interface materialization: live value uses a dropped argument");
            }
          } else if (auto *oldInst =
                         llvm::dyn_cast<llvm::Instruction>(operand)) {
            if (oldInst->getFunction() == Info.Old &&
                VMap.count(oldInst) == 0) {
              llvm::BasicBlock *operandBlock =
                  Blocks.at(oldInst->getParent());
              llvm::Instruction *insertBefore =
                  operandBlock == &block ? &instruction : nullptr;
              materializeValue(oldInst, oldInst->getParent(), insertBefore);
              changed = true;
            }
          } else if (auto *oldBlock =
                         llvm::dyn_cast<llvm::BasicBlock>(operand)) {
            if (oldBlock->getParent() == Info.Old &&
                Blocks.count(oldBlock) == 0) {
              llvm::report_fatal_error(
                  "interface materialization: live value uses an unmapped block");
            }
          }
        }
        if (auto *phi = llvm::dyn_cast<llvm::PHINode>(&instruction)) {
          for (unsigned index = 0; index < phi->getNumIncomingValues();
               ++index) {
            llvm::BasicBlock *oldBlock = phi->getIncomingBlock(index);
            if (oldBlock->getParent() == Info.Old &&
                Blocks.count(oldBlock) == 0) {
              llvm::report_fatal_error(
                  "interface materialization: phi uses an unmapped block");
            }
          }
        }
      }
    }
  }
}

void FunctionMaterializer::remapClonedOperands() {
  for (llvm::BasicBlock &block : *Info.New) {
    for (llvm::Instruction &instruction : block) {
      llvm::RemapInstruction(&instruction, VMap,
                             llvm::RF_IgnoreMissingLocals);
    }
  }
}

void FunctionMaterializer::remapInstructionMetadata() {
  std::map<const llvm::Metadata *, llvm::Metadata *> cache;
  for (llvm::BasicBlock &block : *Info.New) {
    for (llvm::Instruction &instruction : block) {
      llvm::SmallVector<std::pair<unsigned, llvm::MDNode *>, 4> attachments;
      instruction.getAllMetadata(attachments);
      for (const auto &attachment : attachments) {
        if (attachment.second == nullptr ||
            attachment.first == llvm::LLVMContext::MD_dbg) {
          continue;
        }
        llvm::SmallPtrSet<const llvm::MDNode *, 8> active;
        llvm::Metadata *mapped =
            remapMetadata(attachment.second, VMap, cache, active);
        auto *mappedNode = llvm::dyn_cast_or_null<llvm::MDNode>(mapped);
        if (mappedNode != nullptr && mappedNode != attachment.second) {
          instruction.setMetadata(attachment.first, mappedNode);
        }
      }
    }
  }
}

} // namespace

NativeInterfaceMaterializeSummary materializeNativeInterfaces(
    llvm::Module &module, const NativeInterfacePruningResult &result) {
  NativeInterfaceMaterializeSummary summary;
  // 一致性检查：UsefulValues 里的 extract 不允许指向 dropped 字段，否则闭包
  // 本身矛盾（materializer 会在按需物化时报错）。
  for (const llvm::Value *value : result.UsefulValues) {
    const auto *extract = llvm::dyn_cast<llvm::ExtractValueInst>(value);
    if (extract == nullptr || extract->getNumIndices() != 1) {
      continue;
    }
    const auto *call =
        llvm::dyn_cast<llvm::CallBase>(extract->getAggregateOperand());
    if (call == nullptr) {
      continue;
    }
    const llvm::Function *callee = call->getCalledFunction();
    if (callee == nullptr || callee->isDeclaration()) {
      continue;
    }
    auto droppedIt = result.DroppedReturns.find(callee->getName().str());
    if (droppedIt != result.DroppedReturns.end() &&
        std::find(droppedIt->second.begin(), droppedIt->second.end(),
                  extract->getIndices().front()) != droppedIt->second.end()) {
      llvm::errs() << "closure inconsistency: useful extract of dropped field: "
                   << "callee=" << callee->getName()
                   << " index=" << extract->getIndices().front()
                   << " caller=" << extract->getFunction()->getName()
                   << " extract=" << *extract << "\n";
      llvm::report_fatal_error("closure inconsistency");
    }
  }
  std::vector<MaterializeFunction> functions;
  std::map<llvm::Function *, std::vector<unsigned>> keptParamsOf;
  std::map<llvm::Function *, std::vector<unsigned>> keptReturnsOf;
  std::set<llvm::Function *> prunedVarArgTailsOf;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    const std::string name = function.getName().str();
    if (result.PrunedVarArgTails.count(name) != 0) {
      prunedVarArgTailsOf.insert(&function);
    }
    auto paramsIt = result.KeptParams.find(name);
    auto returnsIt = result.KeptReturns.find(name);
    std::vector<unsigned> keptParams;
    std::vector<unsigned> keptReturns;
    if (paramsIt != result.KeptParams.end()) {
      keptParams = paramsIt->second;
    } else {
      for (unsigned index = 0; index < function.arg_size(); ++index) {
        keptParams.push_back(index);
      }
    }
    if (returnsIt != result.KeptReturns.end()) {
      keptReturns = returnsIt->second;
    } else {
      for (unsigned index = 0; index < returnFieldCount(function); ++index) {
        keptReturns.push_back(index);
      }
    }
    // 寄存器接口 thunk 的目标函数：thunk 把返回值写回寄存器、把形参从寄存器
    // 读出来，这些"寄存器写/读"不是 pruning 的观察点。整个接口必须原样保留，
    // 否则 thunk 里的 store 会拿到 void 值/形参被裁而无法物化。
    if (function.getMetadata("notdec.register.thunk") != nullptr) {
      keptParams.clear();
      for (unsigned index = 0; index < function.arg_size(); ++index) {
        keptParams.push_back(index);
      }
      keptReturns.clear();
      for (unsigned index = 0; index < returnFieldCount(function); ++index) {
        keptReturns.push_back(index);
      }
    }
    keptParamsOf[&function] = keptParams;
    keptReturnsOf[&function] = keptReturns;
    functions.push_back(MaterializeFunction{&function, nullptr, keptParams,
                                            keptReturns});
  }

  // 建新函数（新签名）。
  std::map<llvm::Function *, llvm::Function *> newFunctions;
  for (MaterializeFunction &info : functions) {
    llvm::Function *old = info.Old;
    llvm::Type *oldReturn = old->getReturnType();
    auto *oldStruct = llvm::dyn_cast<llvm::StructType>(oldReturn);
    llvm::Type *newReturn = oldReturn;
    if (info.KeptReturns.empty()) {
      newReturn = llvm::Type::getVoidTy(module.getContext());
    } else if (info.KeptReturns.size() == 1) {
      newReturn = oldStruct == nullptr
                      ? oldReturn
                      : oldStruct->getElementType(info.KeptReturns.front());
    } else {
      llvm::SmallVector<llvm::Type *, 8> fieldTypes;
      for (unsigned index : info.KeptReturns) {
        fieldTypes.push_back(oldStruct->getElementType(index));
      }
      newReturn =
          llvm::StructType::get(module.getContext(), fieldTypes);
    }
    std::vector<llvm::Type *> paramTypes;
    for (unsigned index : info.KeptParams) {
      paramTypes.push_back(old->getArg(index)->getType());
    }
    auto *newType = llvm::FunctionType::get(newReturn, paramTypes,
                                            old->isVarArg());
    llvm::Function *newFunction = createReplacementFunction(*old, *newType);
    remapRegisterInterfaceMetadata(*old, *newFunction, info.KeptParams,
                                   info.KeptReturns);
    llvm::AttributeList oldAttrs = old->getAttributes();
    llvm::SmallVector<llvm::AttributeSet, 8> paramAttrs;
    for (unsigned index : info.KeptParams) {
      paramAttrs.push_back(oldAttrs.getParamAttrs(index));
    }
    newFunction->setAttributes(llvm::AttributeList::get(
        module.getContext(), oldAttrs.getFnAttrs(), oldAttrs.getRetAttrs(),
        paramAttrs));
    info.New = newFunction;
    newFunctions[old] = newFunction;
    summary.Functions += 1;
    summary.ParamsRemoved += old->arg_size() - info.KeptParams.size();
    summary.ReturnFieldsRemoved +=
        returnFieldCount(*old) - info.KeptReturns.size();
  }

  // 克隆 body。
  for (MaterializeFunction &info : functions) {
    FunctionMaterializer materializer(module, result, info, newFunctions,
                                      keptParamsOf, keptReturnsOf,
                                      prunedVarArgTailsOf);
    materializer.run();
  }

  // 替换旧函数。
  for (MaterializeFunction &info : functions) {
    info.Old->replaceAllUsesWith(info.New);
    info.Old->eraseFromParent();
  }
  return summary;
}

void printNativeInterfacePruning(const NativeInterfacePruningResult &result,
                                 llvm::raw_ostream &os) {
  const NativeInterfacePruningSummary &summary = result.Summary;
  os << "Native interface pruning: functions=" << summary.Functions
     << " params=" << summary.Params
     << " useful_params=" << summary.UsefulParams
     << " unused_params=" << summary.UnusedParams
     << " return_fields=" << summary.ReturnFields
     << " useful_returns=" << summary.UsefulReturnFields
     << " dropped_returns=" << summary.DroppedReturnFields
     << " register_reads=" << summary.RegisterReads
     << " useful_register_reads=" << summary.UsefulRegisterReads
     << " dead_register_reads=" << summary.DeadRegisterReads << "\n";
  const size_t limit = std::min<size_t>(result.Examples.size(), 8);
  if (limit != 0) {
    os << "  examples:";
    for (size_t index = 0; index < limit; ++index) {
      os << " " << result.Examples[index];
    }
    os << "\n";
  }
}

} // namespace notdec::bin2llvm
