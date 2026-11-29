#include "notdec-bin2llvm/passes/stack/NativeStackPadSlot.h"

#include "core/NotDecMetadata.h"

#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialRead.h"

#include "notdec-bin2llvm/abi/NativeAbi.h"
#include "notdec-bin2llvm/passes/stack/NativeStackAddress.h"

#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Utils/Local.h"

#include <algorithm>
#include <cstdlib>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

namespace notdec::bin2llvm {

namespace {

// ---------------------------------------------------------------------------
// 小工具
// ---------------------------------------------------------------------------

bool isRegisterGlobal(const llvm::Value *value) {
  auto *global =
      llvm::dyn_cast<llvm::GlobalVariable>(value->stripPointerCasts());
  return global != nullptr && global->getMetadata("notdec.register") != nullptr;
}

std::string registerNameOf(const llvm::Value *value) {
  auto *global =
      llvm::dyn_cast<llvm::GlobalVariable>(value->stripPointerCasts());
  if (global == nullptr) {
    return std::string();
  }
  if (auto name = mdField(global->getMetadata("notdec.register"), "name")) {
    if (!name->empty()) {
      return *name;
    }
  }
  return global->getName().str();
}

// NativeStackAddress 没有序，用 (Kind, Base, Offset) 当 std::map 的键。
using SlotKey = std::tuple<int, const void *, int64_t>;

SlotKey slotKey(const NativeStackAddress &address) {
  return SlotKey(static_cast<int>(address.Kind), address.Base, address.Offset);
}

NativeStackAddress addressFromKey(const SlotKey &key) {
  NativeStackAddress address;
  address.Kind = static_cast<NativeStackAddressKind>(std::get<0>(key));
  address.Base = const_cast<llvm::Value *>(
      static_cast<const llvm::Value *>(std::get<1>(key)));
  address.Offset = std::get<2>(key);
  return address;
}

bool addressInRange(const NativeStackAddress &address,
                    const NativeStackAddress &low,
                    const NativeStackAddress &high) {
  if (address.Kind != low.Kind || address.Base != low.Base) {
    return false;
  }
  return address.Offset >= low.Offset && address.Offset < high.Offset;
}

std::optional<NativeStackAddress>
slotOf(llvm::Value *pointer, const NativeStackAddressAnalysis &addresses) {
  return addresses.addressForPointer(pointer);
}

bool addressIsCurrentStackPointer(const NativeStackAddress &address,
                                  const std::optional<NativeStackAddress> &sp) {
  return sp.has_value() && *sp == address;
}

// 一个 push/pop 形态的访问：地址正好是此刻的 SP。
struct SlotAccess {
  NativeStackAddress Address;
  SlotKey Key;
};

std::optional<SlotAccess>
slotAccessAtStackTop(const llvm::Instruction &inst, llvm::Value *pointer,
                     const NativeStackAddressAnalysis &addresses) {
  std::optional<NativeStackAddress> address = slotOf(pointer, addresses);
  if (!address) {
    return std::nullopt;
  }
  if (!addressIsCurrentStackPointer(*address, addresses.stackPointerBefore(inst))) {
    return std::nullopt;
  }
  return SlotAccess{*address, slotKey(*address)};
}

// 寄存器是否被 ABI 归为 callee-saved（effect = unaffected）。
std::set<std::string> calleeSavedRegisters(const NativeAbiSpec &abi) {
  std::set<std::string> result;
  for (const NativeAbiEffect &effect : abi.Effects) {
    if (effect.Kind != NativeAbiEffectKind::Unaffected) {
      continue;
    }
    if (effect.Storage.Kind != NativeAbiStorageKind::Register) {
      continue;
    }
    if (!effect.Storage.Name.empty()) {
      result.insert(effect.Storage.Name);
    }
  }
  return result;
}

// ---------------------------------------------------------------------------
// callee 的栈实参范围 D
// ---------------------------------------------------------------------------

struct CalleeStackInfo {
  // Known=false 表示 D 不可靠（外部函数、变参、栈地址逃逸、帧指针读不完整）。
  bool Known = false;
  uint64_t Bytes = 0;
  bool Variadic = false;
  bool Escaped = false;
  // 帧指针折叠之后仍有无法解析的 RBP 派生访存，D 只是一部分。
  bool Incomplete = false;
};

// value 是否被当作内存指针使用（或经过算术/phi 之后被当作指针）。
// 用于发现“帧指针 load 折叠没覆盖到、但仍被当栈基址使用”的 RBP 读。
bool valueFeedsMemoryAccess(llvm::Value *value,
                            llvm::SmallPtrSetImpl<llvm::Value *> &seen,
                            unsigned depth = 0) {
  if (value == nullptr || depth > 8 || !seen.insert(value).second) {
    return false;
  }
  for (llvm::User *user : value->users()) {
    auto *inst = llvm::dyn_cast<llvm::Instruction>(user);
    if (inst == nullptr) {
      continue;
    }
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(inst)) {
      if (load->getPointerOperand()->stripPointerCasts() == value) {
        return true;
      }
      continue;
    }
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(inst)) {
      if (store->getPointerOperand()->stripPointerCasts() == value) {
        return true;
      }
      continue;
    }
    if (llvm::isa<llvm::BinaryOperator>(inst) ||
        llvm::isa<llvm::CastInst>(inst) ||
        llvm::isa<llvm::GetElementPtrInst>(inst) ||
        llvm::isa<llvm::PHINode>(inst) ||
        llvm::isa<llvm::SelectInst>(inst)) {
      if (valueFeedsMemoryAccess(inst, seen, depth + 1)) {
        return true;
      }
    }
  }
  return false;
}

// 该函数是否有一个把 RSP 派生值写进 @RBP 的 setter（`mov %rsp,%rbp`）。
// 没有 setter 时 RBP 只是普通寄存器，它的 load 不是栈基址，不能按帧指针
// 不完整处理。
bool hasFramePointerSetter(llvm::Function &function,
                          NativeStackAddressAnalysis &addresses) {
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr) {
      continue;
    }
    if (registerNameOf(store->getPointerOperand()) != "RBP") {
      continue;
    }
    if (addresses.addressForIntegerValue(store->getValueOperand())) {
      return true;
    }
  }
  return false;
}

// pre-frame 变参检测：AL 测试（partial_read.i64.i8(@RAX,0)）或
// 连续保存 RDI..R9 的 register save area。pad stage 在 NativeVarArgRewrite
// 之前，!notdec.vararg 还不存在，所以需要这个前置信号。
int gpArgIndex(llvm::StringRef name) {
  static const llvm::StringRef names[] = {"RDI", "RSI", "RDX",
                                          "RCX", "R8",  "R9"};
  for (int i = 0; i < 6; ++i) {
    if (name == names[i]) {
      return i;
    }
  }
  return -1;
}

llvm::Value *stripValueCasts(llvm::Value *value) {
  while (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
    value = cast->getOperand(0);
  }
  return value;
}

bool isPreFrameVarArg(llvm::Function &function,
                      NativeStackAddressAnalysis &addresses) {
  bool hasAlTest = false;
  std::map<int64_t, std::set<int>> saveGroups;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
      std::optional<NativeRegisterPartialReadInfo> read =
          parseNativeRegisterPartialRead(*call);
      if (read && read->Global != nullptr &&
          read->Global->getName() == "RAX" && read->ReadWidth == 8) {
        hasAlTest = true;
      }
    }
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr ||
        !store->getValueOperand()->getType()->isIntegerTy(64)) {
      continue;
    }
    auto *load = llvm::dyn_cast<llvm::LoadInst>(
        stripValueCasts(store->getValueOperand()));
    if (load == nullptr || !load->hasOneUse()) {
      continue;
    }
    auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
        load->getPointerOperand()->stripPointerCasts());
    if (global == nullptr) {
      continue;
    }
    int index = gpArgIndex(global->getName());
    if (index < 0) {
      continue;
    }
    std::optional<NativeStackAddress> address =
        addresses.addressForPointer(store->getPointerOperand());
    if (!address || address->Kind != NativeStackAddressKind::EntryStackPointer) {
      continue;
    }
    int64_t base = address->Offset - 8 * index;
    if (base >= 0) {
      continue;
    }
    saveGroups[base].insert(index);
  }
  bool hasSaveArea = false;
  for (const auto &[base, indices] : saveGroups) {
    (void)base;
    if (indices.size() >= 2) {
      hasSaveArea = true;
      break;
    }
  }

  // va_list 初始化：同一段槽上相邻的 i32 常量
  //   gp_offset = 8k (0..48), fp_offset = 48 + 16m (>=48)
  // 这是编译器 LowerVASTART 的固定形状，比 AL 测试更精确。
  std::map<int64_t, uint64_t> i32Stores;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
    if (store == nullptr ||
        !store->getValueOperand()->getType()->isIntegerTy(32)) {
      continue;
    }
    auto *constant =
        llvm::dyn_cast<llvm::ConstantInt>(store->getValueOperand());
    if (constant == nullptr) {
      continue;
    }
    std::optional<NativeStackAddress> address =
        addresses.addressForPointer(store->getPointerOperand());
    if (!address || address->Kind != NativeStackAddressKind::EntryStackPointer ||
        address->Offset >= 0) {
      continue;
    }
    i32Stores[address->Offset] = constant->getZExtValue();
  }
  bool hasVaListPair = false;
  for (const auto &[offset, gp] : i32Stores) {
    auto next = i32Stores.find(offset + 4);
    if (next == i32Stores.end()) {
      continue;
    }
    uint64_t fp = next->second;
    if (gp <= 48 && gp % 8 == 0 && fp >= 48 && (fp - 48) % 16 == 0) {
      hasVaListPair = true;
      break;
    }
  }
  return hasVaListPair && (hasSaveArea || hasAlTest);
}

// D = callee 实际会读的栈字节数（从 entry_sp + StackShift 起算）。
// 用“读到的最高偏移 + size - StackShift”当下界：删掉没人读的 store 是无害的
// （SP 效果保留），所以下界足够安全；变参和栈地址逃逸才是不安全的情况。
CalleeStackInfo computeCalleeStackInfo(llvm::Function &function,
                                       llvm::GlobalVariable *stackPointer,
                                       llvm::StringRef stackPointerName,
                                       uint64_t stackShift,
                                       const llvm::DataLayout &layout) {
  CalleeStackInfo info;
  if (function.isDeclaration()) {
    return info;
  }
  NativeStackAddressAnalysis addresses(function, stackPointer, stackPointerName);
  if (function.isVarArg() || function.hasMetadata("notdec.vararg") ||
      isPreFrameVarArg(function, addresses)) {
    info.Variadic = true;
    return info;
  }
  uint64_t extent = 0;
  bool sawStackInput = false;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
    if (load == nullptr || load->isVolatile() || load->isAtomic()) {
      continue;
    }
    std::optional<NativeStackAddress> address =
        addresses.addressForPointer(load->getPointerOperand());
    if (!address || address->Kind != NativeStackAddressKind::EntryStackPointer ||
        address->Offset < static_cast<int64_t>(stackShift)) {
      continue;
    }
    sawStackInput = true;
    uint64_t size = layout.getTypeStoreSize(load->getType());
    // 栈参数按 8 字节槽排列：读到 4 字节也说明这一整个槽存在。
    uint64_t end = static_cast<uint64_t>(address->Offset - stackShift) + size;
    end = llvm::alignTo(end, 8);
    extent = std::max(extent, end);
  }
  // 栈参数地址被取走（&arg 传给别的函数、存进内存）时，静态读集不完备。
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *cast = llvm::dyn_cast<llvm::IntToPtrInst>(&inst);
    if (cast == nullptr) {
      continue;
    }
    std::optional<NativeStackAddress> address =
        addresses.addressForPointer(cast);
    if (!address || address->Kind != NativeStackAddressKind::EntryStackPointer ||
        address->Offset < static_cast<int64_t>(stackShift)) {
      continue;
    }
    for (llvm::User *user : cast->users()) {
      auto *memory = llvm::dyn_cast<llvm::Instruction>(user);
      bool direct =
          memory != nullptr &&
          ((llvm::isa<llvm::LoadInst>(memory) && memory->getOperand(0) == cast) ||
           (llvm::isa<llvm::StoreInst>(memory) &&
            memory->getOperand(1) == cast));
      if (!direct) {
        info.Escaped = true;
        return info;
      }
    }
  }
  // phase 0 之后还剩 load @RBP 被当作内存指针使用，说明这条 RBP 读没有
  // 被证明是帧基址（例如帧指针没有被唯一 setter 证明、或 RBP 被当普通寄存器）。
  // 这时 D 只是部分读集，不能当作 exact；保守标 Incomplete，调用方跳过。
  if (hasFramePointerSetter(function, addresses)) {
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
      if (load == nullptr || load->isVolatile() || load->isAtomic()) {
        continue;
      }
      if (registerNameOf(load->getPointerOperand()) != "RBP") {
        continue;
      }
      llvm::SmallPtrSet<llvm::Value *, 16> seen;
      if (valueFeedsMemoryAccess(load, seen)) {
        info.Incomplete = true;
        return info;
      }
    }
  }
  (void)sawStackInput;
  info.Known = true;
  info.Bytes = extent;
  return info;
}

// ---------------------------------------------------------------------------
// 单个函数
// ---------------------------------------------------------------------------

class FunctionProcessor {
public:
  FunctionProcessor(llvm::Function &function, llvm::GlobalVariable *stackPointer,
                    llvm::StringRef stackPointerName,
                    const NativeAbiSpec &abi,
                    const std::map<const llvm::Function *, CalleeStackInfo>
                        &calleeInfo,
                    const NativeStackPadSlotOptions &options,
                    NativeStackPadSlotSummary &summary)
      : F(function), SP(stackPointer), SPName(stackPointerName), Abi(abi),
        CalleeInfo(calleeInfo), Options(options), Summary(summary),
        Addresses(function, stackPointer, stackPointerName),
        Layout(function.getParent()->getDataLayout()) {
    if (const char *trace = getenv("NOTDEC_TRACE_PAD")) {
      TraceFunction = trace;
    }
  }

  void run() {
    collectSlotFacts();
    collectReclaimCandidates();
    identifyCallsitePads();
    identifyProloguePad();
    Summary.PadPushesFound += CallsitePadPushes.size();
    decideReclaims();
    applyPairFixpoint();
    if (Options.Rewrite) {
      applyRewrites();
    }
  }

private:
  struct PushRecord {
    llvm::StoreInst *Store = nullptr;
    SlotKey Key;
    // 空串表示值不是 load @REG（例如 push 常量）；补位判定不看这个字段。
    std::string Register;
  };

  struct PopRecord {
    llvm::LoadInst *Load = nullptr;
    llvm::StoreInst *RegisterStore = nullptr;
    SlotKey Key;
    std::string Register;
    int64_t Offset = 0;
    // 这个 pop 的到达定义。keep 的 pop 用它和补位 push 做成对定点。
    std::vector<llvm::StoreInst *> Defs;
    bool Rewrite = false;
    bool Unresolved = false;
    // 某些路径走到更早的 call 才停：定义集不完整，但已知定义仍然可用。
    bool Blocked = false;
  };

  struct SlotDefs {
    std::vector<llvm::StoreInst *> Stores;
    // 未知 SP 或超出上限：不能证明定义集完整。
    bool Unresolved = false;
    // 某条路径走到了更早的真实 call 还没见到定义：这条路径属于上一个区域，
    // 没有本区域的 store 可删；对 pop 侧则意味着可能读的是更早的 push。
    bool BlockedByCall = false;
  };

  struct ReachingCalls {
    std::vector<llvm::CallBase *> Calls;
    bool Unresolved = false;
  };

  void example(llvm::StringRef kind, llvm::StringRef detail) {
    if (!Options.PrintExamples || Summary.ExamplesPrinted >= Options.MaxExamples) {
      return;
    }
    ++Summary.ExamplesPrinted;
    llvm::errs() << kind << " fn=" << F.getName() << " " << detail << "\n";
  }

  // -------------------------------------------------------------------------
  // 收集 push / pop 形态
  // -------------------------------------------------------------------------

  void collectSlotFacts() {
    for (llvm::Instruction &inst : llvm::instructions(F)) {
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        if (store->isVolatile() || store->isAtomic()) {
          ++Summary.SkippedVolatile;
          continue;
        }
        // push 是 8 字节写栈顶。补位槽的值是 don't care，形态不能要求
        // 它必须来自 load @REG：常量、指针、任意值都可能是补位 push。
        if (Layout.getTypeStoreSize(store->getValueOperand()->getType()) != 8) {
          continue;
        }
        std::optional<SlotAccess> access =
            slotAccessAtStackTop(*store, store->getPointerOperand(), Addresses);
        if (!access) {
          continue;
        }
        ++Summary.StackPushesSeen;
        PushRecord record;
        record.Store = store;
        record.Key = access->Key;
        auto *value = llvm::dyn_cast<llvm::LoadInst>(store->getValueOperand());
        if (value != nullptr && !value->isVolatile() && !value->isAtomic() &&
            isRegisterGlobal(value->getPointerOperand())) {
          ++Summary.RegisterPushesSeen;
          record.Register = registerNameOf(value->getPointerOperand());
        }
        PushRecordByStore[store] = record;
        PushesBySlot[access->Key].push_back(store);
      }
    }
    collectPrologueSaveSlots();
    for (llvm::Instruction &inst : llvm::instructions(F)) {
      auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
      if (load == nullptr || load->isVolatile() || load->isAtomic()) {
        continue;
      }
      std::optional<NativeStackAddress> address =
          Addresses.addressForPointer(load->getPointerOperand());
      if (address) {
        LoadsBySlot[slotKey(*address)].push_back(load);
      }
    }
  }

  // 序言的 callee-saved 保存槽一定会在尾声读回来，永远不当回收/补位处理。
  // 这是真实 save/restore 的豁免，不是补位判定的一部分。
  void collectPrologueSaveSlots() {
    if (F.empty() || CalleeSaved.empty()) {
      return;
    }
    for (llvm::Instruction &inst : F.getEntryBlock()) {
      if (llvm::isa<llvm::CallBase>(inst)) {
        break;
      }
      auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
      if (store == nullptr) {
        continue;
      }
      if (isRegisterGlobal(store->getPointerOperand()) &&
          registerNameOf(store->getPointerOperand()) == SPName) {
        std::optional<int64_t> delta = spDeltaOfStore(store);
        if (delta && *delta != -8) {
          break;
        }
        continue;
      }
      auto found = PushRecordByStore.find(store);
      if (found == PushRecordByStore.end() || found->second.Register.empty()) {
        continue;
      }
      if (CalleeSaved.count(found->second.Register) == 0) {
        continue;
      }
      PrologueSaveSlots.insert(found->second.Key);
    }
  }

  std::optional<int64_t> spDeltaOfStore(llvm::StoreInst *store) {
    llvm::BasicBlock *block = store->getParent();
    if (block == nullptr) {
      return std::nullopt;
    }
    std::optional<NativeStackAddress> after =
        Addresses.stackPointerBefore(*store);
    if (!after) {
      return std::nullopt;
    }
    for (auto it = store->getIterator(); it != block->begin();) {
      --it;
      auto *previous = llvm::dyn_cast<llvm::StoreInst>(&*it);
      if (previous == nullptr ||
          !isRegisterGlobal(previous->getPointerOperand()) ||
          registerNameOf(previous->getPointerOperand()) != SPName) {
        continue;
      }
      std::optional<NativeStackAddress> before =
          Addresses.stackPointerBefore(*previous);
      if (!before || before->Kind != after->Kind ||
          before->Base != after->Base) {
        return std::nullopt;
      }
      return after->Offset - before->Offset;
    }
    return std::nullopt;
  }

  // 序言补位：callee-saved 保存之后、帧分配之前的一条 -8 register push。
  // 没有 callee-saved 保存时不判：那种 push 更可能是 shrink-wrapped 的真
  // spill，宁可漏掉也不能把真实 save/restore 拆成半对。
  void identifyProloguePad() {
    if (F.empty() || CalleeSaved.empty()) {
      return;
    }
    bool sawCalleeSavedSave = false;
    for (llvm::Instruction &inst : F.getEntryBlock()) {
      if (llvm::isa<llvm::CallBase>(inst)) {
        return;
      }
      auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
      if (store == nullptr) {
        continue;
      }
      if (isRegisterGlobal(store->getPointerOperand()) &&
          registerNameOf(store->getPointerOperand()) == SPName) {
        std::optional<int64_t> delta = spDeltaOfStore(store);
        if (delta && *delta != -8) {
          // 帧分配开始，序言 push 区结束。
          return;
        }
        continue;
      }
      auto found = PushRecordByStore.find(store);
      if (found == PushRecordByStore.end() || found->second.Register.empty()) {
        continue;
      }
      if (CalleeSaved.count(found->second.Register) != 0) {
        sawCalleeSavedSave = true;
        continue;
      }
      if (!sawCalleeSavedSave) {
        continue;
      }
      auto address = Addresses.addressForPointer(store->getPointerOperand());
      if (!address) {
        continue;
      }
      ProloguePadPush = store;
      PadPushSet.insert(store);
      ++Summary.ProloguePadsFound;
      example("PROLOGUE_PAD", "off=" + std::to_string(address->Offset) +
                                  " reg=" + found->second.Register);
      return;
    }
  }

  // -------------------------------------------------------------------------
  // 到达定义
  // -------------------------------------------------------------------------

  bool isLifterHelper(const llvm::CallBase &call) {
    const llvm::Function *callee = call.getCalledFunction();
    if (callee == nullptr) {
      return false;
    }
    llvm::StringRef name = callee->getName();
    return name.starts_with("notdec.") || name.starts_with("llvm.");
  }

  std::optional<NativeStackAddress>
  stackPointerAtBlockEntry(llvm::BasicBlock &block) {
    for (llvm::Instruction &inst : block) {
      if (llvm::isa<llvm::PHINode>(&inst)) {
        continue;
      }
      return Addresses.stackPointerBefore(inst);
    }
    return std::nullopt;
  }

  // 从 before 沿 CFG 反向找 target 槽的到达定义：每个路径遇到第一笔写就停。
  // 真实 call 表示“这个区域已经结束/还没建立”，SP 未知或超出上限表示不能
  // 证明定义集完整；两者都让调用方整体放弃，而不是猜一个定义。
  SlotDefs collectDefs(const NativeStackAddress &target,
                       llvm::Instruction &before) {
    SlotDefs result;
    struct WorkItem {
      llvm::BasicBlock *Block = nullptr;
      llvm::Instruction *Stop = nullptr;
    };
    std::vector<WorkItem> work;
    llvm::SmallPtrSet<llvm::BasicBlock *, 32> visited;
    work.push_back({before.getParent(), &before});
    constexpr size_t MaxBlocks = 64;
    constexpr size_t MaxInstructions = 16384;
    size_t scanned = 0;
    while (!work.empty()) {
      WorkItem item = work.back();
      work.pop_back();
      if (item.Block == nullptr || !visited.insert(item.Block).second) {
        continue;
      }
      if (visited.size() > MaxBlocks) {
        result.Unresolved = true;
        break;
      }
      bool pathStopped = false;
      llvm::Instruction *inst =
          item.Stop ? item.Stop->getPrevNode() : item.Block->getTerminator();
      for (; inst != nullptr; inst = inst->getPrevNode()) {
        if (++scanned > MaxInstructions) {
          result.Unresolved = true;
          pathStopped = true;
          break;
        }
        if (auto *call = llvm::dyn_cast<llvm::CallBase>(inst)) {
          if (!isLifterHelper(*call)) {
            result.BlockedByCall = true;
            pathStopped = true;
            break;
          }
          continue;
        }
        auto *store = llvm::dyn_cast<llvm::StoreInst>(inst);
        if (store == nullptr) {
          continue;
        }
        std::optional<NativeStackAddress> address =
            Addresses.addressForPointer(store->getPointerOperand());
        if (address && *address == target) {
          result.Stores.push_back(store);
          pathStopped = true;
          break;
        }
      }
      if (pathStopped) {
        continue;
      }
      if (!stackPointerAtBlockEntry(*item.Block)) {
        result.Unresolved = true;
        continue;
      }
      for (llvm::BasicBlock *predecessor : llvm::predecessors(item.Block)) {
        work.push_back({predecessor, nullptr});
      }
    }
    return result;
  }

  SlotDefs defsAt(llvm::CallBase *call, const SlotKey &key) {
    auto cacheKey = std::make_pair(call, key);
    auto found = DefsCache.find(cacheKey);
    if (found != DefsCache.end()) {
      return found->second;
    }
    SlotDefs result = collectDefs(addressFromKey(key), *call);
    DefsCache.emplace(cacheKey, result);
    return result;
  }

  // 从 pop 反向找它紧邻的 call。遇到 push 就停：那说明 pop 读的是本条
  // push 的 save/restore，而不是某个调用点的 outgoing 区回收。遇到 call
  // 也停：再往前是更早的区域。
  ReachingCalls collectReachingCalls(llvm::LoadInst &load) {
    ReachingCalls result;
    std::vector<llvm::BasicBlock *> work;
    llvm::SmallPtrSet<llvm::BasicBlock *, 32> visited;
    work.push_back(load.getParent());
    constexpr size_t MaxBlocks = 64;
    while (!work.empty()) {
      llvm::BasicBlock *block = work.back();
      work.pop_back();
      if (block == nullptr || !visited.insert(block).second) {
        continue;
      }
      if (visited.size() > MaxBlocks) {
        result.Unresolved = true;
        break;
      }
      bool pathStopped = false;
      llvm::Instruction *inst = (block == load.getParent())
                                    ? load.getPrevNode()
                                    : block->getTerminator();
      for (; inst != nullptr; inst = inst->getPrevNode()) {
        if (auto *call = llvm::dyn_cast<llvm::CallBase>(inst)) {
          if (!isLifterHelper(*call)) {
            result.Calls.push_back(call);
            pathStopped = true;
            break;
          }
          continue;
        }
        auto *store = llvm::dyn_cast<llvm::StoreInst>(inst);
        if (store != nullptr && PushRecordByStore.count(store) != 0) {
          pathStopped = true;
          break;
        }
      }
      if (pathStopped) {
        continue;
      }
      for (llvm::BasicBlock *predecessor : llvm::predecessors(block)) {
        work.push_back(predecessor);
      }
    }
    return result;
  }

  // -------------------------------------------------------------------------
  // 调用点补位 push
  // -------------------------------------------------------------------------

  void identifyCallsitePads() {
    llvm::SmallPtrSet<llvm::StoreInst *, 16> crossBlockCounted;
    for (llvm::Instruction &inst : llvm::instructions(F)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr) {
        continue;
      }
      llvm::Function *callee = call->getCalledFunction();
      if (callee == nullptr) {
        continue;
      }
      ++Summary.CallsSeen;
      const bool trace = TraceFunction == F.getName();
      auto found = CalleeInfo.find(callee);
      CalleeStackInfo info;
      if (found != CalleeInfo.end()) {
        info = found->second;
      }
      if (info.Variadic) {
        ++Summary.SkippedVariadicCallee;
        continue;
      }
      if (info.Escaped) {
        ++Summary.SkippedEscapedCallee;
        continue;
      }
      if (info.Incomplete) {
        ++Summary.SkippedIncompleteStackInputs;
        if (trace) {
          llvm::errs() << "PADTRACE " << F.getName() << " call="
                       << callee->getName() << " incomplete-stack-inputs\n";
        }
        continue;
      }
      if (!info.Known) {
        ++Summary.SkippedUnknownCallee;
        if (trace) {
          llvm::errs() << "PADTRACE " << F.getName() << " call="
                       << callee->getName() << " unknown-D\n";
        }
        continue;
      }
      // 不论有没有补位槽，先把该调用点的 outgoing 参数区登记下来：
      // 回收 pop 只可能出现在这些槽上（见 header 的不变式）。
      std::optional<NativeStackAddress> sp =
          Addresses.stackPointerBefore(*call);
      if (!sp) {
        ++Summary.SkippedNoStackPointer;
        if (trace) {
          llvm::errs() << "PADTRACE " << F.getName() << " call="
                       << callee->getName() << " D=" << info.Bytes
                       << " no-sp\n";
        }
        continue;
      }
      std::optional<NativeStackAddress> high =
          nativeStackAddressWithOffset(*sp,
                                       static_cast<int64_t>(
                                           llvm::alignTo(info.Bytes, 16)));
      if (!high) {
        continue;
      }
      const bool outgoingEscaped =
          outgoingRegionEscapes(*call, *sp, *high);
      if (!outgoingEscaped) {
        std::vector<SlotKey> region;
        for (int64_t off = 0; off < high->Offset - sp->Offset; off += 8) {
          if (std::optional<NativeStackAddress> slot =
                  nativeStackAddressWithOffset(*sp, off)) {
            region.push_back(slotKey(*slot));
          }
        }
        if (!region.empty()) {
          OutgoingRegionKeys.emplace(call, std::move(region));
        }
      }
      // 补位只在这个调用点的 outgoing 区不是 16 的倍数时存在。
      if (info.Bytes % 16 != 8) {
        continue;
      }
      std::optional<NativeStackAddress> pad =
          nativeStackAddressWithOffset(*sp, static_cast<int64_t>(info.Bytes));
      if (!pad) {
        continue;
      }
      ++Summary.PadSlotsFound;
      if (outgoingEscaped) {
        ++Summary.SkippedOutgoingEscaped;
        if (trace) {
          llvm::errs() << "PADTRACE " << F.getName() << " call="
                       << callee->getName() << " D=" << info.Bytes
                       << " pad_off=" << pad->Offset << " outgoing-escaped\n";
        }
        continue;
      }
      SlotDefs defs = defsAt(call, slotKey(*pad));
      if (defs.Unresolved) {
        ++Summary.PadDefsUnresolved;
        if (trace) {
          llvm::errs() << "PADTRACE " << F.getName() << " call="
                       << callee->getName() << " D=" << info.Bytes
                       << " pad_off=" << pad->Offset << " defs-unresolved\n";
        }
        continue;
      }
      if (defs.Stores.empty()) {
        // sub 形态：补位是纯 SP 调整，没有寄存器污染。
        ++Summary.PadDefsMissing;
        if (trace) {
          llvm::errs() << "PADTRACE " << F.getName() << " call="
                       << callee->getName() << " D=" << info.Bytes
                       << " pad_off=" << pad->Offset << " no-push-store\n";
        }
        continue;
      }
      bool allPush = true;
      for (llvm::StoreInst *store : defs.Stores) {
        auto record = PushRecordByStore.find(store);
        if (record == PushRecordByStore.end() ||
            record->second.Key != slotKey(*pad)) {
          allPush = false;
          break;
        }
      }
      if (!allPush) {
        ++Summary.PadDefsNonPush;
        if (trace) {
          llvm::errs() << "PADTRACE " << F.getName() << " call="
                       << callee->getName() << " D=" << info.Bytes
                       << " pad_off=" << pad->Offset << " defs-non-push\n";
        }
        continue;
      }
      if (defs.Stores.size() > 1) {
        ++Summary.PadPushesSharedDefs;
      }
      std::string registers;
      for (llvm::StoreInst *store : defs.Stores) {
        CallsitePadPushes.insert(store);
        PadPushSet.insert(store);
        if (store->getParent() != call->getParent() &&
            crossBlockCounted.insert(store).second) {
          ++Summary.PadPushesCrossBlock;
        }
        auto record = PushRecordByStore.find(store);
        if (record != PushRecordByStore.end()) {
          if (!registers.empty()) {
            registers += ",";
          }
          registers += record->second.Register.empty()
                           ? std::string("?")
                           : record->second.Register;
        }
      }
      if (trace) {
        llvm::errs() << "PADTRACE " << F.getName() << " call="
                     << callee->getName() << " D=" << info.Bytes
                     << " pad_off=" << pad->Offset
                     << " defs=" << defs.Stores.size()
                     << " push_regs=" << registers
                     << (defs.Stores.size() > 1 ? " shared" : "")
                     << (defs.Stores.front()->getParent() != call->getParent()
                             ? " cross-block"
                             : "")
                     << (defs.BlockedByCall ? " blocked" : "")
                     << "\n";
      }
    }
  }

  // outgoing 区里的指针值一旦作为实参传给 callee，callee 就可能读到补位槽；
  // 这时不能把补位 store 当死值删掉。
  bool outgoingRegionEscapes(llvm::CallBase &call,
                             const NativeStackAddress &low,
                             const NativeStackAddress &high) {
    for (llvm::Use &argument : call.args()) {
      if (valueInRegion(argument.get(), low, high)) {
        return true;
      }
    }
    int64_t span = high.Offset - low.Offset;
    for (int64_t offset = 0; offset < span; offset += 8) {
      std::optional<NativeStackAddress> slot =
          nativeStackAddressWithOffset(low, offset);
      if (!slot) {
        continue;
      }
      SlotDefs defs = defsAt(&call, slotKey(*slot));
      for (llvm::StoreInst *store : defs.Stores) {
        if (valueInRegion(store->getValueOperand(), low, high)) {
          return true;
        }
      }
    }
    return false;
  }

  bool valueInRegion(llvm::Value *value, const NativeStackAddress &low,
                     const NativeStackAddress &high) {
    if (value == nullptr) {
      return false;
    }
    if (value->getType()->isPointerTy()) {
      std::optional<NativeStackAddress> address =
          Addresses.addressForPointer(value);
      if (address && addressInRange(*address, low, high)) {
        return true;
      }
    }
    std::optional<NativeStackAddress> address =
        Addresses.addressForIntegerValue(value);
    return address && addressInRange(*address, low, high);
  }

  // -------------------------------------------------------------------------
  // 回收 pop
  // -------------------------------------------------------------------------

  void collectReclaimCandidates() {
    for (llvm::Instruction &inst : llvm::instructions(F)) {
      auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
      if (load == nullptr || load->isVolatile() || load->isAtomic()) {
        continue;
      }
      std::optional<SlotAccess> access =
          slotAccessAtStackTop(*load, load->getPointerOperand(), Addresses);
      if (!access) {
        continue;
      }
      if (!load->hasOneUse()) {
        if (!isRegisterGlobalUser(load)) {
          continue;
        }
        ++Summary.SkippedMultiUse;
        continue;
      }
      auto *store = llvm::dyn_cast<llvm::StoreInst>(*load->user_begin());
      if (store == nullptr || !isRegisterGlobal(store->getPointerOperand())) {
        continue;
      }
      ++Summary.ReclaimLoadsFound;
      PopRecord record;
      record.Load = load;
      record.RegisterStore = store;
      record.Key = access->Key;
      record.Register = registerNameOf(store->getPointerOperand());
      record.Offset = access->Address.Offset;
      PendingReclaims.push_back(record);
    }
  }

  bool hasSameRegisterPushAt(const SlotKey &key,
                             const std::string &registerName) {
    auto found = PushesBySlot.find(key);
    if (found == PushesBySlot.end()) {
      return false;
    }
    for (llvm::StoreInst *store : found->second) {
      auto record = PushRecordByStore.find(store);
      if (record == PushRecordByStore.end() ||
          record->second.Register.empty()) {
        continue;
      }
      if (PadPushSet.count(store) != 0) {
        continue;
      }
      if (record->second.Register == registerName) {
        return true;
      }
    }
    return false;
  }

  // pop 的值是否可能是它自己寄存器的旧值：看“到达 pop 的那些 call”处该槽的
  // 到达定义里有没有同寄存器的非补位 push。补位 push、常量、别的寄存器都说明
  // pop 的目标寄存器是死的，可以删。没有 call 时看 pop 自己的到达定义（本地
  // spill/restore 或序言补位）。
  void decideReclaims() {
    for (PopRecord &record : PendingReclaims) {
      const bool trace = TraceFunction == F.getName();
      auto tracePop = [&](llvm::StringRef verdict, unsigned calls,
                          unsigned defs) {
        if (!trace) {
          return;
        }
        llvm::errs() << "PADPOP " << F.getName()
                     << " off=" << record.Offset << " reg=" << record.Register
                     << " calls=" << calls << " defs=" << defs << " "
                     << verdict << "\n";
      };
      if (PrologueSaveSlots.count(record.Key) != 0) {
        // 真实 callee-saved restore。
        ++Summary.ReclaimSameRegisterSkipped;
        tracePop("keep=prologue-save", 0, 0);
        continue;
      }
      ReachingCalls reaching = collectReachingCalls(*record.Load);
      if (reaching.Unresolved) {
        record.Unresolved = true;
        ++Summary.ReclaimUnresolvedKept;
        tracePop("keep=reaching-unresolved", reaching.Calls.size(), 0);
        continue;
      }
      llvm::SmallPtrSet<llvm::StoreInst *, 8> defs;
      if (reaching.Calls.empty()) {
        SlotDefs local =
            collectDefs(addressFromKey(record.Key), *record.Load);
        if (local.Unresolved) {
          record.Unresolved = true;
          ++Summary.ReclaimUnresolvedKept;
          tracePop("keep=local-unresolved", 0, local.Stores.size());
          continue;
        }
        record.Blocked = local.BlockedByCall;
        for (llvm::StoreInst *store : local.Stores) {
          defs.insert(store);
        }
      } else {
        for (llvm::CallBase *call : reaching.Calls) {
          SlotDefs callDefs = defsAt(call, record.Key);
          if (callDefs.Unresolved) {
            record.Unresolved = true;
            break;
          }
          if (callDefs.BlockedByCall) {
            record.Blocked = true;
          }
          for (llvm::StoreInst *store : callDefs.Stores) {
            defs.insert(store);
          }
        }
        if (record.Unresolved) {
          ++Summary.ReclaimUnresolvedKept;
          tracePop("keep=defs-unresolved", reaching.Calls.size(), 0);
          continue;
        }
      }
      record.Defs.assign(defs.begin(), defs.end());
      bool keep = false;
      for (llvm::StoreInst *store : defs) {
        auto found = PushRecordByStore.find(store);
        if (found == PushRecordByStore.end() ||
            found->second.Register.empty()) {
          continue;
        }
        if (PadPushSet.count(store) != 0) {
          // 已认定是补位 push：槽里的值不是目标寄存器的旧值。
          continue;
        }
        if (found->second.Register == record.Register) {
          keep = true;
          break;
        }
      }
      if (!keep && record.Blocked &&
          hasSameRegisterPushAt(record.Key, record.Register)) {
        // 被更早的 call 截断的路径上可能还有真实 save/restore，保守保留。
        keep = true;
      }
      if (keep) {
        ++Summary.ReclaimSameRegisterSkipped;
        tracePop("keep=same-reg", reaching.Calls.size(), defs.size());
        continue;
      }
      // 槽必须落在**这个 pop 自己到达的某个调用点**的 outgoing 参数区里，
      // 才可能是“调用后回收栈参数/补位槽”的 pop。区外的栈顶 load 是局部
      // 变量重载（例如 `mov rdi,[rsp]`），它的目标寄存器在调用后还要用，
      // 删掉会让 RDI 失去定义、被误判成 callee 的返回槽。见 header 的不变式。
      bool inOutgoingRegion = false;
      for (llvm::CallBase *call : reaching.Calls) {
        auto regionIt = OutgoingRegionKeys.find(call);
        if (regionIt == OutgoingRegionKeys.end()) {
          continue;
        }
        if (std::find(regionIt->second.begin(), regionIt->second.end(),
                      record.Key) != regionIt->second.end()) {
          inOutgoingRegion = true;
          break;
        }
      }
      if (!inOutgoingRegion) {
        ++Summary.ReclaimNonOutgoingKept;
        tracePop("keep=non-outgoing", reaching.Calls.size(), defs.size());
        continue;
      }
      tracePop("rewrite", reaching.Calls.size(), defs.size());
      record.Rewrite = true;
    }
  }

  // 成对定点：补位 push 和回收 pop 必须同生共死。
  //   - 有存活 load 的补位 push 取消；
  //   - 因补位 push 被取消而失去依据的 pop 也取消。
  void applyPairFixpoint() {
    const bool trace = TraceFunction == F.getName();
    std::map<llvm::LoadInst *, PopRecord *> byLoad;
    for (PopRecord &record : PendingReclaims) {
      byLoad[record.Load] = &record;
    }
    constexpr unsigned MaxIterations = 8;
    for (unsigned iteration = 0; iteration < MaxIterations; ++iteration) {
      bool changed = false;
      llvm::SmallPtrSet<llvm::LoadInst *, 32> rewrittenLoads;
      for (PopRecord &record : PendingReclaims) {
        if (record.Rewrite) {
          rewrittenLoads.insert(record.Load);
        }
      }
      std::vector<llvm::StoreInst *> toUnmark;
      for (llvm::StoreInst *store : PadPushSet) {
        auto found = PushRecordByStore.find(store);
        if (found == PushRecordByStore.end()) {
          continue;
        }
        auto loads = LoadsBySlot.find(found->second.Key);
        if (loads == LoadsBySlot.end()) {
          continue;
        }
        for (llvm::LoadInst *load : loads->second) {
          if (rewrittenLoads.count(load) != 0) {
            continue;
          }
          auto pop = byLoad.find(load);
          if (pop != byLoad.end()) {
            PopRecord *record = pop->second;
            // 只有确实出现在这个 pop 已知到达定义里的 pad 才可能被它读到。
            // 别的调用点的 pad 不会因为这个 pop 保留；Unresolved/Blocked 的
            // 路径最多让 pop 读到 don't-care 值，pop 的目标寄存器是死的。
            if (std::find(record->Defs.begin(), record->Defs.end(), store) !=
                record->Defs.end()) {
              if (trace) {
                llvm::errs() << "PADUNMARK " << F.getName()
                             << " off=" << std::get<2>(found->second.Key)
                             << " witness=kept-pop bb="
                             << load->getParent()->getName() << "\n";
              }
              toUnmark.push_back(store);
              break;
            }
            continue;
          }
          // 不是可删除的 pop：这个 store 一定可观察。
          if (trace) {
            llvm::errs() << "PADUNMARK " << F.getName()
                         << " off=" << std::get<2>(found->second.Key)
                         << " witness=non-pop bb="
                         << load->getParent()->getName() << " inst=";
            load->print(llvm::errs());
            llvm::errs() << "\n";
          }
          toUnmark.push_back(store);
          break;
        }
      }
      for (llvm::StoreInst *store : toUnmark) {
        if (PadPushSet.erase(store)) {
          ++Summary.PairUnmarkedPushes;
          changed = true;
        }
      }
      for (PopRecord &record : PendingReclaims) {
        if (!record.Rewrite) {
          continue;
        }
        for (llvm::StoreInst *def : record.Defs) {
          auto found = PushRecordByStore.find(def);
          if (found == PushRecordByStore.end() ||
              found->second.Register.empty()) {
            continue;
          }
          if (PadPushSet.count(def) == 0 &&
              found->second.Register == record.Register) {
            record.Rewrite = false;
            ++Summary.PairUnrewrittenPops;
            changed = true;
            break;
          }
        }
      }
      if (!changed) {
        break;
      }
    }
    PendingCallsitePushes.clear();
    for (llvm::StoreInst *store : CallsitePadPushes) {
      if (store == ProloguePadPush || PadPushSet.count(store) == 0) {
        continue;
      }
      PendingCallsitePushes.push_back(store);
    }
    PendingProloguePushes.clear();
    if (ProloguePadPush != nullptr && PadPushSet.count(ProloguePadPush) != 0) {
      PendingProloguePushes.push_back(ProloguePadPush);
    }
  }

  static bool isRegisterGlobalUser(const llvm::LoadInst *load) {
    for (const llvm::User *user : load->users()) {
      auto *store = llvm::dyn_cast<llvm::StoreInst>(user);
      if (store != nullptr && isRegisterGlobal(store->getPointerOperand())) {
        return true;
      }
    }
    return false;
  }

  void applyRewrites() {
    llvm::SmallPtrSet<llvm::Instruction *, 32> applied;
    for (llvm::StoreInst *store : PendingCallsitePushes) {
      if (!applied.insert(store).second || store->getParent() == nullptr) {
        continue;
      }
      llvm::Value *value = store->getValueOperand();
      llvm::Value *pointer = store->getPointerOperand();
      store->eraseFromParent();
      ++Summary.PadPushesRewritten;
      llvm::RecursivelyDeleteTriviallyDeadInstructions(value);
      llvm::RecursivelyDeleteTriviallyDeadInstructions(pointer);
    }
    for (llvm::StoreInst *store : PendingProloguePushes) {
      if (!applied.insert(store).second || store->getParent() == nullptr) {
        continue;
      }
      llvm::Value *value = store->getValueOperand();
      llvm::Value *pointer = store->getPointerOperand();
      store->eraseFromParent();
      ++Summary.ProloguePadsRewritten;
      llvm::RecursivelyDeleteTriviallyDeadInstructions(value);
      llvm::RecursivelyDeleteTriviallyDeadInstructions(pointer);
    }
    for (PopRecord &record : PendingReclaims) {
      if (!record.Rewrite) {
        continue;
      }
      if (record.RegisterStore->getParent() == nullptr ||
          record.Load->getParent() == nullptr) {
        continue;
      }
      llvm::Value *pointer = record.Load->getPointerOperand();
      record.RegisterStore->eraseFromParent();
      record.Load->eraseFromParent();
      ++Summary.ReclaimLoadsRewritten;
      llvm::RecursivelyDeleteTriviallyDeadInstructions(pointer);
    }
  }

  llvm::Function &F;
  llvm::GlobalVariable *SP;
  llvm::StringRef SPName;
  const NativeAbiSpec &Abi;
  const std::map<const llvm::Function *, CalleeStackInfo> &CalleeInfo;
  const NativeStackPadSlotOptions &Options;
  NativeStackPadSlotSummary &Summary;
  NativeStackAddressAnalysis Addresses;
  const llvm::DataLayout &Layout;
  std::set<std::string> CalleeSaved;

public:
  void setCalleeSaved(std::set<std::string> registers) {
    CalleeSaved = std::move(registers);
  }

private:
  std::string TraceFunction;
  std::map<SlotKey, std::vector<llvm::LoadInst *>> LoadsBySlot;
  std::map<SlotKey, std::vector<llvm::StoreInst *>> PushesBySlot;
  std::map<llvm::StoreInst *, PushRecord> PushRecordByStore;
  std::map<std::pair<const llvm::CallBase *, SlotKey>, SlotDefs> DefsCache;
  std::set<SlotKey> PrologueSaveSlots;
  // 每个已知 D 的调用点的 outgoing 参数区里所有 8 字节槽。
  // 回收 pop 只可能从它自己到达的那个调用的 outgoing 区里读；区外的栈顶
  // load 是局部变量重载。按调用点分开存，避免把“某个 D=8 调用点的槽”
  // 误用到同地址的另一个 D=0 调用点后面。
  std::map<const llvm::CallBase *, std::vector<SlotKey>> OutgoingRegionKeys;
  llvm::SmallPtrSet<llvm::StoreInst *, 32> PadPushSet;
  llvm::SmallPtrSet<llvm::StoreInst *, 32> CallsitePadPushes;
  llvm::StoreInst *ProloguePadPush = nullptr;
  std::vector<llvm::StoreInst *> PendingCallsitePushes;
  std::vector<llvm::StoreInst *> PendingProloguePushes;
  std::vector<PopRecord> PendingReclaims;
};

} // namespace

NativeStackPadSlotSummary
runNativeStackPadSlotPhase(llvm::Module &module,
                           const NativeStackPadSlotOptions &options) {
  NativeStackPadSlotSummary summary;
  std::optional<NativeAbiSpec> abi = readNativeAbiMetadata(module);
  if (!abi || abi->StackPointerRegister.empty()) {
    return summary;
  }
  // 只支持 x86-64 SysV：8 字节 push/pop、call 点 16 字节对齐、caller 清栈。
  // 32 位 i386（ESP/StackShift=4）等不能用 `D % 16 == 8` 和 8 字节槽模型。
  // 注意不能拿 ABI 的 `extrapop` 当判据：hexx64 的默认 cspec 标成 __stdcall、
  // extrapop=8，但实际是 x86-64 调用者清栈。用指针宽度 + RSP/StackShift 判。
  const bool isX86_64 = abi->StackPointerRegister == "RSP" &&
                        abi->StackShift == 8 &&
                        module.getDataLayout().getPointerSize() == 8;
  if (!isX86_64) {
    ++summary.SkippedUnsupportedAbi;
    return summary;
  }
  // 调用方（NativeStackFrameRewrite）已经跑过 phase 0（帧指针 load 折叠），
  // 这里只做 pad 判定；如果还有无法解析的 RBP 读，computeCalleeStackInfo
  // 会把它标成 Incomplete 并跳过。
  llvm::GlobalVariable *stackPointer =
      findNativeStackPointerGlobal(module, abi->StackPointerRegister);
  if (stackPointer == nullptr) {
    return summary;
  }
  const llvm::DataLayout &layout = module.getDataLayout();
  const std::set<std::string> calleeSaved = calleeSavedRegisters(*abi);

  std::map<const llvm::Function *, CalleeStackInfo> calleeInfo;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    calleeInfo.emplace(&function,
                       computeCalleeStackInfo(function, stackPointer,
                                              abi->StackPointerRegister,
                                              abi->StackShift, layout));
  }

  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    ++summary.FunctionsSeen;
    uint64_t before = summary.PadPushesRewritten + summary.ProloguePadsRewritten +
                      summary.ReclaimLoadsRewritten;
    FunctionProcessor processor(function, stackPointer,
                                abi->StackPointerRegister, *abi, calleeInfo,
                                options, summary);
    processor.setCalleeSaved(calleeSaved);
    processor.run();
    uint64_t after = summary.PadPushesRewritten + summary.ProloguePadsRewritten +
                     summary.ReclaimLoadsRewritten;
    if (after != before) {
      ++summary.FunctionsWithPads;
    }
  }
  return summary;
}

void printNativeStackPadSlotSummary(const NativeStackPadSlotSummary &summary,
                                    llvm::raw_ostream &os) {
  os << "Native stack pad slots: functions=" << summary.FunctionsSeen
     << " with_pads=" << summary.FunctionsWithPads
     << " calls=" << summary.CallsSeen
     << " stack_pushes=" << summary.StackPushesSeen
     << " register_pushes=" << summary.RegisterPushesSeen
     << " skipped_unsupported_abi=" << summary.SkippedUnsupportedAbi
     << " pad_slots=" << summary.PadSlotsFound
     << " pad_pushes=" << summary.PadPushesFound
     << " pad_cross_block=" << summary.PadPushesCrossBlock
     << " pad_shared_defs=" << summary.PadPushesSharedDefs
     << " pad_defs_missing=" << summary.PadDefsMissing
     << " pad_defs_nonpush=" << summary.PadDefsNonPush
     << " pad_defs_unresolved=" << summary.PadDefsUnresolved
     << " pad_observed_skipped=" << summary.SkippedObservedPad
     << " pad_pushes_rewritten=" << summary.PadPushesRewritten
     << " prologue_pads=" << summary.ProloguePadsFound
     << " prologue_rewritten=" << summary.ProloguePadsRewritten
     << " reclaims=" << summary.ReclaimLoadsFound
     << " reclaims_rewritten=" << summary.ReclaimLoadsRewritten
     << " reclaim_same_reg=" << summary.ReclaimSameRegisterSkipped
     << " reclaim_unresolved=" << summary.ReclaimUnresolvedKept
     << " reclaim_non_outgoing=" << summary.ReclaimNonOutgoingKept
     << " pair_unmarked_pushes=" << summary.PairUnmarkedPushes
     << " pair_unrewritten_pops=" << summary.PairUnrewrittenPops
     << " skipped_outgoing_escaped=" << summary.SkippedOutgoingEscaped
     << " skipped_no_sp=" << summary.SkippedNoStackPointer
     << " skipped_unknown_callee=" << summary.SkippedUnknownCallee
     << " skipped_incomplete_stack_inputs="
     << summary.SkippedIncompleteStackInputs
     << " skipped_variadic=" << summary.SkippedVariadicCallee
     << " skipped_escaped=" << summary.SkippedEscapedCallee
     << " skipped_multi_use=" << summary.SkippedMultiUse
     << " skipped_volatile=" << summary.SkippedVolatile << "\n";
}

} // namespace notdec::bin2llvm
