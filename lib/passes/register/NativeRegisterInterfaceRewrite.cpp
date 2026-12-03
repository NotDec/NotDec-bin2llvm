#include "notdec-bin2llvm/passes/register/NativeRegisterInterfaceRewrite.h"

#include "RegisterEliminationInternal.h"
#include "RegisterSummaryInternal.h"

#include "notdec-bin2llvm/intrinsics/NativeRegisterBoundary.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialRead.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialWrite.h"
#include "notdec-bin2llvm/passes/register/NativeRegisterDemandAnalysis.h"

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
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/InstCombine/InstCombine.h"
#include "llvm/Transforms/Scalar/BDCE.h"
#include "llvm/Transforms/Scalar/SimplifyCFG.h"
#include "llvm/Transforms/IPO/StripDeadPrototypes.h"
#include "llvm/Transforms/Utils/Local.h"

#include <algorithm>
#include <limits>
#include <map>
#include <set>
#include <string>
#include <vector>

namespace notdec::bin2llvm {

namespace {

namespace {

// 计算"alloca 指针 + 常量偏移"的字节偏移；解析不出来返回 false。
// 整数形态的帧地址（lifter 的 `ptrtoint(gep)` 链）：`add/sub` 常量偏移、
// `ptrtoint(帧指针)` 都能折回 (frame, offset)。用于穿透 ptrtoint/inttoptr。
bool integerFrameOffset(llvm::Value *value, const llvm::AllocaInst *alloca,
                        int64_t &offset);

bool constantAllocaOffset(llvm::Value *pointer, const llvm::AllocaInst *alloca,
                          int64_t &offset) {
  offset = 0;
  llvm::Value *current = pointer;
  for (unsigned depth = 0; depth < 16; ++depth) {
    if (current == alloca) {
      return true;
    }
    if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(current)) {
      if (gep->getPointerOperandType() !=
          llvm::PointerType::get(alloca->getContext(), 0)) {
        return false;
      }
      llvm::APInt accumulated(alloca->getModule()
                                  ->getDataLayout()
                                  .getIndexTypeSizeInBits(gep->getType()),
                              0);
      llvm::APInt variable;
      if (!gep->accumulateConstantOffset(alloca->getModule()->getDataLayout(),
                                         accumulated)) {
        return false;
      }
      offset += static_cast<int64_t>(accumulated.getSExtValue());
      current = gep->getPointerOperand();
      continue;
    }
    if (auto *cast = llvm::dyn_cast<llvm::BitCastInst>(current)) {
      current = cast->getOperand(0);
      continue;
    }
    if (auto *cast = llvm::dyn_cast<llvm::AddrSpaceCastInst>(current)) {
      current = cast->getOperand(0);
      continue;
    }
    if (auto *toPtr = llvm::dyn_cast<llvm::IntToPtrInst>(current)) {
      return integerFrameOffset(toPtr->getOperand(0), alloca, offset);
    }
    return false;
  }
  return false;
}

bool integerFrameOffset(llvm::Value *value, const llvm::AllocaInst *alloca,
                        int64_t &offset) {
  offset = 0;
  llvm::Value *current = value;
  for (unsigned depth = 0; depth < 16; ++depth) {
    if (auto *toInt = llvm::dyn_cast<llvm::PtrToIntInst>(current)) {
      return constantAllocaOffset(toInt->getPointerOperand(), alloca, offset);
    }
    if (auto *zext = llvm::dyn_cast<llvm::ZExtInst>(current)) {
      int64_t base = 0;
      if (!integerFrameOffset(zext->getOperand(0), alloca, base)) {
        return false;
      }
      unsigned bits = zext->getOperand(0)->getType()->getIntegerBitWidth();
      if (bits < 64) {
        base &= static_cast<int64_t>((1ULL << bits) - 1ULL);
      }
      offset = base;
      return true;
    }
    if (auto *trunc = llvm::dyn_cast<llvm::TruncInst>(current)) {
      int64_t base = 0;
      if (!integerFrameOffset(trunc->getOperand(0), alloca, base)) {
        return false;
      }
      unsigned bits = trunc->getType()->getIntegerBitWidth();
      if (bits < 64) {
        base &= static_cast<int64_t>((1ULL << bits) - 1ULL);
      }
      offset = base;
      return true;
    }
    if (auto *bin = llvm::dyn_cast<llvm::BinaryOperator>(current)) {
      if (bin->getOpcode() == llvm::Instruction::Add ||
          bin->getOpcode() == llvm::Instruction::Sub ||
          bin->getOpcode() == llvm::Instruction::Or) {
        int64_t base = 0;
        if (integerFrameOffset(bin->getOperand(0), alloca, base)) {
          if (auto *constant =
                  llvm::dyn_cast<llvm::ConstantInt>(bin->getOperand(1))) {
            int64_t delta = static_cast<int64_t>(constant->getSExtValue());
            if (bin->getOpcode() == llvm::Instruction::Add) {
              offset = base + delta;
            } else if (bin->getOpcode() == llvm::Instruction::Sub) {
              offset = base - delta;
            } else {
              offset = base | delta;
            }
            return true;
          }
        }
      }
    }
    return false;
  }
  return false;
}

// 已证保留的 callee-saved 寄存器：ABI 声明为 unaffected，且 Phase 2 的
// 被观察位事实证明该函数不改写它（MayBeDefined=0）。默认模式只要求低 8 位
// 没有作为入口值被使用（中段/高位读不会成为形参）；sound 模式要求整寄存器
// MayUseEntry=0。只有这类寄存器的入口保存链才可以当作死保存清理。
std::map<std::string, std::set<std::string>>
collectPreservedCalleeSavedRegisters(const AbiFacts &abi,
                                     const NativeRegisterDemandSummary &demand,
                                     bool sound = false) {
  std::map<std::string, std::set<std::string>> preserved;
  for (const NativeRegisterDemandFunctionFacts &function : demand.Functions) {
    for (const auto &[name, registerFacts] : function.Registers) {
      if (abi.Unaffected.count(name) == 0 || name == abi.StackPointer) {
        continue;
      }
      if (!registerFacts.MayBeDefined.isZero()) {
        continue;
      }
      // 保守模式（默认）只要求"低 8 位没有作为入口值被使用"：中段/高位读
      // 不会成为形参，保存链仍可证明是死保存。sound 模式保持整寄存器
      // MayUseEntry 必须为 0。
      const llvm::APInt &use = registerFacts.MayUseEntry;
      bool blocksPreserved = false;
      if (sound) {
        blocksPreserved = !use.isZero();
      } else if (use.getBitWidth() != 0) {
        llvm::APInt lowByte = llvm::APInt::getLowBitsSet(
            use.getBitWidth(), std::min<unsigned>(8, use.getBitWidth()));
        blocksPreserved = !(use & lowByte).isZero();
      }
      if (blocksPreserved) {
        continue;
      }
      preserved[function.FunctionName].insert(name);
    }
  }
  return preserved;
}

using FrameStoreRange =
    std::pair<llvm::StoreInst *, std::pair<int64_t, uint64_t>>;

// 逃逸指针直接指到的槽不能被当作死保存删掉。区间按 [offset, offset+size)
// 判断；escape 偏移落在这个区间内即保护整条 store。
bool storeRangeContainsEscapedPointer(
    const std::pair<int64_t, uint64_t> &range,
    llvm::ArrayRef<int64_t> escapedPtrOffsets) {
  const int64_t end = range.first + static_cast<int64_t>(range.second);
  for (int64_t offset : escapedPtrOffsets) {
    if (offset >= range.first && offset < end) {
      return true;
    }
  }
  return false;
}

bool rangesOverlap(int64_t lhsOffset, uint64_t lhsSize, int64_t rhsOffset,
                   uint64_t rhsSize) {
  return lhsOffset < rhsOffset + static_cast<int64_t>(rhsSize) &&
         rhsOffset < lhsOffset + static_cast<int64_t>(lhsSize);
}

using FrameStoresByBlock =
    std::map<const llvm::BasicBlock *, std::vector<FrameStoreRange>>;

bool isPurePreservedCalleeSavedSaveValue(
    llvm::Value *value, llvm::AllocaInst *frame,
    const FrameStoresByBlock &stores,
    llvm::ArrayRef<int64_t> escapedPtrOffsets,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const std::set<std::string> &preserved,
    llvm::SmallPtrSetImpl<llvm::Value *> &visiting);

// 帧 load 的到达写证明：只沿 load 之前的反向 CFG 找覆盖
// [loadOffset, loadOffset+loadSize) 的最近写。load 之后对同槽的复用写不在
// 反向路径上，绝不能被当成 load 的写入者（hexx64 尾合块弹栈后的局部变量复用
// 就是被旧的全函数 store 扫描误伤的）。每条到达入口的路径都必须被完整覆盖，
// 预算 256 个块；撞预算返回 false。
bool frameLoadReadsPureReachingStores(
    llvm::LoadInst &load, int64_t loadOffset, uint64_t loadSize,
    llvm::AllocaInst *frame, const FrameStoresByBlock &stores,
    llvm::ArrayRef<int64_t> escapedPtrOffsets,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const std::set<std::string> &preserved,
    llvm::SmallPtrSetImpl<llvm::Value *> &visiting) {
  if (loadSize == 0 || loadSize > 64 || load.getParent() == nullptr) {
    return false;
  }
  const llvm::DataLayout &layout = load.getModule()->getDataLayout();
  const uint64_t initialMask =
      loadSize == 64 ? ~0ULL : ((1ULL << loadSize) - 1ULL);
  bool sawStore = false;
  bool impure = false;
  auto scanBlock = [&](llvm::BasicBlock *block, llvm::Instruction *before,
                       uint64_t &mask) -> bool {
    if (block == nullptr) {
      return false;
    }
    for (auto it = block->rbegin(); it != block->rend(); ++it) {
      llvm::Instruction &inst = *it;
      if (before != nullptr && !inst.comesBefore(before)) {
        continue;
      }
      auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
      if (store == nullptr) {
        continue;
      }
      int64_t begin = 0;
      if (!constantAllocaOffset(store->getPointerOperand(), frame, begin)) {
        continue;
      }
      uint64_t storeSize =
          layout.getTypeStoreSize(store->getValueOperand()->getType())
              .getFixedValue();
      if (storeSize == 0 ||
          !rangesOverlap(begin, storeSize, loadOffset, loadSize)) {
        continue;
      }
      sawStore = true;
      if (!isPurePreservedCalleeSavedSaveValue(
              store->getValueOperand(), frame, stores, escapedPtrOffsets, units,
              preserved, visiting)) {
        impure = true;
        return false;
      }
      const int64_t overlapBegin = std::max(begin, loadOffset);
      const int64_t overlapEnd =
          std::min(begin + static_cast<int64_t>(storeSize),
                   loadOffset + static_cast<int64_t>(loadSize));
      for (int64_t byte = overlapBegin; byte < overlapEnd; ++byte) {
        mask &= ~(1ULL << (byte - loadOffset));
      }
      if (mask == 0) {
        return true;
      }
    }
    return false;
  };

  uint64_t mask = initialMask;
  if (scanBlock(load.getParent(), &load, mask)) {
    return sawStore;
  }
  if (impure) {
    return false;
  }
  if (predecessors(load.getParent()).empty()) {
    return false;
  }
  llvm::SmallVector<std::pair<llvm::BasicBlock *, uint64_t>, 32> worklist;
  std::set<std::pair<llvm::BasicBlock *, uint64_t>> visited;
  for (llvm::BasicBlock *predecessor : predecessors(load.getParent())) {
    worklist.push_back({predecessor, mask});
  }
  unsigned budget = 256;
  while (!worklist.empty()) {
    if (budget == 0) {
      return false;
    }
    --budget;
    auto [block, stateMask] = worklist.pop_back_val();
    if (block == nullptr || !visited.insert({block, stateMask}).second) {
      continue;
    }
    uint64_t currentMask = stateMask;
    if (scanBlock(block, nullptr, currentMask)) {
      continue;
    }
    if (impure) {
      return false;
    }
    if (predecessors(block).empty()) {
      return false;
    }
    for (llvm::BasicBlock *predecessor : predecessors(block)) {
      worklist.push_back({predecessor, currentMask});
    }
  }
  return sawStore;
}

// store 的值是否只是"已证保留的 callee-saved 寄存器保存链"：直接 load 该
// 寄存器全局；或从本帧任意常量偏移读回（该区间没有直接取址逃逸，且 load
// 之前的到达写全部递归满足本条件）；或所有 incoming 都来自同一条保存链的
// PHI/Select；或位拆分重组的 ZExt/Trunc/Or/Shl(const)/LShr(const)。
// 循环通过 visiting 截断；共享子值在递归返回后移出 visiting，避免把 DAG
// 误判成环。
bool isPurePreservedCalleeSavedSaveValue(
    llvm::Value *value, llvm::AllocaInst *frame,
    const FrameStoresByBlock &stores,
    llvm::ArrayRef<int64_t> escapedPtrOffsets,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const std::set<std::string> &preserved,
    llvm::SmallPtrSetImpl<llvm::Value *> &visiting) {
  if (value == nullptr || !visiting.insert(value).second) {
    return false;
  }
  bool pure = false;
  if (auto *load = llvm::dyn_cast<llvm::LoadInst>(value)) {
    if (load->isVolatile() || load->isAtomic()) {
      pure = false;
    } else if (auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
                   load->getPointerOperand()->stripPointerCasts())) {
      auto unitIt = units.find(global);
      pure = unitIt != units.end() &&
             preserved.count(unitIt->second.Name) != 0;
    } else {
      int64_t loadOffset = 0;
      if (constantAllocaOffset(load->getPointerOperand(), frame, loadOffset)) {
        uint64_t loadSize =
            load->getModule()
                ->getDataLayout()
                .getTypeStoreSize(load->getType())
                .getFixedValue();
        if (!storeRangeContainsEscapedPointer({loadOffset, loadSize},
                                              escapedPtrOffsets)) {
          pure = frameLoadReadsPureReachingStores(
              *load, loadOffset, loadSize, frame, stores, escapedPtrOffsets,
              units, preserved, visiting);
        }
      }
    }
  } else if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
    pure = true;
    for (llvm::Value *incoming : phi->incoming_values()) {
      if (incoming == phi) {
        continue;
      }
      if (!isPurePreservedCalleeSavedSaveValue(
              incoming, frame, stores, escapedPtrOffsets, units, preserved,
              visiting)) {
        pure = false;
        break;
      }
    }
  } else if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
    pure = isPurePreservedCalleeSavedSaveValue(
               select->getTrueValue(), frame, stores, escapedPtrOffsets, units,
               preserved, visiting) &&
           isPurePreservedCalleeSavedSaveValue(
               select->getFalseValue(), frame, stores, escapedPtrOffsets,
               units, preserved, visiting);
  } else if (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
    if (cast->getOpcode() == llvm::Instruction::ZExt ||
        cast->getOpcode() == llvm::Instruction::Trunc) {
      pure = isPurePreservedCalleeSavedSaveValue(
          cast->getOperand(0), frame, stores, escapedPtrOffsets, units,
          preserved, visiting);
    }
  } else if (auto *bin = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
    switch (bin->getOpcode()) {
    case llvm::Instruction::Or: {
      bool sawNonConstant = false;
      pure = true;
      for (llvm::Value *operand : bin->operand_values()) {
        if (llvm::isa<llvm::Constant>(operand)) {
          continue;
        }
        sawNonConstant = true;
        if (!isPurePreservedCalleeSavedSaveValue(
                operand, frame, stores, escapedPtrOffsets, units, preserved,
                visiting)) {
          pure = false;
          break;
        }
      }
      pure = pure && sawNonConstant;
      break;
    }
    case llvm::Instruction::Shl:
    case llvm::Instruction::LShr:
      if (llvm::isa<llvm::Constant>(bin->getOperand(1))) {
        pure = isPurePreservedCalleeSavedSaveValue(
            bin->getOperand(0), frame, stores, escapedPtrOffsets, units,
            preserved, visiting);
      }
      break;
    default:
      break;
    }
  }
  visiting.erase(value);
  return pure;
}

// native frame 的死保存消除：入口寄存器只被保存进帧槽、而该槽从来没有被读过
// 时，这条 store（和它的入口读）没有任何语义。
uint64_t eraseDeadNativeFrameSaves(
    llvm::Module &module,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const std::map<std::string, std::set<std::string>> &preservedCalleeSaved) {
  uint64_t erased = 0;
  bool changed = true;
  while (changed) {
    changed = false;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    const std::set<std::string> *preserved = nullptr;
    auto preservedIt = preservedCalleeSaved.find(function.getName().str());
    if (preservedIt != preservedCalleeSaved.end()) {
      preserved = &preservedIt->second;
    }
    std::vector<llvm::AllocaInst *> frames;
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&inst);
      if (alloca == nullptr) {
        continue;
      }
      for (llvm::User *user : alloca->users()) {
        auto *call = llvm::dyn_cast<llvm::CallInst>(user);
        if (call != nullptr && call->getCalledFunction() != nullptr &&
            call->getCalledFunction()->getName() ==
                "notdec.register.native_frame.keep") {
          frames.push_back(alloca);
          break;
        }
      }
    }
    for (llvm::AllocaInst *frame : frames) {
      // 收集该帧的所有指针使用；只有常量偏移的 load/store/GEP 才可分析。
      std::vector<std::pair<int64_t, uint64_t>> loadRanges;
      std::vector<std::pair<llvm::StoreInst *, std::pair<int64_t, uint64_t>>>
          stores;
      // 被 ptrtoint 直接取址的常量偏移：即使整数只用于比较，也保守保护
      // 该槽；若随调用逃逸，该槽上的保存链绝不能删。
      std::vector<int64_t> escapedPtrOffsets;
      bool escaped = false;
      // 有 load 无法折算到常量偏移：逃逸帧的常量槽集合不完整，一条都不删。
      bool hasUnknownLoad = false;
      // 帧经非 ptrtoint 通道逃逸且偏移未知（直接传指针、存进别的内存等）。
      bool hasUnknownEscape = false;
      std::vector<llvm::Value *> worklist(frame->users().begin(),
                                          frame->users().end());
      std::set<llvm::Value *> seen;
      while (!worklist.empty()) {
        llvm::Value *user = worklist.back();
        worklist.pop_back();
        if (!seen.insert(user).second) {
          continue;
        }
        // 地址比较不读写槽内容。死比较（如 add rsp 后的标志比较）以前会把
        // 整帧误判成逃逸，放过全部死保存。
        if (llvm::isa<llvm::ICmpInst>(user)) {
          continue;
        }
        if (auto *cast = llvm::dyn_cast<llvm::BitCastInst>(user)) {
          worklist.insert(worklist.end(), cast->users().begin(),
                          cast->users().end());
          continue;
        }
        if (auto *toInt = llvm::dyn_cast<llvm::PtrToIntInst>(user)) {
          int64_t offset = 0;
          if (!constantAllocaOffset(toInt->getPointerOperand(), frame, offset)) {
            escaped = true;
            hasUnknownEscape = true;
            continue;
          }
          escapedPtrOffsets.push_back(offset);
          worklist.insert(worklist.end(), toInt->users().begin(),
                          toInt->users().end());
          continue;
        }
        if (auto *toPtr = llvm::dyn_cast<llvm::IntToPtrInst>(user)) {
          int64_t offset = 0;
          if (!constantAllocaOffset(toPtr, frame, offset)) {
            escaped = true;
            hasUnknownEscape = true;
            continue;
          }
          worklist.insert(worklist.end(), toPtr->users().begin(),
                          toPtr->users().end());
          continue;
        }
        if (auto *zext = llvm::dyn_cast<llvm::ZExtInst>(user)) {
          int64_t offset = 0;
          if (!integerFrameOffset(zext, frame, offset)) {
            escaped = true;
            hasUnknownEscape = true;
            continue;
          }
          worklist.insert(worklist.end(), zext->users().begin(),
                          zext->users().end());
          continue;
        }
        if (auto *trunc = llvm::dyn_cast<llvm::TruncInst>(user)) {
          int64_t offset = 0;
          if (!integerFrameOffset(trunc, frame, offset)) {
            escaped = true;
            hasUnknownEscape = true;
            continue;
          }
          worklist.insert(worklist.end(), trunc->users().begin(),
                          trunc->users().end());
          continue;
        }
        if (auto *bin = llvm::dyn_cast<llvm::BinaryOperator>(user)) {
          if ((bin->getOpcode() == llvm::Instruction::Add ||
               bin->getOpcode() == llvm::Instruction::Sub ||
               bin->getOpcode() == llvm::Instruction::Or) &&
              llvm::isa<llvm::ConstantInt>(bin->getOperand(1))) {
            worklist.insert(worklist.end(), bin->users().begin(),
                            bin->users().end());
            continue;
          }
          escaped = true;
          hasUnknownEscape = true;
          continue;
        }
        if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(user)) {
          int64_t offset = 0;
          if (!constantAllocaOffset(gep, frame, offset)) {
            escaped = true;
            hasUnknownEscape = true;
            continue;
          }
          worklist.insert(worklist.end(), gep->users().begin(),
                          gep->users().end());
          continue;
        }
        if (auto *load = llvm::dyn_cast<llvm::LoadInst>(user)) {
          // 死 load 不算"槽被读过"：接口重建把 callee-saved 的恢复值丢掉后，
          // 恢复 load 还在但已经没人用；它会把保存 store 连带入口读一起吊住
          // （fortune 的 RBX/RBP/R12-R15 入口读就是这么来的）。
          if (load->use_empty()) {
            continue;
          }
          int64_t offset = 0;
          if (!constantAllocaOffset(load->getPointerOperand(), frame, offset)) {
            escaped = true;
            hasUnknownLoad = true;
            continue;
          }
          loadRanges.emplace_back(
              offset, module.getDataLayout().getTypeStoreSize(
                          load->getType()).getFixedValue());
          continue;
        }
        if (auto *store = llvm::dyn_cast<llvm::StoreInst>(user)) {
          int64_t offset = 0;
          if (!constantAllocaOffset(store->getPointerOperand(), frame,
                                    offset)) {
            escaped = true;
            hasUnknownEscape = true;
            continue;
          }
          stores.push_back(
              {store, {offset, module.getDataLayout()
                                   .getTypeStoreSize(store->getValueOperand()
                                                         ->getType())
                                   .getFixedValue()}});
          continue;
        }
        if (auto *call = llvm::dyn_cast<llvm::CallInst>(user)) {
          if (call->getCalledFunction() != nullptr &&
              call->getCalledFunction()->getName() ==
                  "notdec.register.native_frame.keep") {
            continue;
          }
          // 调用把帧地址带出本函数：逐个记录能折回常量偏移的实参，供
          // "该槽是否被直接取址"的保守判断；一个都折不出来就整帧放弃清理。
          bool sawFrameOperand = false;
          for (llvm::Value *operand : call->operands()) {
            int64_t offset = 0;
            if (constantAllocaOffset(operand, frame, offset) ||
                integerFrameOffset(operand, frame, offset)) {
              escapedPtrOffsets.push_back(offset);
              sawFrameOperand = true;
            }
          }
          escaped = true;
          if (!sawFrameOperand) {
            hasUnknownEscape = true;
          }
          continue;
        }
        escaped = true;
        hasUnknownEscape = true;
      }
      // 逃逸帧的未知 load/escape 只阻止"普通 store"清理；已证保留的
      // callee-saved 保存链仍可按下述逐条判据删除（没有 preserved 集合时
      // 整帧没有可删目标，直接跳过）。
      if (escaped && (hasUnknownLoad || hasUnknownEscape) && preserved == nullptr) {
        continue;
      }
      // 按块预分组，避免每个帧 load 都全函数扫一遍 store（大函数上退化成
      // O(stores * loads)）。删除 store 时同步从索引里摘掉，防止后续递归
      // 引用已释放的指令。
      FrameStoresByBlock storesByBlock;
      for (const FrameStoreRange &entry : stores) {
        storesByBlock[entry.first->getParent()].push_back(entry);
      }
      auto forgetStore = [&](llvm::StoreInst *store) {
        auto blockIt = storesByBlock.find(store->getParent());
        if (blockIt == storesByBlock.end()) {
          return;
        }
        std::vector<FrameStoreRange> &blockStores = blockIt->second;
        blockStores.erase(
            std::remove_if(blockStores.begin(), blockStores.end(),
                           [&](const FrameStoreRange &candidate) {
                             return candidate.first == store;
                           }),
            blockStores.end());
      };
      for (auto &[store, range] : stores) {
        bool read = false;
        for (auto &[loadOffset, loadSize] : loadRanges) {
          if (range.first < loadOffset + static_cast<int64_t>(loadSize) &&
              loadOffset < range.first + static_cast<int64_t>(range.second)) {
            read = true;
            break;
          }
        }
        if (read) {
          continue;
        }
        llvm::Value *storedValue = store->getValueOperand();
        if (!escaped) {
          forgetStore(store);
          store->eraseFromParent();
          llvm::RecursivelyDeleteTriviallyDeadInstructions(storedValue);
          ++erased;
          changed = true;
          continue;
        }
        // 逃逸帧不能按"本帧没读过"删普通 store：逃逸 callee 可能读该槽。
        // 只删已证保留 callee-saved 寄存器的入口保存链，且该槽没有被
        // ptrtoint/调用等直接取址；低偏移局部缓冲区的未知 load/escape 不
        // 影响高位保存槽的这条判据。
        if (preserved == nullptr ||
            storeRangeContainsEscapedPointer(range, escapedPtrOffsets)) {
          continue;
        }
        llvm::SmallPtrSet<llvm::Value *, 8> visiting;
        if (!isPurePreservedCalleeSavedSaveValue(
                storedValue, frame, storesByBlock, escapedPtrOffsets, units,
                *preserved, visiting)) {
          continue;
        }
        forgetStore(store);
        store->eraseFromParent();
        llvm::RecursivelyDeleteTriviallyDeadInstructions(storedValue);
        ++erased;
        changed = true;
      }
    }
  }
  }
  return erased;
}

} // namespace

void runInterfaceSimplification(llvm::Module &module) {
  llvm::LoopAnalysisManager loopAnalysis;
  llvm::FunctionAnalysisManager functionAnalysis;
  llvm::CGSCCAnalysisManager cgsccAnalysis;
  llvm::ModuleAnalysisManager moduleAnalysis;
  llvm::PassBuilder builder;
  builder.registerModuleAnalyses(moduleAnalysis);
  builder.registerCGSCCAnalyses(cgsccAnalysis);
  builder.registerFunctionAnalyses(functionAnalysis);
  builder.registerLoopAnalyses(loopAnalysis);
  builder.crossRegisterProxies(loopAnalysis, functionAnalysis, cgsccAnalysis,
                               moduleAnalysis);
  llvm::FunctionPassManager passes;
  passes.addPass(llvm::InstCombinePass());
  passes.addPass(llvm::BDCEPass());
  passes.addPass(llvm::InstCombinePass());
  passes.addPass(llvm::SimplifyCFGPass());
  for (llvm::Function &function : module) {
    if (!function.isDeclaration()) {
      passes.run(function, functionAnalysis);
    }
  }
  // 不能跑 GlobalDCE：库（例如 hexx64）里的函数可能全是 internal linkage，
  // 只被 !notdec.relocation.function_pointer / 导出表元数据引用，IR 里没有
  // 根，GlobalDCE 会把整个模块删空。这里只做无副作用的声明清理。
  llvm::ModulePassManager modulePasses;
  modulePasses.addPass(llvm::StripDeadPrototypesPass());
  modulePasses.run(module, moduleAnalysis);
}

// !notdec.callsite_sp_offset 只是 Phase 1 到 Phase 3 之间的临时交接，
// 不属于最终 IR。
void removeCallsiteStackPointerOffsetMetadata(llvm::Module &module) {
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::Instruction &instruction : llvm::instructions(function)) {
      if (instruction.getMetadata("notdec.callsite_sp_offset") != nullptr) {
        instruction.setMetadata("notdec.callsite_sp_offset", nullptr);
      }
    }
  }
}

// !notdec.callsite_vararg_hint 同样是 Phase 1 → 2 → 3 的临时交接。
void removeCallsiteVarArgHintMetadata(llvm::Module &module) {
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::Instruction &instruction : llvm::instructions(function)) {
      if (instruction.getMetadata("notdec.callsite_vararg_hint") != nullptr) {
        instruction.setMetadata("notdec.callsite_vararg_hint", nullptr);
      }
    }
  }
}

bool callsiteHintIdentityMatches(const NativeCallsiteHint &hint,
                                 const llvm::CallBase &call) {
  const llvm::Function *function = call.getFunction();
  if (function == nullptr || hint.Caller != function->getName()) {
    return false;
  }
  if (!hint.Block.empty() &&
      (call.getParent() == nullptr ||
       hint.Block != call.getParent()->getName())) {
    return false;
  }
  llvm::Function *callee = call.getCalledFunction();
  if (hint.Indirect) {
    return callee == nullptr;
  }
  return callee != nullptr && !hint.Callee.empty() &&
         hint.Callee == callee->getName();
}

unsigned callsiteHintOccurrence(const NativeCallsiteHint &hint,
                                const llvm::CallBase &call) {
  unsigned occurrence = 0;
  if (call.getFunction() == nullptr) {
    return occurrence;
  }
  auto matchesBefore = [&](const llvm::Instruction &inst) {
    if (&inst == &call) {
      return false;
    }
    const auto *candidate = llvm::dyn_cast<llvm::CallBase>(&inst);
    return candidate != nullptr &&
           callsiteHintIdentityMatches(hint, *candidate);
  };
  if (!hint.Block.empty()) {
    if (call.getParent() == nullptr) {
      return occurrence;
    }
    for (const llvm::Instruction &inst : *call.getParent()) {
      if (&inst == &call) {
        break;
      }
      if (matchesBefore(inst)) {
        ++occurrence;
      }
    }
    return occurrence;
  }
  for (const llvm::BasicBlock &block : *call.getFunction()) {
    for (const llvm::Instruction &inst : block) {
      if (&inst == &call) {
        return occurrence;
      }
      if (matchesBefore(inst)) {
        ++occurrence;
      }
    }
  }
  return occurrence;
}

const NativeCallsiteHint *findCallsiteHint(
    const llvm::CallBase &call,
    llvm::ArrayRef<NativeCallsiteHint> hints) {
  for (const NativeCallsiteHint &hint : hints) {
    if (!callsiteHintIdentityMatches(hint, call)) {
      continue;
    }
    if (callsiteHintOccurrence(hint, call) == hint.Occurrence) {
      return &hint;
    }
  }
  return nullptr;
}

struct CallsiteVarArgHintCounts {
  int64_t Int = -1;
  int64_t Float = -1;
};

std::optional<CallsiteVarArgHintCounts>
readCallsiteVarArgHint(const llvm::CallBase &call) {
  llvm::MDNode *node = call.getMetadata("notdec.callsite_vararg_hint");
  if (node == nullptr || node->getNumOperands() != 2) {
    return std::nullopt;
  }
  auto readCount = [&](unsigned index) -> std::optional<int64_t> {
    auto *constant = llvm::dyn_cast_or_null<llvm::ConstantAsMetadata>(
        node->getOperand(index).get());
    if (constant == nullptr) {
      return std::nullopt;
    }
    auto *integer =
        llvm::dyn_cast_or_null<llvm::ConstantInt>(constant->getValue());
    if (integer == nullptr) {
      return std::nullopt;
    }
    return integer->getSExtValue();
  };
  std::optional<int64_t> intCount = readCount(0);
  std::optional<int64_t> floatCount = readCount(1);
  if (!intCount || !floatCount) {
    return std::nullopt;
  }
  CallsiteVarArgHintCounts counts;
  counts.Int = *intCount;
  counts.Float = *floatCount;
  return counts;
}

} // namespace

class InterfaceRewriter {
public:
  InterfaceRewriter(llvm::Module &module,
                    const NativeRegisterInterfaceRewriteOptions &options)
      : Module(module), Options(options), Units(collectRegisterUnits(module)),
        Abi(collectAbiFacts(module, Units)) {
    for (auto &[global, unit] : Units) {
      auto *type = llvm::dyn_cast<llvm::IntegerType>(global->getValueType());
      Widths.emplace(global, type == nullptr ? 0u : type->getBitWidth());
    }
    // 栈指针不是函数接口值：接口重建、被观察位分析和后置栈帧清理都必须把它
    // 当作 ignored register，否则会为 ESP/RSP 生成入口形参/边界读。
    if (!Abi.StackPointer.empty()) {
      Options.IgnoredRegisters.insert(Abi.StackPointer);
    }
  }

  NativeRegisterInterfaceRewriteSummary run() {
    Summary = {};
    // 不能在 rewriteInternalCalls() 读取传出栈实参之前删除未读帧槽 store：
    // fwrite/exit 的栈实参槽在函数内没有 load，唯一的读者在 callee 里。
    // 未逃逸帧槽的使用闭包由 NativeRegisterDemandAnalysis 负责；真正死掉的
    // 保存只允许在 finalize 的调用点重写完成之后清理。
    indexCallsiteBindings();
    gatherDemandAndShapes();
    gatherIndirectCallsiteShapes();
    refineInternalStackParams();
    if (Options.DryRun) {
      reportShapes();
      return Summary;
    }
    createReplacementFunctions();
    rewriteInternalCalls();
    rewriteIndirectCalls();
    rewriteBodies();
    finalize();
    return Summary;
  }

private:
  struct UnitLookup {
    llvm::GlobalVariable *Global = nullptr;
    const RegisterUnit *Unit = nullptr;
  };

  const RegisterUnit *unitForName(llvm::StringRef name) const {
    for (auto &[global, unit] : Units) {
      (void)global;
      if (unit.Name == name) {
        return &unit;
      }
    }
    return nullptr;
  }

  void loadPrototypes() {
    Prototypes = defaultNativeExternalPrototypes();
    if (!Options.ExternalPrototypesJsonPath.empty()) {
      std::string error;
      std::optional<NativeExternalPrototypeMap> loaded =
          loadNativeExternalPrototypesJson(Options.ExternalPrototypesJsonPath,
                                           error);
      if (!loaded) {
        llvm::errs() << "register-interface-rewrite: " << error << "\n";
      } else {
        for (auto &[name, prototype] : *loaded) {
          Prototypes[name] = prototype;
        }
      }
    }
    // 内联原型优先级最高：覆盖 JSON 与内置表。
    for (const auto &[name, prototype] : Options.ExternalPrototypes) {
      Prototypes[name] = prototype;
    }
  }

  bool buildSlotsFromSpecs(llvm::ArrayRef<NativeRegisterSlotSpec> specs,
                           std::vector<NativeSignatureSlot> &slots) {
    slots.clear();
    for (const NativeRegisterSlotSpec &spec : specs) {
      std::optional<NativeSignatureSlot> slot =
          explicitRegisterSlot(spec, Units, Module);
      if (!slot) {
        slots.clear();
        return false;
      }
      slots.push_back(std::move(*slot));
    }
    return true;
  }

  // 强制 ABI 约定与用户钉死签名在 Demand shape 之后应用：前者重跑相应
  // convention 的 shape 规则，后者精确覆写参数/返回槽（空列表 = void）。
  void applyForcedAbiAndPinnedShapes() {
    if (Options.ForcedExternalAbiFunctions.empty() &&
        Options.ForcedInternalAbiFunctions.empty() &&
        Options.PinnedSignatures.empty()) {
      return;
    }
    const std::map<llvm::Function *, FunctionSummaryFacts> facts =
        synthesizeDemandFacts(Module, Demand, Units, Abi);
    for (auto &[function, shape] : Shapes) {
      const std::string name = function->getName().str();
      if (Options.ForcedExternalAbiFunctions.count(name) != 0) {
        shape = shapeForInternalFunction(*function, Units, facts, Abi,
                                         AbiConvention::External,
                                         /*allowMidRegisterParams=*/false);
      } else if (Options.ForcedInternalAbiFunctions.count(name) != 0) {
        shape = shapeForInternalFunction(*function, Units, facts, Abi,
                                         AbiConvention::Internal,
                                         /*allowMidRegisterParams=*/false);
      }
      auto pinIt = Options.PinnedSignatures.find(name);
      if (pinIt == Options.PinnedSignatures.end()) {
        continue;
      }
      SignatureShape pinned = shape;
      if (!buildSlotsFromSpecs(pinIt->second.Params, pinned.Params)) {
        llvm::errs() << "register-interface-rewrite: cannot resolve pinned "
                        "params for "
                     << name << "\n";
        continue;
      }
      if (!buildSlotsFromSpecs(pinIt->second.Returns, pinned.Returns)) {
        llvm::errs() << "register-interface-rewrite: cannot resolve pinned "
                        "returns for "
                     << name << "\n";
        continue;
      }
      shape = std::move(pinned);
    }
  }

  void gatherExternalShapes() {
    for (llvm::Function &function : Module) {
      if (!function.isDeclaration() || function.isIntrinsic() ||
          function.getName().starts_with("notdec.")) {
        continue;
      }
      const NativeExternalPrototype *prototype =
          lookupNativeExternalPrototype(Prototypes, function.getName());
      if (prototype == nullptr) {
        continue;
      }
      SignatureShape shape =
          shapeForKnownExternal(function, Units, Abi, Prototypes);
      if (shape.Params.empty() && shape.Returns.empty()) {
        continue;
      }
      // 外部声明的栈参也必须进入 ExternalShapes：i386 cdecl 的 malloc/
      // fwrite/exit 等全部实参都在栈上，跳过栈槽会把声明退化成 void()。
      ExternalShapes.emplace(&function, std::move(shape));
    }
    inferUnknownExternalShapes();
  }

  unsigned abiInputIndex(llvm::GlobalVariable *global, bool &isFloat) const {
    isFloat = false;
    auto *type = llvm::dyn_cast<llvm::IntegerType>(global->getValueType());
    if (type == nullptr) {
      return ~0u;
    }
    for (unsigned index = 0; index < Abi.IntegerInputsInOrder.size(); ++index) {
      const AbiFacts::RegisterSlot &slot = Abi.IntegerInputsInOrder[index];
      if (unitForGlobalName(slot.UnitName) == global) {
        return index;
      }
    }
    for (unsigned index = 0; index < Abi.FloatInputsInOrder.size(); ++index) {
      const AbiFacts::RegisterSlot &slot = Abi.FloatInputsInOrder[index];
      if (unitForGlobalName(slot.UnitName) == global) {
        isFloat = true;
        return index;
      }
    }
    return ~0u;
  }

  llvm::GlobalVariable *unitForGlobalName(llvm::StringRef name) const {
    for (auto &[global, unit] : Units) {
      if (unit.Name == name) {
        return global;
      }
    }
    return nullptr;
  }

  // 调用点证据分类：值是不是"本函数内定义"的（旧 summary 的 LocalDefinition）。
  // 只有"原寄存器未改动的透传"才不是本地定义：Entry 边界、形参、CallOut
  // 残留，以及只经 trunc/zext/bitcast 等位型转换/常量掩码传递的它们。
  // load/GEP/算术/调用返回值都是本函数内新算出来的实参值。
  bool valueIsLocalDefinition(llvm::Value *value,
                              std::set<llvm::Value *> &seen) const {
    if (value == nullptr || !seen.insert(value).second) {
      return true;
    }
    if (llvm::isa<llvm::Constant>(value) || llvm::isa<llvm::GlobalValue>(value)) {
      return true;
    }
    if (llvm::isa<llvm::Argument>(value)) {
      return false;
    }
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(value)) {
      if (parseNativeRegisterBoundary(*call).has_value()) {
        return false;
      }
      return true;
    }
    if (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
      return valueIsLocalDefinition(cast->getOperand(0), seen);
    }
    if (auto *freeze = llvm::dyn_cast<llvm::FreezeInst>(value)) {
      return valueIsLocalDefinition(freeze->getOperand(0), seen);
    }
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
      for (llvm::Value *incoming : phi->incoming_values()) {
        if (!valueIsLocalDefinition(incoming, seen)) {
          return false;
        }
      }
      return true;
    }
    if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
      return valueIsLocalDefinition(select->getTrueValue(), seen) &&
             valueIsLocalDefinition(select->getFalseValue(), seen);
    }
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
      // 只有位型变换（掩码/位或/异或/移位）才保留“来自入口”这个事实：
      // `and %entry, 0xff` 仍然是入口值的位段。普通算术（add/sub/mul 等）
      // 会在本函数内产生新值，即使另一个操作数是常量，也是本地定义的实参。
      bool constantOperand = llvm::isa<llvm::Constant>(binary->getOperand(0)) ||
                             llvm::isa<llvm::Constant>(binary->getOperand(1));
      switch (binary->getOpcode()) {
      case llvm::Instruction::And:
      case llvm::Instruction::Or:
      case llvm::Instruction::Xor:
      case llvm::Instruction::Shl:
      case llvm::Instruction::LShr:
      case llvm::Instruction::AShr:
        if (constantOperand) {
          llvm::Value *other = llvm::isa<llvm::Constant>(binary->getOperand(0))
                                   ? binary->getOperand(1)
                                   : binary->getOperand(0);
          return valueIsLocalDefinition(other, seen);
        }
        return true;
      default:
        return true;
      }
    }
    // load / GEP / 其它指令：本函数内定义的实参值。
    return true;
  }

  bool valueIsLocalDefinition(llvm::Value *value) const {
    std::set<llvm::Value *> seen;
    return valueIsLocalDefinition(value, seen);
  }

  const NativeRegisterDemandCallsiteFacts *
  demandFactsForCall(const llvm::CallBase *call) const {
    if (call == nullptr) {
      return nullptr;
    }
    auto it = CallsiteDemand.find(call);
    return it == CallsiteDemand.end() ? nullptr : it->second;
  }

  std::set<std::string>
  observedExternalReturns(llvm::ArrayRef<const llvm::CallBase *> calls) const {
    std::set<std::string> observed;
    for (const llvm::CallBase *call : calls) {
      const NativeRegisterDemandCallsiteFacts *facts = demandFactsForCall(call);
      if (facts == nullptr) {
        continue;
      }
      for (const auto &[name, bits] : facts->ExternalReturn) {
        if (!bits.isZero()) {
          observed.insert(name);
        }
      }
    }
    return observed;
  }

  bool buildShapeFromMetadata(const NativeExternalCallShape &meta,
                              SignatureShape &shape) const {
    shape.VarArg = meta.VarArg;
    shape.MaxArgs = meta.MaxArgs;
    for (const NativeRegisterCallInputSlot &input : meta.Inputs) {
      std::optional<NativeSignatureSlot> slot = makeSignatureSlotForCallInput(
          input, Units, Module.getContext());
      if (!slot) {
        return false;
      }
      shape.Params.push_back(*slot);
    }
    return true;
  }

  // 没有 metadata 的兼容路径（例如只跑 interface-rewrite 的调试配置）。
  // 只取所有调用点共同拥有的连续前缀，不把某个调用点的最大参数个数强加给
  // 其它调用点；超出的部分按 vararg 尾巴处理。
  SignatureShape inferShapeFromCallEvidence(
      llvm::ArrayRef<const llvm::CallBase *> calls) {
    unsigned minInteger = std::numeric_limits<unsigned>::max();
    unsigned minFloat = std::numeric_limits<unsigned>::max();
    unsigned maxTotal = 0;
    for (const llvm::CallBase *call : calls) {
      std::set<llvm::GlobalVariable *> seen;
      for (llvm::CallInst *node :
           callInsBefore(const_cast<llvm::CallBase *>(call))) {
        std::optional<NativeRegisterBoundaryInfo> info =
            parseNativeRegisterBoundary(*node);
        if (!info || !valueIsLocalDefinition(info->Value)) {
          continue;
        }
        seen.insert(info->Global);
      }
      unsigned integerPrefix = 0;
      for (const AbiFacts::RegisterSlot &abiSlot : Abi.IntegerInputsInOrder) {
        llvm::GlobalVariable *global = unitForGlobalName(abiSlot.UnitName);
        if (global == nullptr || seen.count(global) == 0) {
          break;
        }
        ++integerPrefix;
      }
      unsigned floatPrefix = 0;
      for (const AbiFacts::RegisterSlot &abiSlot : Abi.FloatInputsInOrder) {
        llvm::GlobalVariable *global = unitForGlobalName(abiSlot.UnitName);
        if (global == nullptr || seen.count(global) == 0) {
          break;
        }
        ++floatPrefix;
      }
      minInteger = std::min(minInteger, integerPrefix);
      minFloat = std::min(minFloat, floatPrefix);
      maxTotal = std::max(maxTotal, integerPrefix + floatPrefix);
    }
    if (minInteger == std::numeric_limits<unsigned>::max()) {
      minInteger = 0;
    }
    if (minFloat == std::numeric_limits<unsigned>::max()) {
      minFloat = 0;
    }
    SignatureShape shape;
    unsigned fixed = minInteger + minFloat;
    shape.VarArg = maxTotal > fixed;
    shape.MaxArgs = shape.VarArg ? maxTotal : 0;
    for (unsigned index = 0; index < minInteger; ++index) {
      std::optional<NativeSignatureSlot> slot = makeSignatureSlotForCallInput(
          callInputSlot(Abi.IntegerInputsInOrder[index]), Units,
          Module.getContext());
      if (!slot) {
        return SignatureShape{};
      }
      shape.Params.push_back(*slot);
    }
    for (unsigned index = 0; index < minFloat; ++index) {
      std::optional<NativeSignatureSlot> slot = makeSignatureSlotForCallInput(
          callInputSlot(Abi.FloatInputsInOrder[index]), Units,
          Module.getContext());
      if (!slot) {
        return SignatureShape{};
      }
      shape.Params.push_back(*slot);
    }
    return shape;
  }

  void appendObservedExternalReturns(
      llvm::Function &callee, llvm::ArrayRef<const llvm::CallBase *> calls,
      SignatureShape &shape) {
    // 显式原型（TypedReturn / ReturnSlots）已经是完整返回类型，不得追加；
    // MaxReturnRegisters == 0 / NoReturn 的 void 原型同样是完整声明，不能
    // 因为调用点观察了 RAX 就补出 i64 返回槽。
    if (!shape.Returns.empty()) {
      return;
    }
    const NativeExternalPrototype *prototype =
        lookupNativeExternalPrototype(Prototypes, callee.getName());
    if (prototype != nullptr &&
        (prototype->TypedReturn || !prototype->ReturnSlots.empty() ||
         prototype->MaxReturnRegisters == 0 || prototype->NoReturn)) {
      return;
    }
    std::set<std::string> observed = observedExternalReturns(calls);
    if (observed.empty()) {
      return;
    }
    // 只看 Demand 真正观察到的 call_out；整型主输出与浮点输出互斥，绝不
    // 生成 { i64, double }。未观察的 XMM0/RAX 不会进入这里。
    addConservativeUnknownReturnSlots(
        shape, /*oldReturnType=*/nullptr, Units, Abi,
        [&](llvm::StringRef name) { return observed.count(name.str()) != 0; });
  }

  void inferUnknownExternalShapes() {
    std::map<llvm::Function *, std::vector<const llvm::CallBase *>>
        callsByCallee;
    for (llvm::Function &function : Module) {
      if (function.isDeclaration()) {
        continue;
      }
      for (llvm::Instruction &inst : llvm::instructions(function)) {
        auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
        if (call == nullptr) {
          continue;
        }
        llvm::Function *callee = call->getCalledFunction();
        if (callee == nullptr || !callee->isDeclaration() ||
            callee->getName().starts_with("notdec.") || callee->isIntrinsic()) {
          continue;
        }
        callsByCallee[callee].push_back(call);
      }
    }
    for (auto &[callee, calls] : callsByCallee) {
      const bool hasKnownPrototype =
          lookupNativeExternalPrototype(Prototypes, callee->getName()) != nullptr;
      auto existing = ExternalShapes.find(callee);
      if (existing == ExternalShapes.end() && !hasKnownPrototype) {
        SignatureShape shape;
        auto metadataIt =
            InferredExternalDeclShapes.find(callee->getName().str());
        bool built = false;
        if (metadataIt != InferredExternalDeclShapes.end()) {
          built = buildShapeFromMetadata(metadataIt->second, shape);
        } else {
          shape = inferShapeFromCallEvidence(calls);
          built = true;
        }
        if (built && (!shape.Params.empty() || shape.VarArg)) {
          existing = ExternalShapes.emplace(callee, std::move(shape)).first;
          ++Summary.ExternalCallsMaterialized;
        }
      }
      // 已知原型无返回类型（getopt/perror）或未知外部：按 Demand 观察到的
      // call_out 补单个互斥返回槽。已有返回槽的 shape 不改。
      if (!observedExternalReturns(calls).empty()) {
        if (existing == ExternalShapes.end() && !hasKnownPrototype &&
            InferredExternalDeclShapes.count(callee->getName().str()) != 0) {
          existing =
              ExternalShapes.emplace(callee, SignatureShape{}).first;
        }
        if (existing != ExternalShapes.end()) {
          appendObservedExternalReturns(*callee, calls, existing->second);
        }
      }
    }
  }

  // 间接调用没有 Function 对象承载类型：在调用指令上重建 SignatureShape。
  // 输入只来自局部 SSA 交接的 !notdec.indirect_inputs（空列表 = 0 参）；返回
  // 来自 Demand 在该调用点观察到的 ABI 输出。尾调用还要继承 caller 的 ABI
  // 返回槽：尾调用返回后直接回到 caller 的调用者，寄存器状态就是 callee 的。
  void gatherIndirectCallsiteShapes() {
    IndirectCallShapes.clear();
    for (const auto &[call, inputs] : IndirectCallInputs) {
      if (call == nullptr || call->getParent() == nullptr ||
          call->getCalledFunction() != nullptr) {
        continue;
      }
      SignatureShape shape;
      for (const NativeRegisterCallInputSlot &input : inputs) {
        std::optional<NativeSignatureSlot> slot =
            makeSignatureSlotForCallInput(input, Units, Module.getContext());
        if (slot) {
          shape.Params.push_back(*slot);
        }
      }
      IndirectCallShapes[const_cast<llvm::CallBase *>(call)] = std::move(shape);
    }

    for (auto &[call, shape] : IndirectCallShapes) {
      const NativeRegisterDemandCallsiteFacts *facts = demandFactsForCall(call);
      if (facts == nullptr) {
        continue;
      }
      auto hasLiveReadEvidence = [&](llvm::StringRef name) {
        auto it = facts->ExternalReturn.find(name.str());
        return it != facts->ExternalReturn.end() && !it->second.isZero();
      };
      if (!observedExternalReturns({call}).empty()) {
        addConservativeUnknownReturnSlots(shape, call->getType(), Units, Abi,
                                          hasLiveReadEvidence);
      }
    }

    for (llvm::Function &function : Module) {
      if (function.isDeclaration()) {
        continue;
      }
      auto callerShapeIt = Shapes.find(&function);
      if (callerShapeIt == Shapes.end() ||
          callerShapeIt->second.Returns.empty()) {
        continue;
      }
      const SignatureShape &callerShape = callerShapeIt->second;
      for (llvm::BasicBlock &block : function) {
        if (!llvm::isa<llvm::ReturnInst>(block.getTerminator())) {
          continue;
        }
        for (llvm::Instruction &inst : block) {
          auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
          if (call == nullptr || !call->isTailCall() ||
              call->getCalledFunction() != nullptr) {
            continue;
          }
          auto callsiteShapeIt = IndirectCallShapes.find(call);
          if (callsiteShapeIt == IndirectCallShapes.end()) {
            continue;
          }
          SignatureShape &callsiteShape = callsiteShapeIt->second;
          for (const NativeSignatureSlot &slot : callerShape.Returns) {
            if (slot.Unit == nullptr) {
              continue;
            }
            if (slot.Kind != NativeSignatureSlotKind::IntegerRegister &&
                slot.Kind != NativeSignatureSlotKind::FloatRegister) {
              continue;
            }
            if (Abi.Outputs.count(slot.Unit->Name) == 0) {
              continue;
            }
            if (Abi.Unaffected.count(slot.Unit->Name) != 0) {
              continue;
            }
            if (signatureHasReturnForRegister(callsiteShape, *slot.Unit)) {
              continue;
            }
            callsiteShape.Returns.push_back(slot);
          }
        }
      }
    }

    // 用户显式给出的间接调用 params/returns 最后覆写：params 在局部 SSA
    // metadata 缺失时（例如直接从 Phase 2/3 快照起跑）也能生效；returns
    // 包括显式空列表 []，必须压过保守返回槽补全与尾调用继承。
    for (llvm::Function &function : Module) {
      if (function.isDeclaration()) {
        continue;
      }
      for (llvm::Instruction &inst : llvm::instructions(function)) {
        auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
        if (call == nullptr || call->getCalledFunction() != nullptr) {
          continue;
        }
        const NativeCallsiteHint *hint =
            findCallsiteHint(*call, Options.CallsiteHints);
        if (hint == nullptr ||
            (!hint->Params.has_value() && !hint->Returns.has_value())) {
          continue;
        }
        SignatureShape &shape = IndirectCallShapes[call];
        if (hint->Params.has_value()) {
          // 用户槽带显式宽度；Phase 1 metadata 只保留寄存器名，直接按提示
          // 重建才能保留宽度。
          (void)buildSlotsFromSpecs(*hint->Params, shape.Params);
        }
        if (hint->Returns.has_value()) {
          (void)buildSlotsFromSpecs(*hint->Returns, shape.Returns);
        }
      }
    }
  }

  static unsigned AbiSlotSizeBits(const AbiFacts::RegisterSlot &slot,
                                  unsigned registerBits) {
    return slot.SizeBits == 0 ? registerBits : slot.SizeBits;
  }

  bool unitIsAbiOutput(llvm::GlobalVariable *global, bool isFloat) const {
    const auto &slots = isFloat ? Abi.FloatOutputsInOrder
                                : Abi.IntegerOutputsInOrder;
    for (const AbiFacts::RegisterSlot &slot : slots) {
      if (unitForGlobalName(slot.UnitName) == global) {
        return true;
      }
    }
    return false;
  }

  bool isCallsiteCandidate(const llvm::CallBase &call,
                           uint64_t callsiteId) const {
    return isAnalyzableCall(call) &&
           getNativeRegisterCallsiteId(call) == callsiteId;
  }

  llvm::CallBase *callsiteForwardInBlock(llvm::CallInst &node,
                                         uint64_t callsiteId) {
    for (llvm::Instruction *cursor = node.getNextNode(); cursor != nullptr;
         cursor = cursor->getNextNode()) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(cursor);
      if (call != nullptr && isCallsiteCandidate(*call, callsiteId)) {
        return call;
      }
    }
    return nullptr;
  }

  llvm::CallBase *callsiteBackwardInBlock(llvm::CallInst &node,
                                          uint64_t callsiteId) {
    for (llvm::Instruction *cursor = node.getPrevNode(); cursor != nullptr;
         cursor = cursor->getPrevNode()) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(cursor);
      if (call != nullptr && isCallsiteCandidate(*call, callsiteId)) {
        return call;
      }
    }
    return nullptr;
  }

  llvm::DominatorTree &dominatorTree(llvm::Function &function) {
    auto it = DominatorTrees.find(&function);
    if (it == DominatorTrees.end()) {
      it = DominatorTrees
               .emplace(&function,
                        std::make_unique<llvm::DominatorTree>(function))
               .first;
    }
    return *it->second;
  }

  llvm::CallBase *
  uniqueDominatingCallsite(llvm::CallInst &node,
                           llvm::ArrayRef<llvm::CallBase *> candidates) {
    llvm::Function *function = node.getFunction();
    if (function == nullptr) {
      return nullptr;
    }
    llvm::DominatorTree &dominator = dominatorTree(*function);
    llvm::CallBase *found = nullptr;
    for (llvm::CallBase *candidate : candidates) {
      if (candidate == nullptr || !dominator.dominates(candidate, &node)) {
        continue;
      }
      if (found != nullptr) {
        return nullptr;
      }
      found = candidate;
    }
    return found;
  }

  // 按 (Function*, callsiteId) 找到边界节点真正归属的调用。SimplifyCFG
  // 克隆包含 call + call_in/call_out 的块之后，同一个 id 在函数里会有多个
  // 调用；此时必须按基本块（再按支配关系）区分，绝不能用 map 覆盖。
  llvm::CallBase *
  resolveCallsiteOwner(llvm::CallInst &node,
                       const NativeRegisterBoundaryInfo &info) {
    llvm::Function *function = node.getFunction();
    if (function == nullptr || info.CallsiteId == 0) {
      return nullptr;
    }
    auto it = CallsiteById.find({function, info.CallsiteId});
    if (it == CallsiteById.end() || it->second.empty()) {
      return nullptr;
    }
    llvm::ArrayRef<llvm::CallBase *> candidates = it->second;
    if (candidates.size() == 1) {
      return candidates.front();
    }
    if (info.Kind == NativeRegisterBoundaryKind::CallIn) {
      // call_in 是 inaccessibleMemOnly(ReadWrite) 锚点，不会跨块、跨调用
      // 移动：本块内向后第一条同 id 的可分析调用就是所属调用。
      return callsiteForwardInBlock(node, info.CallsiteId);
    }
    if (info.Kind == NativeRegisterBoundaryKind::CallOut) {
      if (llvm::CallBase *owner =
              callsiteBackwardInBlock(node, info.CallsiteId)) {
        return owner;
      }
      return uniqueDominatingCallsite(node, candidates);
    }
    return nullptr;
  }

  void indexCallsiteBindings() {
    CallsiteById.clear();
    CallInsByOwner.clear();
    CallOutsByOwner.clear();
    DominatorTrees.clear();
    for (llvm::Function &function : Module) {
      if (function.isDeclaration()) {
        continue;
      }
      for (llvm::Instruction &inst : llvm::instructions(function)) {
        auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
        if (call == nullptr || !isAnalyzableCall(*call)) {
          continue;
        }
        uint64_t id = getNativeRegisterCallsiteId(*call);
        if (id == 0) {
          continue;
        }
        CallsiteById[{&function, id}].push_back(call);
        CallInsByOwner[call];
        CallOutsByOwner[call];
      }
    }
    for (llvm::Function &function : Module) {
      if (function.isDeclaration()) {
        continue;
      }
      for (llvm::Instruction &inst : llvm::instructions(function)) {
        auto *node = llvm::dyn_cast<llvm::CallInst>(&inst);
        if (node == nullptr) {
          continue;
        }
        std::optional<NativeRegisterBoundaryInfo> info =
            parseNativeRegisterBoundary(*node);
        if (!info || info->CallsiteId == 0) {
          continue;
        }
        llvm::CallBase *owner = resolveCallsiteOwner(*node, *info);
        if (owner == nullptr) {
          continue;
        }
        if (info->Kind == NativeRegisterBoundaryKind::CallIn) {
          CallInsByOwner[owner].push_back(node);
        } else if (info->Kind == NativeRegisterBoundaryKind::CallOut) {
          CallOutsByOwner[owner].push_back(node);
        }
      }
    }
  }

  void gatherDemandAndShapes() {
    NativeRegisterDemandOptions demandOptions;
    demandOptions.Sound = Options.Sound;
    demandOptions.IgnoredRegisters = Options.IgnoredRegisters;
    demandOptions.ExternalPrototypesJsonPath =
        Options.ExternalPrototypesJsonPath;
    demandOptions.ExternalPrototypes = Options.ExternalPrototypes;
    demandOptions.PinnedSignatures = Options.PinnedSignatures;
    demandOptions.ForcedExternalAbiFunctions =
        Options.ForcedExternalAbiFunctions;
    demandOptions.ForcedInternalAbiFunctions =
        Options.ForcedInternalAbiFunctions;
    Demand = runNativeRegisterDemandAnalysis(Module, demandOptions);
    CallsiteDemand.clear();
    for (const NativeRegisterDemandCallsiteFacts &facts : Demand.Callsites) {
      if (facts.Call != nullptr) {
        CallsiteDemand[facts.Call] = &facts;
      }
    }
    for (auto &[global, unit] : Units) {
      (void)global;
      (void)unit;
    }
    for (const auto &function : Demand.Functions) {
      llvm::Function *fn = Module.getFunction(function.FunctionName);
      if (fn == nullptr) {
        continue;
      }
      for (const auto &[name, reg] : function.Registers) {
        FactIndex[fn][name] = &reg;
        FactIndexByName[function.FunctionName][name] = &reg;
      }
    }
    Shapes = buildDemandSignatureShapes(Module, Demand, Units, Abi,
                                        /*abiForAllFunctions=*/false);
    applyForcedAbiAndPinnedShapes();
    loadPrototypes();
    InferredExternalDeclShapes = readNativeExternalInputMetadata(Module);
    IndirectCallInputs = readNativeIndirectInputMetadata(Module);
    gatherExternalShapes();
  }

  void reportShapes() {
    for (auto &[function, shape] : Shapes) {
      llvm::errs() << "interface " << function->getName() << " params=";
      for (const NativeSignatureSlot &slot : shape.Params) {
        llvm::errs() << (slot.Unit != nullptr ? slot.Unit->Name : "?") << ":"
                     << slot.SizeBits << "@" << slot.OffsetBits << " ";
      }
      llvm::errs() << "returns=";
      for (const NativeSignatureSlot &slot : shape.Returns) {
        llvm::errs() << (slot.Unit != nullptr ? slot.Unit->Name : "?") << ":"
                     << slot.SizeBits << "@" << slot.OffsetBits << " ";
      }
      llvm::errs() << "\n";
    }
  }

  bool isSkipped(llvm::Function &function) const {
    if (function.isDeclaration() || function.isIntrinsic() ||
        function.getName().starts_with("notdec.")) {
      return true;
    }
    // 变参函数也照常重建：shapeForInternalFunction 会给出 VarArg=true 和
    // 固定参数，调用点按 VarArg 把剩余的 call_in 证据作为 ... 实参传下去。
    // （不重建的话 NativeVarArgRewrite 插入的 llvm.va_start 会落在非变参
    // 函数里，模块直接 verify 失败。）
    return false;
  }

  // 只有"非直接调用"的地址使用（ptrtoint/store ptr/函数指针表）才需要把
  // 旧 Function 对象的所有使用者切到新对象；直接调用点在下面单独换 callee。
  bool hasAddressTakenUses(const llvm::Function &function) const {
    for (const llvm::User *user : function.users()) {
      const auto *call = llvm::dyn_cast<llvm::CallBase>(user);
      if (call != nullptr && call->getCalledFunction() == &function) {
        continue;
      }
      const auto *constant = llvm::dyn_cast<llvm::Constant>(user);
      if (constant != nullptr && llvm::isa<llvm::BlockAddress>(constant)) {
        continue;
      }
      return true;
    }
    return false;
  }

  void createReplacementFunctions() {
    for (auto &[function, shape] : Shapes) {
      ++Summary.FunctionsSeen;
      if (isSkipped(*function)) {
        if (isNativeVarArgFunction(*function)) {
          ++Summary.SkippedVarArgFunctions;
        }
        continue;
      }
      llvm::FunctionType *newType =
          functionTypeForShape(Module.getContext(), shape);
      if (newType == function->getFunctionType()) {
        ActiveShapes[function] = &shape;
        continue;
      }
      llvm::Function *newFunction =
          createReplacementFunction(*function, *newType);
      newFunction->splice(newFunction->end(), function);
      unsigned index = 0;
      for (llvm::Argument &arg : newFunction->args()) {
        if (index < shape.Params.size()) {
          arg.setName(slotRegisterName(shape.Params[index]) + ".arg");
        } else {
          arg.setName("arg" + llvm::Twine(index).str());
        }
        ++index;
      }
      attachRegisterInterfaceMetadata(*newFunction, shape);
      NewFunctions[function] = newFunction;
      ActiveShapes[newFunction] = &shape;
      ++Summary.FunctionsRewritten;
      // 地址被取走的函数必须和间接调用使用同一套类型化 ABI 约定，不能再留
      // 寄存器接口 thunk（否则 `call i64 %fp(i64 %a)` 会跳到读 @RDI 的旧接口）。
      // 直接调用点先换 callee（同步 call 的 FunctionType），其余使用点
      // （ptrtoint / 函数指针全局 / llvm.used）统一走 Value::replaceAllUsesWith：
      // 它会分派到 Constant::handleOperandChange，正确重建 uniqued 常量。
      if (hasAddressTakenUses(*function)) {
        std::vector<llvm::CallBase *> directCalls;
        for (llvm::User *user : function->users()) {
          auto *call = llvm::dyn_cast<llvm::CallBase>(user);
          if (call != nullptr && call->getCalledOperand() == function) {
            directCalls.push_back(call);
          }
        }
        for (llvm::CallBase *call : directCalls) {
          call->setCalledFunction(newFunction);
        }
        function->replaceAllUsesWith(newFunction);
        // 直接调用点已经指向新对象；让 rewriteInternalCalls 也认得这个 callee。
        NewFunctions[newFunction] = newFunction;
      }
    }
    // 已知原型的外部函数：换一个带类型的声明，调用点按原型传参/取返回值。
    for (auto &[declaration, shape] : ExternalShapes) {
      llvm::FunctionType *newType =
          functionTypeForShape(Module.getContext(), shape);
      if (newType == declaration->getFunctionType()) {
        continue;
      }
      llvm::Function *newDeclaration =
          createReplacementFunction(*declaration, *newType);
      attachRegisterInterfaceMetadata(*newDeclaration, shape);
      NewFunctions[declaration] = newDeclaration;
      ActiveShapes[newDeclaration] = &shape;
      ++Summary.ExternalCallsMaterialized;
    }
  }

  llvm::Value *bitsOf(llvm::IRBuilder<> &builder, llvm::Value *value,
                      unsigned width) {
    if (value == nullptr) {
      return nullptr;
    }
    llvm::Type *bitsType = llvm::IntegerType::get(Module.getContext(), width);
    if (value->getType() == bitsType) {
      return value;
    }
    if (value->getType()->isFloatingPointTy()) {
      return builder.CreateBitCast(value, bitsType);
    }
    if (value->getType()->isIntegerTy()) {
      return builder.CreateZExtOrTrunc(value, bitsType);
    }
    return nullptr;
  }

  llvm::Value *bitsToSlot(llvm::IRBuilder<> &builder, llvm::Value *bits,
                          const NativeSignatureSlot &slot) {
    if (bits == nullptr) {
      return nullptr;
    }
    llvm::Type *target = slotType(slot);
    if (bits->getType() == target) {
      return bits;
    }
    if (target->isFloatingPointTy()) {
      return builder.CreateBitCast(bits, target);
    }
    if (target->isIntegerTy()) {
      return builder.CreateZExtOrTrunc(bits, target);
    }
    return nullptr;
  }

  llvm::Value *extractBits(llvm::IRBuilder<> &builder, llvm::Value *value,
                           uint64_t bitOffset, unsigned width,
                           llvm::Twine name) {
    if (value == nullptr) {
      return nullptr;
    }
    unsigned valueWidth = value->getType()->isIntegerTy()
                              ? value->getType()->getIntegerBitWidth()
                              : 0;
    if (valueWidth == 0 || bitOffset + width > valueWidth) {
      return nullptr;
    }
    llvm::Value *shifted = value;
    if (bitOffset != 0) {
      shifted = builder.CreateLShr(
          value, llvm::ConstantInt::get(value->getType(), bitOffset),
          name + ".shr");
    }
    if (width == valueWidth) {
      return shifted;
    }
    return builder.CreateTrunc(shifted,
                               llvm::IntegerType::get(Module.getContext(), width),
                               name);
  }

  llvm::Value *assembleBits(llvm::IRBuilder<> &builder,
                            llvm::ArrayRef<std::tuple<llvm::Value *, unsigned, unsigned>> parts,
                            unsigned width, llvm::Value *fallback,
                            llvm::Twine name, std::set<unsigned> *coveredOut) {
    llvm::Type *bitsType = llvm::IntegerType::get(Module.getContext(), width);
    llvm::Value *result = llvm::ConstantInt::get(bitsType, 0);
    std::set<unsigned> covered;
    for (const auto &[value, offset, partWidth] : parts) {
      llvm::Value *bits = bitsOf(builder, value, partWidth);
      if (bits == nullptr) {
        continue;
      }
      llvm::APInt mask =
          llvm::APInt::getLowBitsSet(width, partWidth).shl(offset);
      llvm::Value *wide = builder.CreateZExt(bits, bitsType, name + ".wide");
      llvm::Value *shifted = builder.CreateShl(
          wide, llvm::ConstantInt::get(bitsType, offset), name + ".shl");
      llvm::Value *masked = builder.CreateAnd(
          shifted, llvm::ConstantInt::get(bitsType, mask), name + ".mask");
      result = builder.CreateOr(result, masked, name + ".or");
      for (unsigned bit = offset; bit < offset + partWidth; ++bit) {
        covered.insert(bit);
      }
    }
    if (fallback != nullptr && covered.size() < width) {
      llvm::Value *bits = bitsOf(builder, fallback, width);
      if (bits != nullptr) {
        llvm::APInt gapMask(width, 0);
        for (unsigned bit = 0; bit < width; ++bit) {
          if (covered.count(bit) == 0) {
            gapMask.setBit(bit);
          }
        }
        if (!gapMask.isZero()) {
          llvm::Value *masked = builder.CreateAnd(
              bits, llvm::ConstantInt::get(bitsType, gapMask),
              name + ".fallback");
          result = builder.CreateOr(result, masked, name + ".or_fallback");
        }
      }
    }
    if (coveredOut != nullptr) {
      *coveredOut = covered;
    }
    return result;
  }

  struct BitSource {
    llvm::Value *Bits = nullptr;
    uint64_t Begin = 0;
    unsigned Width = 0;
  };

  // 在寄存器坐标 [begin, begin+width) 上按优先级拼一个值：每个 source 覆盖
  // 自己的位段（已被前面 source 覆盖的位跳过），剩下的位段按需落寄存器读。
  // 这样窄形参/窄返回槽、跨段的 call_in/exit、非零偏移子段都能正确取位。
  llvm::Value *assembleRange(
      llvm::IRBuilder<> &builder, llvm::GlobalVariable *global, uint64_t begin,
      unsigned width, llvm::ArrayRef<BitSource> sources, bool readGaps,
      llvm::Twine name, const llvm::APInt *gapMask = nullptr) {
    llvm::APInt remaining = llvm::APInt::getAllOnes(width);
    std::vector<std::tuple<llvm::Value *, unsigned, unsigned>> parts;
    for (const BitSource &source : sources) {
      if (source.Bits == nullptr || remaining.isZero()) {
        continue;
      }
      uint64_t sourceEnd = source.Begin + source.Width;
      uint64_t low = std::max(begin, source.Begin);
      uint64_t high = std::min(begin + width, sourceEnd);
      if (low >= high) {
        continue;
      }
      llvm::APInt overlap =
          llvm::APInt::getLowBitsSet(width, high - low).shl(low - begin);
      llvm::APInt take = overlap & remaining;
      if (take.isZero()) {
        continue;
      }
      llvm::Value *bits = bitsOf(builder, source.Bits, source.Width);
      if (bits == nullptr) {
        continue;
      }
      unsigned cursor = 0;
      while (cursor < width) {
        if (!take[cursor]) {
          ++cursor;
          continue;
        }
        unsigned end = cursor;
        while (end < width && take[end]) {
          ++end;
        }
        llvm::Value *piece = extractBits(
            builder, bits, (begin + cursor) - source.Begin, end - cursor,
            name + ".piece");
        if (piece != nullptr) {
          parts.emplace_back(piece, cursor, end - cursor);
          remaining.clearBits(cursor, end);
        }
        cursor = end;
      }
    }
    if (readGaps && !remaining.isZero()) {
      if (gapMask != nullptr) {
        remaining &= *gapMask;
      }
      unsigned cursor = 0;
      while (cursor < width) {
        if (!remaining[cursor]) {
          ++cursor;
          continue;
        }
        unsigned end = cursor;
        while (end < width && remaining[end]) {
          ++end;
        }
        llvm::Value *read =
            registerRead(builder, global, begin + cursor, end - cursor,
                         (name + ".gap_read").str());
        if (read != nullptr) {
          parts.emplace_back(read, cursor, end - cursor);
        }
        remaining.clearBits(cursor, end);
        cursor = end;
      }
    }
    return assembleBits(builder, parts, width, nullptr, name, nullptr);
  }

  // 形参槽 -> 位来源（bit 0 对应 slot.OffsetBits）。
  std::vector<BitSource> paramSources(llvm::Function &function,
                                      const SignatureShape &shape,
                                      llvm::GlobalVariable *global,
                                      llvm::IRBuilder<> &builder) {
    std::vector<BitSource> sources;
    for (unsigned index = 0; index < shape.Params.size(); ++index) {
      const NativeSignatureSlot &slot = shape.Params[index];
      if (slot.Unit == nullptr || slot.Unit->Global != global ||
          index >= function.arg_size()) {
        continue;
      }
      auto argIt = function.arg_begin();
      std::advance(argIt, index);
      llvm::Value *bits = bitsOf(builder, &*argIt, slot.SizeBits);
      if (bits == nullptr) {
        continue;
      }
      sources.push_back(BitSource{bits, slot.OffsetBits, slot.SizeBits});
    }
    return sources;
  }

  // entry 节点可能比形参槽宽（入口节点对 GPR 常常是整宽 64 位，而形参被
  // 观察位收窄成 i32/i16/i8）：按区间求交取形参覆盖的位，其余位落寄存器读。
  llvm::Value *buildEntryValue(llvm::Function &function,
                               const SignatureShape &shape,
                               const NativeRegisterBoundaryInfo &info,
                               llvm::IRBuilder<> &builder) {
    std::vector<BitSource> sources =
        paramSources(function, shape, info.Global, builder);
    // 只给"数据流真的从入口值请求过的位"落 gap read。请求位之外的位没有任何
    // 观察点（partial write 的保留位、窗口垃圾位），填 0 即可；否则整宽
    // read-modify-write 会把 448/512 位的死读带进产物（hexx64 的 ZMM 大头）。
    unsigned fullWidth = Widths[info.Global];
    llvm::APInt observed;
    // createReplacementFunctions() 会把函数体 splice 到新的 llvm::Function
    // 对象，旧的 Function* 键全部失配；必须和 rewriteCallOuts 一样按函数名
    // 回退，否则 Phase 2 算好的 EntryObserved 在重建后的函数里完全失效，
    // 死位会被当成 gap 生成 partial_read。
    const std::map<std::string, const NativeRegisterDemandRegisterFacts *>
        *facts = nullptr;
    auto fnIt = FactIndex.find(&function);
    if (fnIt != FactIndex.end()) {
      facts = &fnIt->second;
    } else {
      auto byNameIt = FactIndexByName.find(function.getName().str());
      if (byNameIt != FactIndexByName.end()) {
        facts = &byNameIt->second;
      }
    }
    if (facts != nullptr) {
      auto regIt = facts->find(unitName(info.Global));
      if (regIt != facts->end() && regIt->second != nullptr &&
          regIt->second->EntryObserved.getBitWidth() == fullWidth) {
        observed = regIt->second->EntryObserved;
      }
    }
    llvm::APInt gapMask;
    if (observed.getBitWidth() == fullWidth) {
      gapMask = observed.lshr(info.BitOffset)
                    .zextOrTrunc(info.BitWidth);
    }
    return assembleRange(builder, info.Global, info.BitOffset, info.BitWidth,
                         sources, /*readGaps=*/true,
                         unitName(info.Global) + ".entry",
                         gapMask.getBitWidth() == info.BitWidth ? &gapMask
                                                                : nullptr);
  }

  llvm::Value *registerRead(llvm::IRBuilder<> &builder,
                            llvm::GlobalVariable *global, uint64_t bitOffset,
                            unsigned width, llvm::StringRef name) {
    unsigned fullWidth = Widths[global];
    llvm::Type *rangeType =
        llvm::IntegerType::get(Module.getContext(), width);
    llvm::Value *read = nullptr;
    if (bitOffset == 0 && width == fullWidth) {
      read = builder.CreateLoad(global->getValueType(), global, name);
    } else {
      auto *type = llvm::dyn_cast<llvm::IntegerType>(global->getValueType());
      if (type == nullptr) {
        return nullptr;
      }
      llvm::Function *callee = getOrInsertNativeRegisterPartialRead(
          *global->getParent(), global->getType(), rangeType,
          type->getBitWidth(), width);
      read = builder.CreateCall(
          callee, {global, builder.getInt64(bitOffset)}, name);
    }
    if (auto *inst = llvm::dyn_cast<llvm::Instruction>(read)) {
      for (auto &[candidate, unit] : Units) {
        if (candidate == global) {
          inst->setMetadata("notdec.register.access",
                            registerAccessNode(Module.getContext(), unit));
          break;
        }
      }
    }
    ++Summary.FallbackRegisterReads;
    return read;
  }

  void registerWrite(llvm::IRBuilder<> &builder, llvm::GlobalVariable *global,
                     uint64_t bitOffset, unsigned width, llvm::Value *value,
                     llvm::StringRef name) {
    unsigned fullWidth = Widths[global];
    llvm::Type *rangeType =
        llvm::IntegerType::get(Module.getContext(), width);
    llvm::Instruction *write = nullptr;
    if (bitOffset == 0 && width == fullWidth &&
        value->getType() == global->getValueType()) {
      write = builder.CreateStore(value, global);
    } else {
      auto *type = llvm::dyn_cast<llvm::IntegerType>(global->getValueType());
      if (type == nullptr) {
        return;
      }
      llvm::Value *bits = bitsOf(builder, value, width);
      if (bits == nullptr) {
        return;
      }
      llvm::Function *callee = getOrInsertNativeRegisterPartialWrite(
          *global->getParent(), global->getType(), rangeType,
          type->getBitWidth(), width);
      // partial_write 返回 void，不能带名字。
      (void)name;
      write = builder.CreateCall(
          callee, {global, bits, builder.getInt64(bitOffset)});
    }
    for (auto &[candidate, unit] : Units) {
      if (candidate == global) {
        write->setMetadata("notdec.register.access",
                           registerAccessNode(Module.getContext(), unit));
        break;
      }
    }
  }

  // 调用点之前连续的一批 call_in（同一调用按 range 生成多条）。
  std::vector<llvm::CallInst *> callInsBefore(llvm::Instruction *call) {
    if (auto *base = llvm::dyn_cast_or_null<llvm::CallBase>(call)) {
      auto indexed = CallInsByOwner.find(base);
      if (indexed != CallInsByOwner.end()) {
        return indexed->second;
      }
    }
    // 证据节点在插入后可能被后续生成的实参计算指令（trunc/lshr/…）与调用
    // 隔开，所以不能只看紧邻的一条：向前扫到"上一个真正的调用"为止，跳过
    // 普通指令和上一调用的 call_out。
    std::vector<llvm::CallInst *> result;
    llvm::Instruction *cursor = call != nullptr ? call->getPrevNode() : nullptr;
    unsigned budget = 4096;
    while (cursor != nullptr && budget-- != 0) {
      auto *inst = llvm::dyn_cast<llvm::CallBase>(cursor);
      if (inst == nullptr) {
        cursor = cursor->getPrevNode();
        continue;
      }
      std::optional<NativeRegisterBoundaryInfo> info =
          parseNativeRegisterBoundary(*inst);
      if (!info) {
        break;
      }
      if (info->Kind == NativeRegisterBoundaryKind::CallIn) {
        result.push_back(llvm::cast<llvm::CallInst>(inst));
      }
      cursor = cursor->getPrevNode();
    }
    std::reverse(result.begin(), result.end());
    return result;
  }

  std::vector<llvm::CallInst *> callOutsAfter(llvm::Instruction *call) {
    if (auto *base = llvm::dyn_cast_or_null<llvm::CallBase>(call)) {
      auto indexed = CallOutsByOwner.find(base);
      if (indexed != CallOutsByOwner.end()) {
        return indexed->second;
      }
    }
    std::vector<llvm::CallInst *> result;
    llvm::Instruction *cursor = call != nullptr ? call->getNextNode() : nullptr;
    unsigned budget = 4096;
    while (cursor != nullptr && budget-- != 0) {
      auto *inst = llvm::dyn_cast<llvm::CallBase>(cursor);
      if (inst == nullptr) {
        if (cursor->isTerminator()) {
          break;
        }
        cursor = cursor->getNextNode();
        continue;
      }
      std::optional<NativeRegisterBoundaryInfo> info =
          parseNativeRegisterBoundary(*inst);
      if (!info) {
        break;
      }
      if (info->Kind == NativeRegisterBoundaryKind::CallOut) {
        result.push_back(llvm::cast<llvm::CallInst>(inst));
      }
      cursor = cursor->getNextNode();
    }
    return result;
  }

  // 从一批 call_in 里拼出某个槽的调用前值。call_in 可能比槽宽（整寄存器
  // 证据 + 窄形参）或只覆盖槽的一部分：按区间求交取位段，缺的位落寄存器读。
  // 防御性检查：call_in 是调用点的调用前证据，只接受与目标 call 同块、
  // 或（旧 IR/下沉场景）支配目标 call 的节点，避免把克隆块里的实参拼进来。
  bool callInScopedToCall(llvm::CallInst &node, llvm::CallBase &call) {
    llvm::Function *function = node.getFunction();
    if (function == nullptr || function != call.getFunction()) {
      return false;
    }
    if (node.getParent() == call.getParent()) {
      return true;
    }
    return dominatorTree(*function).dominates(&node, &call);
  }

  NativeStackAddressAnalysis *stackAnalysis(llvm::Function &function) {
    auto it = StackAnalyses.find(&function);
    if (it != StackAnalyses.end()) {
      return it->second.get();
    }
    llvm::GlobalVariable *stackPointer =
        findNativeStackPointerGlobal(Module, Abi.StackPointer);
    if (stackPointer == nullptr) {
      StackAnalyses.emplace(&function, nullptr);
      return nullptr;
    }
    return StackAnalyses
        .emplace(&function,
                 std::make_unique<NativeStackAddressAnalysis>(
                     function, stackPointer, Abi.StackPointer))
        .first->second.get();
  }

  // Phase 1 固化的调用点 SP 偏移（相对 notdec_stack.native）。局部 SSA 之后
  // @RSP 写已经不存在，这个 metadata 是唯一还能复原栈实参槽的证据。
  std::optional<int64_t>
  callsiteStackPointerOffset(llvm::CallBase &call) const {
    llvm::MDNode *node = call.getMetadata("notdec.callsite_sp_offset");
    if (node == nullptr || node->getNumOperands() != 1) {
      return std::nullopt;
    }
    auto *constant = llvm::dyn_cast_or_null<llvm::ConstantAsMetadata>(
        node->getOperand(0).get());
    if (constant == nullptr) {
      return std::nullopt;
    }
    auto *integer = llvm::dyn_cast_or_null<llvm::ConstantInt>(
        constant->getValue());
    if (integer == nullptr) {
      return std::nullopt;
    }
    return integer->getSExtValue();
  }

  std::optional<int64_t>
  callerFrameOffsetForStackSlot(llvm::CallBase &call,
                                const NativeSignatureSlot &slot) {
    llvm::Function *function = call.getFunction();
    if (function == nullptr) {
      return std::nullopt;
    }
    int64_t delta = static_cast<int64_t>(slot.StackOffset) -
                    static_cast<int64_t>(Abi.StackShift);
    if (std::optional<int64_t> spOffset = callsiteStackPointerOffset(call)) {
      return *spOffset + delta;
    }
    NativeStackAddressAnalysis *analysis = stackAnalysis(*function);
    if (analysis == nullptr) {
      return delta;
    }
    std::optional<NativeStackAddress> stack = analysis->stackPointerBefore(call);
    if (stack && stack->Kind == NativeStackAddressKind::NativeFrame) {
      return stack->Offset + delta;
    }
    return delta;
  }

  // 有界反向 CFG 到达写搜索。旧实现只接受支配调用点的 store，分支内写入
  // 实参槽时会漏找；这里沿前驱块收集所有到达写：
  //   - 唯一到达写；
  //   - 或多条到达写但 value 操作数相同，且该值在调用点可用；
  // 才返回该 store。不同值的多条分支写入保守返回 nullptr（由调用方按缺参
  // 处理，避免把某条分支的值错误地用到所有路径上）。
  llvm::StoreInst *findStackStoreBefore(llvm::CallBase &call,
                                        int64_t frameOffset, uint64_t size) {
    llvm::Function *function = call.getFunction();
    if (function == nullptr || size == 0) {
      return nullptr;
    }
    NativeStackAddressAnalysis *analysis = stackAnalysis(*function);
    if (analysis == nullptr) {
      return nullptr;
    }
    const llvm::DataLayout &layout = Module.getDataLayout();
    const int64_t wantedEnd = frameOffset + static_cast<int64_t>(size);
    auto storeRange = [&](llvm::StoreInst &store, int64_t &begin,
                          int64_t &end) {
      std::optional<NativeStackAddress> address =
          analysis->addressForPointer(store.getPointerOperand());
      if (!address || address->Kind != NativeStackAddressKind::NativeFrame) {
        return false;
      }
      uint64_t storeSize =
          layout.getTypeStoreSize(store.getValueOperand()->getType())
              .getFixedValue();
      if (storeSize == 0) {
        return false;
      }
      begin = address->Offset;
      end = begin + static_cast<int64_t>(storeSize);
      return begin < wantedEnd && frameOffset < end;
    };

    llvm::SmallVector<llvm::StoreInst *, 8> reaching;
    llvm::SmallPtrSet<llvm::StoreInst *, 8> emitted;
    bool conflict = false;
    auto emit = [&](llvm::StoreInst *store) {
      if (store == nullptr || !emitted.insert(store).second) {
        return;
      }
      if (!reaching.empty() &&
          reaching.front()->getValueOperand() != store->getValueOperand()) {
        conflict = true;
      }
      reaching.push_back(store);
    };

    uint64_t blockBudget = 256;
    bool budgetExhausted = false;
    auto scanBlock = [&](llvm::BasicBlock *block, bool onlyBefore) {
      if (blockBudget == 0) {
        budgetExhausted = true;
        return false;
      }
      --blockBudget;
      bool killed = false;
      for (auto it = block->rbegin(); it != block->rend(); ++it) {
        if (onlyBefore && !it->comesBefore(&call)) {
          continue;
        }
        auto *store = llvm::dyn_cast<llvm::StoreInst>(&*it);
        if (store == nullptr) {
          continue;
        }
        int64_t begin = 0;
        int64_t end = 0;
        if (!storeRange(*store, begin, end)) {
          continue;
        }
        emit(store);
        if (begin <= frameOffset && end >= wantedEnd) {
          killed = true;
          break;
        }
      }
      return killed;
    };

    llvm::BasicBlock *initialBlock = call.getParent();
    if (initialBlock == nullptr) {
      return nullptr;
    }
    // 先只看调用点之前：本块内更早的完全覆盖写被更近的写杀死。initialBlock
    // 不放进 visitedBlocks，回边携带的块尾写仍会在前驱扫描时看到。
    bool killed = scanBlock(initialBlock, /*onlyBefore=*/true);
    llvm::SmallVector<llvm::BasicBlock *, 32> worklist;
    llvm::SmallPtrSet<llvm::BasicBlock *, 32> visitedBlocks;
    if (!budgetExhausted && !killed) {
      for (llvm::BasicBlock *predecessor : llvm::predecessors(initialBlock)) {
        worklist.push_back(predecessor);
      }
    }
    while (!worklist.empty() && !budgetExhausted) {
      llvm::BasicBlock *block = worklist.pop_back_val();
      if (block == nullptr || !visitedBlocks.insert(block).second) {
        continue;
      }
      if (scanBlock(block, /*onlyBefore=*/false) || budgetExhausted) {
        continue;
      }
      for (llvm::BasicBlock *predecessor : llvm::predecessors(block)) {
        worklist.push_back(predecessor);
      }
    }
    if (budgetExhausted || conflict || reaching.empty()) {
      return nullptr;
    }
    llvm::Value *value = reaching.front()->getValueOperand();
    if (auto *definition = llvm::dyn_cast<llvm::Instruction>(value)) {
      // 到达写的值必须真的支配调用点，否则把它作为调用实参是非法 IR。
      if (definition->getParent() == nullptr ||
          !dominatorTree(*function).dominates(definition, &call)) {
        return nullptr;
      }
    }
    return reaching.front();
  }

  // 多前驱分支写 / 多条相邻 store 拼装的栈实参：沿调用点之前的反向 CFG
  // 按字节掩码追踪 [frameOffset, frameOffset + size) 的覆盖情况。每条反向
  // 路径上的重叠 store 清掉自己覆盖的字节；到达无前驱的入口块时仍有未覆盖
  // 字节即失败。这样"左分支写 0x11 / 右分支写 0x22"或"两个 i64 store 拼
  // i128"都能按实际内存内容安全回退成帧 load。
  bool canLoadStackSlotFromFrameBefore(llvm::CallBase &call,
                                       int64_t frameOffset, uint64_t size,
                                       llvm::AllocaInst *&outFrame) {
    outFrame = nullptr;
    llvm::Function *function = call.getFunction();
    if (function == nullptr || size == 0 || size > 64 || frameOffset < 0) {
      return false;
    }
    std::optional<std::pair<llvm::AllocaInst *, int64_t>> origin =
        nativeFrameOrigin(*function);
    if (!origin) {
      return false;
    }
    llvm::AllocaInst *frame = origin->first;
    if (origin->second > 0) {
      return false;
    }
    int64_t frameSize = -origin->second;
    if (frameOffset > frameSize - static_cast<int64_t>(size)) {
      return false;
    }
    NativeStackAddressAnalysis *analysis = stackAnalysis(*function);
    if (analysis == nullptr || call.getParent() == nullptr) {
      return false;
    }
    const llvm::DataLayout &layout = Module.getDataLayout();
    const int64_t wantedEnd = frameOffset + static_cast<int64_t>(size);
    bool sawStore = false;
    auto scanBlock = [&](llvm::BasicBlock *block, llvm::Instruction *before,
                         uint64_t &mask) -> bool {
      if (block == nullptr) {
        return false;
      }
      for (auto it = block->rbegin(); it != block->rend(); ++it) {
        llvm::Instruction &inst = *it;
        if (before != nullptr && !inst.comesBefore(before)) {
          continue;
        }
        auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
        if (store == nullptr) {
          continue;
        }
        std::optional<NativeStackAddress> address =
            analysis->addressForPointer(store->getPointerOperand());
        if (!address || address->Kind != NativeStackAddressKind::NativeFrame ||
            address->Base != frame) {
          continue;
        }
        uint64_t storeSize =
            layout.getTypeStoreSize(store->getValueOperand()->getType())
                .getFixedValue();
        if (storeSize == 0) {
          continue;
        }
        int64_t begin = address->Offset;
        int64_t end = begin + static_cast<int64_t>(storeSize);
        if (begin >= wantedEnd || frameOffset >= end) {
          continue;
        }
        sawStore = true;
        int64_t overlapBegin = std::max(begin, frameOffset);
        int64_t overlapEnd = std::min(end, wantedEnd);
        for (int64_t byte = overlapBegin; byte < overlapEnd; ++byte) {
          mask &= ~(1ULL << (byte - frameOffset));
        }
        if (mask == 0) {
          return true;
        }
      }
      return false;
    };

    const uint64_t initialMask =
        size == 64 ? ~0ULL : ((1ULL << size) - 1ULL);
    llvm::BasicBlock *initialBlock = call.getParent();
    uint64_t mask = initialMask;
    if (scanBlock(initialBlock, &call, mask)) {
      outFrame = frame;
      return sawStore;
    }
    if (predecessors(initialBlock).empty()) {
      return false;
    }
    llvm::SmallVector<std::pair<llvm::BasicBlock *, uint64_t>, 32> worklist;
    std::set<std::pair<llvm::BasicBlock *, uint64_t>> visited;
    for (llvm::BasicBlock *predecessor : predecessors(initialBlock)) {
      worklist.push_back({predecessor, mask});
    }
    unsigned budget = 512;
    while (!worklist.empty()) {
      if (budget == 0) {
        return false;
      }
      --budget;
      auto [block, stateMask] = worklist.pop_back_val();
      if (block == nullptr || !visited.insert({block, stateMask}).second) {
        continue;
      }
      uint64_t currentMask = stateMask;
      if (scanBlock(block, nullptr, currentMask)) {
        continue;
      }
      if (predecessors(block).empty()) {
        return false;
      }
      for (llvm::BasicBlock *predecessor : predecessors(block)) {
        worklist.push_back({predecessor, currentMask});
      }
    }
    if (!sawStore) {
      return false;
    }
    outFrame = frame;
    return true;
  }

  bool stackValueFitsSlot(llvm::Value *value,
                          const NativeSignatureSlot &slot) {
    llvm::Type *target = slotType(slot);
    if (value == nullptr || target == nullptr || !value->getType()->isSized() ||
        !target->isSized()) {
      return false;
    }
    if (value->getType() == target) {
      return true;
    }
    unsigned valueBits = value->getType()->getScalarSizeInBits();
    unsigned targetBits = target->getScalarSizeInBits();
    bool valueInteger = value->getType()->isIntegerTy();
    bool targetInteger = target->isIntegerTy();
    if (valueInteger && targetInteger) {
      return true;
    }
    return valueBits == targetBits &&
           ((valueInteger && target->isFloatingPointTy()) ||
            (value->getType()->isFloatingPointTy() && targetInteger));
  }

  llvm::Value *coerceStackValue(llvm::IRBuilder<> &builder, llvm::Value *value,
                                llvm::Type *target, llvm::Twine name) {
    if (value == nullptr || target == nullptr) {
      return nullptr;
    }
    if (value->getType() == target) {
      return value;
    }
    if (value->getType()->isIntegerTy() && target->isIntegerTy()) {
      return builder.CreateZExtOrTrunc(value, target, name);
    }
    if (value->getType()->isIntegerTy() &&
        target->isFloatingPointTy() &&
        value->getType()->getScalarSizeInBits() ==
            target->getScalarSizeInBits()) {
      return builder.CreateBitCast(value, target, name);
    }
    if (value->getType()->isFloatingPointTy() && target->isIntegerTy() &&
        value->getType()->getScalarSizeInBits() ==
            target->getScalarSizeInBits()) {
      return builder.CreateBitCast(value, target, name);
    }
    return nullptr;
  }

  llvm::StoreInst *stackStoreForSlot(llvm::CallBase &call,
                                     const NativeSignatureSlot &slot,
                                     int64_t &frameOffset, uint64_t &size) {
    std::optional<int64_t> offset =
        callerFrameOffsetForStackSlot(call, slot);
    if (!offset) {
      return nullptr;
    }
    frameOffset = *offset;
    size = slot.StackSize;
    if (size == 0) {
      llvm::Type *type = slotType(slot);
      if (type == nullptr || !type->isSized()) {
        return nullptr;
      }
      size = Module.getDataLayout().getTypeStoreSize(type).getFixedValue();
    }
    if (size == 0) {
      return nullptr;
    }
    return findStackStoreBefore(call, frameOffset, size);
  }

  bool canReadStackSlotBefore(llvm::CallBase &call,
                              const NativeSignatureSlot &slot) {
    int64_t frameOffset = 0;
    uint64_t size = 0;
    llvm::StoreInst *store = stackStoreForSlot(call, slot, frameOffset, size);
    if (store != nullptr) {
      return stackValueFitsSlot(store->getValueOperand(), slot);
    }
    // 单支配 store 快速路径失败（多前驱不同值 / 多 store 拼装）时，只要
    // 调用点之前的每条路径都完整覆盖了槽字节，就可以从帧里 load 当前值。
    llvm::AllocaInst *frame = nullptr;
    return size != 0 &&
           canLoadStackSlotFromFrameBefore(call, frameOffset, size, frame);
  }

  llvm::Value *buildStackArgForSlot(llvm::IRBuilder<> &builder,
                                    const NativeSignatureSlot &slot,
                                    llvm::CallBase &call) {
    int64_t frameOffset = 0;
    uint64_t size = 0;
    llvm::StoreInst *store = stackStoreForSlot(call, slot, frameOffset, size);
    if (store != nullptr) {
      return coerceStackValue(builder, store->getValueOperand(),
                              slotType(slot), "stack.arg.cast");
    }
    llvm::AllocaInst *frame = nullptr;
    if (size == 0 ||
        !canLoadStackSlotFromFrameBefore(call, frameOffset, size, frame)) {
      return nullptr;
    }
    llvm::Type *target = slotType(slot);
    if (target == nullptr || !target->isSized() ||
        Module.getDataLayout().getTypeStoreSize(target).getFixedValue() !=
            size) {
      return nullptr;
    }
    // 多写收敛后栈槽的内容就是调用瞬间的真实内存值：直接按槽类型从帧里
    // load。用 align 1，避免把原 store 的对齐假设强加到合成地址上。
    llvm::Value *pointer = builder.CreateInBoundsGEP(
        llvm::Type::getInt8Ty(Module.getContext()), frame,
        llvm::ConstantInt::get(llvm::Type::getInt64Ty(Module.getContext()),
                               frameOffset),
        "stack.arg.frame.ptr");
    return builder.CreateAlignedLoad(target, pointer, llvm::Align(1),
                                     "stack.arg.frame");
  }

  llvm::Value *buildArgForSlot(llvm::IRBuilder<> &builder,
                               llvm::ArrayRef<llvm::CallInst *> callIns,
                               const NativeSignatureSlot &slot,
                               llvm::CallBase *targetCall) {
    if (slot.Unit == nullptr) {
      if (targetCall == nullptr) {
        return nullptr;
      }
      return buildStackArgForSlot(builder, slot, *targetCall);
    }
    std::vector<BitSource> sources;
    for (llvm::CallInst *node : callIns) {
      std::optional<NativeRegisterBoundaryInfo> info =
          parseNativeRegisterBoundary(*node);
      if (!info || info->Global != slot.Unit->Global) {
        continue;
      }
      if (targetCall != nullptr && !callInScopedToCall(*node, *targetCall)) {
        continue;
      }
      sources.push_back(BitSource{info->Value, info->BitOffset, info->BitWidth});
    }
    if (sources.empty()) {
      ++Summary.MissingArgs;
    }
    llvm::Value *assembled =
        assembleRange(builder, slot.Unit->Global, slot.OffsetBits,
                      slot.SizeBits, sources, /*readGaps=*/true,
                      slot.Unit->Name + ".arg");
    return bitsToSlot(builder, assembled, slot);
  }

  bool functionReferencesGlobal(llvm::Function &function,
                                llvm::GlobalVariable *global) {
    if (global == nullptr) {
      return false;
    }
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      for (llvm::Value *operand : inst.operand_values()) {
        if (operand->stripPointerCasts() == global) {
          return true;
        }
      }
    }
    return false;
  }

  // 内部函数栈形参的调用点精化：形状规则按 callee 入口 load 收集了候选
  // 栈参，但只有真正能从某个直接调用点之前的帧槽读出值的连续前缀才有实参
  // 证据。尾调用/显式 PreserveParam 由 caller 的入口栈槽承载，不裁剪。
  void refineInternalStackParams() {
    for (auto &[function, shape] : Shapes) {
      if (function == nullptr || function->isDeclaration()) {
        continue;
      }
      auto firstStack = std::find_if(
          shape.Params.begin(), shape.Params.end(),
          [](const NativeSignatureSlot &slot) {
            return slot.Kind == NativeSignatureSlotKind::IntegerStack ||
                   slot.Kind == NativeSignatureSlotKind::FloatStack;
          });
      if (firstStack == shape.Params.end()) {
        continue;
      }
      bool hasDirectCall = false;
      bool hasTailCall = false;
      bool hasPreservedStackParam = false;
      unsigned finalArity = shape.Params.size();
      for (const NativeSignatureSlot &slot : shape.Params) {
        if ((slot.Kind == NativeSignatureSlotKind::IntegerStack ||
             slot.Kind == NativeSignatureSlotKind::FloatStack) &&
            slot.PreserveParam) {
          hasPreservedStackParam = true;
        }
      }
      for (llvm::User *user : function->users()) {
        auto *call = llvm::dyn_cast<llvm::CallBase>(user);
        if (call == nullptr || call->getCalledFunction() != function) {
          continue;
        }
        hasDirectCall = true;
        if (auto *callInst = llvm::dyn_cast<llvm::CallInst>(call);
            callInst != nullptr && callInst->isTailCall()) {
          hasTailCall = true;
        }
        unsigned bound = 0;
        for (const NativeSignatureSlot &slot : shape.Params) {
          if (slot.Unit != nullptr) {
            ++bound;
            continue;
          }
          if (!canReadStackSlotBefore(*call, slot)) {
            break;
          }
          ++bound;
        }
        finalArity = std::min(finalArity, bound);
      }
      if (!hasDirectCall || finalArity >= shape.Params.size() ||
          hasTailCall || hasPreservedStackParam) {
        continue;
      }
      shape.Params.resize(finalArity);
    }
  }

  void rewriteInternalCalls() {
    std::vector<llvm::CallBase *> calls;
    for (llvm::Function &function : Module) {
      if (function.isDeclaration()) {
        continue;
      }
      for (llvm::Instruction &inst : llvm::instructions(function)) {
        auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
        if (call == nullptr) {
          continue;
        }
        llvm::Function *callee = call->getCalledFunction();
        if (callee == nullptr ||
            (NewFunctions.count(callee) == 0 &&
             ExternalShapes.count(callee) == 0 &&
             ActiveShapes.count(callee) == 0)) {
          continue;
        }
        calls.push_back(call);
      }
    }
    for (llvm::CallBase *call : calls) {
      rewriteInternalCall(*call);
    }
  }

  bool registerConsumedByFixedSlot(llvm::GlobalVariable *global,
                                   const SignatureShape &shape) const {
    if (global == nullptr) {
      return true;
    }
    for (const NativeSignatureSlot &slot : shape.Params) {
      if (slot.Unit != nullptr && slot.Unit->Global == global) {
        return true;
      }
    }
    return false;
  }

  // 变参调用：把没被固定形参消费的 call_in 证据按 ABI 顺序作为 ... 实参。
  // 整数寄存器 → i64，浮点寄存器 → double/float；调用点证据本身已经过滤过
  // clobber 派生值（builder 的 emitLocalCallEvidence），所以这里传的就是
  // 编译器真正为这次调用准备的值。
  //
  // 同一寄存器的 call_in 可能被 plannedRanges 切成多段（例如 [0:32) +
  // [32:64)）。必须先按寄存器分组、用 assembleRange 拼成一个值，再生成一个
  // 实参；否则一个 64 位 GPR 会被当成两个 i64 变参。
  void appendVarArgTails(llvm::IRBuilder<> &builder,
                         llvm::ArrayRef<llvm::CallInst *> callIns,
                         llvm::CallBase *call, const SignatureShape &shape,
                         bool externalCallee,
                         std::vector<llvm::Value *> &args) {
    struct TailGroup {
      llvm::GlobalVariable *Global = nullptr;
      bool Float = false;
      unsigned Index = ~0u;
      uint64_t End = 0;
      std::vector<std::pair<llvm::Value *, std::pair<uint64_t, unsigned>>>
          Sources;
    };
    std::map<llvm::GlobalVariable *, TailGroup> groups;
    llvm::Function *caller =
        callIns.empty() ? nullptr : callIns.front()->getFunction();
    const SignatureShape *callerShape = nullptr;
    if (caller != nullptr) {
      auto shapeIt = Shapes.find(caller);
      if (shapeIt != Shapes.end()) {
        callerShape = &shapeIt->second;
      } else {
        auto activeIt = ActiveShapes.find(caller);
        if (activeIt != ActiveShapes.end()) {
          callerShape = activeIt->second;
        }
      }
    }
    const bool callerVarArg =
        caller != nullptr && isNativeVarArgFunction(*caller);
    for (llvm::CallInst *node : callIns) {
      std::optional<NativeRegisterBoundaryInfo> info =
          parseNativeRegisterBoundary(*node);
      if (!info || registerConsumedByFixedSlot(info->Global, shape)) {
        continue;
      }
      // 外部变参尾巴只能来自本调用点真正写过的值。未触碰的 entry(@REG)
      // （FUN_4750: open(path, 0) 透传的 RDX）不是实参证据，绝不能当成
      // 第 3 个变参；内部 vararg 的透传参数仍要保留（wrapper 语义）。
      if (externalCallee && !valueIsLocalDefinition(info->Value)) {
        continue;
      }
      // 内部变参也一样：未触碰的入口值只有在调用者自己就是变参函数（要把
      // 自己的 ... 尾巴转下去）或该寄存器本来就是调用者形参时才透传。
      // 否则会给仅有 1 个形参的非变参调用者凭空补出 RSI/RDX 入口读。
      if (!externalCallee && !valueIsLocalDefinition(info->Value) &&
          !callerVarArg &&
          (callerShape == nullptr ||
           !registerConsumedByFixedSlot(info->Global, *callerShape))) {
        continue;
      }
      bool isFloat = false;
      unsigned index = abiInputIndex(info->Global, isFloat);
      if (index == ~0u) {
        continue;
      }
      TailGroup &group = groups[info->Global];
      group.Global = info->Global;
      group.Float = isFloat;
      group.Index = index;
      group.End = std::max<uint64_t>(group.End,
                                     info->BitOffset + info->BitWidth);
      group.Sources.push_back(
          {info->Value, {info->BitOffset, info->BitWidth}});
    }

    std::vector<TailGroup> tails;
    tails.reserve(groups.size());
    for (auto &[global, group] : groups) {
      (void)global;
      if (group.End == 0) {
        continue;
      }
      tails.push_back(std::move(group));
    }
    std::sort(tails.begin(), tails.end(), [](const TailGroup &lhs,
                                             const TailGroup &rhs) {
      if (lhs.Float != rhs.Float) {
        return !lhs.Float;
      }
      return lhs.Index < rhs.Index;
    });
    std::optional<CallsiteVarArgHintCounts> varArgCounts;
    if (call != nullptr) {
      varArgCounts = readCallsiteVarArgHint(*call);
      if (!varArgCounts) {
        if (const NativeCallsiteHint *hint =
                findCallsiteHint(*call, Options.CallsiteHints)) {
          if (hint->VarArgIntArgs.has_value() ||
              hint->VarArgFloatArgs.has_value()) {
            CallsiteVarArgHintCounts counts;
            counts.Int = hint->VarArgIntArgs
                             ? static_cast<int64_t>(*hint->VarArgIntArgs)
                             : -1;
            counts.Float = hint->VarArgFloatArgs
                               ? static_cast<int64_t>(*hint->VarArgFloatArgs)
                               : -1;
            varArgCounts = counts;
          }
        }
      }
    }
    unsigned integerTailCount = 0;
    unsigned floatTailCount = 0;
    for (const TailGroup &tail : tails) {
      // 用户逐调用点声明的变参个数：只保留前 N 个整数/浮点尾巴。
      if (!tail.Float) {
        if (varArgCounts && varArgCounts->Int >= 0 &&
            static_cast<int64_t>(integerTailCount) >= varArgCounts->Int) {
          continue;
        }
        ++integerTailCount;
      } else {
        if (varArgCounts && varArgCounts->Float >= 0 &&
            static_cast<int64_t>(floatTailCount) >= varArgCounts->Float) {
          continue;
        }
        ++floatTailCount;
      }
      if (shape.MaxArgs != 0 && args.size() >= shape.MaxArgs) {
        break;
      }
      // 一个变参实参最大 64 位；ZMM 的 call_in 只应覆盖低 64 位。
      const unsigned width =
          static_cast<unsigned>(std::min<uint64_t>(tail.End, 64));
      if (width == 0) {
        continue;
      }
      std::vector<BitSource> sources;
      sources.reserve(tail.Sources.size());
      for (const auto &[value, range] : tail.Sources) {
        sources.push_back(BitSource{value, range.first, range.second});
      }
      // 尾巴的位段缺口表示"这个调用点没有该位的证据"，不能为它补一条
      // 寄存器读：那会把编译器没触碰的寄存器值当成实参（hexx64 的 ZMM/
      // 分段 GPR 读膨胀）。缺口按 0 占位，寄存器顺序和实参个数保持不变。
      llvm::Value *assembled = assembleRange(
          builder, tail.Global, 0, width, sources, /*readGaps=*/false,
          tail.Global->getName() + ".vararg");
      llvm::Value *bits = bitsOf(builder, assembled, width);
      if (bits == nullptr) {
        continue;
      }
      if (tail.Float && width <= 32) {
        llvm::Value *f32Bits = bitsOf(builder, bits, 32);
        if (f32Bits == nullptr) {
          continue;
        }
        args.push_back(builder.CreateBitCast(
            f32Bits, llvm::Type::getFloatTy(Module.getContext())));
      } else if (tail.Float) {
        llvm::Value *wide = bitsOf(builder, bits, 64);
        if (wide == nullptr) {
          continue;
        }
        args.push_back(
            builder.CreateBitCast(wide, llvm::Type::getDoubleTy(Module.getContext())));
      } else {
        llvm::Value *wide = bitsOf(builder, bits, 64);
        if (wide == nullptr) {
          continue;
        }
        args.push_back(wide);
      }
    }
  }

  void rewriteInternalCall(llvm::CallBase &call) {
    llvm::Function *callee = call.getCalledFunction();
    auto newIt = NewFunctions.find(callee);
    const SignatureShape *shape = nullptr;
    bool externalCallee = false;
    auto shapeIt = Shapes.find(callee);
    if (shapeIt != Shapes.end()) {
      shape = &shapeIt->second;
    } else {
      auto externalIt = ExternalShapes.find(callee);
      if (externalIt != ExternalShapes.end()) {
        shape = &externalIt->second;
        externalCallee = true;
      }
    }
    // 地址被取走的函数已经 RAUW 成新对象：直接调用点的 callee 就是新对象，
    // shape 要从 ActiveShapes 取。
    if (shape == nullptr) {
      auto activeIt = ActiveShapes.find(callee);
      if (activeIt != ActiveShapes.end()) {
        shape = activeIt->second;
      }
    }
    if (shape == nullptr) {
      return;
    }
    std::vector<llvm::CallInst *> callIns = callInsBefore(&call);
    std::vector<llvm::CallInst *> callOuts = callOutsAfter(&call);
    // 外部声明已经就是 shape 的类型（没有重建新声明）：原 call 本身就是
    // 返回值载体。只在它确实有绑定的 call_out 时消费证据，避免改变没有
    // call_out 的外部调用原有物化行为。
    if (newIt == NewFunctions.end()) {
      // 类型未变化的内部函数也走 ActiveShapes：它的 call_in 只是局部 SSA
      // 交接证据，shape 已经不消费的寄存器绝不能再落成调用前寄存器写；
      // call_out 仍按 callee 的 MayBeDefined/返回槽解析。
      const bool internalActiveShape =
          !callee->isDeclaration() && ActiveShapes.count(callee) != 0;
      if (internalActiveShape) {
        for (llvm::CallInst *node : callIns) {
          std::optional<NativeRegisterBoundaryInfo> info =
              parseNativeRegisterBoundary(*node);
          // 只丢弃 callee 函数体完全不引用的寄存器证据：如果 callee 还会
          // 以寄存器读的形式使用该全局，这条 call_in 仍是它的实参通道，
          // 必须留给 rewriteBody 物化成调用前寄存器写。
          if (info && functionReferencesGlobal(*callee, info->Global)) {
            continue;
          }
          node->eraseFromParent();
        }
        if (!callOuts.empty()) {
          rewriteCallOuts(callee, *shape, &call, /*externalCallee=*/false,
                          callOuts);
        }
        ++Summary.CallsRewritten;
        return;
      }
      if (callOuts.empty()) {
        return;
      }
      for (llvm::CallInst *node : callIns) {
        node->eraseFromParent();
      }
      rewriteCallOuts(callee, *shape, &call, externalCallee, callOuts);
      ++Summary.CallsRewritten;
      return;
    }
    llvm::Function *newCallee = newIt->second;
    llvm::IRBuilder<> builder(&call);
    std::vector<llvm::Value *> args;
    args.reserve(shape->Params.size());
    for (const NativeSignatureSlot &slot : shape->Params) {
      llvm::Value *arg = buildArgForSlot(builder, callIns, slot, &call);
      if (arg == nullptr) {
        arg = llvm::Constant::getNullValue(slotType(slot));
        ++Summary.MissingArgs;
      }
      args.push_back(arg);
    }
    if (shape->VarArg) {
      appendVarArgTails(builder, callIns, &call, *shape, externalCallee, args);
    }
    llvm::CallInst *newCall = builder.CreateCall(newCallee, args);
    newCall->setCallingConv(call.getCallingConv());
    if (!call.getType()->isVoidTy()) {
      if (newCall->getType()->isVoidTy()) {
        // 旧调用有返回值、新调用没有：返回值无使用者时可以安全改写成 void；
        // 仍被使用时无法替换，保留旧调用。
        if (!call.use_empty()) {
          newCall->eraseFromParent();
          return;
        }
      } else if (newCall->getType() == call.getType()) {
        call.replaceAllUsesWith(newCall);
      } else {
        newCall->eraseFromParent();
        return;
      }
    }
    llvm::Instruction *callPointer = newCall;
    for (llvm::CallInst *node : callIns) {
      node->eraseFromParent();
    }
    call.eraseFromParent();
    ++Summary.CallsRewritten;
    rewriteCallOuts(newCallee, *shape, callPointer, externalCallee, callOuts);
  }

  void rewriteIndirectCalls() {
    std::vector<llvm::CallBase *> calls;
    for (llvm::Function &function : Module) {
      if (function.isDeclaration()) {
        continue;
      }
      for (llvm::Instruction &inst : llvm::instructions(function)) {
        auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
        if (call == nullptr || call->getCalledFunction() != nullptr ||
            IndirectCallShapes.count(call) == 0) {
          continue;
        }
        calls.push_back(call);
      }
    }
    for (llvm::CallBase *call : calls) {
      rewriteIndirectCall(*call);
    }
  }

  void rewriteIndirectCall(llvm::CallBase &call) {
    auto shapeIt = IndirectCallShapes.find(&call);
    if (shapeIt == IndirectCallShapes.end()) {
      return;
    }
    const SignatureShape &shape = shapeIt->second;
    std::vector<llvm::CallInst *> callIns = callInsBefore(&call);
    std::vector<llvm::CallInst *> callOuts = callOutsAfter(&call);
    llvm::IRBuilder<> builder(&call);
    std::vector<llvm::Value *> args;
    args.reserve(shape.Params.size());
    for (const NativeSignatureSlot &slot : shape.Params) {
      llvm::Value *arg = buildArgForSlot(builder, callIns, slot, &call);
      if (arg == nullptr) {
        arg = llvm::Constant::getNullValue(slotType(slot));
        ++Summary.MissingArgs;
      }
      args.push_back(arg);
    }
    llvm::FunctionType *newType =
        functionTypeForShape(Module.getContext(), shape);
    llvm::CallInst *newCall = builder.CreateCall(
        newType, call.getCalledOperand(), args, call.getName());
    newCall->setCallingConv(call.getCallingConv());
    newCall->setDebugLoc(call.getDebugLoc());
    if (auto *oldCall = llvm::dyn_cast<llvm::CallInst>(&call)) {
      // 保留 tail / musttail / notail，否则间接尾调用的返回通道会退化。
      newCall->setTailCallKind(oldCall->getTailCallKind());
    }
    newCall->copyMetadata(call);
    if (!call.getType()->isVoidTy()) {
      if (newCall->getType()->isVoidTy()) {
        // 显式 returns: [] 强制 void：旧返回值没有使用者时才允许改写。
        if (!call.use_empty()) {
          newCall->eraseFromParent();
          return;
        }
      } else if (newCall->getType() == call.getType()) {
        call.replaceAllUsesWith(newCall);
      } else {
        // 旧调用有返回值、新签名没有同类型返回：保留旧调用和它的 call_in。
        newCall->eraseFromParent();
        return;
      }
    }
    for (llvm::CallInst *node : callIns) {
      node->eraseFromParent();
    }
    call.eraseFromParent();
    ++Summary.CallsRewritten;
    // 间接 callee 的寄存器状态不可知，按外部 callee 处理：调用后未由返回槽
    // 覆盖的位才落 clobber_read。
    rewriteCallOuts(nullptr, shape, newCall, /*externalCallee=*/true, callOuts);
  }

  void rewriteCallOuts(llvm::Function *callee, const SignatureShape &shape,
                       llvm::Instruction *newCall, bool externalCallee,
                       llvm::ArrayRef<llvm::CallInst *> outs) {
    if (outs.empty()) {
      return;
    }
    // 函数对象可能已经换过（类型化替换）：先按 Function* 查，失败再按函数名
    // 查同一份 Demand facts。否则内部 callee 的 MayBeDefined 会丢成 0，
    // call_out 把本应完整的返回值误判成部分写、带回调用前的寄存器位。
    const std::map<std::string, const NativeRegisterDemandRegisterFacts *> *
        facts = nullptr;
    if (callee != nullptr) {
      auto factsIt = FactIndex.find(callee);
      if (factsIt != FactIndex.end()) {
        facts = &factsIt->second;
      } else {
        auto byNameIt = FactIndexByName.find(callee->getName().str());
        if (byNameIt != FactIndexByName.end()) {
          facts = &byNameIt->second;
        }
      }
    }
    std::unique_ptr<llvm::DominatorTree> domTree;
    for (llvm::CallInst *node : outs) {
      std::optional<NativeRegisterBoundaryInfo> info =
          parseNativeRegisterBoundary(*node);
      if (!info) {
        continue;
      }
      // newCall 必须支配 call_out 所在位置才能用返回值替换；被移动/异常
      // 布局不满足时退回寄存器读兜底。
      bool returnDominates = newCall != nullptr &&
                             !newCall->getType()->isVoidTy() &&
                             newCall->getFunction() == node->getFunction();
      if (returnDominates) {
        if (!domTree) {
          domTree =
              std::make_unique<llvm::DominatorTree>(*node->getFunction());
        }
        returnDominates = domTree->dominates(newCall, node);
      }
      llvm::IRBuilder<> builder(node);
      unsigned regWidth = Widths[info->Global];
      uint64_t offset = info->BitOffset;
      unsigned width = info->BitWidth;
      llvm::APInt defined(regWidth, 0);
      if (externalCallee) {
        // 外部 callee 的寄存器状态不可知：保守认为全部被改写。
        defined = llvm::APInt::getAllOnes(regWidth);
      } else if (facts != nullptr) {
        auto regIt = facts->find(unitName(info->Global));
        if (regIt != facts->end()) {
          defined = regIt->second->MayBeDefined.zextOrTrunc(regWidth);
        }
      }
      std::vector<std::tuple<llvm::Value *, unsigned, unsigned>> parts;
      std::set<unsigned> coveredBits;
      // 返回槽覆盖的位：从调用返回值里取。
      if (returnDominates) {
        for (unsigned index = 0; index < shape.Returns.size(); ++index) {
          const NativeSignatureSlot &slot = shape.Returns[index];
          if (slot.Unit == nullptr || slot.Unit->Global != info->Global) {
            continue;
          }
          uint64_t slotBegin = slot.OffsetBits;
          uint64_t slotEnd = slot.OffsetBits + slot.SizeBits;
          uint64_t wantBegin = std::max<uint64_t>(offset, slotBegin);
          uint64_t wantEnd = std::min<uint64_t>(offset + width, slotEnd);
          if (wantBegin >= wantEnd) {
            continue;
          }
          llvm::Value *slotValue = extractSlotResult(builder, shape, newCall,
                                                     index);
          if (slotValue == nullptr) {
            continue;
          }
          llvm::Value *slotBits = bitsOf(builder, slotValue, slot.SizeBits);
          llvm::Value *piece = extractBits(
              builder, slotBits, wantBegin - slotBegin,
              static_cast<unsigned>(wantEnd - wantBegin),
              unitName(info->Global) + ".ret_part");
          if (piece == nullptr) {
            continue;
          }
          parts.emplace_back(piece, static_cast<unsigned>(wantBegin - offset),
                             static_cast<unsigned>(wantEnd - wantBegin));
          for (uint64_t bit = wantBegin; bit < wantEnd; ++bit) {
            coveredBits.insert(static_cast<unsigned>(bit - offset));
          }
        }
      }
      // 被调函数没写过的位：沿用 pre。
      llvm::APInt throughMask =
          llvm::APInt::getLowBitsSet(regWidth, width).shl(offset) & ~defined;
      if (!throughMask.isZero()) {
        // 被调函数没写的位直接复用 pre：按掩码 and 后整段并进来（任意掩码
        // 都行，不要求从 bit 0 连续）。
        llvm::APInt localThrough =
            throughMask.lshr(offset).zextOrTrunc(width);
        llvm::Value *preBits = bitsOf(builder, info->Value, width);
        if (preBits != nullptr) {
          llvm::Value *masked = builder.CreateAnd(
              preBits, llvm::ConstantInt::get(
                           llvm::IntegerType::get(Module.getContext(), width),
                           localThrough),
              unitName(info->Global) + ".through");
          parts.emplace_back(masked, 0, width);
          for (unsigned bit = 0; bit < width; ++bit) {
            if (localThrough[bit]) {
              coveredBits.insert(bit);
            }
          }
        }
      }
      // 保底：无法承载的位（clobber 但没有返回槽）落寄存器读。
      llvm::Value *fallback = nullptr;
      if (coveredBits.size() < width) {
        fallback = registerRead(builder, info->Global, offset, width,
                                unitName(info->Global) + ".clobber_read");
      }
      llvm::Value *assembled =
          assembleBits(builder, parts, width, fallback,
                       unitName(info->Global) + ".out", nullptr);
      if (assembled == nullptr) {
        continue;
      }
      node->replaceAllUsesWith(assembled);
      node->eraseFromParent();
      ++Summary.CallOutNodes;
    }
  }

  llvm::Value *extractSlotResult(llvm::IRBuilder<> &builder,
                                 const SignatureShape &shape,
                                 llvm::Instruction *call, unsigned index) {
    if (index >= shape.Returns.size()) {
      return nullptr;
    }
    if (shape.Returns.size() == 1) {
      return call;
    }
    if (!call->getType()->isStructTy()) {
      return nullptr;
    }
    return builder.CreateExtractValue(call, index,
                                      "ret." + shape.Returns[index].Unit->Name);
  }

  std::string unitName(llvm::GlobalVariable *global) const {
    for (auto &[candidate, unit] : Units) {
      if (candidate == global) {
        return unit.Name;
      }
    }
    return {};
  }

  // 剩余（未重写）call_in 的回写防呆：值本身就是同一寄存器的入口读
  // （未改动的 entry 边界节点，或 entry 已替换成的 load / partial_read）时，
  // `store (load @REG), @REG` 是自读写回，没有任何语义，直接丢掉。
  bool valueIsSameRegisterEntryRead(llvm::Value *value,
                                    llvm::GlobalVariable *global) const {
    if (value == nullptr || global == nullptr) {
      return false;
    }
    if (auto *call = llvm::dyn_cast<llvm::CallInst>(value)) {
      if (std::optional<NativeRegisterBoundaryInfo> info =
              parseNativeRegisterBoundary(*call);
          info && info->Kind == NativeRegisterBoundaryKind::Entry &&
          info->Global == global) {
        return true;
      }
      if (std::optional<NativeRegisterPartialReadInfo> info =
              parseNativeRegisterPartialRead(*call);
          info && info->Global == global) {
        return true;
      }
      return false;
    }
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(value)) {
      return load->getPointerOperand()->stripPointerCasts() == global;
    }
    return false;
  }

  void rewriteBodies() {
    for (llvm::Function &function : Module) {
      if (function.isDeclaration()) {
        continue;
      }
      rewriteBody(function);
    }
  }

  // 从合并后的栈形参里取出一次访问所需的字节片段（小端）：先按相对字节
  // 偏移右移，再截到访问类型。访问比槽窄时截断，相同宽度时直接复用。
  llvm::Value *extractStackSlotValue(llvm::IRBuilder<> &builder,
                                     llvm::Value *argument,
                                     uint64_t relativeBytes,
                                     llvm::Type *accessType,
                                     llvm::StringRef name) {
    if (argument == nullptr || accessType == nullptr ||
        !accessType->isSized()) {
      return nullptr;
    }
    llvm::Type *argType = argument->getType();
    if (!argType->isSized()) {
      return nullptr;
    }
    if (relativeBytes == 0 && argType == accessType) {
      return argument;
    }
    unsigned accessBits = accessType->getScalarSizeInBits();
    unsigned argBits = argType->getScalarSizeInBits();
    if (accessBits == 0 || argBits == 0) {
      return nullptr;
    }
    llvm::Type *argIntType =
        llvm::IntegerType::get(accessType->getContext(), argBits);
    llvm::Value *bits = argument;
    if (!argType->isIntegerTy()) {
      if (!argType->isFloatingPointTy()) {
        return nullptr;
      }
      bits = builder.CreateBitCast(argument, argIntType,
                                   name + ".bits");
    }
    if (relativeBytes != 0) {
      uint64_t shift = relativeBytes * 8;
      if (shift >= argBits) {
        return nullptr;
      }
      bits = builder.CreateLShr(bits,
                                llvm::ConstantInt::get(argIntType, shift),
                                name + ".shr");
    }
    if (accessType->isIntegerTy()) {
      if (accessBits == argBits) {
        return bits;
      }
      if (accessBits > argBits) {
        return builder.CreateZExt(bits, accessType, name + ".zext");
      }
      return builder.CreateTrunc(bits, accessType, name + ".trunc");
    }
    if (accessType->isFloatingPointTy()) {
      if (accessBits > argBits) {
        return nullptr;
      }
      llvm::Value *narrow = bits;
      if (accessBits != argBits) {
        llvm::Type *accessIntType =
            llvm::IntegerType::get(accessType->getContext(), accessBits);
        narrow =
            builder.CreateTrunc(bits, accessIntType, name + ".trunc");
      }
      return builder.CreateBitCast(narrow, accessType, name + ".cast");
    }
    return nullptr;
  }

  struct StackSlotAccess {
    llvm::Instruction *Inst = nullptr;
    uint64_t Offset = 0;
    uint64_t Size = 0;
    bool IsStore = false;
  };

  void rewriteStackParamLoads(llvm::Function &function,
                             const SignatureShape &shape) {
    bool hasStackParam = false;
    for (const NativeSignatureSlot &slot : shape.Params) {
      if (slot.Kind == NativeSignatureSlotKind::IntegerStack ||
          slot.Kind == NativeSignatureSlotKind::FloatStack) {
        hasStackParam = true;
        break;
      }
    }
    if (!hasStackParam) {
      return;
    }
    NativeStackAddressAnalysis *analysis = stackAnalysis(function);
    if (analysis == nullptr) {
      return;
    }
    const llvm::DataLayout &layout = Module.getDataLayout();
    std::vector<StackSlotAccess> accesses;
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      llvm::Value *pointer = nullptr;
      llvm::Type *type = nullptr;
      bool isStore = false;
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        if (!load->getType()->isSized()) {
          continue;
        }
        pointer = load->getPointerOperand();
        type = load->getType();
      } else if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        if (!store->getValueOperand()->getType()->isSized()) {
          continue;
        }
        pointer = store->getPointerOperand();
        type = store->getValueOperand()->getType();
        isStore = true;
      } else {
        continue;
      }
      std::optional<NativeStackAddress> address =
          analysis->addressForPointer(pointer);
      if (!address ||
          address->Kind != NativeStackAddressKind::EntryStackPointer ||
          address->Offset < 0) {
        continue;
      }
      uint64_t size = layout.getTypeStoreSize(type).getFixedValue();
      if (size == 0) {
        continue;
      }
      accesses.push_back(StackSlotAccess{&inst,
                                         static_cast<uint64_t>(address->Offset),
                                         size, isStore});
    }
    if (accesses.empty()) {
      return;
    }

    unsigned paramIndex = 0;
    for (const NativeSignatureSlot &slot : shape.Params) {
      llvm::Argument *argument =
          paramIndex < function.arg_size() ? function.getArg(paramIndex)
                                           : nullptr;
      ++paramIndex;
      if (slot.Kind != NativeSignatureSlotKind::IntegerStack &&
          slot.Kind != NativeSignatureSlotKind::FloatStack) {
        continue;
      }
      if (argument == nullptr) {
        continue;
      }
      uint64_t slotSize = slot.StackSize;
      if (slotSize == 0) {
        llvm::Type *type = slotType(slot);
        if (type == nullptr || !type->isSized()) {
          continue;
        }
        slotSize = layout.getTypeStoreSize(type).getFixedValue();
      }
      if (slotSize == 0) {
        continue;
      }
      const uint64_t slotEnd = slot.StackOffset + slotSize;
      std::vector<size_t> contained;
      bool mutated = false;
      bool unsafe = false;
      for (size_t index = 0; index < accesses.size(); ++index) {
        const StackSlotAccess &access = accesses[index];
        const uint64_t accessEnd = access.Offset + access.Size;
        bool overlaps =
            access.Offset < slotEnd && slot.StackOffset < accessEnd;
        if (!overlaps) {
          continue;
        }
        bool isContained = access.Offset >= slot.StackOffset &&
                           accessEnd <= slotEnd;
        if (!isContained) {
          // 跨槽 store 不能只改到局部 alloca：它还会写槽外字节。
          if (access.IsStore) {
            unsafe = true;
            break;
          }
          continue;
        }
        contained.push_back(index);
        if (access.IsStore) {
          mutated = true;
        }
      }
      if (unsafe || contained.empty()) {
        continue;
      }
      std::string slotName =
          slot.AbiName.empty() ? "stack.local" : slot.AbiName;
      if (!mutated) {
        for (size_t index : contained) {
          StackSlotAccess &access = accesses[index];
          if (access.IsStore || access.Inst == nullptr ||
              access.Inst->getParent() == nullptr) {
            continue;
          }
          auto *load = llvm::cast<llvm::LoadInst>(access.Inst);
          llvm::IRBuilder<> builder(load);
          llvm::Value *value = extractStackSlotValue(
              builder, argument, access.Offset - slot.StackOffset,
              load->getType(), slotName + ".load");
          if (value == nullptr) {
            continue;
          }
          load->replaceAllUsesWith(value);
          load->eraseFromParent();
          access.Inst = nullptr;
        }
        continue;
      }
      // 被原地修改的入口栈参数槽：入口处 local alloca 承载形参初始值，再把
      // 区间内所有 load/store 改到这个局部对象。后续 InstCombine 会把
      // store->load 前向成 SSA，既保留“修改后值”的语义，也彻底去掉
      // %RSP.entry 的使用者。
      llvm::BasicBlock &entryBlock = function.getEntryBlock();
      llvm::IRBuilder<> entryBuilder(&entryBlock, entryBlock.begin());
      llvm::AllocaInst *local = entryBuilder.CreateAlloca(
          argument->getType(), nullptr, slotName + ".local");
      entryBuilder.CreateStore(argument, local);
      for (size_t index : contained) {
        StackSlotAccess &access = accesses[index];
        if (access.Inst == nullptr || access.Inst->getParent() == nullptr) {
          continue;
        }
        uint64_t relative = access.Offset - slot.StackOffset;
        llvm::IRBuilder<> builder(access.Inst);
        llvm::Value *pointer = local;
        if (relative != 0) {
          pointer = builder.CreateInBoundsGEP(
              llvm::Type::getInt8Ty(Module.getContext()), local,
              llvm::ConstantInt::get(
                  llvm::Type::getInt64Ty(Module.getContext()), relative),
              slotName + ".local.ptr");
        }
        access.Inst->setOperand(access.IsStore ? 1 : 0, pointer);
        // 合并后的宽形参 alloca 只在类型 ABI 对齐上有保证；非零相对偏移
        // 不一定满足原访问的对齐要求，保守降到 align 1（绝不抬高）。
        if (relative != 0) {
          if (auto *load = llvm::dyn_cast<llvm::LoadInst>(access.Inst)) {
            if (relative % load->getAlign().value() != 0) {
              load->setAlignment(llvm::Align(1));
            }
          } else if (auto *store =
                         llvm::dyn_cast<llvm::StoreInst>(access.Inst)) {
            if (relative % store->getAlign().value() != 0) {
              store->setAlignment(llvm::Align(1));
            }
          }
        }
      }
    }
  }

  void rewriteBody(llvm::Function &function) {
    auto shapeIt = ActiveShapes.find(&function);
    const SignatureShape *shape =
        shapeIt != ActiveShapes.end() ? shapeIt->second : nullptr;

    std::vector<llvm::CallInst *> entries;
    std::vector<llvm::CallInst *> callIns;
    std::vector<llvm::CallInst *> callOuts;
    std::vector<llvm::CallInst *> exits;
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
      if (call == nullptr) {
        continue;
      }
      std::optional<NativeRegisterBoundaryInfo> info =
          parseNativeRegisterBoundary(*call);
      if (!info) {
        continue;
      }
      switch (info->Kind) {
      case NativeRegisterBoundaryKind::Entry:
        entries.push_back(call);
        break;
      case NativeRegisterBoundaryKind::CallIn:
        callIns.push_back(call);
        break;
      case NativeRegisterBoundaryKind::CallOut:
        callOuts.push_back(call);
        break;
      case NativeRegisterBoundaryKind::Exit:
        exits.push_back(call);
        break;
      }
    }

    for (llvm::CallInst *node : entries) {
      std::optional<NativeRegisterBoundaryInfo> info =
          parseNativeRegisterBoundary(*node);
      if (!info) {
        continue;
      }
      llvm::IRBuilder<> builder(node);
      llvm::Value *value =
          shape != nullptr
              ? buildEntryValue(function, *shape, *info, builder)
              : registerRead(builder, info->Global, info->BitOffset,
                             info->BitWidth,
                             unitName(info->Global) + ".entry_read");
      if (value == nullptr) {
        continue;
      }
      node->replaceAllUsesWith(value);
      node->eraseFromParent();
      ++Summary.EntryNodes;
    }

    if (shape != nullptr) {
      rewriteStackParamLoads(function, *shape);
    }

    // 没有被内部调用重写消费的 call_in：调用前落寄存器写（外部/间接调用）。
    for (llvm::CallInst *node : callIns) {
      std::optional<NativeRegisterBoundaryInfo> info =
          parseNativeRegisterBoundary(*node);
      if (!info) {
        continue;
      }
      if (valueIsSameRegisterEntryRead(info->Value, info->Global)) {
        node->eraseFromParent();
        ++Summary.CallInNodes;
        continue;
      }
      llvm::IRBuilder<> builder(node);
      registerWrite(builder, info->Global, info->BitOffset, info->BitWidth,
                    info->Value, unitName(info->Global) + ".arg_store");
      node->eraseFromParent();
      ++Summary.CallInNodes;
      ++Summary.ExternalCallsMaterialized;
    }

    // 同上：没被重写的 call_out 落调用后寄存器读。
    for (llvm::CallInst *node : callOuts) {
      std::optional<NativeRegisterBoundaryInfo> info =
          parseNativeRegisterBoundary(*node);
      if (!info) {
        continue;
      }
      llvm::IRBuilder<> builder(node);
      llvm::Value *value =
          registerRead(builder, info->Global, info->BitOffset, info->BitWidth,
                       unitName(info->Global) + ".clobber_read");
      if (value == nullptr) {
        continue;
      }
      node->replaceAllUsesWith(value);
      node->eraseFromParent();
      ++Summary.CallOutNodes;
    }

    rewriteReturns(function, shape, exits);
    for (llvm::CallInst *node : exits) {
      if (node->getParent() != nullptr) {
        node->eraseFromParent();
      }
      ++Summary.ExitNodes;
    }
  }

  void rewriteReturns(llvm::Function &function, const SignatureShape *shape,
                      llvm::ArrayRef<llvm::CallInst *> exits) {
    for (llvm::BasicBlock &block : function) {
      auto *ret = llvm::dyn_cast<llvm::ReturnInst>(block.getTerminator());
      if (ret == nullptr) {
        continue;
      }
      if (shape == nullptr || shape->Returns.empty()) {
        if (ret->getReturnValue() != nullptr) {
          llvm::IRBuilder<> builder(ret);
          builder.CreateRetVoid();
          ret->eraseFromParent();
        }
        continue;
      }
      llvm::IRBuilder<> builder(ret);
      std::vector<llvm::Value *> values;
      for (const NativeSignatureSlot &slot : shape->Returns) {
        std::vector<BitSource> sources;
        if (slot.Unit != nullptr) {
          // 先 exit（写过的位），再形参（ReturnEntry 双向位）；重叠的位不会
          // 被重复拼，剩下的位落寄存器读。
          for (llvm::CallInst *node : exits) {
            if (node->getParent() != &block) {
              continue;
            }
            std::optional<NativeRegisterBoundaryInfo> info =
                parseNativeRegisterBoundary(*node);
            if (!info || info->Global != slot.Unit->Global) {
              continue;
            }
            sources.push_back(
                BitSource{info->Value, info->BitOffset, info->BitWidth});
          }
          for (const BitSource &source :
               paramSources(function, *shape, slot.Unit->Global, builder)) {
            sources.push_back(source);
          }
        }
        llvm::Value *bits = assembleRange(
            builder, slot.Unit->Global, slot.OffsetBits, slot.SizeBits,
            sources, /*readGaps=*/true, slot.Unit->Name + ".ret_bits");
        llvm::Value *value = bitsToSlot(builder, bits, slot);
        if (value == nullptr) {
          value = llvm::Constant::getNullValue(slotType(slot));
        }
        values.push_back(value);
      }
      llvm::Value *returnValue = nullptr;
      if (values.size() == 1) {
        returnValue = values.front();
      } else {
        llvm::Type *structType = returnTypeForShape(Module.getContext(), *shape);
        returnValue = llvm::UndefValue::get(structType);
        for (unsigned index = 0; index < values.size(); ++index) {
          returnValue = builder.CreateInsertValue(returnValue, values[index],
                                                  index);
        }
      }
      builder.CreateRet(returnValue);
      ret->eraseFromParent();
    }
  }

  void finalize() {
    // 删除空的旧函数（已经 splice 掉函数体、且不再被调用）。
    for (auto &[oldFunction, newFunction] : NewFunctions) {
      (void)newFunction;
      if (oldFunction->use_empty() && oldFunction->empty() &&
          oldFunction->getParent() != nullptr) {
        oldFunction->eraseFromParent();
      }
    }
    // 删除残留的边界节点（理论上已被全部替换；保底再扫一遍）。
    for (llvm::Function &function : Module) {
      if (function.isDeclaration()) {
        continue;
      }
      for (llvm::Instruction &inst : llvm::instructions(function)) {
        auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
        if (call != nullptr && parseNativeRegisterBoundary(*call).has_value()) {
          ++Summary.RemainingBoundaryNodes;
        }
      }
    }
    // 无用的边界声明。
    std::vector<llvm::Function *> dead;
    for (llvm::Function &function : Module) {
      if (function.isDeclaration() && function.use_empty() &&
          isNativeRegisterBoundaryName(function.getName())) {
        dead.push_back(&function);
      }
    }
    for (llvm::Function *function : dead) {
      function->eraseFromParent();
    }
    // partial_read 是"读全局寄存器"的纯值操作：lifter 建的声明没有属性，
    // InstCombine/BDCE 不会删没人用的读。补上 readnone + nounwind + willreturn，
    // 接口重建后没人观察的读取就会自然消失。
    for (llvm::Function &function : Module) {
      if (!function.isDeclaration() ||
          !function.getName().starts_with("notdec.partial_read.")) {
        continue;
      }
      // partial_read 只读它自己的 @REG 参数指向的全局，不能标成 readnone：
      // 否则 InstCombine/EarlyCSE 会跨 store/外部调用把它 CSE 或上提。
      // argMemOnly(Ref) 仍然让"没有使用者的读"可以被 DCE 掉。
      function.setMemoryEffects(
          llvm::MemoryEffects::argMemOnly(llvm::ModRefInfo::Ref));
      function.addFnAttr(llvm::Attribute::NoUnwind);
      function.addFnAttr(llvm::Attribute::WillReturn);
    }
    // 调用点栈实参已经全部读入实参列表，现在才允许清死保存。
    const std::map<std::string, std::set<std::string>> preservedCalleeSaved =
        collectPreservedCalleeSavedRegisters(Abi, Demand, Options.Sound);
    runInterfaceSimplification(Module);
    eraseDeadNativeFrameSaves(Module, Units, preservedCalleeSaved);
    runInterfaceSimplification(Module);
    // 后置 native 栈帧/canary 清理：删掉死 @ESP/@RSP 读写、死 alloca/store，
    // 再跑一轮轻量收尾简化。旧 register-elimination 路径在 L473-L495 做的是
    // 同一组收尾。
    NativeStackFrameCleanupOptions cleanupOptions;
    cleanupOptions.StackPointerRegister = Abi.StackPointer;
    cleanupOptions.Registers = Options.IgnoredRegisters;
    (void)runNativeStackFrameCleanup(Module, cleanupOptions);
    (void)runNativeStackCanaryCleanup(Module);
    eraseDeadNativeFrameSaves(Module, Units, preservedCalleeSaved);
    runInterfaceSimplification(Module);
    // !notdec.callsite 只是局部 SSA 到接口重建之间的临时绑定，不进入最终 IR。
    removeNativeRegisterCallsiteMetadata(Module);
    // Phase 1 交接的未知外部固定前缀和间接调用输入槽也是临时 metadata。
    removeNativeExternalInputMetadata(Module);
    removeNativeIndirectInputMetadata(Module);
    removeCallsiteStackPointerOffsetMetadata(Module);
    removeCallsiteVarArgHintMetadata(Module);
  }

  llvm::Module &Module;
  NativeRegisterInterfaceRewriteOptions Options;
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
  // 重建后的 Function 对象 → shape（旧对象在 Shapes 里；类型没变的函数直接复用）。
  std::map<llvm::Function *, const SignatureShape *> ActiveShapes;
  std::map<llvm::Function *, llvm::Function *> NewFunctions;
  NativeRegisterInterfaceRewriteSummary Summary;
};


NativeRegisterInterfaceRewriteSummary runNativeRegisterInterfaceRewrite(
    llvm::Module &module,
    const NativeRegisterInterfaceRewriteOptions &options) {
  InterfaceRewriter rewriter(module, options);
  NativeRegisterInterfaceRewriteSummary summary = rewriter.run();
  if (options.PrintSummary) {
    printNativeRegisterInterfaceRewriteSummary(summary, llvm::errs());
  }
  return summary;
}

void printNativeRegisterInterfaceRewriteSummary(
    const NativeRegisterInterfaceRewriteSummary &summary,
    llvm::raw_ostream &os) {
  os << "Native register interface rewrite: functions_seen="
     << summary.FunctionsSeen
     << " rewritten=" << summary.FunctionsRewritten
     << " calls_rewritten=" << summary.CallsRewritten
     << " external_calls_materialized="
     << summary.ExternalCallsMaterialized
     << " entries=" << summary.EntryNodes
     << " call_ins=" << summary.CallInNodes
     << " call_outs=" << summary.CallOutNodes
     << " exits=" << summary.ExitNodes
     << " fallback_reads=" << summary.FallbackRegisterReads
     << " missing_args=" << summary.MissingArgs
     << " skipped_vararg=" << summary.SkippedVarArgFunctions
     << " remaining_boundary_nodes=" << summary.RemainingBoundaryNodes
     << "\n";
}

} // namespace notdec::bin2llvm
