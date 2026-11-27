#include "notdec-bin2llvm/passes/stack/NativeStackPadSlot.h"

#include "core/NotDecMetadata.h"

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
  // Known=false 表示 D 不可靠（外部函数、变参、栈地址逃逸）。
  bool Known = false;
  uint64_t Bytes = 0;
  bool Variadic = false;
  bool Escaped = false;
};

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
  if (function.isVarArg() || function.hasMetadata("notdec.vararg")) {
    info.Variadic = true;
    return info;
  }
  NativeStackAddressAnalysis addresses(function, stackPointer, stackPointerName);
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
  (void)sawStackInput;
  info.Known = true;
  info.Bytes = extent;
  return info;
}

// ---------------------------------------------------------------------------
// 单个函数
// ---------------------------------------------------------------------------

struct PendingErase {
  llvm::Instruction *Instruction = nullptr;
  llvm::Value *DeadOperand = nullptr;
};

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
    // 先把所有 pop 形态的 load 归类：补位槽的“没有存活读者”要用到它。
    // 真正删不删在 identifyReclaims 里决定——那之前要先知道哪些 push 是补位 push，
    // 才能区分“同寄存器的补位 push”（pop 可删）和“同寄存器的真实保存”（不能删）。
    collectReclaimCandidates();
    identifyCallsitePads();
    identifyProloguePad();
    buildNonPadPushRegisters();
    identifyReclaims();
    if (Options.Rewrite) {
      applyRewrites();
    }
  }

private:
  struct PushRecord {
    llvm::StoreInst *Store = nullptr;
    SlotKey Key;
    std::string Register;
  };

  struct PopRecord {
    llvm::LoadInst *Load = nullptr;
    llvm::StoreInst *RegisterStore = nullptr;
    SlotKey Key;
    std::string Register;
    int64_t Offset = 0;
  };

  void example(llvm::StringRef kind, llvm::StringRef detail) {
    if (!Options.PrintExamples || Summary.ExamplesPrinted >= Options.MaxExamples) {
      return;
    }
    ++Summary.ExamplesPrinted;
    llvm::errs() << kind << " fn=" << F.getName() << " " << detail << "\n";
  }

  void collectSlotFacts() {
    for (llvm::Instruction &inst : llvm::instructions(F)) {
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        if (store->isVolatile() || store->isAtomic()) {
          ++Summary.SkippedVolatile;
          continue;
        }
        auto *value = llvm::dyn_cast<llvm::LoadInst>(store->getValueOperand());
        if (value == nullptr || value->isVolatile() || value->isAtomic() ||
            !isRegisterGlobal(value->getPointerOperand())) {
          continue;
        }
        std::optional<SlotAccess> access =
            slotAccessAtStackTop(*store, store->getPointerOperand(), Addresses);
        if (!access) {
          continue;
        }
        ++Summary.RegisterPushesSeen;
        if (TraceFunction == F.getName()) {
          llvm::errs() << "PADPUSH fn=" << F.getName()
                       << " off=" << access->Address.Offset
                       << " reg=" << registerNameOf(value->getPointerOperand())
                       << "\n";
        }
        PushRecord record;
        record.Store = store;
        record.Key = access->Key;
        record.Register = registerNameOf(value->getPointerOperand());
        PushRecordByStore[store] = record;
      }
    }
    collectPrologueSaveSlots();
    // 记下每个槽上的所有 load：补位槽的判定要用“还有没有存活的读者”。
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

  void identifyCallsitePads() {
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
      if (!info.Known) {
        ++Summary.SkippedUnknownCallee;
        if (trace) {
          llvm::errs() << "PADTRACE " << F.getName() << " call="
                       << callee->getName() << " unknown-D\n";
        }
        continue;
      }
      // 补位只在这个调用点的 outgoing 区不是 16 的倍数时存在。
      if (info.Bytes % 16 != 8) {
        continue;
      }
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
      std::optional<NativeStackAddress> pad =
          nativeStackAddressWithOffset(*sp, static_cast<int64_t>(info.Bytes));
      if (!pad) {
        continue;
      }
      ++Summary.PadSlotsFound;
      // 最近的、写这个槽的 store 才算这个调用点的补位 push。
      llvm::StoreInst *push = findPushStoreBefore(*call, *pad);
      if (push == nullptr) {
        // sub 形态：补位是纯 SP 调整，没有寄存器污染。
        if (trace) {
          llvm::errs() << "PADTRACE " << F.getName() << " call="
                       << callee->getName() << " D=" << info.Bytes
                       << " pad_off=" << pad->Offset << " no-push-store\n";
        }
        continue;
      }
      if (trace) {
        llvm::errs() << "PADTRACE " << F.getName() << " call="
                     << callee->getName() << " D=" << info.Bytes
                     << " pad_off=" << pad->Offset << " push_reg="
                     << PushRecordByStore[push].Register << "\n";
      }
      if (slotHasSurvivingLoad(slotKey(*pad)) &&
          !slotReadOnlyByPops(slotKey(*pad))) {
        ++Summary.SkippedObservedPad;
        if (trace) {
          llvm::LoadInst *witness = firstSurvivingLoad(slotKey(*pad));
          llvm::errs() << "PADTRACE " << F.getName() << " call="
                       << callee->getName() << " pad_off=" << pad->Offset
                       << " observed_skip";
          if (witness != nullptr) {
            llvm::errs() << " witness_bb="
                         << witness->getParent()->getName() << " witness=";
            witness->print(llvm::errs());
          }
          llvm::errs() << "\n";
        }
        continue;
      }
      ++Summary.PadPushesFound;
      example("CALLSITE_PAD",
              "callee=" + callee->getName().str() + " D=" +
                  std::to_string(info.Bytes) + " off=" +
                  std::to_string(pad->Offset) + " reg=" +
                  PushRecordByStore[push].Register);
      PendingCallsitePushes.push_back(push);
    }
  }

  // 提升器自己的 helper（notdec.* / llvm.*）不算真实调用，不能截断扫描：
  // 参数装载会夹着一堆 partial_read/partial_write。
  static bool isLifterHelper(const llvm::CallBase &call) {
    const llvm::Function *callee = call.getCalledFunction();
    if (callee == nullptr) {
      return false;
    }
    llvm::StringRef name = callee->getName();
    return name.starts_with("notdec.") || name.starts_with("llvm.");
  }

  llvm::StoreInst *findPushStoreBefore(llvm::CallBase &call,
                                       const NativeStackAddress &pad) {
    llvm::BasicBlock *block = call.getParent();
    if (block == nullptr) {
      return nullptr;
    }
    for (auto it = call.getIterator(); it != block->begin();) {
      --it;
      llvm::Instruction &inst = *it;
      if (auto *other = llvm::dyn_cast<llvm::CallBase>(&inst)) {
        // 真实的调用会切断这个调用点的 outgoing 区建立过程；提升器 helper 不会。
        if (!isLifterHelper(*other)) {
          return nullptr;
        }
        continue;
      }
      auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
      if (store == nullptr) {
        continue;
      }
      auto found = PushRecordByStore.find(store);
      if (found == PushRecordByStore.end()) {
        continue;
      }
      std::optional<NativeStackAddress> address =
          Addresses.addressForPointer(store->getPointerOperand());
      if (address && *address == pad) {
        return store;
      }
    }
    return nullptr;
  }

  // 序言里（帧分配之前）的那些 register push 是 callee-saved 的真实保存：
  // 它们的槽在尾声一定会被读回来，永远不能当回收处理。
  void collectPrologueSaveSlots() {
    if (F.empty()) {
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
          // 帧分配开始，序言 push 区结束。
          break;
        }
        continue;
      }
      auto found = PushRecordByStore.find(store);
      if (found == PushRecordByStore.end()) {
        continue;
      }
      // 只有 callee-saved 的序言 push 才是“一定会在尾声读回来”的保存。
      // 没有 callee-saved 集合时保守地把全部序言 push 都算进去。
      if (!CalleeSaved.empty() &&
          CalleeSaved.count(found->second.Register) == 0) {
        continue;
      }
      PrologueSaveSlots.insert(found->second.Key);
    }
  }

  // 一条写 SP 的 store 的增量。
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

  void identifyProloguePad() {
    if (F.empty() || CalleeSaved.empty()) {
      // 没有 callee-saved 集合时无法区分“补位”和“真实保存”，整体跳过。
      return;
    }
    // 序言补位 = callee-saved 保存之后、帧分配之前的一条 -8 register push，
    // 且它的槽没有存活的读者。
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
          return;
        }
        continue;
      }
      auto found = PushRecordByStore.find(store);
      if (found == PushRecordByStore.end()) {
        continue;
      }
      if (CalleeSaved.count(found->second.Register) != 0) {
        continue;
      }
      std::optional<NativeStackAddress> address =
          Addresses.addressForPointer(store->getPointerOperand());
      if (!address) {
        continue;
      }
      // 与调用点补位同一套判据：除了回收 pop 之外没有别的读者。
      SlotKey key = slotKey(*address);
      if (slotHasSurvivingLoad(key) && !slotReadOnlyByPops(key)) {
        continue;
      }
      ++Summary.ProloguePadsFound;
      example("PROLOGUE_PAD", "off=" + std::to_string(address->Offset) +
                                  " reg=" + found->second.Register);
      PendingProloguePushes.push_back(store);
      return;
    }
  }


  // 槽上的读全部是 pop 形态（地址==当时的 SP，值只喂一次寄存器写）时，这个
  // 槽只可能被“回收”读。付不起代价的那些 pop（目标寄存器同名、或落在
  // canary 失败这类不可达路径里）读到的也就是补位槽里的垃圾。
  bool slotReadOnlyByPops(const SlotKey &key) {
    auto found = LoadsBySlot.find(key);
    if (found == LoadsBySlot.end()) {
      return true;
    }
    for (llvm::LoadInst *load : found->second) {
      if (ReclaimLoadsToRemove.count(load) != 0) {
        continue;
      }
      std::optional<NativeStackAddress> address =
          Addresses.addressForPointer(load->getPointerOperand());
      std::optional<NativeStackAddress> sp =
          Addresses.stackPointerBefore(*load);
      if (!address || !sp || *address != *sp || !load->hasOneUse()) {
        return false;
      }
      auto *store = llvm::dyn_cast<llvm::StoreInst>(*load->user_begin());
      if (store == nullptr || !isRegisterGlobal(store->getPointerOperand())) {
        return false;
      }
    }
    return true;
  }

  llvm::LoadInst *firstSurvivingLoad(const SlotKey &key) {
    auto found = LoadsBySlot.find(key);
    if (found == LoadsBySlot.end()) {
      return nullptr;
    }
    for (llvm::LoadInst *load : found->second) {
      if (ReclaimLoadsToRemove.count(load) == 0) {
        return load;
      }
    }
    return nullptr;
  }

  // 槽上还有没有“存活”的读者：已被判定要删掉的 reclaim load 不算。
  bool slotHasSurvivingLoad(const SlotKey &key) {
    auto found = LoadsBySlot.find(key);
    if (found == LoadsBySlot.end()) {
      return false;
    }
    for (llvm::LoadInst *load : found->second) {
      if (ReclaimLoadsToRemove.count(load) == 0) {
        return true;
      }
    }
    return false;
  }


  // 函数级同寄存器 push：覆盖非 entry 的序言（shrink-wrapped）和共享尾声。
  // 局部配对只看当前块 + 直接前驱，会漏掉 push 在远端块、pop 在共享尾声的
  // 真实 save/restore（FUN_100ec0：push 在 bb_100ec5，pop 在 bb_100f01）。
  // 只统计“非补位”的 push：共享补位槽上的同寄存器 pad push 不应该让 pop 保留，
  // 否则 FUN_334770 那种一个槽被多个调用点共用的形态就永远删不掉。
  bool slotHasNonPadSameRegisterPush(const SlotKey &key,
                                     const std::string &reg) const {
    auto found = NonPadPushRegistersBySlot.find(key);
    return found != NonPadPushRegistersBySlot.end() &&
           found->second.count(reg) != 0;
  }

  void buildNonPadPushRegisters() {
    std::set<llvm::StoreInst *> padPushes;
    for (llvm::StoreInst *store : PendingCallsitePushes) {
      padPushes.insert(store);
    }
    for (llvm::StoreInst *store : PendingProloguePushes) {
      padPushes.insert(store);
    }
    NonPadPushRegistersBySlot.clear();
    for (const auto &[store, record] : PushRecordByStore) {
      if (padPushes.count(store) != 0) {
        continue;
      }
      NonPadPushRegistersBySlot[record.Key].insert(record.Register);
    }
  }

  bool pushOfSameRegisterNear(llvm::Instruction &pop, const SlotKey &key,
                              const std::string &reg) {
    llvm::BasicBlock *block = pop.getParent();
    if (block == nullptr) {
      return false;
    }
    if (blockWritesSlotWithRegister(*block, key, reg, &pop)) {
      return true;
    }
    for (llvm::BasicBlock *predecessor : llvm::predecessors(block)) {
      if (blockWritesSlotWithRegister(*predecessor, key, reg, nullptr)) {
        return true;
      }
    }
    return false;
  }

  bool blockWritesSlotWithRegister(llvm::BasicBlock &block, const SlotKey &key,
                                   const std::string &reg,
                                   const llvm::Instruction *before) {
    for (llvm::Instruction &inst : block) {
      if (before != nullptr && &inst == before) {
        break;
      }
      auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
      if (store == nullptr) {
        continue;
      }
      auto found = PushRecordByStore.find(store);
      if (found == PushRecordByStore.end() || found->second.Key != key) {
        continue;
      }
      if (found->second.Register == reg) {
        return true;
      }
    }
    return false;
  }

  // 第一遍：只找 pop 形态的 load（load [SP] + store @REG），不决定删不删。
  // 把它们放进 ReclaimLoadsToRemove，让后续补位槽判定不把 pop 自身当成
  // “存活读者”；真正的删除在 identifyReclaims 里由 push 的性质决定。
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
      ReclaimLoadsToRemove.insert(load);
      PendingReclaims.push_back(record);
    }
  }

  // 第二遍：在补位 push 已经识别出来之后，决定哪些 pop 真的可以删。
  void identifyReclaims() {
    std::vector<PopRecord> pending;
    pending.reserve(PendingReclaims.size());
    for (const PopRecord &record : PendingReclaims) {
      // 序言保存槽：尾声的 pop 是真恢复，永远不动。
      if (PrologueSaveSlots.count(record.Key) != 0) {
        ++Summary.ReclaimSameRegisterSkipped;
        continue;
      }
      // 槽里存过同一个寄存器的非补位 push：这是真实的 save/restore，或至少
      // 不能证明是补位回收。局部配对先覆盖常见情形；函数级集合兜底非 entry
      // 序言和共享尾声（FUN_100ec0）。保守起见宁可保留，不误删。
      if (pushOfSameRegisterNear(*record.Load, record.Key, record.Register) ||
          slotHasNonPadSameRegisterPush(record.Key, record.Register)) {
        ++Summary.ReclaimSameRegisterSkipped;
        continue;
      }
      example("RECLAIM",
              "off=" + std::to_string(record.Offset) + " reg=" + record.Register);
      pending.push_back(record);
    }
    PendingReclaims = std::move(pending);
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
    // 调用点补位 push：删掉 store，保留 SP 更新。
    for (llvm::StoreInst *store : PendingCallsitePushes) {
      if (store->getParent() == nullptr) {
        continue;
      }
      llvm::Value *value = store->getValueOperand();
      llvm::Value *pointer = store->getPointerOperand();
      store->eraseFromParent();
      ++Summary.PadPushesRewritten;
      llvm::RecursivelyDeleteTriviallyDeadInstructions(value);
      llvm::RecursivelyDeleteTriviallyDeadInstructions(pointer);
    }
    // 序言补位 push。
    for (llvm::StoreInst *store : PendingProloguePushes) {
      if (store->getParent() == nullptr) {
        continue;
      }
      llvm::Value *value = store->getValueOperand();
      llvm::Value *pointer = store->getPointerOperand();
      store->eraseFromParent();
      ++Summary.ProloguePadsRewritten;
      llvm::RecursivelyDeleteTriviallyDeadInstructions(value);
      llvm::RecursivelyDeleteTriviallyDeadInstructions(pointer);
    }
    // 回收：删掉 load 和寄存器写，保留 SP 更新。补位 push/pop 是同一个假
    // 内存往返的两端；`Rewrite=true` 就一起删，没有只删 push 的模式。
    // 真实 save/restore 在 identifyReclaims 里已经排除。
    for (const PopRecord &record : PendingReclaims) {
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
  // 所有 pop 形态的 load；补位槽判定把它们当“非观察读”，避免 pop 自己把槽否掉。
  // 真正删除的集合是 PendingReclaims（identifyReclaims 过滤后的结果）。
  llvm::SmallPtrSet<llvm::LoadInst *, 16> ReclaimLoadsToRemove;
  std::set<SlotKey> PrologueSaveSlots;
  std::map<SlotKey, std::set<std::string>> NonPadPushRegistersBySlot;
  std::map<llvm::StoreInst *, PushRecord> PushRecordByStore;
  std::vector<llvm::StoreInst *> PendingCallsitePushes;
  std::vector<llvm::StoreInst *> PendingProloguePushes;
  std::vector<PopRecord> PendingReclaims;
};

} // namespace

NativeStackPadSlotSummary
runNativeStackPadSlot(llvm::Module &module,
                      const NativeStackPadSlotOptions &options) {
  NativeStackPadSlotSummary summary;
  std::optional<NativeAbiSpec> abi = readNativeAbiMetadata(module);
  if (!abi || abi->StackPointerRegister.empty()) {
    return summary;
  }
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
     << " register_pushes=" << summary.RegisterPushesSeen
     << " pad_slots=" << summary.PadSlotsFound
     << " pad_pushes=" << summary.PadPushesFound
     << " pad_observed_skipped=" << summary.SkippedObservedPad
     << " pad_pushes_rewritten=" << summary.PadPushesRewritten
     << " prologue_pads=" << summary.ProloguePadsFound
     << " prologue_rewritten=" << summary.ProloguePadsRewritten
     << " reclaims=" << summary.ReclaimLoadsFound
     << " reclaims_rewritten=" << summary.ReclaimLoadsRewritten
     << " reclaim_same_reg=" << summary.ReclaimSameRegisterSkipped
     << " skipped_no_sp=" << summary.SkippedNoStackPointer
     << " skipped_unknown_callee=" << summary.SkippedUnknownCallee
     << " skipped_variadic=" << summary.SkippedVariadicCallee
     << " skipped_escaped=" << summary.SkippedEscapedCallee
     << " skipped_multi_use=" << summary.SkippedMultiUse
     << " skipped_volatile=" << summary.SkippedVolatile << "\n";
}

} // namespace notdec::bin2llvm
