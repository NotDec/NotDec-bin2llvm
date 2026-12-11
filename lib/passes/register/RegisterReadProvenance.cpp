#include "notdec-bin2llvm/passes/register/RegisterReadProvenance.h"

#include "RegisterModel.h"

#include "notdec-bin2llvm/abi/NativeExternalPrototype.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialRead.h"
#include "notdec-bin2llvm/passes/register/NativeInterfacePruning.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <deque>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace notdec::bin2llvm {

namespace {

// ----------------------------- 基础设施 ---------------------------------

bool isRegisterGlobal(const llvm::Value *value) {
  if (value == nullptr || !value->getType()->isPointerTy()) {
    return false;
  }
  const llvm::Value *underlying = value->stripPointerCasts();
  auto *global = llvm::dyn_cast_or_null<llvm::GlobalVariable>(
      const_cast<llvm::Value *>(underlying));
  return global != nullptr && global->getMetadata("notdec.register") != nullptr;
}

std::string metadataField(const llvm::MDNode *node, llvm::StringRef key) {
  if (node == nullptr) {
    return "";
  }
  const std::string prefix = (key + "=").str();
  for (const llvm::MDOperand &operand : node->operands()) {
    auto *text = llvm::dyn_cast_or_null<llvm::MDString>(operand.get());
    if (text == nullptr) {
      continue;
    }
    llvm::StringRef value = text->getString();
    if (value.starts_with(prefix)) {
      return value.drop_front(prefix.size()).str();
    }
  }
  return "";
}

const llvm::Function *functionOf(const llvm::Value *value) {
  if (auto *argument = llvm::dyn_cast<llvm::Argument>(value)) {
    return argument->getParent();
  }
  if (auto *instruction = llvm::dyn_cast<llvm::Instruction>(value)) {
    return instruction->getFunction();
  }
  return nullptr;
}

unsigned valueBitWidth(const llvm::Value *value) {
  if (value == nullptr || !value->getType()->isIntegerTy()) {
    return 0;
  }
  return value->getType()->getIntegerBitWidth();
}

std::string describeValue(const llvm::Value *value) {
  if (value == nullptr) {
    return "<null>";
  }
  if (!value->getName().empty()) {
    return value->getName().str();
  }
  std::string text;
  llvm::raw_string_ostream stream(text);
  value->printAsOperand(stream, false);
  return stream.str();
}

// 每个 root 类别一位；Mask 是“从该节点出发能到达哪些类别”的并集。
enum RootBit : uint32_t {
  BitExternal = 1u << 0,
  BitIndirect = 1u << 1,
  BitVarArg = 1u << 2,
  BitAbiReturn = 1u << 3,
  BitStore = 1u << 4,
  BitControl = 1u << 5,
  BitAddress = 1u << 6,
  BitIntrinsic = 1u << 7,
  BitNoDirectCaller = 1u << 8,
  BitUnknown = 1u << 9,
};

uint32_t bitOf(RegisterReadRootKind kind) {
  switch (kind) {
  case RegisterReadRootKind::ExternalArgument:
    return BitExternal;
  case RegisterReadRootKind::IndirectArgument:
    return BitIndirect;
  case RegisterReadRootKind::VarArgArgument:
    return BitVarArg;
  case RegisterReadRootKind::AbiReturn:
    return BitAbiReturn;
  case RegisterReadRootKind::ObservableStore:
    return BitStore;
  case RegisterReadRootKind::ControlFlow:
    return BitControl;
  case RegisterReadRootKind::AddressUse:
    return BitAddress;
  case RegisterReadRootKind::IntrinsicArgument:
    return BitIntrinsic;
  case RegisterReadRootKind::NoDirectCaller:
    return BitNoDirectCaller;
  case RegisterReadRootKind::Dead:
  case RegisterReadRootKind::Cycle:
  case RegisterReadRootKind::Unknown:
    return BitUnknown;
  }
  return BitUnknown;
}

RegisterReadRootKind enumOf(uint32_t bit) {
  switch (bit) {
  case BitExternal:
    return RegisterReadRootKind::ExternalArgument;
  case BitIndirect:
    return RegisterReadRootKind::IndirectArgument;
  case BitVarArg:
    return RegisterReadRootKind::VarArgArgument;
  case BitAbiReturn:
    return RegisterReadRootKind::AbiReturn;
  case BitStore:
    return RegisterReadRootKind::ObservableStore;
  case BitControl:
    return RegisterReadRootKind::ControlFlow;
  case BitAddress:
    return RegisterReadRootKind::AddressUse;
  case BitIntrinsic:
    return RegisterReadRootKind::IntrinsicArgument;
  case BitNoDirectCaller:
    return RegisterReadRootKind::NoDirectCaller;
  default:
    return RegisterReadRootKind::Unknown;
  }
}

const char *rootKindName(RegisterReadRootKind kind) {
  switch (kind) {
  case RegisterReadRootKind::ExternalArgument:
    return "external";
  case RegisterReadRootKind::IndirectArgument:
    return "indirect";
  case RegisterReadRootKind::VarArgArgument:
    return "vararg";
  case RegisterReadRootKind::AbiReturn:
    return "abi_return";
  case RegisterReadRootKind::ObservableStore:
    return "store";
  case RegisterReadRootKind::ControlFlow:
    return "control";
  case RegisterReadRootKind::AddressUse:
    return "address";
  case RegisterReadRootKind::IntrinsicArgument:
    return "intrinsic";
  case RegisterReadRootKind::NoDirectCaller:
    return "no_direct_caller";
  case RegisterReadRootKind::Dead:
    return "dead";
  case RegisterReadRootKind::Cycle:
    return "cycle";
  case RegisterReadRootKind::Unknown:
    return "unknown";
  }
  return "unknown";
}

bool isTerminalSinkBit(uint32_t bit) {
  return bit == BitExternal || bit == BitIndirect || bit == BitVarArg ||
         bit == BitAbiReturn || bit == BitStore || bit == BitControl ||
         bit == BitAddress || bit == BitIntrinsic;
}

// ----------------------------- 图节点 -----------------------------------

struct NodeKey {
  const llvm::Value *Value = nullptr;
  // -1：标量或整块聚合；>=0：跟踪返回 struct 的第 field 个字段。
  int Field = -1;

  bool operator==(const NodeKey &other) const {
    return Value == other.Value && Field == other.Field;
  }
};

struct NodeKeyInfo {
  static inline NodeKey getEmptyKey() { return NodeKey{nullptr, -2}; }
  static inline NodeKey getTombstoneKey() {
    return NodeKey{reinterpret_cast<const llvm::Value *>(1), -2};
  }
  static unsigned getHashValue(const NodeKey &key) {
    return llvm::DenseMapInfo<std::pair<const llvm::Value *, int>>::getHashValue(
        {key.Value, key.Field});
  }
  static bool isEqual(const NodeKey &lhs, const NodeKey &rhs) {
    return lhs == rhs;
  }
};

struct UseClassification {
  uint32_t TerminalMask = 0;
  // 变参终点记录的 callee（只用于报告）。
  const llvm::Function *VarArgCallee = nullptr;
  llvm::SmallVector<NodeKey, 4> Children;
};

struct VaListScan {
  bool External = false;
  bool Indirect = false;
  bool Escaped = false;
  bool Bounded = false;
  uint64_t MaxEndBits = 0;
};

} // namespace

// ----------------------------- 实现 -------------------------------------

struct RegisterReadProvenanceAnalysis::Impl {
  llvm::Module &Module;
  RegisterReadProvenanceOptions Options;
  std::vector<RegisterReadProvenance> Reads;
  RegisterReadAuditSummary Summary;

  std::map<const llvm::Function *, std::vector<const llvm::CallBase *>>
      Callers;

  // 节点图：按发现顺序存，边双向存一份（前驱用于数据流回灌）。
  struct GraphNode {
    NodeKey Key;
    uint32_t TerminalMask = 0;
    llvm::SmallVector<unsigned, 4> Children;
    llvm::SmallVector<unsigned, 4> Predecessors;
    uint32_t Mask = 0;
  };
  std::vector<GraphNode> Nodes;
  llvm::DenseMap<NodeKey, unsigned, NodeKeyInfo> NodeIds;
  bool BudgetExceeded = false;

  std::map<const llvm::Function *, VarArgConsumptionInfo> VarArgInfo;
  mutable std::map<const llvm::Function *, uint64_t> VarArgSites;

  Impl(llvm::Module &module, const RegisterReadProvenanceOptions &options)
      : Module(module), Options(options) {}

  void buildCallers();
  void collectReads();
  void discoverGraph();
  void solveMasks();
  void analyzeReads();
  void analyzeVarArgFunctions();

  unsigned nodeFor(NodeKey key);
  void expandUse(NodeKey node, const llvm::Use &use,
                 UseClassification &classification) const;
  std::string describeTerminal(NodeKey node, uint32_t bit) const;
  std::string describeEdge(NodeKey from, NodeKey to) const;

  void addRead(const llvm::Function &function, llvm::Instruction &read,
               RegisterReadKind kind, llvm::StringRef unit, uint64_t offset,
               uint64_t width);
  std::string survivalReason(const RegisterReadProvenance &read) const;
  bool findWitness(unsigned node, uint32_t bit,
                   std::vector<std::string> &path,
                   std::set<unsigned> &visiting);
  bool findDeadWitness(unsigned node, std::vector<std::string> &path,
                       std::set<unsigned> &visiting);
};

void RegisterReadProvenanceAnalysis::Impl::buildCallers() {
  for (llvm::Function &function : Module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::Instruction &instruction : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
      if (call == nullptr) {
        continue;
      }
      if (const llvm::Function *callee = call->getCalledFunction()) {
        Callers[callee].push_back(call);
      }
    }
  }
}

void RegisterReadProvenanceAnalysis::Impl::addRead(
    const llvm::Function &function, llvm::Instruction &read,
    RegisterReadKind kind, llvm::StringRef unit, uint64_t offset,
    uint64_t width) {
  RegisterReadProvenance provenance;
  provenance.Function = &function;
  provenance.Read = &read;
  provenance.Kind = kind;
  provenance.Unit = unit.str();
  provenance.Offset = offset;
  provenance.Width = width;
  Reads.push_back(std::move(provenance));
}

void RegisterReadProvenanceAnalysis::Impl::collectReads() {
  for (llvm::Function &function : Module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::Instruction &instruction : llvm::instructions(function)) {
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
        const llvm::Value *pointer = load->getPointerOperand();
        if (!isRegisterGlobal(pointer)) {
          continue;
        }
        auto *global =
            llvm::dyn_cast<llvm::GlobalVariable>(pointer->stripPointerCasts());
        if (global == nullptr) {
          continue;
        }
        RegisterReadKind kind = RegisterReadKind::Entry;
        if (instruction.getMetadata(
                "notdec.register.summary_ssa.call_effect_read") != nullptr) {
          kind = RegisterReadKind::PostCall;
        }
        addRead(function, instruction, kind, unitName(*global), 0,
                valueBitWidth(load));
        continue;
      }
      auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
      if (call == nullptr) {
        continue;
      }
      if (std::optional<NativeRegisterPartialReadInfo> info =
              parseNativeRegisterPartialRead(*call)) {
        if (info->Global == nullptr) {
          continue;
        }
        RegisterReadKind kind = RegisterReadKind::RangeEntry;
        if (instruction.getMetadata(
                "notdec.register.summary_ssa.call_effect_read") != nullptr) {
          kind = RegisterReadKind::PostCall;
        }
        addRead(function, instruction, kind, unitName(*info->Global),
                info->BitOffset, info->ReadWidth);
        continue;
      }
      const llvm::Function *callee = call->getCalledFunction();
      if (callee != nullptr &&
          callee->getName().starts_with(
              "notdec.register.summary_clobber.")) {
        std::string unit = metadataField(
            instruction.getMetadata(
                "notdec.register.summary_ssa.call_value"),
            "name");
        addRead(function, instruction, RegisterReadKind::Placeholder, unit, 0,
                valueBitWidth(call));
      }
    }
  }
}

unsigned RegisterReadProvenanceAnalysis::Impl::nodeFor(NodeKey key) {
  auto it = NodeIds.find(key);
  if (it != NodeIds.end()) {
    return it->second;
  }
  const unsigned id = static_cast<unsigned>(Nodes.size());
  Nodes.push_back(GraphNode{key});
  NodeIds[key] = id;
  return id;
}

void RegisterReadProvenanceAnalysis::Impl::expandUse(
    NodeKey node, const llvm::Use &use, UseClassification &classification) const {
  const llvm::Value *value = node.Value;
  llvm::User *user = use.getUser();

  auto addChild = [&](const llvm::Value *child, int field) {
    if (child != nullptr) {
      classification.Children.push_back(NodeKey{child, field});
    }
  };

  if (auto *call = llvm::dyn_cast<llvm::CallBase>(user)) {
    const unsigned operandNo = use.getOperandNo();
    if (operandNo >= call->arg_size()) {
      classification.TerminalMask |= BitIndirect;
      return;
    }
    const llvm::Function *callee = call->getCalledFunction();
    if (callee == nullptr) {
      classification.TerminalMask |= BitIndirect;
      return;
    }
    llvm::StringRef name = callee->getName();
    if (name.starts_with("llvm.") || name.starts_with("notdec.")) {
      classification.TerminalMask |= BitIntrinsic;
      return;
    }
    if (callee->isDeclaration() ||
        isInterfacePruningExternallyVisible(*callee)) {
      classification.TerminalMask |= BitExternal;
      return;
    }
    if (operandNo >= callee->arg_size()) {
      classification.TerminalMask |= BitVarArg;
      classification.VarArgCallee = callee;
      return;
    }
    addChild(callee->getArg(operandNo), -1);
    return;
  }

  if (auto *ret = llvm::dyn_cast<llvm::ReturnInst>(user)) {
    const llvm::Function *retFunction = ret->getFunction();
    if (retFunction != nullptr &&
        isInterfacePruningExternallyVisible(*retFunction)) {
      classification.TerminalMask |= BitAbiReturn;
      return;
    }
    const auto callersIt = Callers.find(retFunction);
    if (callersIt == Callers.end() || callersIt->second.empty()) {
      classification.TerminalMask |= BitNoDirectCaller;
      return;
    }
    for (const llvm::CallBase *call : callersIt->second) {
      if (call->getType()->isVoidTy()) {
        classification.TerminalMask |= BitUnknown;
        continue;
      }
      addChild(call, node.Field);
    }
    return;
  }

  if (auto *store = llvm::dyn_cast<llvm::StoreInst>(user)) {
    (void)store;
    classification.TerminalMask |= BitStore;
    return;
  }

  if (auto *load = llvm::dyn_cast<llvm::LoadInst>(user)) {
    (void)load;
    classification.TerminalMask |= BitAddress;
    return;
  }

  if (llvm::isa<llvm::BranchInst>(user) || llvm::isa<llvm::SwitchInst>(user) ||
      llvm::isa<llvm::IndirectBrInst>(user) ||
      llvm::isa<llvm::ResumeInst>(user)) {
    classification.TerminalMask |= BitControl;
    return;
  }

  if (auto *extract = llvm::dyn_cast<llvm::ExtractValueInst>(user)) {
    if (extract->getNumIndices() != 1 || node.Field < 0) {
      addChild(extract, -1);
      return;
    }
    const unsigned index = extract->getIndices().front();
    if (static_cast<int>(index) == node.Field) {
      addChild(extract, -1);
    }
    return;
  }

  if (auto *insert = llvm::dyn_cast<llvm::InsertValueInst>(user)) {
    if (insert->getNumIndices() != 1) {
      addChild(insert, node.Field);
      return;
    }
    const unsigned index = insert->getIndices().front();
    if (insert->getInsertedValueOperand() == value) {
      addChild(insert, static_cast<int>(index));
    } else {
      addChild(insert, node.Field);
    }
    return;
  }

  if (llvm::isa<llvm::PHINode>(user) || llvm::isa<llvm::SelectInst>(user) ||
      llvm::isa<llvm::CastInst>(user) ||
      llvm::isa<llvm::BinaryOperator>(user) ||
      llvm::isa<llvm::UnaryOperator>(user) ||
      llvm::isa<llvm::GetElementPtrInst>(user) ||
      llvm::isa<llvm::FreezeInst>(user) || llvm::isa<llvm::CmpInst>(user)) {
    addChild(llvm::cast<llvm::Instruction>(user), node.Field);
    return;
  }

  if (auto *instruction = llvm::dyn_cast<llvm::Instruction>(user)) {
    if (!instruction->getType()->isVoidTy()) {
      addChild(instruction, node.Field);
    } else {
      classification.TerminalMask |= BitUnknown;
    }
    return;
  }

  classification.TerminalMask |= BitUnknown;
}

void RegisterReadProvenanceAnalysis::Impl::discoverGraph() {
  // 从每条读出发做一次 BFS，建出可达子图。
  std::deque<unsigned> worklist;
  for (RegisterReadProvenance &read : Reads) {
    const unsigned id = nodeFor(NodeKey{read.Read, -1});
    worklist.push_back(id);
  }
  while (!worklist.empty()) {
    const unsigned id = worklist.front();
    worklist.pop_front();
    GraphNode &node = Nodes[id];
    if (node.TerminalMask != 0 || !node.Children.empty()) {
      continue; // 已展开
    }
    if (Options.MaxNodes != 0 && Nodes.size() >= Options.MaxNodes) {
      BudgetExceeded = true;
      node.TerminalMask |= BitUnknown;
      continue;
    }
    // nodeFor(child) 可能让 Nodes 重新分配，不能在跨调用期间持有 node 引用。
    const NodeKey key = node.Key;
    uint32_t terminalMask = 0;
    llvm::SmallVector<unsigned, 8> childIds;
    for (const llvm::Use &use : key.Value->uses()) {
      UseClassification classification;
      expandUse(key, use, classification);
      terminalMask |= classification.TerminalMask;
      if (classification.VarArgCallee != nullptr) {
        ++VarArgSites[classification.VarArgCallee];
      }
      for (const NodeKey &child : classification.Children) {
        childIds.push_back(nodeFor(child));
      }
    }
    Nodes[id].TerminalMask |= terminalMask;
    for (unsigned childId : childIds) {
      Nodes[id].Children.push_back(childId);
      Nodes[childId].Predecessors.push_back(id);
      worklist.push_back(childId);
    }
  }
}

void RegisterReadProvenanceAnalysis::Impl::solveMasks() {
  // 单调数据流：mask(node) = terminal(node) ∪ ⋃ mask(child)。
  // 环由 worklist 收敛处理，不需要在栈切割。
  std::deque<unsigned> worklist;
  for (unsigned id = 0; id < Nodes.size(); ++id) {
    Nodes[id].Mask = Nodes[id].TerminalMask;
    worklist.push_back(id);
  }
  while (!worklist.empty()) {
    const unsigned id = worklist.front();
    worklist.pop_front();
    GraphNode &node = Nodes[id];
    uint32_t mask = node.TerminalMask;
    for (unsigned child : node.Children) {
      mask |= Nodes[child].Mask;
    }
    if (mask == node.Mask) {
      continue;
    }
    node.Mask = mask;
    for (unsigned predecessor : node.Predecessors) {
      worklist.push_back(predecessor);
    }
  }
}

std::string
RegisterReadProvenanceAnalysis::Impl::describeTerminal(NodeKey node,
                                                       uint32_t bit) const {
  // 只给 witness/打印用：重新扫一遍这个节点的 use，找对应类别的 detail。
  for (const llvm::Use &use : node.Value->uses()) {
    UseClassification classification;
    expandUse(node, use, classification);
    if ((classification.TerminalMask & bit) == 0) {
      continue;
    }
    llvm::User *user = use.getUser();
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(user)) {
      const llvm::Function *callee = call->getCalledFunction();
      std::string text = callee == nullptr
                             ? "<indirect>"
                             : callee->getName().str();
      if (bit == BitVarArg && callee != nullptr) {
        text += " arg#" + std::to_string(use.getOperandNo());
      }
      text += " @" + std::string(call->getFunction()->getName()) + ":" +
              describeValue(call);
      return text;
    }
    if (auto *instruction = llvm::dyn_cast<llvm::Instruction>(user)) {
      return std::string(instruction->getFunction()->getName()) + ":" +
             describeValue(instruction);
    }
  }
  return "";
}

std::string
RegisterReadProvenanceAnalysis::Impl::describeEdge(NodeKey from,
                                                   NodeKey to) const {
  const llvm::Function *fromFunction = functionOf(from.Value);
  const llvm::Function *toFunction = functionOf(to.Value);
  std::string fromName =
      fromFunction == nullptr ? "<null>" : fromFunction->getName().str();
  std::string toName =
      toFunction == nullptr ? "<null>" : toFunction->getName().str();
  if (llvm::isa<llvm::ReturnInst>(from.Value)) {
    return fromName + ".ret -> " + toName + ":" + describeValue(to.Value);
  }
  if (auto *argument = llvm::dyn_cast<llvm::Argument>(to.Value)) {
    return "arg#" + std::to_string(argument->getArgNo()) + " -> " +
           argument->getParent()->getName().str() + "(" +
           describeValue(to.Value) + ")";
  }
  if (fromFunction != nullptr && toFunction != nullptr &&
      fromFunction != toFunction) {
    return fromName + ":" + describeValue(from.Value) + " -> " + toName + ":" +
           describeValue(to.Value);
  }
  return "";
}

std::string RegisterReadProvenanceAnalysis::Impl::survivalReason(
    const RegisterReadProvenance &read) const {
  if (read.Kind == RegisterReadKind::Placeholder) {
    return "placeholder_metadata";
  }
  if (read.Function != nullptr && read.Function->isVarArg() &&
      read.Kind == RegisterReadKind::Entry) {
    return "vararg_return_skip";
  }
  return "";
}

void RegisterReadProvenanceAnalysis::Impl::analyzeReads() {
  for (RegisterReadProvenance &read : Reads) {
    auto it = NodeIds.find(NodeKey{read.Read, -1});
    const uint32_t mask = it == NodeIds.end() ? 0 : Nodes[it->second].Mask;
    read.Unobserved = mask == 0;
    if (read.Unobserved) {
      RegisterReadRoot root;
      root.Kind = RegisterReadRootKind::Dead;
      root.Function = read.Function;
      root.Detail = "no sink";
      read.Roots.push_back(std::move(root));
    } else {
      for (uint32_t bit = 1; bit != 0 && bit <= BitUnknown; bit <<= 1) {
        if ((mask & bit) == 0) {
          continue;
        }
        RegisterReadRoot root;
        root.Kind = enumOf(bit);
        read.Roots.push_back(std::move(root));
        if (isTerminalSinkBit(bit)) {
          ++Summary.Sinks[rootKindName(enumOf(bit))];
        }
      }
    }
    read.SurvivalReason = survivalReason(read);
    ++Summary.Reads;
    switch (read.Kind) {
    case RegisterReadKind::Entry:
      ++Summary.EntryReads;
      break;
    case RegisterReadKind::RangeEntry:
      ++Summary.RangeEntryReads;
      break;
    case RegisterReadKind::PostCall:
      ++Summary.PostCallReads;
      break;
    case RegisterReadKind::Placeholder:
      ++Summary.Placeholders;
      break;
    }
    ++Summary.Units[read.Unit];
    if (read.Unobserved) {
      ++Summary.Unobserved;
      auto nodeIt = NodeIds.find(NodeKey{read.Read, -1});
      if (nodeIt != NodeIds.end()) {
        std::vector<std::string> path;
        std::set<unsigned> visiting;
        findDeadWitness(nodeIt->second, path, visiting);
        bool cycle = false;
        for (const std::string &hop : path) {
          cycle |= hop.rfind("[cycle]", 0) == 0;
        }
        if (cycle) {
          ++Summary.UnobservedCycle;
        } else {
          ++Summary.UnobservedDead;
        }
      }
    }
  }
}

bool RegisterReadProvenanceAnalysis::Impl::findWitness(
    unsigned nodeId, uint32_t bit, std::vector<std::string> &path,
    std::set<unsigned> &visiting) {
  if (!visiting.insert(nodeId).second) {
    return false;
  }
  GraphNode &node = Nodes[nodeId];
  if ((node.Mask & bit) == 0) {
    visiting.erase(nodeId);
    return false;
  }
  if ((node.TerminalMask & bit) != 0) {
    std::string detail = describeTerminal(node.Key, bit);
    if (!detail.empty()) {
      path.push_back(detail);
    }
    visiting.erase(nodeId);
    return true;
  }
  for (unsigned childId : node.Children) {
    if ((Nodes[childId].Mask & bit) == 0) {
      continue;
    }
    std::vector<std::string> sub;
    if (!findWitness(childId, bit, sub, visiting)) {
      continue;
    }
    std::string hop = describeEdge(node.Key, Nodes[childId].Key);
    if (!hop.empty()) {
      path.push_back(hop);
    }
    path.insert(path.end(), sub.begin(), sub.end());
    visiting.erase(nodeId);
    return true;
  }
  visiting.erase(nodeId);
  return false;
}


namespace {

bool functionHasIndirectCall(const llvm::Function &function) {
  for (const llvm::BasicBlock &block : function) {
    for (const llvm::Instruction &instruction : block) {
      const auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
      if (call != nullptr && call->getCalledFunction() == nullptr) {
        return true;
      }
    }
  }
  return false;
}

void scanVaListValue(const llvm::Module &module, const llvm::Value &value,
                     VaListScan &scan,
                     llvm::SmallPtrSetImpl<const llvm::Value *> &seen) {
  if (!seen.insert(&value).second) {
    return;
  }
  for (const llvm::Use &use : value.uses()) {
    llvm::User *user = use.getUser();
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(user)) {
      const llvm::Function *callee = call->getCalledFunction();
      if (callee == nullptr) {
        scan.Indirect = true;
        continue;
      }
      llvm::StringRef name = callee->getName();
      if (name.starts_with("llvm.va_copy")) {
        // va_copy(dst, src)：src 被消费时，真正的消费在 dst 上。
        if (use.getOperandNo() == 1 && call->arg_size() >= 1) {
          scanVaListValue(module, *call->getArgOperand(0), scan, seen);
        }
        continue;
      }
      if (name.starts_with("llvm.va_start") ||
          name.starts_with("llvm.va_end")) {
        continue;
      }
      if (name.starts_with("notdec.")) {
        continue;
      }
      if (callee->isDeclaration()) {
        scan.External = true;
        continue;
      }
      const unsigned operandNo = use.getOperandNo();
      if (operandNo >= callee->arg_size()) {
        scan.Indirect = true;
        continue;
      }
      scanVaListValue(module, *callee->getArg(operandNo), scan, seen);
      continue;
    }
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(user)) {
      scan.Bounded = true;
      llvm::APInt offset(64, 0);
      if (auto *gep = llvm::dyn_cast<llvm::GEPOperator>(
              load->getPointerOperand()->stripPointerCasts())) {
        gep->accumulateConstantOffset(module.getDataLayout(), offset);
      }
      const int64_t bits = offset.getSExtValue() * 8;
      const uint64_t width =
          load->getType()->isSized()
              ? std::max<uint64_t>(1,
                                   load->getType()->getPrimitiveSizeInBits())
              : 64;
      if (bits >= 0) {
        scan.MaxEndBits =
            std::max<uint64_t>(scan.MaxEndBits,
                               static_cast<uint64_t>(bits) + width);
      }
      continue;
    }
    if (llvm::isa<llvm::StoreInst>(user) || llvm::isa<llvm::ReturnInst>(user)) {
      scan.Escaped = true;
      continue;
    }
    if (auto *cast = llvm::dyn_cast<llvm::CastInst>(user)) {
      scanVaListValue(module, *cast, scan, seen);
      continue;
    }
    if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(user)) {
      scanVaListValue(module, *gep, scan, seen);
      continue;
    }
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(user)) {
      scanVaListValue(module, *phi, scan, seen);
      continue;
    }
    if (auto *select = llvm::dyn_cast<llvm::SelectInst>(user)) {
      scanVaListValue(module, *select, scan, seen);
      continue;
    }
    scan.Escaped = true;
  }
}

} // namespace

VarArgConsumptionInfo
classifyVarArgFunction(const llvm::Function &function) {
  VarArgConsumptionInfo info;
  const llvm::Module *module = function.getParent();
  llvm::SmallVector<const llvm::CallBase *, 2> vaStarts;
  for (const llvm::Instruction &instruction : llvm::instructions(function)) {
    const auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction);
    if (call == nullptr) {
      continue;
    }
    const llvm::Function *callee = call->getCalledFunction();
    if (callee != nullptr && callee->getName().starts_with("llvm.va_start") &&
        call->arg_size() != 0) {
      vaStarts.push_back(call);
    }
  }
  if (vaStarts.empty() || module == nullptr) {
    info.Kind = VarArgConsumptionKind::NoVaStart;
    return info;
  }
  VaListScan scan;
  llvm::SmallPtrSet<const llvm::Value *, 16> seen;
  for (const llvm::CallBase *vaStart : vaStarts) {
    scanVaListValue(*module, *vaStart->getArgOperand(0), scan, seen);
  }
  info.MaxEndBits = scan.MaxEndBits;
  if (scan.External) {
    info.Kind = VarArgConsumptionKind::ConsumedExternal;
    info.Detail = "va_list reaches an external call";
  } else if (scan.Indirect) {
    info.Kind = VarArgConsumptionKind::ConsumedIndirect;
    info.Detail = "va_list reaches an indirect call";
  } else if (scan.Escaped) {
    info.Kind = VarArgConsumptionKind::Escaped;
    info.Detail = "va_list escapes to memory/return";
  } else if (scan.Bounded) {
    info.Kind = VarArgConsumptionKind::Bounded;
    info.Detail = "va_list only read directly";
  } else if (functionHasIndirectCall(function)) {
    info.Kind = VarArgConsumptionKind::UnusedButIndirect;
    info.Detail = "va_list unused in IR, but the function has indirect calls";
  } else {
    info.Kind = VarArgConsumptionKind::Unused;
    info.Detail = "va_list unused";
  }
  return info;
}

void RegisterReadProvenanceAnalysis::Impl::analyzeVarArgFunctions() {
  for (llvm::Function &function : Module) {
    if (function.isDeclaration() || !function.isVarArg()) {
      continue;
    }
    VarArgInfo[&function] = classifyVarArgFunction(function);
  }
  Summary.VarArgConsumption = VarArgInfo;
  Summary.VarArgCallSites = VarArgSites;
}

const char *varArgConsumptionKindName(VarArgConsumptionKind kind) {
  switch (kind) {
  case VarArgConsumptionKind::NoVaStart:
    return "no-va-start";
  case VarArgConsumptionKind::Unused:
    return "unused";
  case VarArgConsumptionKind::UnusedButIndirect:
    return "unused-but-indirect";
  case VarArgConsumptionKind::ConsumedExternal:
    return "consumed-external";
  case VarArgConsumptionKind::ConsumedIndirect:
    return "consumed-indirect";
  case VarArgConsumptionKind::Bounded:
    return "bounded";
  case VarArgConsumptionKind::Escaped:
    return "escaped";
  }
  return "unknown";
}

bool RegisterReadProvenanceAnalysis::Impl::findDeadWitness(
    unsigned nodeId, std::vector<std::string> &path,
    std::set<unsigned> &visiting) {
  if (!visiting.insert(nodeId).second) {
    return false;
  }
  GraphNode &node = Nodes[nodeId];
  if (node.Mask != 0) {
    visiting.erase(nodeId);
    return false;
  }
  bool sawCycleChild = false;
  for (unsigned childId : node.Children) {
    if (Nodes[childId].Mask != 0) {
      continue;
    }
    if (visiting.count(childId) != 0) {
      sawCycleChild = true;
      continue;
    }
    std::vector<std::string> sub;
    if (!findDeadWitness(childId, sub, visiting)) {
      continue;
    }
    std::string hop = describeEdge(node.Key, Nodes[childId].Key);
    if (!hop.empty()) {
      path.push_back(hop);
    }
    path.insert(path.end(), sub.begin(), sub.end());
    visiting.erase(nodeId);
    return true;
  }
  // 没有非环的死孩子：这是一个死端（或只剩环）。
  const llvm::Function *function = functionOf(node.Key.Value);
  std::string site =
      function == nullptr ? "<null>" : function->getName().str();
  if (sawCycleChild) {
    path.push_back("[cycle] " + site + ":" +
                   describeValue(node.Key.Value));
  } else {
    path.push_back("dead: " + site + ":" + describeValue(node.Key.Value));
  }
  visiting.erase(nodeId);
  return true;
}

// ----------------------------- 对外接口 ---------------------------------

RegisterReadProvenanceAnalysis::RegisterReadProvenanceAnalysis(
    llvm::Module &module, const RegisterReadProvenanceOptions &options)
    : Impl_(std::make_unique<Impl>(module, options)) {
  Impl_->buildCallers();
  Impl_->collectReads();
  Impl_->discoverGraph();
  Impl_->solveMasks();
  Impl_->analyzeReads();
  Impl_->analyzeVarArgFunctions();
}

RegisterReadProvenanceAnalysis::~RegisterReadProvenanceAnalysis() = default;

const std::vector<RegisterReadProvenance> &
RegisterReadProvenanceAnalysis::reads() const {
  return Impl_->Reads;
}

const RegisterReadAuditSummary &RegisterReadProvenanceAnalysis::summary() const {
  return Impl_->Summary;
}

void RegisterReadProvenanceAnalysis::print(llvm::raw_ostream &os) const {
  const RegisterReadAuditSummary &summary = Impl_->Summary;
  os << "Native register read audit: reads=" << summary.Reads
     << " entry=" << summary.EntryReads
     << " range_entry=" << summary.RangeEntryReads
     << " post_call=" << summary.PostCallReads
     << " placeholders=" << summary.Placeholders
     << " unobserved=" << summary.Unobserved << " (dead="
     << summary.UnobservedDead << " cycle=" << summary.UnobservedCycle
     << ")\n";
  os << "  sinks:";
  for (const auto &[name, count] : summary.Sinks) {
    os << " " << name << "=" << count;
  }
  os << "\n  units:";
  for (const auto &[name, count] : summary.Units) {
    os << " " << name << "=" << count;
  }
  os << "\n";
  if (!summary.VarArgConsumption.empty()) {
    os << "  vararg consumers:";
    for (const auto &[function, info] : summary.VarArgConsumption) {
      const auto sitesIt = summary.VarArgCallSites.find(function);
      if (sitesIt == summary.VarArgCallSites.end() ||
          sitesIt->second == 0) {
        continue;
      }
      os << "\n    " << function->getName() << " "
         << varArgConsumptionKindName(info.Kind) << " call_sites=" << sitesIt->second;
      if (info.Kind == VarArgConsumptionKind::Bounded) {
        os << " max_end_bits=" << info.MaxEndBits;
      }
    }
    os << "\n";
  }

  std::map<std::pair<std::string, std::string>, uint64_t> groups;
  std::map<std::pair<std::string, std::string>, const RegisterReadProvenance *>
      examples;
  for (const RegisterReadProvenance &read : Impl_->Reads) {
    if (!read.Unobserved) {
      continue;
    }
    std::pair<std::string, std::string> key{
        read.Function == nullptr ? "<null>" : read.Function->getName().str(),
        read.SurvivalReason};
    ++groups[key];
    examples.emplace(key, &read);
  }
  for (const auto &[key, count] : groups) {
    os << "  unobserved " << key.first;
    if (!key.second.empty()) {
      os << " [" << key.second << "]";
    }
    os << " x" << count;
    const auto exampleIt = examples.find(key);
    if (exampleIt != examples.end() && exampleIt->second != nullptr) {
      const RegisterReadProvenance &read = *exampleIt->second;
      os << " e.g. " << read.Unit << "[" << read.Offset << ":"
         << read.Width << "]";
    }
    os << "\n";
  }

  // 语义覆盖根因候选：仅在仍有残留读时追加。因果发射：对每条残留读从
  // 已建好的 Nodes 图前向 BFS，只记录能被该读的值真正到达的调用点：
  // (a) arg_flow：节点 uses 直接流向 BitVarArg / BitIndirect，或流向
  //     BitExternal 且为变参/未知外部/内部变参调用；
  // (b) store_before_call：节点到达 BitStore 终端 StoreInst（包括跨函数
  //     返回后在 caller 里的 store），从该 store 所在块其后指令及最多
  //     2 跳后继块找最近的变参/未知外部/内部变参调用，或间接调用
  //     （当 hasIndirectSink 时）。
  // 终端 sink 仅为 control/address/abi_return/no_direct_caller/dead/cycle
  // 且不满足 (a)/(b) 的读不发射伪造 hint（取消旧的盲目全函数回退 BFS）。
  // 同一读命中同一调用只计 1 次；聚合键仍为
  // (caller, block, callee, occurrence, indirect)，行尾追加
  // func_occurrence= 与 causal=（arg_flow 优先于 store_before_call）。
  if (summary.Reads > 0) {
    auto isVariadicOrUnknownExternal = [](const llvm::CallBase &call) {
      const llvm::Function *callee = call.getCalledFunction();
      if (callee == nullptr || !callee->isDeclaration()) {
        return false;
      }
      const llvm::StringRef name = callee->getName();
      if (name.starts_with("notdec.") || name.starts_with("llvm.")) {
        return false;
      }
      if (callee->isVarArg()) {
        return true;
      }
      const NativeExternalPrototype *proto = lookupNativeExternalPrototype(
          defaultNativeExternalPrototypes(), name);
      return proto == nullptr || proto->VarArg;
    };
    auto isIndirectCall = [](const llvm::CallBase &call) {
      return call.getCalledFunction() == nullptr && !call.isInlineAsm();
    };
    auto occurrenceInBlock = [](const llvm::CallBase &call) {
      unsigned occurrence = 0;
      const llvm::BasicBlock *block = call.getParent();
      if (block == nullptr) {
        return occurrence;
      }
      for (const llvm::Instruction &inst : *block) {
        if (&inst == &call) {
          break;
        }
        const auto *candidate = llvm::dyn_cast<llvm::CallBase>(&inst);
        if (candidate == nullptr) {
          continue;
        }
        const bool sameIdentity =
            (call.getCalledFunction() == nullptr &&
             candidate->getCalledFunction() == nullptr &&
             !candidate->isInlineAsm()) ||
            (call.getCalledFunction() != nullptr &&
             candidate->getCalledFunction() == call.getCalledFunction());
        if (sameIdentity) {
          ++occurrence;
        }
      }
      return occurrence;
    };
    auto sameCallIdentity = [](const llvm::CallBase &lhs,
                               const llvm::CallBase &rhs) {
      if (lhs.getCalledFunction() == nullptr &&
          rhs.getCalledFunction() == nullptr) {
        return !lhs.isInlineAsm() && !rhs.isInlineAsm();
      }
      return lhs.getCalledFunction() != nullptr &&
             lhs.getCalledFunction() == rhs.getCalledFunction();
    };
    auto funcOccurrenceInFunction = [&](const llvm::CallBase &call) {
      unsigned occurrence = 0;
      const llvm::Function *function = call.getFunction();
      if (function == nullptr) {
        return occurrence;
      }
      for (const llvm::BasicBlock &block : *function) {
        for (const llvm::Instruction &inst : block) {
          if (&inst == &call) {
            return occurrence;
          }
          const auto *candidate = llvm::dyn_cast<llvm::CallBase>(&inst);
          if (candidate != nullptr && sameCallIdentity(call, *candidate)) {
            ++occurrence;
          }
        }
      }
      return occurrence;
    };
    const bool hasIndirectSink =
        summary.Sinks.find("indirect") != summary.Sinks.end() &&
        summary.Sinks.at("indirect") > 0;
    auto findNearestCallAfterStore =
        [&](const llvm::StoreInst *store) -> const llvm::CallBase * {
      if (store == nullptr || store->getParent() == nullptr) {
        return nullptr;
      }
      auto isStoreCandidate = [&](const llvm::CallBase &candidate) {
        const llvm::Function *callee = candidate.getCalledFunction();
        if (callee != nullptr &&
            (isVariadicOrUnknownExternal(candidate) || callee->isVarArg())) {
          return true;
        }
        return hasIndirectSink && isIndirectCall(candidate);
      };
      const llvm::BasicBlock *startBlock = store->getParent();
      std::deque<std::pair<const llvm::BasicBlock *, unsigned>> work;
      llvm::SmallPtrSet<const llvm::BasicBlock *, 16> visited;
      work.push_back({startBlock, 0});
      while (!work.empty()) {
        auto [block, distance] = work.front();
        work.pop_front();
        if (block == nullptr || !visited.insert(block).second) {
          continue;
        }
        bool pastStore = block != startBlock;
        for (const llvm::Instruction &inst : *block) {
          if (!pastStore) {
            if (&inst == store) {
              pastStore = true;
            }
            continue;
          }
          const auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
          if (call != nullptr && isStoreCandidate(*call)) {
            return call;
          }
        }
        if (distance < 2) {
          for (auto it = llvm::succ_begin(block);
               it != llvm::succ_end(block); ++it) {
            work.push_back({*it, distance + 1});
          }
        }
      }
      return nullptr;
    };

    enum class CausalKind { ArgFlow, StoreBeforeCall };
    struct CausalCandidate {
      CausalKind Kind = CausalKind::StoreBeforeCall;
      bool Indirect = false;
    };
    using HintKey =
        std::tuple<std::string, std::string, std::string, unsigned, bool>;
    struct HintAggregate {
      uint64_t Reads = 0;
      unsigned FuncOccurrence = 0;
      bool HasArgFlow = false;
    };
    std::map<HintKey, HintAggregate> hintCandidates;
    for (const RegisterReadProvenance &read : Impl_->Reads) {
      if (read.Read == nullptr) {
        continue;
      }
      auto startIt = Impl_->NodeIds.find(NodeKey{read.Read, -1});
      if (startIt == Impl_->NodeIds.end()) {
        continue;
      }
      std::map<const llvm::CallBase *, CausalCandidate> perRead;
      auto recordCandidate = [&](const llvm::CallBase *call,
                                 CausalKind kind, bool indirect) {
        if (call == nullptr) {
          return;
        }
        auto it = perRead.find(call);
        if (it == perRead.end()) {
          perRead.emplace(call, CausalCandidate{kind, indirect});
        } else if (kind == CausalKind::ArgFlow) {
          it->second.Kind = CausalKind::ArgFlow;
          it->second.Indirect = indirect;
        }
      };
      std::deque<unsigned> work;
      std::set<unsigned> visited;
      work.push_back(startIt->second);
      visited.insert(startIt->second);
      while (!work.empty()) {
        const unsigned id = work.front();
        work.pop_front();
        if (id >= Impl_->Nodes.size()) {
          continue;
        }
        const auto &node = Impl_->Nodes[id];
        const llvm::Value *value = node.Key.Value;
        if (value != nullptr) {
          for (const llvm::Use &use : value->uses()) {
            llvm::User *user = use.getUser();
            if (auto *call = llvm::dyn_cast<llvm::CallBase>(user)) {
              const unsigned operandNo = use.getOperandNo();
              const llvm::Function *callee = call->getCalledFunction();
              bool isArgFlowCandidate = false;
              bool indirect = false;
              if (operandNo >= call->arg_size()) {
                isArgFlowCandidate = true;
                indirect = true;
              } else if (callee == nullptr) {
                if (!call->isInlineAsm()) {
                  isArgFlowCandidate = true;
                  indirect = true;
                }
              } else if (callee->getName().starts_with("llvm.") ||
                         callee->getName().starts_with("notdec.")) {
                // intrinsic / notdec 边界不作语义覆盖候选。
              } else if (callee->isDeclaration() ||
                         isInterfacePruningExternallyVisible(*callee)) {
                if (isVariadicOrUnknownExternal(*call) ||
                    callee->isVarArg()) {
                  isArgFlowCandidate = true;
                }
              } else if (operandNo >= callee->arg_size()) {
                if (callee->isVarArg()) {
                  isArgFlowCandidate = true;
                }
              }
              if (isArgFlowCandidate) {
                recordCandidate(call, CausalKind::ArgFlow, indirect);
              }
            } else if (auto *store =
                           llvm::dyn_cast<llvm::StoreInst>(user)) {
              if (use.getOperandNo() != 0) {
                continue;
              }
              if (const llvm::CallBase *call =
                      findNearestCallAfterStore(store)) {
                recordCandidate(call, CausalKind::StoreBeforeCall,
                                call->getCalledFunction() == nullptr);
              }
            }
          }
        }
        for (unsigned childId : node.Children) {
          if (visited.insert(childId).second) {
            work.push_back(childId);
          }
        }
      }
      for (const auto &[call, candidate] : perRead) {
        const llvm::Function *caller = call->getFunction();
        if (caller == nullptr) {
          continue;
        }
        const llvm::Function *callee = call->getCalledFunction();
        HintKey hintKey{caller->getName().str(),
                        call->getParent() == nullptr
                            ? std::string()
                            : call->getParent()->getName().str(),
                        candidate.Indirect || callee == nullptr
                            ? std::string()
                            : callee->getName().str(),
                        occurrenceInBlock(*call), candidate.Indirect};
        HintAggregate &aggregate = hintCandidates[hintKey];
        if (aggregate.Reads == 0) {
          aggregate.FuncOccurrence = funcOccurrenceInFunction(*call);
        }
        ++aggregate.Reads;
        if (candidate.Kind == CausalKind::ArgFlow) {
          aggregate.HasArgFlow = true;
        }
      }
    }
    if (!hintCandidates.empty()) {
      os << "  semantic override hints:\n";
      for (const auto &[key, aggregate] : hintCandidates) {
        const char *causal =
            aggregate.HasArgFlow ? "arg_flow" : "store_before_call";
        if (std::get<4>(key)) {
          os << "    indirect_callsite caller=" << std::get<0>(key)
             << " block=" << std::get<1>(key)
             << " occurrence=" << std::get<3>(key)
             << " reads=" << aggregate.Reads
             << " func_occurrence=" << aggregate.FuncOccurrence
             << " causal=" << causal
             << "\n";
        } else {
          os << "    variadic_callsite caller=" << std::get<0>(key)
             << " block=" << std::get<1>(key)
             << " callee=" << std::get<2>(key)
             << " occurrence=" << std::get<3>(key)
             << " reads=" << aggregate.Reads
             << " func_occurrence=" << aggregate.FuncOccurrence
             << " causal=" << causal
             << "\n";
        }
      }
    }
  }
}

bool RegisterReadProvenanceAnalysis::printTrace(llvm::StringRef functionValue,
                                                 llvm::raw_ostream &os) const {
  const RegisterReadProvenance *match = nullptr;
  llvm::StringRef functionName = functionValue;
  llvm::StringRef valueName;
  if (functionValue.contains(':')) {
    auto split = functionValue.split(':');
    functionName = split.first;
    valueName = split.second;
  } else if (functionValue.contains('@')) {
    auto split = functionValue.split('@');
    functionName = split.first;
    valueName = split.second;
  }
  for (const RegisterReadProvenance &read : Impl_->Reads) {
    if (read.Function == nullptr ||
        read.Function->getName() != functionName) {
      continue;
    }
    if (!valueName.empty()) {
      std::string name = read.Read->getName().str();
      llvm::StringRef probe = valueName;
      probe.consume_front("%");
      if (name != probe) {
        continue;
      }
    }
    match = &read;
    break;
  }
  if (match == nullptr) {
    os << "read not found: " << functionValue << "\n";
    return false;
  }
  os << functionName << ":" << describeValue(match->Read) << " "
     << match->Unit << "[" << match->Offset << ":" << match->Width << "]"
     << " kind=";
  switch (match->Kind) {
  case RegisterReadKind::Entry:
    os << "entry";
    break;
  case RegisterReadKind::RangeEntry:
    os << "range_entry";
    break;
  case RegisterReadKind::PostCall:
    os << "post_call";
    break;
  case RegisterReadKind::Placeholder:
    os << "placeholder";
    break;
  }
  os << " unobserved=" << (match->Unobserved ? "true" : "false")
     << " survival=" << match->SurvivalReason << "\n";
  auto it = Impl_->NodeIds.find(NodeKey{match->Read, -1});
  if (it == Impl_->NodeIds.end()) {
    return true;
  }
  const uint32_t mask = Impl_->Nodes[it->second].Mask;
  if (mask == 0) {
    std::vector<std::string> path;
    std::set<unsigned> visiting;
    if (Impl_->findDeadWitness(it->second, path, visiting)) {
      os << "  [dead] ";
      for (size_t index = 0; index < path.size(); ++index) {
        if (index != 0) {
          os << " -> ";
        }
        os << path[index];
      }
      os << "\n";
    } else {
      os << "  [dead] no sink reachable\n";
    }
    return true;
  }
  for (uint32_t bit = 1; bit != 0 && bit <= BitUnknown; bit <<= 1) {
    if ((mask & bit) == 0) {
      continue;
    }
    os << "  [" << rootKindName(enumOf(bit)) << "]\n";
    std::vector<std::string> path;
    std::set<unsigned> visiting;
    if (Impl_->findWitness(it->second, bit, path, visiting)) {
      os << "    ";
      for (size_t index = 0; index < path.size(); ++index) {
        if (index != 0) {
          os << " -> ";
        }
        os << path[index];
      }
      os << "\n";
    }
  }
  return true;
}

} // namespace notdec::bin2llvm
