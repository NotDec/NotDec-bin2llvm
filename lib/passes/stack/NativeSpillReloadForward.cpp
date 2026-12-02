#include "notdec-bin2llvm/passes/stack/NativeSpillReloadForward.h"

#include "notdec-bin2llvm/passes/stack/NativeStackAddress.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/raw_ostream.h"

#include <cstdlib>
#include <map>
#include <set>
#include <optional>
#include <tuple>
#include <utility>
#include <vector>

namespace notdec::bin2llvm {

namespace {

struct FrameSlot {
  const llvm::AllocaInst *Base = nullptr;
  int64_t Offset = 0;

  bool operator<(const FrameSlot &other) const {
    return std::tie(Base, Offset) < std::tie(other.Base, other.Offset);
  }
};

// 未逃逸 native frame 的识别。帧对象的地址一旦交给 callee、存进内存或返回，
// 整个函数就不能按未逃逸帧做前向。判定必须沿整数派生的地址链完整走到叶子：
// 允许穿透常量地址派生（cast/GEP/ptrtoint/inttoptr/zext/trunc/add/sub/or），
// 只接受 load/store 的指针操作数与 native_frame.keep 作为终端使用。
// 与 NativeRegisterDemandAnalysis.cpp 的 nativeFrameEscapes() 保持一致。
bool frameEscapes(llvm::AllocaInst &frame) {
  llvm::SmallVector<llvm::Value *, 16> worklist{&frame};
  llvm::SmallPtrSet<llvm::Value *, 16> seen;
  while (!worklist.empty()) {
    llvm::Value *value = worklist.pop_back_val();
    if (!seen.insert(value).second) {
      continue;
    }
    for (llvm::User *user : value->users()) {
      if (auto *cast = llvm::dyn_cast<llvm::BitCastInst>(user)) {
        if (cast->getOperand(0) != value) {
          return true;
        }
        worklist.push_back(cast);
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::AddrSpaceCastInst>(user)) {
        if (cast->getOperand(0) != value) {
          return true;
        }
        worklist.push_back(cast);
        continue;
      }
      if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(user)) {
        if (gep->getPointerOperand() != value) {
          return true;
        }
        worklist.push_back(gep);
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::PtrToIntInst>(user)) {
        if (cast->getOperand(0) != value) {
          return true;
        }
        worklist.push_back(cast);
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::IntToPtrInst>(user)) {
        if (cast->getOperand(0) != value) {
          return true;
        }
        worklist.push_back(cast);
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::ZExtInst>(user)) {
        if (cast->getOperand(0) != value) {
          return true;
        }
        worklist.push_back(cast);
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::TruncInst>(user)) {
        if (cast->getOperand(0) != value) {
          return true;
        }
        worklist.push_back(cast);
        continue;
      }
      if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(user)) {
        // 只允许与常量做 add/sub/or：非常量二元运算可能把帧地址与任意值
        // 混合，无法再证明它仍是帧内偏移。
        bool constantDerived = false;
        if (binary->getOperand(0) == value) {
          constantDerived =
              llvm::isa<llvm::ConstantInt>(binary->getOperand(1));
        } else if (binary->getOperand(1) == value) {
          constantDerived =
              llvm::isa<llvm::ConstantInt>(binary->getOperand(0));
        }
        if (!constantDerived ||
            (binary->getOpcode() != llvm::Instruction::Add &&
             binary->getOpcode() != llvm::Instruction::Sub &&
             binary->getOpcode() != llvm::Instruction::Or)) {
          return true;
        }
        worklist.push_back(binary);
        continue;
      }
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(user)) {
        if (load->getPointerOperand() != value) {
          return true;
        }
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(user)) {
        // 作为 value 存进内存就是逃逸；只有 pointer 操作数是允许的终端使用。
        if (store->getPointerOperand() != value ||
            store->getValueOperand() == value) {
          return true;
        }
        continue;
      }
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(user)) {
        llvm::Function *callee = call->getCalledFunction();
        if (callee != nullptr &&
            callee->getName() == "notdec.register.native_frame.keep" &&
            llvm::is_contained(call->args(), value)) {
          continue;
        }
        return true;
      }
      // ret / phi / select / 普通 call / 其他内建：一律逃逸。
      return true;
    }
  }
  return false;
}

bool frameObjectEscapes(llvm::Function &function) {
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&instruction);
    if (alloca == nullptr || !alloca->hasName() ||
        !alloca->getName().starts_with("notdec_stack.native")) {
      continue;
    }
    if (frameEscapes(*alloca)) {
      return true;
    }
  }
  return false;
}

bool hasRegisterAccessMetadata(const llvm::Value *value) {
  auto *instruction = llvm::dyn_cast<llvm::Instruction>(value);
  return instruction != nullptr &&
         instruction->getMetadata("notdec.register.access") != nullptr;
}

bool isRegisterValue(
    llvm::Value *value,
    const llvm::DenseSet<const llvm::GlobalVariable *> &registerGlobals) {
  if (auto *load = llvm::dyn_cast<llvm::LoadInst>(value)) {
    auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
        load->getPointerOperand()->stripPointerCasts());
    if (global != nullptr && registerGlobals.count(global) != 0) {
      return true;
    }
  }
  if (auto *call = llvm::dyn_cast<llvm::CallBase>(value)) {
    llvm::Function *callee = call->getCalledFunction();
    if (callee != nullptr &&
        callee->getName().starts_with("notdec.partial_read.")) {
      return true;
    }
  }
  return hasRegisterAccessMetadata(value);
}

bool isRegisterReload(
    llvm::LoadInst *load,
    const llvm::DenseSet<const llvm::GlobalVariable *> &registerGlobals) {
  for (llvm::User *user : load->users()) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(user);
    if (store == nullptr || store->getValueOperand() != load) {
      continue;
    }
    auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
        store->getPointerOperand()->stripPointerCasts());
    if (global != nullptr && registerGlobals.count(global) != 0) {
      return true;
    }
  }
  return false;
}

std::optional<FrameSlot> slotOf(const NativeStackAddressAnalysis &analysis,
                                llvm::Value *pointer) {
  std::optional<NativeStackAddress> address =
      analysis.addressForPointer(pointer);
  if (!address || address->Kind != NativeStackAddressKind::NativeFrame ||
      address->Base == nullptr) {
    return std::nullopt;
  }
  auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(address->Base);
  if (alloca == nullptr) {
    return std::nullopt;
  }
  return FrameSlot{alloca, address->Offset};
}

llvm::Value *resolveForwarded(llvm::Value *value,
                              const std::map<llvm::Value *, llvm::Value *>
                                  &forwarded) {
  llvm::SmallPtrSet<llvm::Value *, 8> seen;
  while (value != nullptr && seen.insert(value).second) {
    auto it = forwarded.find(value);
    if (it == forwarded.end()) {
      break;
    }
    value = it->second;
  }
  return value;
}

// 帧槽访问按字节区间建模。跨块保存/恢复前向只允许整槽、无重叠的访问：
// 同 alloca 上不同 offset 的写（例如 8 字节保存 + 4 字节部分写）可能在
// 字节上重叠，不能当成同一个槽前向，也不能删除其中任何一个 store。
struct ByteRange {
  int64_t Begin = 0;
  int64_t End = 0;
};

std::optional<ByteRange> byteRangeOf(const llvm::DataLayout &layout,
                                     const FrameSlot &slot,
                                     llvm::Type *type) {
  llvm::TypeSize size = layout.getTypeStoreSize(type);
  if (size.isScalable()) {
    return std::nullopt;
  }
  return ByteRange{slot.Offset,
                   slot.Offset + static_cast<int64_t>(size.getFixedValue())};
}

// 区间未知（可扩展向量等）时保守地视为重叠。
bool byteRangesOverlap(const std::optional<ByteRange> &a,
                       const std::optional<ByteRange> &b) {
  if (!a || !b) {
    return true;
  }
  return a->Begin < b->End && b->Begin < a->End;
}

bool hasOverlappingStore(
    const llvm::StoreInst *candidate, const FrameSlot &slot,
    const std::map<const llvm::AllocaInst *,
                   std::vector<std::pair<const llvm::StoreInst *, FrameSlot>>>
        &allStores,
    const llvm::DataLayout &layout) {
  std::optional<ByteRange> candidateRange =
      byteRangeOf(layout, slot, candidate->getValueOperand()->getType());
  auto it = allStores.find(slot.Base);
  if (it == allStores.end()) {
    return false;
  }
  for (const auto &[other, otherSlot] : it->second) {
    if (other == candidate) {
      continue;
    }
    if (byteRangesOverlap(
            candidateRange,
            byteRangeOf(layout, otherSlot,
                        other->getValueOperand()->getType()))) {
      return true;
    }
  }
  return false;
}

bool hasOverlappingLoad(
    const llvm::StoreInst *store, const FrameSlot &slot,
    const std::map<const llvm::AllocaInst *,
                   std::vector<std::pair<const llvm::LoadInst *, FrameSlot>>>
        &allLoads,
    const llvm::DataLayout &layout) {
  std::optional<ByteRange> storeRange =
      byteRangeOf(layout, slot, store->getValueOperand()->getType());
  auto it = allLoads.find(slot.Base);
  if (it == allLoads.end()) {
    return false;
  }
  for (const auto &[load, loadSlot] : it->second) {
    if (byteRangesOverlap(
            storeRange,
            byteRangeOf(layout, loadSlot, load->getType()))) {
      return true;
    }
  }
  return false;
}

uint64_t forwardFunction(
    llvm::Function &function, llvm::GlobalVariable *stackPointer,
    llvm::StringRef stackPointerName,
    const llvm::DenseSet<const llvm::GlobalVariable *> &registerGlobals,
    NativeSpillReloadForwardSummary &summary, bool forwardCrossBlockSaves) {
  if (frameObjectEscapes(function)) {
    ++summary.SkippedEscapedFunctions;
    if (std::getenv("NOTDEC_TRACE_SPILL") != nullptr) {
      llvm::errs() << "SPILL skip function=" << function.getName()
                   << " reason=frame_escapes\n";
    }
    return 0;
  }
  NativeStackAddressAnalysis analysis(function, stackPointer,
                                      stackPointerName);
  std::vector<std::pair<llvm::LoadInst *, llvm::Value *>> replacements;
  std::map<llvm::Value *, llvm::Value *> forwarded;
  for (llvm::BasicBlock &block : function) {
    std::map<FrameSlot, llvm::Value *> available;
    for (llvm::Instruction &instruction : block) {
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
        if (store->isVolatile() || store->isAtomic()) {
          continue;
        }
        if (!isRegisterValue(store->getValueOperand(), registerGlobals)) {
          continue;
        }
        std::optional<FrameSlot> slot =
            slotOf(analysis, store->getPointerOperand());
        if (!slot) {
          continue;
        }
        available[*slot] =
            resolveForwarded(store->getValueOperand(), forwarded);
        ++summary.StoresSeen;
        continue;
      }
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
        if (load->isVolatile() || load->isAtomic()) {
          ++summary.SkippedVolatile;
          continue;
        }
        std::optional<FrameSlot> slot =
            slotOf(analysis, load->getPointerOperand());
        if (!slot) {
          continue;
        }
        ++summary.LoadsSeen;
        if (!isRegisterReload(load, registerGlobals)) {
          continue;
        }
        auto it = available.find(*slot);
        if (it == available.end()) {
          continue;
        }
        llvm::Value *value = resolveForwarded(it->second, forwarded);
        if (value == load) {
          continue;
        }
        if (value->getType() != load->getType()) {
          ++summary.SkippedTypeMismatch;
          continue;
        }
        forwarded[load] = value;
        replacements.emplace_back(load, value);
      }
    }
  }
  std::set<llvm::StoreInst *> forwardedSaveStores;
  if (forwardCrossBlockSaves) {
  // 跨块保存/恢复：callee-saved 的 prologue/epilogue 存的是寄存器入口值，
  // 恢复 load 却在 exit 块。同一帧槽只有一个 store、且该 store 支配全部
  // load 时，可以把 load 直接换成 store 的值（SSA 值 / 入口读），保存/恢复
  // 对就整对消失；否则进入 SSA 后它会被当成真寄存器读（fortune 的 RBX/RBP/
  // R12-R15 入口读）。
  {
    const llvm::DataLayout &layout = function.getParent()->getDataLayout();
    llvm::DominatorTree dominator(function);
    std::map<FrameSlot, llvm::StoreInst *> singleStore;
    std::map<FrameSlot, std::vector<llvm::LoadInst *>> slotLoads;
    // 按 alloca 记录全部 store（含 volatile/atomic）的字节区间，用于判断
    // 候选保存 store 是否与同帧其它写有部分重叠。
    std::map<const llvm::AllocaInst *,
             std::vector<std::pair<const llvm::StoreInst *, FrameSlot>>>
        allStores;
    for (llvm::BasicBlock &block : function) {
      for (llvm::Instruction &instruction : block) {
        if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
          std::optional<FrameSlot> slot =
              slotOf(analysis, store->getPointerOperand());
          if (!slot) {
            continue;
          }
          allStores[slot->Base].emplace_back(store, *slot);
          if (store->isVolatile() || store->isAtomic()) {
            continue;
          }
          auto [it, inserted] = singleStore.emplace(*slot, store);
          if (!inserted) {
            it->second = nullptr; // 多个写：放弃该槽
          }
          continue;
        }
        if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
          if (load->isVolatile() || load->isAtomic()) {
            continue;
          }
          std::optional<FrameSlot> slot =
              slotOf(analysis, load->getPointerOperand());
          if (!slot) {
            continue;
          }
          slotLoads[*slot].push_back(load);
        }
      }
    }
    for (auto &[slot, store] : singleStore) {
      if (store == nullptr) {
        continue;
      }
      auto loadsIt = slotLoads.find(slot);
      if (loadsIt == slotLoads.end()) {
        continue;
      }
      llvm::Value *stored = resolveForwarded(store->getValueOperand(), forwarded);
      // 跨块保存/恢复只针对 callee-saved 寄存器值。非寄存器的局部变量初始化
      // （例如 store i64 0）不是保存/恢复对，绝不能跨调用前向。
      if (!isRegisterValue(stored, registerGlobals)) {
        continue;
      }
      // 同 alloca 上任何字节重叠的其它 store 都说明该槽可能被部分覆盖；此时
      // 不能把整槽值前向到恢复 load，否则会读到被覆盖后的语义。
      if (hasOverlappingStore(store, slot, allStores, layout)) {
        continue;
      }
      bool allDomininated = true;
      for (llvm::LoadInst *load : loadsIt->second) {
        if (!dominator.dominates(store, load)) {
          allDomininated = false;
          break;
        }
      }
      if (!allDomininated) {
        continue;
      }
      bool forwardedAny = false;
      for (llvm::LoadInst *load : loadsIt->second) {
        if (stored->getType() != load->getType()) {
          ++summary.SkippedTypeMismatch;
          continue;
        }
        if (std::getenv("NOTDEC_TRACE_SPILL") != nullptr) {
          llvm::errs() << "SPILL forward-cross-block function="
                       << function.getName() << " load=" << load->getName()
                       << "\n";
        }
        load->replaceAllUsesWith(stored);
        load->eraseFromParent();
        ++summary.Forwards;
        forwardedAny = true;
      }
      if (forwardedAny) {
        forwardedSaveStores.insert(store);
      }
    }
  }

  }
  // 同块 spill/reload 前向与跨块保存/恢复是两个独立开关：forwardCrossBlockSaves
  // 只控制 callee-saved 的跨块保存/恢复，不能把同块转发一起关掉（旧单测和
  // 旧路径都依赖同块转发）。
  for (auto &[load, value] : replacements) {
    value = resolveForwarded(value, forwarded);
    if (value == load || load->getParent() == nullptr) {
      continue;
    }
    if (std::getenv("NOTDEC_TRACE_SPILL") != nullptr) {
      llvm::errs() << "SPILL forward function=" << function.getName()
                   << " load=" << load->getName() << " value=";
      value->printAsOperand(llvm::errs(), false);
      llvm::errs() << "\n";
    }
    load->replaceAllUsesWith(value);
    load->eraseFromParent();
    ++summary.Forwards;
  }
  if (forwardCrossBlockSaves) {
  // 只删除确实承载了上面跨块前向替换的保存 store，并且必须确认该槽已经
  // 没有任何剩余 reader。绝不能按"单次写 + 无 load"的泛化条件删除：调用点
  // 的传出栈实参槽（fortune i386 的 fwrite 第 2/3/4 参、exit 第 1 参）同样
  // 是单次写且函数内无 load，但它们的读者在 callee 里，删掉就是静默丢参数。
  {
    const llvm::DataLayout &layout = function.getParent()->getDataLayout();
    std::map<FrameSlot, llvm::StoreInst *> singleStore;
    for (llvm::BasicBlock &block : function) {
      for (llvm::Instruction &instruction : block) {
        auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
        if (store == nullptr) {
          continue;
        }
        std::optional<FrameSlot> slot =
            slotOf(analysis, store->getPointerOperand());
        if (!slot) {
          continue;
        }
        auto [it, inserted] = singleStore.emplace(*slot, store);
        if (!inserted) {
          it->second = nullptr;
        }
      }
    }
    // 剩余 reader 按字节区间判断：即使 load 的 offset 与保存 store 不完全
    // 相同，只要字节重叠就说明该 store 仍被读取，不能删除。
    std::map<const llvm::AllocaInst *,
             std::vector<std::pair<const llvm::LoadInst *, FrameSlot>>>
        allLoads;
    for (llvm::BasicBlock &block : function) {
      for (llvm::Instruction &instruction : block) {
        auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction);
        if (load == nullptr) {
          continue;
        }
        std::optional<FrameSlot> loadSlot =
            slotOf(analysis, load->getPointerOperand());
        if (!loadSlot) {
          continue;
        }
        allLoads[loadSlot->Base].emplace_back(load, *loadSlot);
      }
    }
    for (auto &[slot, store] : singleStore) {
      if (store == nullptr || store->getParent() == nullptr ||
          forwardedSaveStores.count(store) == 0) {
        continue;
      }
      if (!hasOverlappingLoad(store, slot, allLoads, layout)) {
        store->eraseFromParent();
      }
    }
  }
  }
  return replacements.size();
}

} // namespace

NativeSpillReloadForwardSummary
forwardNativeSpillReloads(
    llvm::Module &module, llvm::StringRef stackPointerName,
    llvm::ArrayRef<llvm::GlobalVariable *> registerGlobals,
    bool forwardCrossBlockSaves) {
  NativeSpillReloadForwardSummary summary;
  if (stackPointerName.empty()) {
    return summary;
  }
  llvm::GlobalVariable *stackPointer =
      findNativeStackPointerGlobal(module, stackPointerName);
  if (stackPointer == nullptr) {
    return summary;
  }
  llvm::DenseSet<const llvm::GlobalVariable *> registerSet(
      registerGlobals.begin(), registerGlobals.end());
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    ++summary.FunctionsSeen;
    forwardFunction(function, stackPointer, stackPointerName, registerSet,
                    summary, forwardCrossBlockSaves);
  }
  return summary;
}

void printNativeSpillReloadForwardSummary(
    const NativeSpillReloadForwardSummary &summary, llvm::raw_ostream &os) {
  os << "Native spill/reload forwarding: functions=" << summary.FunctionsSeen
     << " stores=" << summary.StoresSeen << " loads=" << summary.LoadsSeen
     << " forwards=" << summary.Forwards
     << " skipped_escaped_functions=" << summary.SkippedEscapedFunctions
     << " skipped_type_mismatch=" << summary.SkippedTypeMismatch
     << " skipped_volatile=" << summary.SkippedVolatile << "\n";
}

} // namespace notdec::bin2llvm
