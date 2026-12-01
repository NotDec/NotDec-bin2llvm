#include "notdec-bin2llvm/passes/stack/NativeSpillReloadForward.h"

#include "notdec-bin2llvm/passes/stack/NativeStackAddress.h"

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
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

llvm::AllocaInst *frameAllocaOf(llvm::Value *value) {
  value = value->stripPointerCasts();
  if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(value)) {
    if (alloca->hasName() &&
        alloca->getName().starts_with("notdec_stack.native")) {
      return alloca;
    }
    return nullptr;
  }
  if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(value)) {
    return frameAllocaOf(gep->getPointerOperand());
  }
  return nullptr;
}

// 帧对象是否逃逸。keep 是 marker，不算真实 escape；ptrtoint/inttoptr/
// 常量地址运算交给 NativeStackAddressAnalysis 判断。其他把帧指针交给
// callee、存进内存或返回的用法一律保守跳过。
bool frameObjectEscapes(llvm::Function &function) {
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    for (llvm::Use &operand : instruction.operands()) {
      llvm::Value *value = operand.get();
      if (frameAllocaOf(value) == nullptr) {
        continue;
      }
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
        if (load->getPointerOperand() == value) {
          continue;
        }
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
        if (store->getPointerOperand() == value) {
          continue;
        }
        return true;
      }
      if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(&instruction)) {
        if (gep->getPointerOperand() == value) {
          continue;
        }
      }
      if (auto *cast = llvm::dyn_cast<llvm::BitCastInst>(&instruction)) {
        if (cast->getOperand(0) == value) {
          continue;
        }
      }
      if (auto *cast =
              llvm::dyn_cast<llvm::AddrSpaceCastInst>(&instruction)) {
        if (cast->getOperand(0) == value) {
          continue;
        }
      }
      if (llvm::isa<llvm::PtrToIntInst>(instruction) ||
          llvm::isa<llvm::IntToPtrInst>(instruction) ||
          llvm::isa<llvm::BinaryOperator>(instruction)) {
        continue;
      }
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(&instruction)) {
        llvm::Function *callee = call->getCalledFunction();
        if (callee != nullptr &&
            callee->getName() == "notdec.register.native_frame.keep") {
          continue;
        }
      }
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
    llvm::DominatorTree dominator(function);
    std::map<FrameSlot, llvm::StoreInst *> singleStore;
    std::map<FrameSlot, std::vector<llvm::LoadInst *>> slotLoads;
    for (llvm::BasicBlock &block : function) {
      for (llvm::Instruction &instruction : block) {
        if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
          if (store->isVolatile() || store->isAtomic()) {
            continue;
          }
          std::optional<FrameSlot> slot =
              slotOf(analysis, store->getPointerOperand());
          if (!slot) {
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
    for (auto &[slot, store] : singleStore) {
      if (store == nullptr || store->getParent() == nullptr ||
          forwardedSaveStores.count(store) == 0) {
        continue;
      }
      bool hasReader = false;
      for (llvm::BasicBlock &block : function) {
        for (llvm::Instruction &instruction : block) {
          auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction);
          if (load == nullptr) {
            continue;
          }
          std::optional<FrameSlot> loadSlot =
              slotOf(analysis, load->getPointerOperand());
          if (loadSlot && loadSlot->Base == slot.Base &&
              loadSlot->Offset == slot.Offset) {
            hasReader = true;
            break;
          }
        }
        if (hasReader) {
          break;
        }
      }
      if (!hasReader) {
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
