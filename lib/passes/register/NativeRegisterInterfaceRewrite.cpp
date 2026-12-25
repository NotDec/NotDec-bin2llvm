#include "notdec-bin2llvm/passes/register/NativeRegisterInterfaceRewrite.h"

#include "CalleeSavedSaveAnalysis.h"
#include "RegisterEliminationInternal.h"
#include "RegisterSummaryInternal.h"

#include "notdec-bin2llvm/intrinsics/NativeRegisterBoundary.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialRead.h"
#include "notdec-bin2llvm/intrinsics/NativeRegisterPartialWrite.h"
#include "notdec-bin2llvm/passes/register/NativeRegisterDemandAnalysis.h"

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/APInt.h"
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
std::map<std::string, std::map<std::string, llvm::APInt>>
collectPreservedCalleeSavedRegisters(const AbiFacts &abi,
                                     const NativeRegisterDemandSummary &demand,
                                     bool sound = false) {
  std::map<std::string, std::map<std::string, llvm::APInt>> preserved;
  for (const NativeRegisterDemandFunctionFacts &function : demand.Functions) {
    for (const auto &[name, registerFacts] : function.Registers) {
      if (abi.Unaffected.count(name) == 0 || name == abi.StackPointer) {
        continue;
      }
      unsigned width = registerFacts.MayBeDefined.getBitWidth();
      if (width == 0) {
        width = registerFacts.MayUseEntry.getBitWidth();
      }
      if (width == 0) {
        continue;
      }
      llvm::APInt unaffectedMask = llvm::APInt::getAllOnes(width);
      auto maskIt = abi.UnaffectedMasks.find(name);
      if (maskIt != abi.UnaffectedMasks.end() &&
          maskIt->second.getBitWidth() != 0) {
        unaffectedMask = maskIt->second.zextOrTrunc(width);
      }
      if (!(registerFacts.MayBeDefined.zextOrTrunc(width) & unaffectedMask)
               .isZero()) {
        continue;
      }
      // 保守模式（默认）只要求"低 8 位没有作为入口值被使用"：中段/高位读
      // 不会成为形参，保存链仍可证明是死保存。sound 模式保持整寄存器
      // MayUseEntry 必须为 0。
      const llvm::APInt &use = registerFacts.MayUseEntry;
      bool blocksPreserved = false;
      if (sound) {
        blocksPreserved =
            use.getBitWidth() != 0 &&
            !(use.zextOrTrunc(width) & unaffectedMask).isZero();
      } else if (use.getBitWidth() != 0) {
        llvm::APInt lowByte =
            llvm::APInt::getLowBitsSet(width, std::min<unsigned>(8, width));
        blocksPreserved = !(use.zextOrTrunc(width) & lowByte).isZero();
      }
      if (blocksPreserved) {
        continue;
      }
      preserved[function.FunctionName][name] = unaffectedMask;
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

bool isClosedCycleValueTransferInstruction(const llvm::Instruction *inst) {
  if (inst == nullptr) {
    return false;
  }
  if (llvm::isa<llvm::PHINode>(inst) || llvm::isa<llvm::SelectInst>(inst) ||
      llvm::isa<llvm::TruncInst>(inst) || llvm::isa<llvm::ZExtInst>(inst)) {
    return true;
  }
  if (const auto *bin = llvm::dyn_cast<llvm::BinaryOperator>(inst)) {
    switch (bin->getOpcode()) {
    case llvm::Instruction::Or:
    case llvm::Instruction::And:
    case llvm::Instruction::Shl:
    case llvm::Instruction::LShr:
      return true;
    default:
      return false;
    }
  }
  return false;
}

using FrameStoresByBlock =
    std::map<const llvm::BasicBlock *, std::vector<FrameStoreRange>>;

// 帧 load 的到达写收集：只沿 load 之前的反向 CFG 找覆盖
// [loadOffset, loadOffset+loadSize) 的最近写。load 之后对同槽的复用写不在
// 反向路径上，绝不能被当成 load 的写入者（hexx64 尾合块弹栈后的局部变量复用
// 就是被旧的全函数 store 扫描误伤的）。每条到达入口的路径都必须被完整覆盖，
// 预算 256 个块；撞预算返回 false。outReachingStores 仅收集到达写，可能含
// 重复 StoreInst*，由调用方的幂等工作表求解器处理。
bool collectFrameLoadReachingStores(
    llvm::LoadInst &load, int64_t loadOffset, uint64_t loadSize,
    llvm::AllocaInst *frame, const FrameStoresByBlock &stores,
    llvm::SmallVectorImpl<llvm::StoreInst *> &outReachingStores) {
  (void)stores;
  if (loadSize == 0 || loadSize > 64 || load.getParent() == nullptr) {
    return false;
  }
  const llvm::DataLayout &layout = load.getModule()->getDataLayout();
  const uint64_t initialMask =
      loadSize == 64 ? ~0ULL : ((1ULL << loadSize) - 1ULL);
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
      outReachingStores.push_back(store);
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
    if (predecessors(block).empty()) {
      return false;
    }
    for (llvm::BasicBlock *predecessor : predecessors(block)) {
      worklist.push_back({predecessor, currentMask});
    }
  }
  return sawStore;
}

// native frame 的死保存消除：入口寄存器只被保存进帧槽、而该槽从来没有被读过
// 时，这条 store（和它的入口读）没有任何语义。
uint64_t eraseDeadNativeFrameSaves(
    llvm::Module &module,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const std::map<std::string, std::map<std::string, llvm::APInt>>
        &preservedCalleeSaved) {
  uint64_t erased = 0;
  bool changed = true;
  while (changed) {
    changed = false;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    const std::map<std::string, llvm::APInt> *preserved = nullptr;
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
      std::vector<std::pair<llvm::LoadInst *, std::pair<int64_t, uint64_t>>>
          frameLoads;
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
      // 从 frame 出发按“当前值”遍历：每条 StoreInst 才能明确区分当前值
      // 是作为 pointerOperand（本帧槽写入）还是作为 valueOperand（帧派生
      // 地址/整数被存进内存，即真正的逃逸）。
      std::vector<llvm::Value *> worklist{frame};
      std::set<llvm::Value *> seen;
      while (!worklist.empty()) {
        llvm::Value *value = worklist.back();
        worklist.pop_back();
        if (!seen.insert(value).second) {
          continue;
        }
        for (llvm::User *user : value->users()) {
          // 地址比较不读写槽内容。死比较（如 add rsp 后的标志比较）以前会把
          // 整帧误判成逃逸，放过全部死保存。
          if (llvm::isa<llvm::ICmpInst>(user)) {
            continue;
          }
          if (auto *cast = llvm::dyn_cast<llvm::BitCastInst>(user)) {
            worklist.push_back(cast);
            continue;
          }
          if (auto *toInt = llvm::dyn_cast<llvm::PtrToIntInst>(user)) {
            int64_t offset = 0;
            if (!constantAllocaOffset(toInt->getPointerOperand(), frame,
                                      offset)) {
              escaped = true;
              hasUnknownEscape = true;
              continue;
            }
            escapedPtrOffsets.push_back(offset);
            worklist.push_back(toInt);
            continue;
          }
          if (auto *toPtr = llvm::dyn_cast<llvm::IntToPtrInst>(user)) {
            int64_t offset = 0;
            if (!constantAllocaOffset(toPtr, frame, offset)) {
              escaped = true;
              hasUnknownEscape = true;
              continue;
            }
            worklist.push_back(toPtr);
            continue;
          }
          if (auto *zext = llvm::dyn_cast<llvm::ZExtInst>(user)) {
            int64_t offset = 0;
            if (!integerFrameOffset(zext, frame, offset)) {
              escaped = true;
              hasUnknownEscape = true;
              continue;
            }
            worklist.push_back(zext);
            continue;
          }
          if (auto *trunc = llvm::dyn_cast<llvm::TruncInst>(user)) {
            int64_t offset = 0;
            if (!integerFrameOffset(trunc, frame, offset)) {
              escaped = true;
              hasUnknownEscape = true;
              continue;
            }
            worklist.push_back(trunc);
            continue;
          }
          if (auto *bin = llvm::dyn_cast<llvm::BinaryOperator>(user)) {
            bool constantDerived = false;
            if (bin->getOperand(0) == value) {
              constantDerived =
                  llvm::isa<llvm::ConstantInt>(bin->getOperand(1));
            } else if (bin->getOperand(1) == value) {
              constantDerived =
                  llvm::isa<llvm::ConstantInt>(bin->getOperand(0));
            }
            if (!constantDerived ||
                (bin->getOpcode() != llvm::Instruction::Add &&
                 bin->getOpcode() != llvm::Instruction::Sub &&
                 bin->getOpcode() != llvm::Instruction::Or)) {
              escaped = true;
              hasUnknownEscape = true;
              continue;
            }
            worklist.push_back(bin);
            continue;
          }
          if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(user)) {
            if (gep->getPointerOperand() != value) {
              escaped = true;
              hasUnknownEscape = true;
              continue;
            }
            int64_t offset = 0;
            if (!constantAllocaOffset(gep, frame, offset)) {
              escaped = true;
              hasUnknownEscape = true;
              continue;
            }
            worklist.push_back(gep);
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
            if (!constantAllocaOffset(load->getPointerOperand(), frame,
                                      offset)) {
              escaped = true;
              hasUnknownLoad = true;
              continue;
            }
            frameLoads.push_back(
                {load, {offset, module.getDataLayout()
                                   .getTypeStoreSize(load->getType())
                                   .getFixedValue()}});
            continue;
          }
          if (auto *store = llvm::dyn_cast<llvm::StoreInst>(user)) {
            int64_t offset = 0;
            if (store->getValueOperand() == value) {
              // 帧派生指针/整数作为值写进内存：地址已经逃逸，之后可能经
              // 该槽加载回来间接访问帧内任意槽。能折回常量偏移时记录该
              // 槽，避免把它当普通保存删掉；同时按未知 load 处理整帧。
              if (constantAllocaOffset(value, frame, offset) ||
                  integerFrameOffset(value, frame, offset)) {
                escapedPtrOffsets.push_back(offset);
              } else {
                hasUnknownEscape = true;
              }
              escaped = true;
              hasUnknownLoad = true;
              continue;
            }
            if (store->getPointerOperand() == value) {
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
            escaped = true;
            hasUnknownEscape = true;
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
      auto matchLeaf = [&](llvm::Value *candidate,
                           unsigned maxObservedBits) -> CalleeSavedLeafMatch {
        if (auto *load = llvm::dyn_cast<llvm::LoadInst>(candidate)) {
          if (load->isVolatile() || load->isAtomic()) {
            return {CalleeSavedLeafMatchKind::InvalidLeaf, nullptr};
          }
          auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
              load->getPointerOperand()->stripPointerCasts());
          if (global == nullptr) {
            return {};
          }
          auto unitIt = units.find(global);
          if (unitIt == units.end()) {
            return {};
          }
          auto preservedIt = preserved->find(unitIt->second.Name);
          if (preservedIt == preserved->end()) {
            return {CalleeSavedLeafMatchKind::InvalidLeaf, nullptr};
          }
          const llvm::APInt &preservedMask = preservedIt->second;
          unsigned fullWidth = preservedMask.getBitWidth();
          if (fullWidth == 0) {
            return {CalleeSavedLeafMatchKind::InvalidLeaf, nullptr};
          }
          unsigned effectiveBits =
              (maxObservedBits > 0 && maxObservedBits < fullWidth)
                  ? maxObservedBits
                  : fullWidth;
          llvm::APInt effectiveMask =
              llvm::APInt::getLowBitsSet(fullWidth, effectiveBits);
          if (effectiveMask.isZero() ||
              (preservedMask & effectiveMask) != effectiveMask) {
            return {CalleeSavedLeafMatchKind::InvalidLeaf, nullptr};
          }
          return {CalleeSavedLeafMatchKind::ValidLeaf, global};
        }
        if (auto *call = llvm::dyn_cast<llvm::CallBase>(candidate)) {
          std::optional<NativeRegisterPartialReadInfo> partial =
              parseNativeRegisterPartialRead(*call);
          if (!partial) {
            return {};
          }
          if (partial->Global == nullptr || partial->BitOffset != 0 ||
              partial->ReadWidth == 0) {
            return {CalleeSavedLeafMatchKind::InvalidLeaf, nullptr};
          }
          auto unitIt = units.find(partial->Global);
          if (unitIt == units.end()) {
            return {CalleeSavedLeafMatchKind::InvalidLeaf, nullptr};
          }
          auto preservedIt = preserved->find(unitIt->second.Name);
          if (preservedIt == preserved->end()) {
            return {CalleeSavedLeafMatchKind::InvalidLeaf, nullptr};
          }
          unsigned effectiveBits =
              (maxObservedBits > 0 &&
               maxObservedBits < partial->ReadWidth)
                  ? maxObservedBits
                  : partial->ReadWidth;
          llvm::APInt effectiveMask =
              registerRangeMask(partial->Global, 0, effectiveBits);
          const llvm::APInt &preservedMask = preservedIt->second;
          bool pure = effectiveMask.getBitWidth() != 0 &&
                      !effectiveMask.isZero() &&
                      preservedMask.getBitWidth() ==
                          effectiveMask.getBitWidth() &&
                      (preservedMask & effectiveMask) == effectiveMask;
          if (!pure) {
            return {CalleeSavedLeafMatchKind::InvalidLeaf, nullptr};
          }
          return {CalleeSavedLeafMatchKind::ValidLeaf, partial->Global};
        }
        return {};
      };
      auto collectFrameReachingStoresForLoad =
          [&](llvm::LoadInst &load,
              llvm::SmallVectorImpl<llvm::StoreInst *> &out) -> bool {
        int64_t loadOffset = 0;
        if (!constantAllocaOffset(load.getPointerOperand(), frame,
                                  loadOffset)) {
          return false;
        }
        uint64_t loadSize =
            module.getDataLayout()
                .getTypeStoreSize(load.getType())
                .getFixedValue();
        if (storeRangeContainsEscapedPointer({loadOffset, loadSize},
                                             escapedPtrOffsets)) {
          return false;
        }
        return collectFrameLoadReachingStores(
            load, loadOffset, loadSize, frame, storesByBlock, out);
      };
      bool erasedPlainStore = false;
      for (auto &[store, range] : stores) {
        bool read = false;
        for (auto &[load, loadRange] : frameLoads) {
          (void)load;
          if (rangesOverlap(range.first, range.second, loadRange.first,
                            loadRange.second)) {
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
          erasedPlainStore = true;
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
        if (provePreservedCalleeSavedSaveGlobal(
                storedValue, matchLeaf,
                collectFrameReachingStoresForLoad) == nullptr) {
          continue;
        }
        forgetStore(store);
        store->eraseFromParent();
        llvm::RecursivelyDeleteTriviallyDeadInstructions(storedValue);
        ++erased;
        changed = true;
        erasedPlainStore = true;
      }
      if (erasedPlainStore) {
        // 上面的普通清理可能连带删除了 frameLoads 里的 load（经
        // RecursivelyDeleteTriviallyDeadInstructions）。指针已失效，交给外层
        // 不动点下一轮重新收集，绝不在这里继续访问旧集合。
        break;
      }
      if (preserved == nullptr) {
        continue;
      }
      // 低偏移局部缓冲区指针存栈只会触发 hasUnknownLoad，不代表高位已证
      // preserved callee-saved 保存槽被取址或发生未知逃逸；它与单条死保存
      // 清理一致，仍受三重护栏保护：候选 store 不得包含 escapedPtrOffsets、
      // 与同帧任意非 S store 字节重叠即踢出、load 正向闭包必须完全封闭在
      // 纯值传输指令与 S 中 store 内。存在未知逃逸（hasUnknownEscape）时仍
      // 整体保守跳过。
      if (hasUnknownEscape) {
        continue;
      }
      // 封闭死 preserved 保存/恢复环清理（单调缩小不动点）：
      // 环内每条 store 与 load 互为使用者，逐条 "有重叠 load 就保留" 会
      // 全部互锁。先把候选 store 放进集合 S，任何与 S 中 store 重叠的 load
      // 只要正向闭包不完全封闭在“纯值传输指令 + S 中 store 的值操作数”，
      // 就把对应 store 从 S 中单调踢出，直到收敛。
      std::set<llvm::StoreInst *> candidateStores;
      for (const FrameStoreRange &entry : stores) {
        llvm::StoreInst *store = entry.first;
        const std::pair<int64_t, uint64_t> &range = entry.second;
        if (store->isVolatile() || store->isAtomic()) {
          continue;
        }
        if (storeRangeContainsEscapedPointer(range, escapedPtrOffsets)) {
          continue;
        }
        if (provePreservedCalleeSavedSaveGlobal(
                store->getValueOperand(), matchLeaf,
                collectFrameReachingStoresForLoad) == nullptr) {
          continue;
        }
        candidateStores.insert(store);
      }
      auto loadClosedInStoreSet =
          [&](llvm::LoadInst *load,
              const std::set<llvm::StoreInst *> &storeSet) -> bool {
        if (load == nullptr || load->getParent() == nullptr) {
          return false;
        }
        // volatile/atomic load 本身有可观察副作用，即使结果只进死环也不能
        // 当作纯值传输擦除，按外部观测者保守踢出对应 store。
        if (load->isVolatile() || load->isAtomic()) {
          return false;
        }
        llvm::SmallPtrSet<llvm::Instruction *, 32> visited;
        llvm::SmallVector<llvm::Instruction *, 32> worklist;
        visited.insert(load);
        worklist.push_back(load);
        while (!worklist.empty()) {
          llvm::Instruction *current = worklist.pop_back_val();
          for (llvm::User *user : current->users()) {
            if (auto *store = llvm::dyn_cast<llvm::StoreInst>(user)) {
              if (store->getValueOperand() == current &&
                  store->getPointerOperand() != current &&
                  storeSet.count(store) != 0) {
                continue;
              }
              return false;
            }
            auto *inst = llvm::dyn_cast<llvm::Instruction>(user);
            if (inst == nullptr ||
                !isClosedCycleValueTransferInstruction(inst)) {
              return false;
            }
            if (visited.insert(inst).second) {
              worklist.push_back(inst);
            }
          }
        }
        return true;
      };
      bool candidateChanged = true;
      while (candidateChanged) {
        candidateChanged = false;
        for (const FrameStoreRange &entry : stores) {
          llvm::StoreInst *store = entry.first;
          if (candidateStores.count(store) == 0) {
            continue;
          }
          const std::pair<int64_t, uint64_t> &range = entry.second;
          bool overlapsNonCandidateStore = false;
          for (const FrameStoreRange &otherEntry : stores) {
            if (candidateStores.count(otherEntry.first) != 0) {
              continue;
            }
            if (rangesOverlap(range.first, range.second,
                              otherEntry.second.first,
                              otherEntry.second.second)) {
              overlapsNonCandidateStore = true;
              break;
            }
          }
          if (overlapsNonCandidateStore) {
            candidateStores.erase(store);
            candidateChanged = true;
            continue;
          }
          for (auto &[load, loadRange] : frameLoads) {
            if (load->getParent() == nullptr || load->use_empty()) {
              continue;
            }
            if (!rangesOverlap(range.first, range.second, loadRange.first,
                               loadRange.second)) {
              continue;
            }
            if (!loadClosedInStoreSet(load, candidateStores)) {
              candidateStores.erase(store);
              candidateChanged = true;
              break;
            }
          }
        }
      }
      if (candidateStores.empty()) {
        continue;
      }
      // 收敛后 S 内的 store 与重叠 load 的正向纯值闭包完全封闭。先收集待
      // 擦除的 load 和纯值传输指令，再先删 store、后 RAUW(poison) 删除闭包。
      std::vector<llvm::Instruction *> cycleInsts;
      llvm::SmallPtrSet<llvm::Instruction *, 32> cycleInstSet;
      llvm::SmallVector<llvm::Instruction *, 32> closureWorklist;
      for (auto &[load, loadRange] : frameLoads) {
        if (load->getParent() == nullptr || load->use_empty()) {
          continue;
        }
        bool overlapsCandidateStore = false;
        for (const FrameStoreRange &entry : stores) {
          if (candidateStores.count(entry.first) == 0) {
            continue;
          }
          if (rangesOverlap(entry.second.first, entry.second.second,
                            loadRange.first, loadRange.second)) {
            overlapsCandidateStore = true;
            break;
          }
        }
        if (!overlapsCandidateStore) {
          continue;
        }
        if (cycleInstSet.insert(load).second) {
          cycleInsts.push_back(load);
          closureWorklist.push_back(load);
        }
      }
      while (!closureWorklist.empty()) {
        llvm::Instruction *current = closureWorklist.pop_back_val();
        for (llvm::User *user : current->users()) {
          auto *inst = llvm::dyn_cast<llvm::Instruction>(user);
          if (inst == nullptr ||
              !isClosedCycleValueTransferInstruction(inst)) {
            continue;
          }
          if (cycleInstSet.insert(inst).second) {
            cycleInsts.push_back(inst);
            closureWorklist.push_back(inst);
          }
        }
      }
      llvm::SmallVector<llvm::WeakTrackingVH, 8> storedValues;
      for (const FrameStoreRange &entry : stores) {
        llvm::StoreInst *store = entry.first;
        if (candidateStores.count(store) == 0) {
          continue;
        }
        storedValues.emplace_back(store->getValueOperand());
        forgetStore(store);
        store->eraseFromParent();
      }
      for (llvm::Instruction *inst : cycleInsts) {
        if (inst->getParent() == nullptr) {
          continue;
        }
        inst->replaceAllUsesWith(llvm::PoisonValue::get(inst->getType()));
        inst->eraseFromParent();
      }
      for (llvm::WeakTrackingVH &storedValue : storedValues) {
        llvm::Value *value = storedValue;
        if (value == nullptr) {
          continue;
        }
        llvm::RecursivelyDeleteTriviallyDeadInstructions(value);
      }
      erased += candidateStores.size();
      changed = true;
      // 本轮已删除 S 中的指令与闭环 load/纯值传输指令，frameLoads/stores
      // 中的裸指针已失效；交给外层 while (changed) 重新收集。
      break;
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

// !notdec.callsite_vararg_hint / !notdec.vararg_forwarded_entry /
// !notdec.vararg_tail_inputs 同样是 Phase 1 → 2 → 3 的临时交接。
void removeCallsiteVarArgHintMetadata(llvm::Module &module) {
  static constexpr const char *kTempMetadataNames[] = {
      "notdec.callsite_vararg_hint",
      "notdec.callsite_indirect_returns_hint",
      "notdec.vararg_forwarded_entry",
      "notdec.vararg_tail_inputs",
  };
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::Instruction &instruction : llvm::instructions(function)) {
      for (const char *name : kTempMetadataNames) {
        if (instruction.getMetadata(name) != nullptr) {
          instruction.setMetadata(name, nullptr);
        }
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
  // Stage 稳定回退：hint.Block 非空但 caller 中不存在该名基本块（例如
  // 块在早期 stage 已合并/重命名）、hint.Occurrence==0、且 caller 内同
  // (callee/indirect) 身份调用点恰好只有一个时，安全匹配该唯一调用点。
  // 同 callee 有 >=2 个调用点时绝不回退。
  const llvm::Function *callerFunction = call.getFunction();
  if (callerFunction != nullptr) {
    auto identityIgnoringBlock = [](const NativeCallsiteHint &hint,
                                    const llvm::CallBase &candidate) {
      const llvm::Function *function = candidate.getFunction();
      if (function == nullptr || hint.Caller != function->getName()) {
        return false;
      }
      llvm::Function *callee = candidate.getCalledFunction();
      if (hint.Indirect) {
        return callee == nullptr;
      }
      return callee != nullptr && !hint.Callee.empty() &&
             hint.Callee == callee->getName();
    };
    for (const NativeCallsiteHint &hint : hints) {
      if (hint.Block.empty() || hint.Occurrence != 0 ||
          !identityIgnoringBlock(hint, call)) {
        continue;
      }
      bool blockExists = false;
      for (const llvm::BasicBlock &block : *callerFunction) {
        if (block.getName() == hint.Block) {
          blockExists = true;
          break;
        }
      }
      if (blockExists) {
        continue;
      }
      unsigned matchingCalls = 0;
      for (const llvm::Instruction &inst : llvm::instructions(*callerFunction)) {
        const auto *candidate = llvm::dyn_cast<llvm::CallBase>(&inst);
        if (candidate != nullptr && identityIgnoringBlock(hint, *candidate)) {
          ++matchingCalls;
        }
      }
      if (matchingCalls == 1) {
        return &hint;
      }
    }
  }
  return nullptr;
}

// 对关心（Params/Returns/NoReturn）的 hint 在扫描完成后显式告警未匹配者，
// 避免 stage 间块名失配静默 no-op。
void warnUnmatchedCallsiteHints(llvm::Module &module,
                                llvm::ArrayRef<NativeCallsiteHint> hints) {
  if (hints.empty()) {
    return;
  }
  std::vector<unsigned> matched(hints.size(), 0);
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr) {
        continue;
      }
      if (const NativeCallsiteHint *hint = findCallsiteHint(*call, hints)) {
        ++matched[static_cast<size_t>(hint - hints.data())];
      }
    }
  }
  for (size_t i = 0; i < hints.size(); ++i) {
    const NativeCallsiteHint &hint = hints[i];
    if (matched[i] == 0 &&
        (hint.Params.has_value() || hint.Returns.has_value() ||
         hint.NoReturn.has_value() || hint.VarArgIntArgs.has_value() ||
         hint.VarArgFloatArgs.has_value())) {
      llvm::errs() << "warning: unmatched callsite semantic hint: caller="
                   << hint.Caller << " callee=" << hint.Callee
                   << " block=" << hint.Block
                   << " occurrence=" << hint.Occurrence << "\n";
    }
  }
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
    if (std::optional<NativeAbiSpec> abi = readNativeAbiMetadata(Module)) {
      Win64Abi = isX86_64Win64Abi(*abi);
    }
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
    warnUnmatchedCallsiteHints(Module, Options.CallsiteHints);
    cacheCallsiteHints();
    refineInternalStackParams();
    if (Options.DryRun) {
      reportShapes();
      return Summary;
    }
    createReplacementFunctions();
    collectInternalActiveCalleeGlobalReads();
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

  // findCallsiteHint 依赖被调函数名；createReplacementFunctions() 会把旧
  // callee 的名字移交给新函数（takeName），之后 snapshot 单独跑 Phase 3 时
  // callee->getName() 已经为空。因此在改名之前先把 CallBase* -> hint 缓存。
  std::map<const llvm::CallBase *, const NativeCallsiteHint *>
      CallsiteHintsByCall;

  void cacheCallsiteHints() {
    CallsiteHintsByCall.clear();
    if (Options.CallsiteHints.empty()) {
      return;
    }
    for (llvm::Function &function : Module) {
      if (function.isDeclaration()) {
        continue;
      }
      for (llvm::Instruction &inst : llvm::instructions(function)) {
        auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
        if (call == nullptr) {
          continue;
        }
        if (const NativeCallsiteHint *hint =
                findCallsiteHint(*call, Options.CallsiteHints)) {
          CallsiteHintsByCall[call] = hint;
        }
      }
    }
  }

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
      // 接口重建按 llvmType 精确收窄整数输入槽的观察位宽（例如 I8 只观察
      // 低 8 位），局部 SSA/原型推断阶段仍需保留字宽 ABI 槽给 planned ranges
      // 和 vararg 去重使用。
      for (NativeSignatureSlot &slot : shape.Params) {
        if (slot.Kind == NativeSignatureSlotKind::IntegerRegister &&
            slot.Unit != nullptr && slot.LlvmType != nullptr &&
            slot.LlvmType->isIntegerTy()) {
          slot.SizeBits = std::min<uint64_t>(
              slot.SizeBits, slot.LlvmType->getIntegerBitWidth());
        }
      }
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

  // 调用点证据分类：值是不是"本函数内定义"的（见
  // isNativeLocalDefinitionValue，Phase 2/3 共用同一判据）。
  const NativeRegisterDemandCallsiteFacts *
  demandFactsForCall(const llvm::CallBase *call) const {
    if (call == nullptr) {
      return nullptr;
    }
    auto it = CallsiteDemand.find(call);
    return it == CallsiteDemand.end() ? nullptr : it->second;
  }

  // call_out 节点在节点坐标上被 Phase 2 实际观察到的位；缺失或位宽为 0
  // 时返回全 0。Phase 3 只对这些位落 clobber_read，未观察位填 0。
  llvm::APInt callOutObservedMask(const llvm::CallInst *node,
                                  unsigned width) const {
    if (node != nullptr) {
      auto it = Demand.CallOutObserved.find(node);
      if (it != Demand.CallOutObserved.end() &&
          it->second.getBitWidth() != 0) {
        return it->second.zextOrTrunc(width);
      }
    }
    return llvm::APInt(width, 0);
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

  std::map<std::string, llvm::APInt>
  observedExternalReturnMasks(
      llvm::ArrayRef<const llvm::CallBase *> calls) const {
    std::map<std::string, llvm::APInt> masks;
    for (const llvm::CallBase *call : calls) {
      const NativeRegisterDemandCallsiteFacts *facts = demandFactsForCall(call);
      if (facts == nullptr) {
        continue;
      }
      for (const auto &[name, bits] : facts->ExternalReturn) {
        if (bits.isZero()) {
          continue;
        }
        auto it = masks.find(name);
        if (it == masks.end()) {
          masks.emplace(name, bits);
          continue;
        }
        unsigned width =
            std::max(it->second.getBitWidth(), bits.getBitWidth());
        it->second =
            it->second.zextOrTrunc(width) | bits.zextOrTrunc(width);
      }
    }
    return masks;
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
        if (!info || !isNativeLocalDefinitionValue(info->Value,
                                                  info->Global)) {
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
    // 多调用点外部声明：整型首返回槽与浮点首返回槽同时被观察时按
    // callsite 计数多数胜出。否则个别偶发/伪浮点观察（如某个调用点的
    // ZMM0）会把整个外部声明推成 double，其余调用点的 RAX 返回值全部
    // 退化成寄存器读。
    if (calls.size() > 1 && !Abi.IntegerOutputsInOrder.empty() &&
        !Abi.FloatOutputsInOrder.empty()) {
      const std::string &firstIntName =
          Abi.IntegerOutputsInOrder.front().UnitName;
      const std::string &firstFloatName =
          Abi.FloatOutputsInOrder.front().UnitName;
      unsigned intCallCount = 0;
      unsigned floatCallCount = 0;
      for (const llvm::CallBase *call : calls) {
        const NativeRegisterDemandCallsiteFacts *facts =
            demandFactsForCall(call);
        if (facts == nullptr) {
          continue;
        }
        auto observes = [&](const std::string &name) {
          auto it = facts->ExternalReturn.find(name);
          return it != facts->ExternalReturn.end() && !it->second.isZero();
        };
        if (observes(firstIntName)) {
          ++intCallCount;
        }
        if (observes(firstFloatName)) {
          ++floatCallCount;
        }
      }
      if (intCallCount > 0 && floatCallCount > 0 &&
          intCallCount > floatCallCount) {
        observed.erase(firstFloatName);
      }
    }
    std::map<std::string, llvm::APInt> observedMasks =
        observedExternalReturnMasks(calls);
    // 只看 Demand 真正观察到的 call_out；整型主输出与浮点输出互斥，绝不
    // 生成 { i64, double }。未观察的 XMM0/RAX 不会进入这里。
    addConservativeUnknownReturnSlots(
        shape, /*oldReturnType=*/nullptr, Units, Abi,
        [&](llvm::StringRef name) { return observed.count(name.str()) != 0; },
        [&](llvm::StringRef name) -> llvm::APInt {
          auto it = observedMasks.find(name.str());
          return it == observedMasks.end() ? llvm::APInt() : it->second;
        });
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
        if (existing == ExternalShapes.end() && hasKnownPrototype) {
          // 0 参且无显式返回类型的已知原型（getpagesize/getuid/rand/...）在
          // gatherExternalShapes 里因 shape 全空被跳过；调用点观察到的
          // call_out 仍必须补成返回槽，否则返回值会被静默丢弃成 void。
          const NativeExternalPrototype *prototype =
              lookupNativeExternalPrototype(Prototypes, callee->getName());
          if (prototype != nullptr && !prototype->NoReturn &&
              prototype->MaxReturnRegisters > 0 && !prototype->TypedReturn &&
              prototype->ReturnSlots.empty()) {
            SignatureShape shape;
            appendObservedExternalReturns(*callee, calls, shape);
            if (!shape.Returns.empty()) {
              existing = ExternalShapes.emplace(callee, std::move(shape)).first;
            }
          }
        } else if (existing == ExternalShapes.end() && !hasKnownPrototype &&
                   InferredExternalDeclShapes.count(callee->getName().str()) !=
                       0) {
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
      auto observedMaskForRegister = [&](llvm::StringRef name) -> llvm::APInt {
        auto it = facts->ExternalReturn.find(name.str());
        return it == facts->ExternalReturn.end() ? llvm::APInt() : it->second;
      };
      if (!observedExternalReturns({call}).empty()) {
        addConservativeUnknownReturnSlots(shape, call->getType(), Units, Abi,
                                          hasLiveReadEvidence,
                                          observedMaskForRegister);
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
    // 包括显式空列表 []，必须压过保守返回槽补全与尾调用继承。Phase 1 固化
    // 的 !notdec.callsite_indirect_returns_hint 在没有 Options.CallsiteHints
    // 时（仅靠 metadata 启动 Phase 3）同样要生效。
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
        const bool hasHintParams =
            hint != nullptr && hint->Params.has_value();
        const bool hasHintReturns =
            hint != nullptr && hint->Returns.has_value();
        std::optional<std::vector<NativeRegisterSlotSpec>> metadataReturns;
        if (!hasHintReturns) {
          metadataReturns = readCallsiteIndirectReturnHintMetadata(*call);
        }
        if (!hasHintParams && !hasHintReturns && !metadataReturns.has_value()) {
          continue;
        }
        SignatureShape &shape = IndirectCallShapes[call];
        if (hasHintParams) {
          // 用户槽带显式宽度；Phase 1 metadata 只保留寄存器名，直接按提示
          // 重建才能保留宽度。
          (void)buildSlotsFromSpecs(*hint->Params, shape.Params);
        }
        if (hasHintReturns) {
          (void)buildSlotsFromSpecs(*hint->Returns, shape.Returns);
        } else if (metadataReturns.has_value()) {
          (void)buildSlotsFromSpecs(*metadataReturns, shape.Returns);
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
    CallsiteSpByOwner.clear();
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
    // 动态 SP 锚点归属：与 call_in 同规则——单候选直接取，多候选在同块
    // 内向后第一条同 id 可分析调用即归属。
    for (llvm::Function &function : Module) {
      if (function.isDeclaration()) {
        continue;
      }
      for (llvm::Instruction &inst : llvm::instructions(function)) {
        auto *node = llvm::dyn_cast<llvm::CallInst>(&inst);
        if (node == nullptr) {
          continue;
        }
        std::optional<std::pair<llvm::Value *, uint64_t>> spInfo =
            parseNativeCallsiteSp(*node);
        if (!spInfo) {
          continue;
        }
        llvm::CallBase *owner = nullptr;
        if (spInfo->second != 0 && node->getFunction() != nullptr) {
          auto it = CallsiteById.find({node->getFunction(), spInfo->second});
          if (it != CallsiteById.end() && !it->second.empty()) {
            if (it->second.size() == 1) {
              owner = it->second.front();
            } else {
              owner = callsiteForwardInBlock(*node, spInfo->second);
            }
          }
        }
        if (owner == nullptr && spInfo->second == 0) {
          for (llvm::Instruction *cursor = node->getNextNode();
               cursor != nullptr; cursor = cursor->getNextNode()) {
            auto *candidate = llvm::dyn_cast<llvm::CallBase>(cursor);
            if (candidate != nullptr && isAnalyzableCall(*candidate)) {
              owner = candidate;
              break;
            }
          }
        }
        if (owner != nullptr) {
          CallsiteSpByOwner[owner] = node;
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
    demandOptions.CallsiteHints = Options.CallsiteHints;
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
    // Shapes is keyed by Function*; iterate functions in module order so
    // replacement function creation and argument naming do not depend on
    // heap layout.
    std::vector<llvm::Function *> orderedFunctions;
    orderedFunctions.reserve(Module.size());
    for (llvm::Function &function : Module) {
      orderedFunctions.push_back(&function);
    }
    for (llvm::Function *function : orderedFunctions) {
      auto shapeIt = Shapes.find(function);
      if (shapeIt == Shapes.end()) {
        continue;
      }
      SignatureShape &shape = shapeIt->second;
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
    for (llvm::Function *declaration : orderedFunctions) {
      auto shapeIt = ExternalShapes.find(declaration);
      if (shapeIt == ExternalShapes.end()) {
        continue;
      }
      SignatureShape &shape = shapeIt->second;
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
    // 动态 SP 调用点绝不回退到 frame+delta：那会把无关 notdec_stack.native
    // 局部变量误传成栈实参。动态实参由 findDynamicStackStoreBefore /
    // canLoadDynamicStackSlotBefore 按锚点 SP 单独恢复。
    if (CallsiteSpByOwner.count(&call) != 0) {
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
                                        int64_t frameOffset, uint64_t size,
                                        uint64_t *outRelativeBytes = nullptr) {
    if (outRelativeBytes != nullptr) {
      *outRelativeBytes = 0;
    }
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

    // (store, [begin, end))：强查找必须同时看每条到达写的区间，光看
    // ValueOperand 指针相同不够——两条 `store i64 0` 分别写 +0/+8 拼
    // i128 时返回任一条做 zext 都会把高半部读成 0 语义外的值。
    llvm::SmallVector<std::pair<llvm::StoreInst *, std::pair<int64_t, int64_t>>,
                      8>
        reaching;
    llvm::SmallPtrSet<llvm::StoreInst *, 8> emitted;
    bool conflict = false;
    auto emit = [&](llvm::StoreInst *store, int64_t begin, int64_t end) {
      if (store == nullptr || !emitted.insert(store).second) {
        return;
      }
      if (!reaching.empty() &&
          reaching.front().first->getValueOperand() !=
              store->getValueOperand()) {
        conflict = true;
      }
      reaching.push_back({store, {begin, end}});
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
        emit(store, begin, end);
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
    // 强查找加固：单条到达写恰好起始于 frameOffset 时保留原兼容行为
    // （窄 store 的 zext 语义由上层 coerce 处理）；起始于 frameOffset 之
    // 前的更宽写必须完全覆盖目标槽，或是 SysV x86-64 80 位 long double
    // 的 10 字节写进入 16 字节对齐槽（[begin+10, begin+16) 为 ABI 填充
    // 尾），此时按相对字节偏移 frameOffset-begin 切片提取。起始于
    // frameOffset 之后的写绝不能冒充整槽值。写高半部的窄 store 在这套
    // 规则下仍被拒，绝不把低位误当目标槽值。多条到达写必须同起点且每
    // 条都完全覆盖整槽；其余一律冲突退回整槽 load。唯一的窄写例外：
    // 多条到达写同值（emit 的 conflict 已保证）、同起点 == frameOffset、
    // 且都是 1/2/4 字节整数窄写（x86-64 SysV 调用者把 int/short/char
    // 实参以窄 store 写进 8B 标量栈槽）——任一条到达路径上都没有覆盖
    // 整槽的写（否则它会先被 reverse scan 杀死、窄写不会出现在 reaching
    // 里），此时与单条窄写一样按 zext 交给上层 coerce。
    uint64_t relativeBytes = 0;
    if (reaching.size() == 1) {
      const int64_t begin = reaching.front().second.first;
      const int64_t end = reaching.front().second.second;
      const uint64_t storeSize = static_cast<uint64_t>(end - begin);
      if (begin == frameOffset) {
        relativeBytes = 0;
      } else if (begin < frameOffset && frameOffset < end) {
        llvm::Type *valueType =
            reaching.front().first->getValueOperand()->getType();
        const bool scalarIntOrFloat =
            valueType != nullptr && valueType->isSized() &&
            !valueType->isAggregateType() && !valueType->isVectorTy() &&
            (valueType->isIntegerTy() || valueType->isFloatingPointTy());
        const bool coversSlot = end >= wantedEnd;
        const bool paddedFp80Slot =
            storeSize == 10 && wantedEnd <= begin + 16;
        if (!scalarIntOrFloat || (!coversSlot && !paddedFp80Slot)) {
          return nullptr;
        }
        relativeBytes = static_cast<uint64_t>(frameOffset - begin);
      } else {
        return nullptr;
      }
    } else {
      const int64_t begin = reaching.front().second.first;
      bool coversSlot = true;
      bool sameOffsetNarrow = begin == frameOffset;
      for (const auto &entry : reaching) {
        if (entry.second.first != begin) {
          coversSlot = false;
          sameOffsetNarrow = false;
        }
        if (!(entry.second.first <= frameOffset &&
              entry.second.second >= wantedEnd)) {
          coversSlot = false;
        }
        if (!(entry.second.first == frameOffset &&
              entry.second.second > entry.second.first &&
              entry.second.second < wantedEnd)) {
          sameOffsetNarrow = false;
        }
      }
      // 窄写例外还要求值是 1/2/4 字节整数（emit 的 conflict 已保证多条
      // 到达写 value 操作数相同；同操作数必同宽度，只需查第一条）。
      llvm::Type *valueType =
          reaching.front().first->getValueOperand()->getType();
      const uint64_t frontStoreSize = static_cast<uint64_t>(
          reaching.front().second.second - reaching.front().second.first);
      const bool narrowInteger =
          valueType != nullptr && valueType->isIntegerTy() &&
          (frontStoreSize == 1 || frontStoreSize == 2 ||
           frontStoreSize == 4);
      if (!coversSlot && !(sameOffsetNarrow && narrowInteger)) {
        return nullptr;
      }
      relativeBytes = static_cast<uint64_t>(frameOffset - begin);
    }
    llvm::Value *value = reaching.front().first->getValueOperand();
    if (auto *definition = llvm::dyn_cast<llvm::Instruction>(value)) {
      // 到达写的值必须真的支配调用点，否则把它作为调用实参是非法 IR。
      if (definition->getParent() == nullptr ||
          !dominatorTree(*function).dominates(definition, &call)) {
        return nullptr;
      }
    }
    if (outRelativeBytes != nullptr) {
      *outRelativeBytes = relativeBytes;
    }
    return reaching.front().first;
  }

  // 仿射整数分解：剥离带常量操作数的 add/sub（最多 16 层，带溢出检查），
  // 返回 {基底值, 常量偏移}，使 base = root + constOffset。
  std::pair<llvm::Value *, int64_t> decomposeAffineInt(llvm::Value *value) {
    llvm::Value *root = value;
    int64_t offset = 0;
    for (unsigned depth = 0; depth < 16; ++depth) {
      auto *binary = llvm::dyn_cast_or_null<llvm::BinaryOperator>(root);
      if (binary == nullptr) {
        break;
      }
      auto signedConstant = [](llvm::Value *operand, int64_t &result) -> bool {
        auto *constant = llvm::dyn_cast<llvm::ConstantInt>(operand);
        if (constant == nullptr || constant->getBitWidth() > 64) {
          return false;
        }
        result = constant->getSExtValue();
        return true;
      };
      int64_t constant = 0;
      if (binary->getOpcode() == llvm::Instruction::Add) {
        if (signedConstant(binary->getOperand(1), constant)) {
          if ((constant > 0 &&
               offset > std::numeric_limits<int64_t>::max() - constant) ||
              (constant < 0 &&
               offset < std::numeric_limits<int64_t>::min() - constant)) {
            break;
          }
          offset += constant;
          root = binary->getOperand(0);
          continue;
        }
        if (signedConstant(binary->getOperand(0), constant)) {
          if ((constant > 0 &&
               offset > std::numeric_limits<int64_t>::max() - constant) ||
              (constant < 0 &&
               offset < std::numeric_limits<int64_t>::min() - constant)) {
            break;
          }
          offset += constant;
          root = binary->getOperand(1);
          continue;
        }
        break;
      }
      if (binary->getOpcode() == llvm::Instruction::Sub &&
          signedConstant(binary->getOperand(1), constant)) {
        if ((constant > 0 &&
             offset < std::numeric_limits<int64_t>::min() + constant) ||
            (constant < 0 &&
             offset > std::numeric_limits<int64_t>::max() + constant)) {
          break;
        }
        offset -= constant;
        root = binary->getOperand(0);
        continue;
      }
      break;
    }
    return {root, offset};
  }

  // 把指针解析为相对动态 SP（spRoot + spConst）的字节偏移：穿透 pointer
  // casts、GEP 常量字节偏移与 inttoptr，整数基底经仿射分解后必须与
  // spRoot 是同一 SSA 值。
  std::optional<int64_t> resolveDynamicSpAddress(
      llvm::Value *pointer, llvm::Value *spRoot, int64_t spConst,
      const llvm::DataLayout &layout) {
    if (pointer == nullptr || spRoot == nullptr) {
      return std::nullopt;
    }
    llvm::Value *current = pointer;
    int64_t gepOffset = 0;
    for (unsigned depth = 0; depth < 16; ++depth) {
      current = current->stripPointerCasts();
      if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(current)) {
        llvm::APInt byteOffset(
            layout.getIndexSizeInBits(gep->getPointerAddressSpace()), 0);
        if (!gep->accumulateConstantOffset(layout, byteOffset)) {
          return std::nullopt;
        }
        int64_t delta = byteOffset.getSExtValue();
        if ((delta > 0 &&
             gepOffset > std::numeric_limits<int64_t>::max() - delta) ||
            (delta < 0 &&
             gepOffset < std::numeric_limits<int64_t>::min() - delta)) {
          return std::nullopt;
        }
        gepOffset += delta;
        current = gep->getPointerOperand();
        continue;
      }
      if (auto *intToPtr = llvm::dyn_cast<llvm::IntToPtrInst>(current)) {
        current = intToPtr->getOperand(0);
        break;
      }
      return std::nullopt;
    }
    auto [root, constOffset] = decomposeAffineInt(current);
    if (root == spRoot) {
      __int128 total =
          static_cast<__int128>(gepOffset) + constOffset - spConst;
      if (total > std::numeric_limits<int64_t>::max() ||
          total < std::numeric_limits<int64_t>::min()) {
        return std::nullopt;
      }
      return static_cast<int64_t>(total);
    }
    // 兜底：Phase 1 simplification 可能把 (sp + C) 重结合成等价仿射形
    // （如 (entry - dyn) + 8 => (entry + 8) - dyn）。按带符号叶多重集
    // 比较 addr 与 sp（spRoot + spConst）的仿射形：叶全等时二者只差
    // 常量（i64 add/sub 环上精确成立），仍是同一动态 SP 基底。
    auto affineForm = [](llvm::Value *value,
                         std::map<llvm::Value *, int64_t> &coeff,
                         __int128 &constant) -> bool {
      llvm::SmallVector<std::pair<llvm::Value *, int64_t>, 32> worklist;
      worklist.push_back({value, 1});
      unsigned budget = 64;
      while (!worklist.empty()) {
        if (budget-- == 0) {
          return false;
        }
        auto [leaf, sign] = worklist.pop_back_val();
        if (auto *constantInt = llvm::dyn_cast<llvm::ConstantInt>(leaf)) {
          if (constantInt->getBitWidth() > 64) {
            return false;
          }
          constant += static_cast<__int128>(sign) *
                      constantInt->getSExtValue();
          continue;
        }
        if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(leaf)) {
          if (binary->getOpcode() == llvm::Instruction::Add) {
            worklist.push_back({binary->getOperand(0), sign});
            worklist.push_back({binary->getOperand(1), sign});
            continue;
          }
          if (binary->getOpcode() == llvm::Instruction::Sub) {
            worklist.push_back({binary->getOperand(0), sign});
            worklist.push_back({binary->getOperand(1), -sign});
            continue;
          }
        }
        int64_t &entry = coeff[leaf];
        entry += sign;
        if (entry == 0) {
          coeff.erase(leaf);
        }
      }
      return true;
    };
    std::map<llvm::Value *, int64_t> addrCoeff;
    std::map<llvm::Value *, int64_t> spCoeff;
    __int128 addrConstant = gepOffset;
    __int128 spConstant = 0;
    if (!affineForm(current, addrCoeff, addrConstant) ||
        !affineForm(spRoot, spCoeff, spConstant)) {
      return std::nullopt;
    }
    spConstant += spConst;
    if (addrCoeff != spCoeff) {
      return std::nullopt;
    }
    __int128 total = addrConstant - spConstant;
    if (total > std::numeric_limits<int64_t>::max() ||
        total < std::numeric_limits<int64_t>::min()) {
      return std::nullopt;
    }
    return static_cast<int64_t>(total);
  }

  // 动态 SP 的到达写查找：有界反向 CFG（budget=256）。遇到任何中间
  // 可分析调用立即停止该路径并整体失败（保守视为 clobber，绝不跨调用
  // 窃取旧 push）；解析不到 SP 仿射基底、也非 NativeFrame 的未知 RAM
  // store 同样整体失败。命中区间/同值/支配检查与 findStackStoreBefore
  // 一致（含强查找加固）。
  llvm::StoreInst *findDynamicStackStoreBefore(llvm::CallBase &call,
                                               llvm::Value *spValue,
                                               int64_t delta,
                                               uint64_t size) {
    llvm::Function *function = call.getFunction();
    if (function == nullptr || size == 0 || spValue == nullptr ||
        call.getParent() == nullptr) {
      return nullptr;
    }
    const llvm::DataLayout &layout = Module.getDataLayout();
    auto [spRoot, spConst] = decomposeAffineInt(spValue);
    const int64_t wantedEnd = delta + static_cast<int64_t>(size);
    NativeStackAddressAnalysis *analysis = stackAnalysis(*function);
    llvm::GlobalVariable *stackPointer =
        findNativeStackPointerGlobal(Module, Abi.StackPointer);
    llvm::SmallVector<std::pair<llvm::StoreInst *, std::pair<int64_t, int64_t>>,
                      8>
        reaching;
    llvm::SmallPtrSet<llvm::StoreInst *, 8> emitted;
    bool conflict = false;
    bool blocked = false;
    auto emit = [&](llvm::StoreInst *store, int64_t begin, int64_t end) {
      if (store == nullptr || !emitted.insert(store).second) {
        return;
      }
      if (!reaching.empty() &&
          reaching.front().first->getValueOperand() !=
              store->getValueOperand()) {
        conflict = true;
      }
      reaching.push_back({store, {begin, end}});
    };
    enum class Path { Open, Killed, Blocked };
    uint64_t blockBudget = 256;
    bool budgetExhausted = false;
    auto scanBlock = [&](llvm::BasicBlock *block, bool onlyBefore) -> Path {
      if (blockBudget == 0) {
        budgetExhausted = true;
        return Path::Blocked;
      }
      --blockBudget;
      for (auto it = block->rbegin(); it != block->rend(); ++it) {
        llvm::Instruction &inst = *it;
        if (onlyBefore && !inst.comesBefore(&call)) {
          continue;
        }
        if (auto *candidate = llvm::dyn_cast<llvm::CallBase>(&inst)) {
          if (isAnalyzableCall(*candidate)) {
            return Path::Blocked;
          }
          continue;
        }
        auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
        if (store == nullptr) {
          continue;
        }
        uint64_t storeSize =
            layout.getTypeStoreSize(store->getValueOperand()->getType())
                .getFixedValue();
        if (storeSize == 0) {
          continue;
        }
        if (std::optional<int64_t> relative = resolveDynamicSpAddress(
                store->getPointerOperand(), spRoot, spConst, layout)) {
          int64_t begin = *relative;
          int64_t end = begin + static_cast<int64_t>(storeSize);
          if (begin < wantedEnd && delta < end) {
            emit(store, begin, end);
            if (begin <= delta && end >= wantedEnd) {
              return Path::Killed;
            }
          }
          continue;
        }
        if (stackPointer != nullptr &&
            store->getPointerOperand()->stripPointerCasts() ==
                stackPointer) {
          continue;
        }
        if (analysis != nullptr) {
          if (std::optional<NativeStackAddress> address =
                  analysis->addressForPointer(store->getPointerOperand());
              address &&
              address->Kind == NativeStackAddressKind::NativeFrame) {
            continue;
          }
        }
        return Path::Blocked;
      }
      return Path::Open;
    };
    llvm::BasicBlock *initialBlock = call.getParent();
    Path initial = scanBlock(initialBlock, /*onlyBefore=*/true);
    if (initial == Path::Blocked) {
      blocked = true;
    }
    llvm::SmallVector<llvm::BasicBlock *, 32> worklist;
    llvm::SmallPtrSet<llvm::BasicBlock *, 32> visitedBlocks;
    if (!budgetExhausted && initial == Path::Open) {
      for (llvm::BasicBlock *predecessor : llvm::predecessors(initialBlock)) {
        worklist.push_back(predecessor);
      }
    }
    while (!worklist.empty() && !budgetExhausted) {
      llvm::BasicBlock *block = worklist.pop_back_val();
      if (block == nullptr || !visitedBlocks.insert(block).second) {
        continue;
      }
      Path path = scanBlock(block, /*onlyBefore=*/false);
      if (path == Path::Blocked) {
        blocked = true;
        continue;
      }
      if (path != Path::Open || budgetExhausted) {
        continue;
      }
      for (llvm::BasicBlock *predecessor : llvm::predecessors(block)) {
        worklist.push_back(predecessor);
      }
    }
    if (budgetExhausted || blocked || conflict || reaching.empty()) {
      return nullptr;
    }
    for (const auto &entry : reaching) {
      if (entry.second.first != delta) {
        return nullptr;
      }
    }
    if (reaching.size() > 1) {
      bool coversSlot = true;
      bool sameOffsetNarrow = true;
      for (const auto &entry : reaching) {
        if (!(entry.second.first <= delta &&
              entry.second.second >= wantedEnd)) {
          coversSlot = false;
        }
        // 同起点窄写例外（与静态 findStackStoreBefore 一致）：上
        // 面的 begin != delta 检查已保证同起点，这里要求每条都窄于
        // 整槽且非空；同值（conflict）与 1/2/4 字节整数由下面查。
        if (!(entry.second.second > entry.second.first &&
              entry.second.second < wantedEnd)) {
          sameOffsetNarrow = false;
        }
      }
      llvm::Type *valueType =
          reaching.front().first->getValueOperand()->getType();
      const uint64_t frontStoreSize = static_cast<uint64_t>(
          reaching.front().second.second - reaching.front().second.first);
      const bool narrowInteger =
          valueType != nullptr && valueType->isIntegerTy() &&
          (frontStoreSize == 1 || frontStoreSize == 2 ||
           frontStoreSize == 4);
      if (!coversSlot && !(sameOffsetNarrow && narrowInteger)) {
        return nullptr;
      }
    }
    llvm::Value *value = reaching.front().first->getValueOperand();
    if (auto *definition = llvm::dyn_cast<llvm::Instruction>(value)) {
      if (definition->getParent() == nullptr ||
          !dominatorTree(*function).dominates(definition, &call)) {
        return nullptr;
      }
    }
    return reaching.front().first;
  }

  // 动态 SP 的多写字节覆盖检查：有界反向 CFG 按字节掩码追踪
  // [delta, delta+size) 的覆盖；中间可分析调用或未知非-NativeFrame
  // store 处停止并失败。
  bool canLoadDynamicStackSlotBefore(llvm::CallBase &call,
                                     llvm::Value *spValue, int64_t delta,
                                     uint64_t size) {
    llvm::Function *function = call.getFunction();
    if (function == nullptr || spValue == nullptr || size == 0 ||
        size > 64 || call.getParent() == nullptr) {
      return false;
    }
    const llvm::DataLayout &layout = Module.getDataLayout();
    auto [spRoot, spConst] = decomposeAffineInt(spValue);
    const int64_t wantedEnd = delta + static_cast<int64_t>(size);
    NativeStackAddressAnalysis *analysis = stackAnalysis(*function);
    llvm::GlobalVariable *stackPointer =
        findNativeStackPointerGlobal(Module, Abi.StackPointer);
    enum class Path { Open, Killed, Blocked };
    auto scanBlock = [&](llvm::BasicBlock *block, llvm::Instruction *before,
                         uint64_t &mask) -> Path {
      if (block == nullptr) {
        return Path::Blocked;
      }
      for (auto it = block->rbegin(); it != block->rend(); ++it) {
        llvm::Instruction &inst = *it;
        if (before != nullptr && !inst.comesBefore(before)) {
          continue;
        }
        if (auto *candidate = llvm::dyn_cast<llvm::CallBase>(&inst)) {
          if (isAnalyzableCall(*candidate)) {
            return Path::Blocked;
          }
          continue;
        }
        auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
        if (store == nullptr) {
          continue;
        }
        uint64_t storeSize =
            layout.getTypeStoreSize(store->getValueOperand()->getType())
                .getFixedValue();
        if (storeSize == 0) {
          continue;
        }
        if (std::optional<int64_t> relative = resolveDynamicSpAddress(
                store->getPointerOperand(), spRoot, spConst, layout)) {
          int64_t begin = *relative;
          int64_t end = begin + static_cast<int64_t>(storeSize);
          int64_t overlapBegin = std::max(begin, delta);
          int64_t overlapEnd = std::min(end, wantedEnd);
          for (int64_t byte = overlapBegin; byte < overlapEnd; ++byte) {
            mask &= ~(1ULL << (byte - delta));
          }
          if (mask == 0) {
            return Path::Killed;
          }
          continue;
        }
        if (stackPointer != nullptr &&
            store->getPointerOperand()->stripPointerCasts() ==
                stackPointer) {
          continue;
        }
        if (analysis != nullptr) {
          if (std::optional<NativeStackAddress> address =
                  analysis->addressForPointer(store->getPointerOperand());
              address &&
              address->Kind == NativeStackAddressKind::NativeFrame) {
            continue;
          }
        }
        return Path::Blocked;
      }
      return Path::Open;
    };
    const uint64_t initialMask =
        size == 64 ? ~0ULL : ((1ULL << size) - 1ULL);
    llvm::BasicBlock *initialBlock = call.getParent();
    uint64_t mask = initialMask;
    Path initial = scanBlock(initialBlock, &call, mask);
    if (initial == Path::Killed) {
      return true;
    }
    if (initial != Path::Open ||
        llvm::pred_begin(initialBlock) == llvm::pred_end(initialBlock)) {
      return false;
    }
    llvm::SmallVector<std::pair<llvm::BasicBlock *, uint64_t>, 32> worklist;
    std::set<std::pair<llvm::BasicBlock *, uint64_t>> visited;
    for (llvm::BasicBlock *predecessor : llvm::predecessors(initialBlock)) {
      worklist.push_back({predecessor, mask});
    }
    uint64_t budget = 256;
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
      Path path = scanBlock(block, nullptr, currentMask);
      if (path == Path::Blocked) {
        return false;
      }
      if (path == Path::Killed) {
        continue;
      }
      if (llvm::pred_begin(block) == llvm::pred_end(block)) {
        return false;
      }
      for (llvm::BasicBlock *predecessor : llvm::predecessors(block)) {
        worklist.push_back({predecessor, currentMask});
      }
    }
    return true;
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
                                     int64_t &frameOffset, uint64_t &size,
                                     uint64_t *outRelativeBytes = nullptr) {
    if (outRelativeBytes != nullptr) {
      *outRelativeBytes = 0;
    }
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
    return findStackStoreBefore(call, frameOffset, size, outRelativeBytes);
  }

  // 动态 SP 调用点的槽信息：锚点 SP 值 + 相对调用点 SP 的字节 delta +
  // 槽大小。命中 CallsiteSpByOwner 才返回 true。
  bool dynamicSpForSlot(llvm::CallBase &call, const NativeSignatureSlot &slot,
                        llvm::Value *&spValue, int64_t &delta,
                        uint64_t &size) {
    auto it = CallsiteSpByOwner.find(&call);
    if (it == CallsiteSpByOwner.end() || it->second == nullptr) {
      return false;
    }
    std::optional<std::pair<llvm::Value *, uint64_t>> spInfo =
        parseNativeCallsiteSp(*it->second);
    if (!spInfo || spInfo->first == nullptr) {
      return false;
    }
    spValue = spInfo->first;
    delta = static_cast<int64_t>(slot.StackOffset) -
            static_cast<int64_t>(Abi.StackShift);
    size = slot.StackSize;
    if (size == 0) {
      llvm::Type *type = slotType(slot);
      if (type == nullptr || !type->isSized()) {
        return false;
      }
      size = Module.getDataLayout().getTypeStoreSize(type).getFixedValue();
    }
    return size != 0;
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

  bool canReadStackSlotBefore(llvm::CallBase &call,
                              const NativeSignatureSlot &slot) {
    llvm::Value *spValue = nullptr;
    int64_t delta = 0;
    uint64_t dynamicSize = 0;
    if (dynamicSpForSlot(call, slot, spValue, delta, dynamicSize)) {
      if (llvm::StoreInst *store =
              findDynamicStackStoreBefore(call, spValue, delta, dynamicSize)) {
        return stackValueFitsSlot(store->getValueOperand(), slot);
      }
      return canLoadDynamicStackSlotBefore(call, spValue, delta,
                                           dynamicSize);
    }
    int64_t frameOffset = 0;
    uint64_t size = 0;
    uint64_t relativeBytes = 0;
    llvm::StoreInst *store =
        stackStoreForSlot(call, slot, frameOffset, size, &relativeBytes);
    if (store != nullptr) {
      if (relativeBytes == 0) {
        return stackValueFitsSlot(store->getValueOperand(), slot);
      }
      // 更宽写的高半段切片：只能经 extractStackSlotValue 按相对字节偏移
      // 提取（lshr + trunc/zext），绝不能走 coerce 的低位截断。
      llvm::Type *valTy = store->getValueOperand()->getType();
      llvm::Type *dstTy = slotType(slot);
      if (valTy == nullptr || dstTy == nullptr || !valTy->isSized() ||
          !dstTy->isSized() || valTy->isAggregateType() ||
          dstTy->isAggregateType() || valTy->isVectorTy() ||
          dstTy->isVectorTy() ||
          !(valTy->isIntegerTy() || valTy->isFloatingPointTy()) ||
          !(dstTy->isIntegerTy() || dstTy->isFloatingPointTy())) {
        return false;
      }
      if (!(relativeBytes * 8 < valTy->getScalarSizeInBits())) {
        return false;
      }
      if (dstTy->isFloatingPointTy() &&
          dstTy->getScalarSizeInBits() > valTy->getScalarSizeInBits()) {
        return false;
      }
      return true;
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
    llvm::Value *spValue = nullptr;
    int64_t delta = 0;
    uint64_t dynamicSize = 0;
    if (dynamicSpForSlot(call, slot, spValue, delta, dynamicSize)) {
      if (llvm::StoreInst *store = findDynamicStackStoreBefore(
              call, spValue, delta, dynamicSize)) {
        return coerceStackValue(builder, store->getValueOperand(),
                                slotType(slot), "stack.arg.cast");
      }
      if (!canLoadDynamicStackSlotBefore(call, spValue, delta,
                                         dynamicSize)) {
        return nullptr;
      }
      llvm::Type *target = slotType(slot);
      if (target == nullptr || !target->isSized() ||
          Module.getDataLayout().getTypeStoreSize(target).getFixedValue() !=
              dynamicSize) {
        return nullptr;
      }
      // 多写拼装的动态槽：从调用瞬间 SP 直接 load。spValue 定义在
      // callsite_sp 锚点上、必然支配 call，插入点本身在 call 之前。
      llvm::Value *address = builder.CreateAdd(
          spValue,
          llvm::ConstantInt::get(spValue->getType(),
                                 static_cast<uint64_t>(delta)),
          "stack.arg.dynamic.addr");
      llvm::Value *pointer = builder.CreateIntToPtr(
          address, llvm::PointerType::get(Module.getContext(), 0),
          "stack.arg.dynamic.ptr");
      return builder.CreateAlignedLoad(target, pointer, llvm::Align(1),
                                       "stack.arg.dynamic");
    }
    int64_t frameOffset = 0;
    uint64_t size = 0;
    uint64_t relativeBytes = 0;
    llvm::StoreInst *store =
        stackStoreForSlot(call, slot, frameOffset, size, &relativeBytes);
    if (store != nullptr) {
      if (relativeBytes > 0) {
        return extractStackSlotValue(builder, store->getValueOperand(),
                                     relativeBytes, slotType(slot),
                                     "stack.arg.slice");
      }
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

  // buildEntryValue 只给 EntryObserved 里未被 shape 形参覆盖的位落 gap
  // registerRead；EntryObserved 为零时整条入口边界填 0，不会碰 @REG。
  // 这里用与 buildEntryValue 相同的 FactIndex/FactIndexByName 回退查事实。
  bool entryBoundaryNeedsRegisterRead(llvm::Function &function,
                                      llvm::GlobalVariable *global) {
    auto shapeIt = ActiveShapes.find(&function);
    if (shapeIt == ActiveShapes.end() || shapeIt->second == nullptr) {
      return true;
    }
    const SignatureShape &shape = *shapeIt->second;
    unsigned fullWidth = 0;
    auto widthIt = Widths.find(global);
    if (widthIt != Widths.end()) {
      fullWidth = widthIt->second;
    }
    if (fullWidth == 0) {
      return true;
    }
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
    if (facts == nullptr) {
      return true;
    }
    auto regIt = facts->find(unitName(global));
    if (regIt == facts->end() || regIt->second == nullptr ||
        regIt->second->EntryObserved.getBitWidth() != fullWidth) {
      return true;
    }
    llvm::APInt covered(fullWidth, 0);
    for (const NativeSignatureSlot &slot : shape.Params) {
      if (slot.Unit == nullptr || slot.Unit->Global != global ||
          slot.SizeBits == 0 || slot.OffsetBits >= fullWidth) {
        continue;
      }
      unsigned width =
          std::min<uint64_t>(slot.SizeBits, fullWidth - slot.OffsetBits);
      covered |= llvm::APInt::getLowBitsSet(fullWidth, width)
                     .shl(slot.OffsetBits);
    }
    return !(regIt->second->EntryObserved & ~covered).isZero();
  }

  llvm::GlobalVariable *
  registerGlobalReferencedBy(llvm::Value *value) const {
    if (value == nullptr) {
      return nullptr;
    }
    auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
        value->stripPointerCasts());
    if (global == nullptr || Units.count(global) == 0) {
      return nullptr;
    }
    return global;
  }

  // rewriteInternalCalls() 按模块函数顺序处理调用点。改写 callee 自身的嵌套
  // 调用时，rewriteCallOuts() 会往 callee 函数体插入临时调用后 clobber_read
  // （普通 load @REG / notdec.partial_read(@REG, ...)）。这些读是改写过程
  // 的产物，不是 callee 的入口读；若等到 caller 被处理时再扫 callee 函数体，
  // 位于 callee 之后的 caller 会误保留 call_in 并物化出多余的寄存器写。
  // 因此必须在任何调用点改写之前，一次性收集每个 active callee 的入口全局读。
  void collectInternalActiveCalleeGlobalReads() {
    InternalActiveCalleeEntryGlobals.clear();
    for (const auto &[function, shape] : ActiveShapes) {
      (void)shape;
      if (function == nullptr || function->isDeclaration()) {
        continue;
      }
      std::set<llvm::GlobalVariable *> globals;
      for (llvm::Instruction &inst : llvm::instructions(*function)) {
        if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
          std::optional<NativeRegisterBoundaryInfo> info =
              parseNativeRegisterBoundary(*call);
          if (info) {
            // call_in / call_out / exit 只是边界另一侧的交接证据，不代表
            // callee 在入口读调用者传来的 @REG。Entry 只有在 buildEntryValue
            // 真会为该寄存器落 registerRead 时才算。边界节点的操作数一律
            // 不扫描。
            if (info->Kind == NativeRegisterBoundaryKind::Entry &&
                info->Global != nullptr &&
                entryBoundaryNeedsRegisterRead(*function, info->Global)) {
              globals.insert(info->Global);
            }
            continue;
          }
          std::optional<NativeRegisterPartialWriteInfo> partial =
              parseNativeRegisterPartialWrite(*call);
          if (partial) {
            // 写入目标 partial->Global 不算读，只看写入值。
            if (llvm::GlobalVariable *global =
                    registerGlobalReferencedBy(partial->Value)) {
              globals.insert(global);
            }
            continue;
          }
        }
        if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
          // 指针操作数是写入目标，不是读；只看写入值。
          if (llvm::GlobalVariable *global =
                  registerGlobalReferencedBy(store->getValueOperand())) {
            globals.insert(global);
          }
          continue;
        }
        for (llvm::Value *operand : inst.operand_values()) {
          if (llvm::GlobalVariable *global =
                  registerGlobalReferencedBy(operand)) {
            globals.insert(global);
          }
        }
      }
      if (!globals.empty()) {
        InternalActiveCalleeEntryGlobals[function] = std::move(globals);
      }
    }
  }

  bool internalActiveCalleeReadsGlobalAtEntry(
      llvm::Function &callee, llvm::GlobalVariable *global) const {
    if (global == nullptr) {
      return false;
    }
    auto it = InternalActiveCalleeEntryGlobals.find(&callee);
    return it != InternalActiveCalleeEntryGlobals.end() &&
           it->second.count(global) != 0;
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
                         llvm::ArrayRef<llvm::CallInst *> callOuts,
                         llvm::CallBase *call, llvm::Function *calleeBody,
                         const SignatureShape &shape, bool externalCallee,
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
    // 已经绑定到固定形参的调用点值。尾部 GP 槽如果携带同一个 SSA 值，说明
    // 它只是固定参数计算结果的临时落点，不是新的 `...` 实参。
    std::set<llvm::Value *> fixedArgumentValues;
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
      if (!info) {
        continue;
      }
      if (registerConsumedByFixedSlot(info->Global, shape)) {
        fixedArgumentValues.insert(info->Value);
        continue;
      }
      // 外部变参尾巴只能来自本调用点真正写过的值。未触碰的 entry(@REG)
      // （FUN_4750: open(path, 0) 透传的 RDX）不是实参证据，绝不能当成
      // 第 3 个变参；内部 vararg 的透传参数仍要保留（wrapper 语义）。
      // Phase 1 已按逐调用点证据接受并标记的尾巴槽必须放行：它的 SSA 值
      // 可能经入口形参重建后变成 Argument 或同寄存器 entry。
      if (externalCallee &&
          !isNativeLocalDefinitionValue(info->Value, info->Global) &&
          node->getMetadata("notdec.vararg_forwarded_entry") == nullptr) {
        continue;
      }
      // 内部变参也一样：未触碰的入口值只有在调用者自己就是变参函数（要把
      // 自己的 ... 尾巴转下去）或该寄存器本来就是调用者形参时才透传。
      // 否则会给仅有 1 个形参的非变参调用者凭空补出 RSI/RDX 入口读。
      if (!externalCallee &&
          !isNativeLocalDefinitionValue(info->Value, info->Global) &&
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
    // 逐调用点显式声明的变参个数是用户/语义提示给出的精确覆盖；
    // Int 侧声明只跳过 GP 启发式，Float 侧声明不影响 GP 侧。
    std::optional<CallsiteVarArgHintCounts> varArgCounts;
    if (call != nullptr) {
      varArgCounts = readCallsiteVarArgHint(*call);
      if (!varArgCounts) {
        const NativeCallsiteHint *hint = nullptr;
        auto cached = CallsiteHintsByCall.find(call);
        if (cached != CallsiteHintsByCall.end()) {
          hint = cached->second;
        } else {
          hint = findCallsiteHint(*call, Options.CallsiteHints);
        }
        if (hint != nullptr) {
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

    // 固定参数计算链里的局部 scratch 判定。只认保守的中间运算集合：
    // icmp/select/and/or/xor/zext/trunc；允许沿着编译器的局部 alloca 栈槽
    // 回溯（O0 常把 select 结果先 spill 回栈槽再在调用块 reload 给固定参）。
    // 任何一个用户不在参数计算链上（例如另外存内存/用于别处）都不裁。
    auto isAllowedScratchInstruction = [](llvm::Value *value) -> bool {
      auto *inst = llvm::dyn_cast_or_null<llvm::Instruction>(value);
      if (inst == nullptr) {
        return false;
      }
      if (llvm::isa<llvm::ICmpInst>(inst) || llvm::isa<llvm::SelectInst>(inst) ||
          llvm::isa<llvm::ZExtInst>(inst) || llvm::isa<llvm::TruncInst>(inst)) {
        return true;
      }
      auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(inst);
      if (binary == nullptr) {
        return false;
      }
      switch (binary->getOpcode()) {
      case llvm::Instruction::And:
      case llvm::Instruction::Or:
      case llvm::Instruction::Xor:
        return true;
      default:
        return false;
      }
    };
    auto underlyingAlloca = [](llvm::Value *pointer) -> const llvm::AllocaInst * {
      llvm::Value *current = pointer;
      for (unsigned depth = 0; depth < 16 && current != nullptr; ++depth) {
        current = current->stripPointerCasts();
        if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(current)) {
          return alloca;
        }
        if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(current)) {
          current = gep->getPointerOperand();
          continue;
        }
        if (auto *cast = llvm::dyn_cast<llvm::CastInst>(current)) {
          current = cast->getOperand(0);
          continue;
        }
        return nullptr;
      }
      return nullptr;
    };
    // 仅接受非逃逸、所有访问都是常量偏移的局部 alloca。任何指针逃逸、
    // 非常量 GEP 访问或原子/volatile 访问都直接放弃回溯。
    std::map<const llvm::AllocaInst *, bool> trackedAllocaCache;
    auto isTrackedConstantOffsetAlloca =
        [&](const llvm::AllocaInst *alloca) -> bool {
      if (alloca == nullptr) {
        return false;
      }
      auto cached = trackedAllocaCache.find(alloca);
      if (cached != trackedAllocaCache.end()) {
        return cached->second;
      }
      bool tracked = llvm::isa<llvm::ConstantInt>(alloca->getArraySize());
      llvm::SmallVector<llvm::Value *, 16> worklist{
          const_cast<llvm::AllocaInst *>(alloca)};
      llvm::SmallPtrSet<const llvm::Value *, 32> seen;
      while (tracked && !worklist.empty()) {
        llvm::Value *value = worklist.pop_back_val();
        if (!seen.insert(value).second) {
          continue;
        }
        for (llvm::User *user : value->users()) {
          if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(user)) {
            if (gep->getPointerOperand() != value) {
              tracked = false;
              break;
            }
            worklist.push_back(gep);
            continue;
          }
          if (auto *cast = llvm::dyn_cast<llvm::BitCastInst>(user)) {
            if (cast->getOperand(0) != value) {
              tracked = false;
              break;
            }
            worklist.push_back(cast);
            continue;
          }
          if (auto *cast = llvm::dyn_cast<llvm::AddrSpaceCastInst>(user)) {
            if (cast->getOperand(0) != value) {
              tracked = false;
              break;
            }
            worklist.push_back(cast);
            continue;
          }
          if (auto *load = llvm::dyn_cast<llvm::LoadInst>(user)) {
            int64_t offset = 0;
            if (load->getPointerOperand() != value || load->isAtomic() ||
                load->isVolatile() ||
                !constantAllocaOffset(load->getPointerOperand(), alloca,
                                      offset)) {
              tracked = false;
              break;
            }
            continue;
          }
          if (auto *store = llvm::dyn_cast<llvm::StoreInst>(user)) {
            int64_t offset = 0;
            if (store->getPointerOperand() != value ||
                store->getValueOperand() == value || store->isAtomic() ||
                store->isVolatile() ||
                !constantAllocaOffset(store->getPointerOperand(), alloca,
                                      offset)) {
              tracked = false;
              break;
            }
            continue;
          }
          if (auto *callUser = llvm::dyn_cast<llvm::CallBase>(user)) {
            llvm::Function *callee = callUser->getCalledFunction();
            if (callee != nullptr &&
                callee->getName() == "notdec.register.native_frame.keep" &&
                llvm::is_contained(callUser->args(), value)) {
              continue;
            }
            tracked = false;
            break;
          }
          if (llvm::isa<llvm::ICmpInst>(user)) {
            // 比较只产生 i1，不捕获指针，也不会经该指针写内存。
            continue;
          }
          tracked = false;
          break;
        }
      }
      trackedAllocaCache[alloca] = tracked;
      return tracked;
    };
    // 严格保守的同块到达定值：只从 load 向前扫；最近一条同 alloca、同常量
    // 偏移、同类型的 store 才是到达定义。跨块 store 一律不收集；遇到调用、
    // 原子/volatile 写、无法解析的别名写或同槽位被别的写覆盖时立即中止。
    auto collectLocalStackStores =
        [&](llvm::LoadInst *load, auto &&callback) {
          if (load == nullptr || load->isAtomic() || load->isVolatile() ||
              load->getParent() == nullptr) {
            return;
          }
          const llvm::AllocaInst *alloca =
              underlyingAlloca(load->getPointerOperand());
          if (alloca == nullptr ||
              !isTrackedConstantOffsetAlloca(alloca)) {
            return;
          }
          int64_t loadOffset = 0;
          if (!constantAllocaOffset(load->getPointerOperand(), alloca,
                                    loadOffset)) {
            return;
          }
          for (llvm::Instruction *cursor = load->getPrevNode();
               cursor != nullptr; cursor = cursor->getPrevNode()) {
            if (llvm::isa<llvm::DbgInfoIntrinsic>(cursor) ||
                (llvm::isa<llvm::IntrinsicInst>(cursor) &&
                 llvm::cast<llvm::IntrinsicInst>(cursor)
                     ->isLifetimeStartOrEnd())) {
              continue;
            }
            if (llvm::isa<llvm::CallBase>(cursor)) {
              return;
            }
            if (auto *store = llvm::dyn_cast<llvm::StoreInst>(cursor)) {
              if (store->isAtomic() || store->isVolatile()) {
                return;
              }
              const llvm::AllocaInst *storeAlloca =
                  underlyingAlloca(store->getPointerOperand());
              int64_t storeOffset = 0;
              if (storeAlloca == alloca &&
                  constantAllocaOffset(store->getPointerOperand(), alloca,
                                       storeOffset)) {
                if (storeOffset != loadOffset ||
                    store->getValueOperand()->getType() != load->getType()) {
                  return;
                }
                callback(store->getValueOperand());
                return;
              }
              if (storeAlloca == nullptr ||
                  !isTrackedConstantOffsetAlloca(storeAlloca) ||
                  !constantAllocaOffset(store->getPointerOperand(),
                                        storeAlloca, storeOffset)) {
                return;
              }
              // 不同非逃逸 alloca 的常量偏移写与当前槽位不可能别名。
              continue;
            }
            if (cursor->mayWriteToMemory()) {
              return;
            }
          }
        };
    auto isTrackedAllocaLoad = [&](llvm::LoadInst *load) -> bool {
      if (load == nullptr || load->isAtomic() || load->isVolatile()) {
        return false;
      }
      const llvm::AllocaInst *alloca =
          underlyingAlloca(load->getPointerOperand());
      if (alloca == nullptr ||
          !isTrackedConstantOffsetAlloca(alloca)) {
        return false;
      }
      int64_t offset = 0;
      return constantAllocaOffset(load->getPointerOperand(), alloca, offset);
    };
    auto traverseArgumentChains =
        [&](llvm::ArrayRef<llvm::Value *> roots,
            std::set<llvm::Value *> &scratchValues,
            std::set<llvm::Value *> &chainValues,
            std::vector<std::pair<llvm::APInt, llvm::APInt>> *selectArms,
            std::set<uint64_t> *chainConstants) {
          std::vector<llvm::Value *> worklist;
          std::set<llvm::Value *> pushed;
          auto push = [&](llvm::Value *value) {
            if (value == nullptr || !pushed.insert(value).second) {
              return;
            }
            worklist.push_back(value);
          };
          auto collectInstructionConstants = [&](llvm::Instruction *inst) {
            if (chainConstants == nullptr || inst == nullptr) {
              return;
            }
            for (llvm::Value *operand : inst->operands()) {
              auto *integer = llvm::dyn_cast<llvm::ConstantInt>(operand);
              if (integer == nullptr || integer->getBitWidth() > 64) {
                continue;
              }
              chainConstants->insert(
                  integer->getValue().zextOrTrunc(64).getZExtValue());
            }
          };
          for (llvm::Value *root : roots) {
            if (root == nullptr) {
              continue;
            }
            chainValues.insert(root);
            if (isAllowedScratchInstruction(root)) {
              push(root);
              continue;
            }
            if (auto *load = llvm::dyn_cast<llvm::LoadInst>(root);
                load != nullptr && isTrackedAllocaLoad(load)) {
              push(root);
            }
          }
          auto visitOperand = [&](llvm::Value *operand) {
            if (operand == nullptr) {
              return;
            }
            if (isAllowedScratchInstruction(operand)) {
              scratchValues.insert(operand);
              chainValues.insert(operand);
              push(operand);
              return;
            }
            if (auto *load = llvm::dyn_cast<llvm::LoadInst>(operand);
                load != nullptr && isTrackedAllocaLoad(load)) {
              chainValues.insert(load);
              push(load);
            }
          };
          unsigned budget = 512;
          while (!worklist.empty() && budget-- != 0) {
            llvm::Value *value = worklist.back();
            worklist.pop_back();
            if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
              collectInstructionConstants(select);
              if (selectArms != nullptr) {
                auto *trueConstant =
                    llvm::dyn_cast<llvm::ConstantInt>(select->getTrueValue());
                auto *falseConstant =
                    llvm::dyn_cast<llvm::ConstantInt>(select->getFalseValue());
                if (trueConstant != nullptr && falseConstant != nullptr &&
                    trueConstant->getBitWidth() <= 64 &&
                    falseConstant->getBitWidth() <= 64) {
                  selectArms->emplace_back(
                      trueConstant->getValue().zextOrTrunc(64),
                      falseConstant->getValue().zextOrTrunc(64));
                }
              }
              for (llvm::Value *operand : select->operands()) {
                visitOperand(operand);
              }
              continue;
            }
            if (auto *inst = llvm::dyn_cast<llvm::Instruction>(value);
                inst != nullptr && isAllowedScratchInstruction(inst)) {
              collectInstructionConstants(inst);
              for (llvm::Value *operand : inst->operands()) {
                visitOperand(operand);
              }
              continue;
            }
            if (auto *load = llvm::dyn_cast<llvm::LoadInst>(value)) {
              collectLocalStackStores(load, [&](llvm::Value *stored) {
                if (isAllowedScratchInstruction(stored)) {
                  chainValues.insert(stored);
                  push(stored);
                  return;
                }
                if (auto *innerLoad =
                        llvm::dyn_cast<llvm::LoadInst>(stored);
                    innerLoad != nullptr && isTrackedAllocaLoad(innerLoad)) {
                  chainValues.insert(innerLoad);
                  push(innerLoad);
                }
              });
            }
          }
        };
    std::set<const llvm::Value *> currentCallInNodes;
    for (llvm::CallInst *node : callIns) {
      currentCallInNodes.insert(node);
    }
    std::set<const llvm::Value *> currentCallOutNodes;
    for (llvm::CallInst *node : callOuts) {
      currentCallOutNodes.insert(node);
    }
    auto isTransparentCurrentCallBoundary =
        [&](llvm::Instruction *userInst,
            llvm::GlobalVariable *tailGlobal) -> bool {
      auto *callUser = llvm::dyn_cast<llvm::CallBase>(userInst);
      if (callUser == nullptr) {
        return false;
      }
      std::optional<NativeRegisterBoundaryInfo> info =
          parseNativeRegisterBoundary(*callUser);
      if (!info) {
        return false;
      }
      if (currentCallInNodes.count(callUser) != 0) {
        return info->Kind == NativeRegisterBoundaryKind::CallIn;
      }
      if (currentCallOutNodes.count(callUser) != 0) {
        return info->Kind == NativeRegisterBoundaryKind::CallOut &&
               tailGlobal != nullptr && info->Global == tailGlobal;
      }
      return false;
    };
    auto usedOnlyByArgumentChain =
        [&](llvm::Value *value,
            const std::set<llvm::Value *> &chainValues,
            llvm::GlobalVariable *tailGlobal) -> bool {
      for (llvm::User *user : value->users()) {
        auto *userInst = llvm::dyn_cast<llvm::Instruction>(user);
        if (userInst == nullptr) {
          return false;
        }
        if (auto *callUser = llvm::dyn_cast<llvm::CallBase>(userInst);
            callUser != nullptr &&
            parseNativeRegisterBoundary(*callUser).has_value()) {
          if (isTransparentCurrentCallBoundary(userInst, tailGlobal)) {
            continue;
          }
          // 其他调用点的 call_in / call_out，以及 exit / entry 边界都不是
          // 透明用途：该值在别处仍被使用，绝不能裁掉。
          return false;
        }
        // 寄存器 summary SSA 的 phi 只是把调用前的寄存器值沿 CFG 带到出口，
        // 不是该值在调用点的独立用途（Os/shred::direct_mode 的 RCX scratch
        // 会被出口 phi 引用一次）。
        if (auto *phi = llvm::dyn_cast<llvm::PHINode>(userInst);
            phi != nullptr &&
            phi->getMetadata("notdec.register.summary_ssa.phi") != nullptr) {
          continue;
        }
        if (chainValues.count(user) == 0) {
          return false;
        }
      }
      return true;
    };
    auto usedOnlyByEarlierSelectAndCallBoundary =
        [&](llvm::Value *value, const llvm::SelectInst *select,
            llvm::GlobalVariable *tailGlobal) -> bool {
      for (llvm::User *user : value->users()) {
        if (user == select) {
          continue;
        }
        auto *userInst = llvm::dyn_cast<llvm::Instruction>(user);
        if (userInst == nullptr) {
          return false;
        }
        if (auto *callUser = llvm::dyn_cast<llvm::CallBase>(userInst);
            callUser != nullptr &&
            parseNativeRegisterBoundary(*callUser).has_value()) {
          if (isTransparentCurrentCallBoundary(userInst, tailGlobal)) {
            continue;
          }
          return false;
        }
        if (auto *phi = llvm::dyn_cast<llvm::PHINode>(userInst);
            phi != nullptr &&
            phi->getMetadata("notdec.register.summary_ssa.phi") != nullptr) {
          continue;
        }
        return false;
      }
      return true;
    };
    std::vector<std::pair<llvm::APInt, llvm::APInt>> fixedSelectArms;
    std::set<llvm::Value *> fixedScratchValues;
    std::set<llvm::Value *> fixedChainValues;
    std::set<uint64_t> fixedChainConstants;
    std::vector<llvm::Value *> fixedRootValues(fixedArgumentValues.begin(),
                                               fixedArgumentValues.end());
    traverseArgumentChains(fixedRootValues, fixedScratchValues,
                           fixedChainValues, &fixedSelectArms,
                           &fixedChainConstants);
    auto constantMatchesFixedSelectArmDifference =
        [&](const llvm::APInt &constant) -> bool {
      if (constant.getBitWidth() > 64) {
        return false;
      }
      llvm::APInt narrowed = constant.zextOrTrunc(64);
      if (narrowed.isZero() || narrowed.isAllOnes()) {
        return false;
      }
      // 数值相等不足以证明 provenance：真实 mode=0600 可能恰好等于
      // 0x40 ^ 0x1c0。常量必须确实作为固定实参计算链上的指令操作数出现。
      if (fixedChainConstants.count(narrowed.getZExtValue()) == 0) {
        return false;
      }
      for (const auto &[first, second] : fixedSelectArms) {
        if (first == second) {
          continue;
        }
        llvm::APInt overlap = first & second;
        // 只接受编译器 `cmovne`/`select` 常量掩码形态：两个分支都是非零
        // 常量且一个严格包含另一个，尾部常量正好是两者的差异位。
        if (overlap.isZero() ||
            (overlap != first && overlap != second)) {
          continue;
        }
        llvm::APInt difference = (first | second) ^ overlap;
        if (difference != 0 && difference == narrowed) {
          return true;
        }
      }
      return false;
    };
    auto matchesEarlierTailSelectArm =
        [&](llvm::Value *value, size_t currentIndex,
            llvm::GlobalVariable *tailGlobal) -> bool {
      auto *bitwise = llvm::dyn_cast<llvm::BinaryOperator>(value);
      if (bitwise == nullptr) {
        return false;
      }
      switch (bitwise->getOpcode()) {
      case llvm::Instruction::And:
      case llvm::Instruction::Or:
      case llvm::Instruction::Xor:
        break;
      default:
        return false;
      }
      if (!llvm::isa<llvm::ConstantInt>(bitwise->getOperand(0)) &&
          !llvm::isa<llvm::ConstantInt>(bitwise->getOperand(1))) {
        return false;
      }
      for (size_t index = 0; index < currentIndex; ++index) {
        for (const auto &earlier : tails[index].Sources) {
          auto *select =
              llvm::dyn_cast_or_null<llvm::SelectInst>(earlier.first);
          if (select == nullptr || select->getParent() == nullptr ||
              select->getParent() != bitwise->getParent()) {
            continue;
          }
          if (select->getTrueValue() != value &&
              select->getFalseValue() != value) {
            continue;
          }
          if (usedOnlyByEarlierSelectAndCallBoundary(value, select,
                                                     tailGlobal)) {
            return true;
          }
        }
      }
      return false;
    };
    // 可变参 callee 的 va_start 若只在某个固定参数位掩码非零的分支里可达，
    // 而调用点的固定实参已可证明该位恒为 0，则 callee 永远不会读取任何
    // vararg；此时可以安全丢弃全部尾部实参。这里只处理可静态证明的
    // 唯一到达 store 的非逃逸栈槽，不参与 scratch 链一般回溯。
    auto resolveSingleDominatingStoreValue =
        [&](llvm::LoadInst *load) -> llvm::Value * {
      if (load == nullptr || load->isAtomic() || load->isVolatile() ||
          load->getFunction() == nullptr) {
        return nullptr;
      }
      const llvm::AllocaInst *alloca =
          underlyingAlloca(load->getPointerOperand());
      if (alloca == nullptr || !isTrackedConstantOffsetAlloca(alloca)) {
        return nullptr;
      }
      int64_t loadOffset = 0;
      if (!constantAllocaOffset(load->getPointerOperand(), alloca,
                                loadOffset)) {
        return nullptr;
      }
      const llvm::DataLayout &layout = Module.getDataLayout();
      uint64_t loadSize =
          layout.getTypeStoreSize(load->getType()).getFixedValue();
      if (loadSize == 0) {
        return nullptr;
      }
      llvm::StoreInst *onlyStore = nullptr;
      for (llvm::Instruction &inst : llvm::instructions(*load->getFunction())) {
        auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
        if (store == nullptr || store->isAtomic() || store->isVolatile()) {
          continue;
        }
        if (underlyingAlloca(store->getPointerOperand()) != alloca) {
          continue;
        }
        int64_t storeOffset = 0;
        if (!constantAllocaOffset(store->getPointerOperand(), alloca,
                                  storeOffset)) {
          return nullptr;
        }
        uint64_t storeSize =
            layout.getTypeStoreSize(store->getValueOperand()->getType())
                .getFixedValue();
        if (storeSize == 0) {
          continue;
        }
        int64_t loadBegin = loadOffset;
        int64_t loadEnd = loadOffset + static_cast<int64_t>(loadSize);
        int64_t storeBegin = storeOffset;
        int64_t storeEnd = storeOffset + static_cast<int64_t>(storeSize);
        if (storeBegin < loadEnd && loadBegin < storeEnd) {
          if (onlyStore != nullptr) {
            return nullptr;
          }
          onlyStore = store;
        }
      }
      if (onlyStore == nullptr ||
          onlyStore->getValueOperand()->getType() != load->getType()) {
        return nullptr;
      }
      if (!dominatorTree(*load->getFunction()).dominates(onlyStore, load)) {
        return nullptr;
      }
      return onlyStore->getValueOperand();
    };
    auto traceEntryGlobal = [&](llvm::Value *value) -> llvm::GlobalVariable * {
      for (unsigned depth = 0; depth < 32 && value != nullptr; ++depth) {
        if (auto *argument = llvm::dyn_cast<llvm::Argument>(value)) {
          unsigned index = argument->getArgNo();
          if (index < shape.Params.size() &&
              shape.Params[index].Unit != nullptr) {
            return shape.Params[index].Unit->Global;
          }
          return nullptr;
        }
        if (auto *call = llvm::dyn_cast<llvm::CallBase>(value)) {
          std::optional<NativeRegisterBoundaryInfo> info =
              parseNativeRegisterBoundary(*call);
          if (info &&
              info->Kind == NativeRegisterBoundaryKind::Entry) {
            return info->Global;
          }
          return nullptr;
        }
        if (auto *cast = llvm::dyn_cast<llvm::TruncInst>(value)) {
          value = cast->getOperand(0);
          continue;
        }
        if (auto *cast = llvm::dyn_cast<llvm::ZExtInst>(value)) {
          value = cast->getOperand(0);
          continue;
        }
        if (auto *cast = llvm::dyn_cast<llvm::SExtInst>(value)) {
          value = cast->getOperand(0);
          continue;
        }
        if (auto *freeze = llvm::dyn_cast<llvm::FreezeInst>(value)) {
          value = freeze->getOperand(0);
          continue;
        }
        if (auto *cast = llvm::dyn_cast<llvm::BitCastInst>(value)) {
          value = cast->getOperand(0);
          continue;
        }
        return nullptr;
      }
      return nullptr;
    };
    auto canReachBlock = [&](llvm::BasicBlock *from,
                             llvm::BasicBlock *target) -> bool {
      if (from == nullptr || target == nullptr) {
        return false;
      }
      if (from == target) {
        return true;
      }
      llvm::SmallVector<llvm::BasicBlock *, 16> worklist{from};
      llvm::SmallPtrSet<llvm::BasicBlock *, 16> seen;
      unsigned budget = 256;
      while (!worklist.empty() && budget-- != 0) {
        llvm::BasicBlock *block = worklist.pop_back_val();
        if (block == nullptr || !seen.insert(block).second) {
          continue;
        }
        for (llvm::BasicBlock *successor : llvm::successors(block)) {
          if (successor == target) {
            return true;
          }
          worklist.push_back(successor);
        }
      }
      return false;
    };
    auto provesMaskZero = [&](auto &&self, llvm::Value *value, uint64_t mask,
                              unsigned depth) -> bool {
      if (value == nullptr || mask == 0 || depth == 0) {
        return false;
      }
      if (auto *integer = llvm::dyn_cast<llvm::ConstantInt>(value)) {
        unsigned bits = integer->getBitWidth();
        if (bits == 0 || bits > 64) {
          return false;
        }
        uint64_t effectiveMask =
            bits == 64 ? mask : (mask & ((1ULL << bits) - 1ULL));
        return (integer->getValue().zextOrTrunc(64).getZExtValue() &
                effectiveMask) == 0;
      }
      if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
        return self(self, select->getTrueValue(), mask, depth - 1) &&
               self(self, select->getFalseValue(), mask, depth - 1);
      }
      if (auto *zext = llvm::dyn_cast<llvm::ZExtInst>(value)) {
        return self(self, zext->getOperand(0), mask, depth - 1);
      }
      if (auto *trunc = llvm::dyn_cast<llvm::TruncInst>(value)) {
        unsigned bits = value->getType()->getIntegerBitWidth();
        uint64_t effectiveMask =
            bits >= 64 ? mask : (mask & ((1ULL << bits) - 1ULL));
        if (effectiveMask == 0) {
          return true;
        }
        return self(self, trunc->getOperand(0), effectiveMask, depth - 1);
      }
      if (auto *cast = llvm::dyn_cast<llvm::BitCastInst>(value);
          cast != nullptr && value->getType()->isIntegerTy()) {
        return self(self, cast->getOperand(0), mask, depth - 1);
      }
      if (auto *freeze = llvm::dyn_cast<llvm::FreezeInst>(value)) {
        return self(self, freeze->getOperand(0), mask, depth - 1);
      }
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(value)) {
        if (llvm::Value *stored = resolveSingleDominatingStoreValue(load)) {
          return self(self, stored, mask, depth - 1);
        }
        return false;
      }
      return false;
    };
    auto allCalleeVaStartsUnreachable =
        [&](llvm::Function *callee) -> bool {
      if (callee == nullptr || callee->isDeclaration() ||
          shape.Params.empty()) {
        return false;
      }
      std::vector<std::pair<llvm::GlobalVariable *, uint64_t>> guards;
      unsigned vaStartCount = 0;
      llvm::DominatorTree &dt = dominatorTree(*callee);
      for (llvm::Instruction &inst : llvm::instructions(*callee)) {
        auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
        if (call == nullptr) {
          continue;
        }
        llvm::Function *called = call->getCalledFunction();
        if (called == nullptr ||
            !called->getName().starts_with("llvm.va_start")) {
          continue;
        }
        ++vaStartCount;
        llvm::BasicBlock *vaBlock = call->getParent();
        bool matched = false;
        for (llvm::DomTreeNode *node = dt.getNode(vaBlock);
             node != nullptr && !matched; node = node->getIDom()) {
          llvm::BasicBlock *domBlock = node->getBlock();
          if (domBlock == nullptr || domBlock == vaBlock) {
            continue;
          }
          auto *branch =
              llvm::dyn_cast<llvm::BranchInst>(domBlock->getTerminator());
          if (branch == nullptr || !branch->isConditional()) {
            continue;
          }
          llvm::BasicBlock *trueSucc = branch->getSuccessor(0);
          llvm::BasicBlock *falseSucc = branch->getSuccessor(1);
          bool trueCan = canReachBlock(trueSucc, vaBlock);
          bool falseCan = canReachBlock(falseSucc, vaBlock);
          if (trueCan == falseCan) {
            continue;
          }
          bool viaTrue = trueCan;
          llvm::Value *condition = branch->getCondition();
          while (auto *freeze =
                     llvm::dyn_cast_or_null<llvm::FreezeInst>(condition)) {
            condition = freeze->getOperand(0);
          }
          auto *cmp = llvm::dyn_cast_or_null<llvm::ICmpInst>(condition);
          if (cmp == nullptr) {
            continue;
          }
          auto predicate = cmp->getPredicate();
          if (predicate != llvm::ICmpInst::ICMP_EQ &&
              predicate != llvm::ICmpInst::ICMP_NE) {
            continue;
          }
          llvm::Value *other = nullptr;
          if (auto *zero =
                  llvm::dyn_cast<llvm::ConstantInt>(cmp->getOperand(0));
              zero != nullptr && zero->isZero()) {
            other = cmp->getOperand(1);
          } else if (auto *zero =
                         llvm::dyn_cast<llvm::ConstantInt>(cmp->getOperand(1));
                     zero != nullptr && zero->isZero()) {
            other = cmp->getOperand(0);
          }
          if (other == nullptr) {
            continue;
          }
          auto *andInst = llvm::dyn_cast<llvm::BinaryOperator>(other);
          if (andInst == nullptr ||
              andInst->getOpcode() != llvm::Instruction::And) {
            continue;
          }
          llvm::ConstantInt *mask = nullptr;
          llvm::Value *argValue = nullptr;
          if (auto *constant =
                  llvm::dyn_cast<llvm::ConstantInt>(andInst->getOperand(1))) {
            mask = constant;
            argValue = andInst->getOperand(0);
          } else if (auto *constant = llvm::dyn_cast<llvm::ConstantInt>(
                         andInst->getOperand(0))) {
            mask = constant;
            argValue = andInst->getOperand(1);
          }
          if (mask == nullptr || argValue == nullptr || mask->isZero() ||
              mask->getBitWidth() > 64) {
            continue;
          }
          llvm::GlobalVariable *global = traceEntryGlobal(argValue);
          if (global == nullptr) {
            continue;
          }
          bool predicateEq = predicate == llvm::ICmpInst::ICMP_EQ;
          bool requiresNonZero =
              (viaTrue && !predicateEq) || (!viaTrue && predicateEq);
          if (!requiresNonZero) {
            continue;
          }
          guards.emplace_back(global, mask->getZExtValue());
          matched = true;
        }
        if (!matched) {
          return false;
        }
      }
      if (vaStartCount == 0) {
        return false;
      }
      for (const auto &[global, mask] : guards) {
        const NativeSignatureSlot *slot = nullptr;
        for (const NativeSignatureSlot &param : shape.Params) {
          if (param.Unit != nullptr && param.Unit->Global == global) {
            if (slot != nullptr) {
              slot = nullptr;
              break;
            }
            slot = &param;
          }
        }
        if (slot == nullptr) {
          return false;
        }
        llvm::Value *fixedValue = nullptr;
        unsigned matches = 0;
        for (llvm::CallInst *node : callIns) {
          std::optional<NativeRegisterBoundaryInfo> info =
              parseNativeRegisterBoundary(*node);
          if (!info || info->Global != global || info->Value == nullptr) {
            continue;
          }
          if (info->BitOffset > slot->OffsetBits ||
              info->BitOffset + info->BitWidth <
                  slot->OffsetBits + slot->SizeBits ||
              !info->Value->getType()->isIntegerTy()) {
            continue;
          }
          fixedValue = info->Value;
          ++matches;
        }
        if (matches != 1 || fixedValue == nullptr ||
            !provesMaskZero(provesMaskZero, fixedValue, mask, 16)) {
          return false;
        }
      }
      return true;
    };
    if (!externalCallee && calleeBody != nullptr && !tails.empty() &&
        allCalleeVaStartsUnreachable(calleeBody)) {
      tails.clear();
    }
    // O2 chcon::diropen: `or $0x90900,%edx; mov %edx,%esi; call open_safer`
    // 把算好的 flags 留在 RDX，RDX 的 call_in 与固定参 RSI 的 call_in 是
    // 同一个 SSA 值。这个尾部 GP 槽只是已消费的临时/中转寄存器，不能当成
    // 第 3 个变参。只裁尾部连续的这类槽：后面若还有独立计算的新变参槽
    // （例如 RDX 已消费但 RCX 是新值），整段保留。
    size_t gpTailCount = 0;
    while (gpTailCount < tails.size() && !tails[gpTailCount].Float) {
      ++gpTailCount;
    }
    if (!varArgCounts || varArgCounts->Int < 0) {
      while (gpTailCount > 0) {
        const size_t currentIndex = gpTailCount - 1;
        const TailGroup &tail = tails[currentIndex];
        const bool onlyFixedArgumentValues =
            !tail.Sources.empty() &&
            llvm::all_of(tail.Sources, [&](const auto &source) {
              return fixedArgumentValues.count(source.first) != 0;
            });
        bool removable = onlyFixedArgumentValues;
        if (!removable && !externalCallee) {
          bool sawMeaningfulSource = false;
          bool allSourcesRemovable = true;
          for (const auto &source : tail.Sources) {
            llvm::Value *value = source.first;
            if (value == nullptr ||
                llvm::isa<llvm::UndefValue>(value) ||
                llvm::isa<llvm::PoisonValue>(value)) {
              continue;
            }
            if (auto *integer =
                    llvm::dyn_cast<llvm::ConstantInt>(value);
                integer != nullptr && integer->isZero()) {
              continue;
            }
            sawMeaningfulSource = true;
            if (fixedArgumentValues.count(value) != 0) {
              continue;
            }
            bool conflictsWithEarlierTail = false;
            for (size_t index = 0; index < currentIndex; ++index) {
              for (const auto &earlier : tails[index].Sources) {
                if (earlier.first == value) {
                  conflictsWithEarlierTail = true;
                  break;
                }
              }
              if (conflictsWithEarlierTail) {
                break;
              }
            }
            if (!conflictsWithEarlierTail) {
              // 一般 scratch 链只允许来自固定实参计算链；更早的 vararg
              // tail 不再作为通用表达式树 root。
              if (isAllowedScratchInstruction(value) &&
                  fixedScratchValues.count(value) != 0 &&
                  usedOnlyByArgumentChain(value, fixedChainValues,
                                          tail.Global)) {
                continue;
              }
              if (auto *integer =
                      llvm::dyn_cast<llvm::ConstantInt>(value);
                  integer != nullptr &&
                  constantMatchesFixedSelectArmDifference(
                      integer->getValue())) {
                continue;
              }
              // 对更早 vararg tail 只接受 cmov/select 的二元位运算分支臂：
              // 更早 tail 本身是同块 select，候选值恰为一个 and/or/xor 臂，
              // 且该臂只被当前 select 与当前调用点边界使用。
              if (matchesEarlierTailSelectArm(value, currentIndex,
                                              tail.Global)) {
                continue;
              }
            }
            allSourcesRemovable = false;
            break;
          }
          removable = sawMeaningfulSource && allSourcesRemovable;
        }
        if (!removable) {
          break;
        }
        tails.erase(tails.begin() +
                    static_cast<std::ptrdiff_t>(currentIndex));
        --gpTailCount;
      }
    }
    unsigned integerTailCount = 0;
    unsigned floatTailCount = 0;
    for (const TailGroup &tail : tails) {
      // Win64 变参浮点实参同时占用同位置的 GP 槽，va_list 只读取 GP home
      // area；这里只保留 GP tail，避免同一浮点实参被传两遍。
      if (tail.Float && Win64Abi) {
        continue;
      }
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
          // 只丢弃 callee 函数体在改写前就完全不引用的寄存器证据：如果
          // callee 本身会以寄存器读的形式使用该全局，这条 call_in 仍是它的
          // 实参通道，必须留给 rewriteBody 物化成调用前寄存器写。
          if (info &&
              internalActiveCalleeReadsGlobalAtEntry(*callee, info->Global)) {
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
      appendVarArgTails(builder, callIns, callOuts, &call, newCallee, *shape,
                        externalCallee, args);
    }
    llvm::CallInst *newCall = builder.CreateCall(newCallee, args);
    newCall->setCallingConv(call.getCallingConv());
    if (!call.getType()->isVoidTy()) {
      if (call.use_empty()) {
        // 返回值无使用者：新调用无论返回 void 还是不同类型都可安全替换。
      } else if (newCall->getType() == call.getType()) {
        call.replaceAllUsesWith(newCall);
      } else if (call.getType()->isIntegerTy() &&
                 newCall->getType()->isIntegerTy()) {
        llvm::Value *adapted =
            builder.CreateZExtOrTrunc(newCall, call.getType());
        call.replaceAllUsesWith(adapted);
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
      // 保底：无法承载的位（clobber 但没有返回槽）只在 Phase 2 真正观察到
      // 时落寄存器读；未观察位填 0，与 buildEntryValue 的 EntryObserved 门控
      // 一致，绝不用 poison/undef。
      llvm::Value *fallback = nullptr;
      if (coveredBits.size() < width) {
        llvm::APInt uncovered(width, 0);
        for (unsigned bit = 0; bit < width; ++bit) {
          if (coveredBits.count(bit) == 0) {
            uncovered.setBit(bit);
          }
        }
        if (!(uncovered & callOutObservedMask(node, width)).isZero()) {
          fallback = registerRead(builder, info->Global, offset, width,
                                  unitName(info->Global) + ".clobber_read");
        }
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
    // 取地址逃逸的入口栈参数：只看 load/store 指针操作数会漏掉
    // `add %RSP.entry, 32` 作为 call 实参这类叶级逃逸——callee 通过它
    // 原地改字段后，后续 load 若仍读未更新的入口形参就是误编译。收集
    // 所有解析到 EntrySP+off（off>=0）的整数/指针值的叶级 Use，落入
    // 任一栈形参槽的逃逸统一改到入口的连续局部缓冲上（字段相对偏移
    // 与 ABI 一致）；落在槽外（如返回地址+0）的逃逸绝不改写。
    {
      struct StackSlotInfo {
        const NativeSignatureSlot *Slot = nullptr;
        llvm::Argument *Argument = nullptr;
        uint64_t Offset = 0;
        uint64_t End = 0;
      };
      struct AddressEscape {
        llvm::Use *U = nullptr;
        llvm::Instruction *User = nullptr;
        uint64_t Offset = 0;
      };
      auto resolveEntryAddress =
          [&](llvm::Value *value) -> std::optional<NativeStackAddress> {
        if (value == nullptr) {
          return std::nullopt;
        }
        if (value->getType()->isPointerTy()) {
          return analysis->addressForPointer(value);
        }
        if (value->getType()->isIntegerTy()) {
          return analysis->addressForIntegerValue(value);
        }
        return std::nullopt;
      };
      auto isEntryAddress = [&](llvm::Value *value,
                                uint64_t &offset) -> bool {
        std::optional<NativeStackAddress> address =
            resolveEntryAddress(value);
        if (!address ||
            address->Kind != NativeStackAddressKind::EntryStackPointer ||
            address->Offset < 0) {
          return false;
        }
        offset = static_cast<uint64_t>(address->Offset);
        return true;
      };

      std::vector<StackSlotInfo> slotInfos;
      unsigned slotParamIndex = 0;
      for (const NativeSignatureSlot &slot : shape.Params) {
        llvm::Argument *argument =
            slotParamIndex < function.arg_size()
                ? function.getArg(slotParamIndex)
                : nullptr;
        ++slotParamIndex;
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
        slotInfos.push_back(StackSlotInfo{&slot, argument, slot.StackOffset,
                                          slot.StackOffset + slotSize});
      }

      if (!slotInfos.empty()) {
        std::vector<AddressEscape> escapes;
        for (llvm::Instruction &inst : llvm::instructions(function)) {
          uint64_t off = 0;
          if (!isEntryAddress(&inst, off)) {
            continue;
          }
          for (llvm::Use &use : inst.uses()) {
            auto *userInst =
                llvm::dyn_cast<llvm::Instruction>(use.getUser());
            if (userInst == nullptr) {
              continue;
            }
            // 已归入 accesses 的 load/store 指针操作数不是叶级逃逸。
            if (auto *load = llvm::dyn_cast<llvm::LoadInst>(userInst)) {
              if (load->getPointerOperand() == use.get() &&
                  use.getOperandNo() == 0) {
                continue;
              }
            } else if (auto *store =
                           llvm::dyn_cast<llvm::StoreInst>(userInst)) {
              if (store->getPointerOperand() == use.get() &&
                  use.getOperandNo() == 1) {
                continue;
              }
            }
            // 纯地址传递用户（且自身仍解析到 EntrySP）不是叶级逃逸：
            // 它的用户会在扫描该用户指令时被单独判定。
            bool pureAddressUser = false;
            if (llvm::isa<llvm::IntToPtrInst>(userInst) ||
                llvm::isa<llvm::PtrToIntInst>(userInst) ||
                llvm::isa<llvm::BitCastInst>(userInst) ||
                llvm::isa<llvm::AddrSpaceCastInst>(userInst) ||
                llvm::isa<llvm::GetElementPtrInst>(userInst) ||
                (llvm::isa<llvm::BinaryOperator>(userInst) &&
                 (userInst->getOpcode() == llvm::Instruction::Add ||
                  userInst->getOpcode() == llvm::Instruction::Sub))) {
              uint64_t ignored = 0;
              pureAddressUser = isEntryAddress(userInst, ignored);
            }
            if (pureAddressUser) {
              continue;
            }
            llvm::Type *usedType = use.get()->getType();
            if (!usedType->isPointerTy() && !usedType->isIntegerTy()) {
              continue;
            }
            escapes.push_back(AddressEscape{&use, userInst, off});
          }
        }

        uint64_t minOffset = slotInfos.front().Offset;
        uint64_t maxEnd = slotInfos.front().End;
        for (const StackSlotInfo &info : slotInfos) {
          minOffset = std::min(minOffset, info.Offset);
          maxEnd = std::max(maxEnd, info.End);
        }
        std::vector<AddressEscape> matchedEscapes;
        for (const AddressEscape &escape : escapes) {
          for (const StackSlotInfo &info : slotInfos) {
            if (escape.Offset >= info.Offset && escape.Offset < info.End) {
              matchedEscapes.push_back(escape);
              break;
            }
          }
        }
        const uint64_t spanBytes =
            maxEnd > minOffset ? maxEnd - minOffset : 0;
        bool crossingStore = false;
        for (const StackSlotAccess &access : accesses) {
          if (!access.IsStore) {
            continue;
          }
          const uint64_t accessEnd = access.Offset + access.Size;
          bool overlaps = access.Offset < maxEnd && minOffset < accessEnd;
          bool contained =
              access.Offset >= minOffset && accessEnd <= maxEnd;
          if (overlaps && !contained) {
            crossingStore = true;
            break;
          }
        }
        if (!matchedEscapes.empty() && spanBytes > 0 &&
            spanBytes <= 65536 && !crossingStore) {
          llvm::BasicBlock &entryBlock = function.getEntryBlock();
          llvm::IRBuilder<> entryBuilder(&entryBlock, entryBlock.begin());
          llvm::AllocaInst *local = entryBuilder.CreateAlloca(
              llvm::ArrayType::get(llvm::Type::getInt8Ty(Module.getContext()),
                                   spanBytes),
              nullptr, "stack_params.local");
          local->setAlignment(llvm::Align(16));
          auto *i8Type = llvm::Type::getInt8Ty(Module.getContext());
          auto *i64Type = llvm::Type::getInt64Ty(Module.getContext());
          auto localPointerAt = [&](llvm::IRBuilder<> &builder,
                                    uint64_t absoluteOffset,
                                    llvm::Twine name) -> llvm::Value * {
            uint64_t relative = absoluteOffset - minOffset;
            if (relative == 0) {
              return local;
            }
            return builder.CreateInBoundsGEP(
                i8Type, local,
                llvm::ConstantInt::get(i64Type, relative), name);
          };
          for (const StackSlotInfo &info : slotInfos) {
            llvm::Value *pointer = localPointerAt(
                entryBuilder, info.Offset, "stack_params.local.slot.ptr");
            llvm::StoreInst *store =
                entryBuilder.CreateStore(info.Argument, pointer);
            uint64_t relative = info.Offset - minOffset;
            unsigned align =
                layout.getABITypeAlign(info.Argument->getType()).value();
            if (relative != 0 && align != 0 && relative % align != 0) {
              store->setAlignment(llvm::Align(1));
            }
          }
          for (const StackSlotAccess &access : accesses) {
            const uint64_t accessEnd = access.Offset + access.Size;
            if (access.Inst == nullptr ||
                access.Inst->getParent() == nullptr ||
                access.Offset < minOffset || accessEnd > maxEnd) {
              continue;
            }
            uint64_t relative = access.Offset - minOffset;
            llvm::IRBuilder<> builder(access.Inst);
            llvm::Value *pointer = localPointerAt(
                builder, access.Offset, "stack_params.local.ptr");
            access.Inst->setOperand(access.IsStore ? 1 : 0, pointer);
            if (relative != 0) {
              if (auto *load =
                      llvm::dyn_cast<llvm::LoadInst>(access.Inst)) {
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
          for (const AddressEscape &escape : matchedEscapes) {
            llvm::Type *origType = escape.U->get()->getType();
            llvm::IRBuilder<> builder(escape.User);
            if (auto *phi = llvm::dyn_cast<llvm::PHINode>(escape.User)) {
              llvm::BasicBlock *predecessor =
                  phi->getIncomingBlock(escape.U->getOperandNo());
              if (predecessor == nullptr ||
                  predecessor->getTerminator() == nullptr) {
                continue;
              }
              builder.SetInsertPoint(predecessor->getTerminator());
            }
            llvm::Value *gep = builder.CreateInBoundsGEP(
                i8Type, local,
                llvm::ConstantInt::get(i64Type,
                                       escape.Offset - minOffset),
                "stack_params.local.escape.ptr");
            if (origType->isPointerTy()) {
              escape.U->set(gep);
            } else if (origType->isIntegerTy()) {
              llvm::Value *cast =
                  builder.CreatePtrToInt(gep, origType,
                                         "stack_params.local.escape.int");
              escape.U->set(cast);
            }
          }
          return;
        }
      }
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
      llvm::Value *value = nullptr;
      if (callOutObservedMask(node, info->BitWidth).isZero()) {
        // 没有被任何语义 sink 观察到：未观察位直接填 0。
        value = llvm::ConstantInt::get(node->getType(), 0);
      } else {
        value = registerRead(builder, info->Global, info->BitOffset,
                             info->BitWidth,
                             unitName(info->Global) + ".clobber_read");
      }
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
    std::vector<llvm::Function *> deadOldFunctions;
    for (llvm::Function &function : Module) {
      if (NewFunctions.count(&function) != 0 && function.use_empty() &&
          function.empty()) {
        deadOldFunctions.push_back(&function);
      }
    }
    for (llvm::Function *oldFunction : deadOldFunctions) {
      oldFunction->eraseFromParent();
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
    const std::map<std::string, std::map<std::string, llvm::APInt>>
        preservedCalleeSaved =
        collectPreservedCalleeSavedRegisters(Abi, Demand, Options.Sound);
    // 动态 SP 锚点已完成使命：擦除全部 notdec.register.callsite_sp.* 调用
    // 与无使用者声明，确保零残留 helper、不引入额外 %RSP 读。
    {
      std::vector<llvm::CallInst *> spCalls;
      for (llvm::Function &function : Module) {
        if (function.isDeclaration()) {
          continue;
        }
        for (llvm::Instruction &inst : llvm::instructions(function)) {
          auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
          if (call != nullptr && parseNativeCallsiteSp(*call)) {
            spCalls.push_back(call);
          }
        }
      }
      for (llvm::CallInst *call : spCalls) {
        call->eraseFromParent();
      }
      std::vector<llvm::Function *> deadSpDecls;
      for (llvm::Function &function : Module) {
        if (function.isDeclaration() && function.use_empty() &&
            isNativeCallsiteSpName(function.getName())) {
          deadSpDecls.push_back(&function);
        }
      }
      for (llvm::Function *function : deadSpDecls) {
        function->eraseFromParent();
      }
    }
    runInterfaceSimplification(Module);
    eraseDeadNativeFrameSaves(Module, Units, preservedCalleeSaved);
    runInterfaceSimplification(Module);
    // 后置 native 栈帧/canary 清理：删掉死 @ESP/@RSP 读写、死 alloca/store，
    // 再跑一轮轻量收尾简化。旧 register-elimination 路径在 L473-L495 做的是
    // 同一组收尾。
    NativeStackFrameCleanupOptions cleanupOptions;
    cleanupOptions.StackPointerRegister = Abi.StackPointer;
    cleanupOptions.Registers = Options.IgnoredRegisters;
    const NativeStackFrameCleanupSummary frameCleanup =
        runNativeStackFrameCleanup(Module, cleanupOptions);
    const NativeStackCanaryCleanupSummary canaryCleanup =
        runNativeStackCanaryCleanup(Module);
    const bool postCleanupChanged =
        frameCleanup.AccessesRewritten != 0 ||
        frameCleanup.FramePointerLoadsReplaced != 0 ||
        frameCleanup.RegisterLoadsRemoved != 0 ||
        frameCleanup.RegisterStoresRemoved != 0 ||
        frameCleanup.StackAllocaLoadsRemoved != 0 ||
        frameCleanup.StackAllocaStoresRemoved != 0 ||
        frameCleanup.StackAllocasRemoved != 0 ||
        frameCleanup.SplitNonEscapingSlots != 0 ||
        frameCleanup.PromotedSplitSlots != 0 ||
        canaryCleanup.CanaryChecksRemoved != 0 ||
        canaryCleanup.FailBlocksRemoved != 0 ||
        canaryCleanup.FailFunctionsRemoved != 0;
    // canary 清理折叠 fail 分支后，不可达冷块虽被删除，但冷块链条留在
    // 可达块中的死 PHI 与死恢复 load 仍吊着 preserved callee-saved 保存槽；
    // 必须先化简让这些恢复 load 真正消失，再清死保存。
    if (postCleanupChanged) {
      runInterfaceSimplification(Module);
    }
    eraseDeadNativeFrameSaves(Module, Units, preservedCalleeSaved);
    runInterfaceSimplification(Module);
    {
      std::set<std::string> pinnedNames;
      for (const auto &entry : Options.PinnedSignatures) {
        pinnedNames.insert(entry.first);
      }
      DeadInterfaceEliminationOptions dieOptions;
      dieOptions.Sound = Options.Sound;
      dieOptions.ForcedExternalAbiFunctions =
          &Options.ForcedExternalAbiFunctions;
      dieOptions.ForcedInternalAbiFunctions =
          &Options.ForcedInternalAbiFunctions;
      dieOptions.PinnedFunctionNames = &pinnedNames;
      const DeadInterfaceEliminationSummary dieSummary =
          runDeadInterfaceElimination(Module, dieOptions,
                                      runInterfaceSimplification);
      if (dieSummary.FunctionsRewritten != 0) {
        eraseDeadNativeFrameSaves(Module, Units, preservedCalleeSaved);
        runInterfaceSimplification(Module);
      }
    }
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
