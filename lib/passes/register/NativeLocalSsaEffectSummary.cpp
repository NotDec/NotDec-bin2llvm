#include "RegisterEliminationInternal.h"
#include "notdec-bin2llvm/passes/stack/NativeFrameUtils.h"
#include "notdec-bin2llvm/passes/vararg/NativeVarArgRewrite.h"

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/DataLayout.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Transforms/Utils/Local.h"

#include <algorithm>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace notdec::bin2llvm {

namespace {

unsigned integerWidth(llvm::Type *type) {
  auto *integer = llvm::dyn_cast_or_null<llvm::IntegerType>(type);
  return integer == nullptr ? 0 : integer->getBitWidth();
}

unsigned valueWidth(llvm::Value *value) {
  return value == nullptr ? 0 : integerWidth(value->getType());
}

unsigned globalWidth(llvm::GlobalVariable *global,
                     const std::map<llvm::GlobalVariable *, RegisterUnit> &units) {
  if (global == nullptr) {
    return 0;
  }
  unsigned width = integerWidth(global->getValueType());
  if (width == 0) {
    auto it = units.find(global);
    if (it != units.end()) {
      width = static_cast<unsigned>(it->second.Size * 8);
    }
  }
  return width;
}

llvm::APInt zeroMask(unsigned width) {
  return width == 0 ? llvm::APInt() : llvm::APInt(width, 0);
}

llvm::APInt allOnes(unsigned width) {
  return width == 0 ? llvm::APInt() : llvm::APInt::getAllOnes(width);
}

llvm::APInt normalizeMask(const llvm::APInt &mask, unsigned width) {
  if (width == 0) {
    return llvm::APInt();
  }
  if (mask.getBitWidth() == 0) {
    return llvm::APInt(width, 0);
  }
  return mask.zextOrTrunc(width);
}

llvm::APInt rangeMask(unsigned width, uint64_t offset, uint32_t partWidth) {
  if (width == 0 || partWidth == 0 || offset >= width) {
    return zeroMask(width);
  }
  unsigned usable = std::min<uint32_t>(
      partWidth, width - static_cast<unsigned>(offset));
  if (usable == 0) {
    return zeroMask(width);
  }
  return llvm::APInt::getLowBitsSet(width, usable)
      .shl(static_cast<unsigned>(offset))
      .zextOrTrunc(width);
}

llvm::APInt extractSegment(const llvm::APInt &mask, uint64_t offset,
                           unsigned width, unsigned sourceWidth) {
  if (width == 0) {
    return llvm::APInt();
  }
  if (sourceWidth == 0 || offset >= sourceWidth) {
    return zeroMask(width);
  }
  llvm::APInt normalized = normalizeMask(mask, sourceWidth);
  return normalizeMask(normalized.lshr(static_cast<unsigned>(offset)), width);
}

bool maskNonZero(const llvm::APInt &mask) {
  return mask.getBitWidth() != 0 && !mask.isZero();
}

std::string hexMask(const llvm::APInt &mask) {
  if (mask.getBitWidth() == 0) {
    return "0";
  }
  llvm::SmallVector<char, 64> text;
  mask.toString(text, 16, false);
  return std::string(text.begin(), text.end());
}

uint64_t storeSizeBytes(const llvm::DataLayout &layout, llvm::Type *type) {
  if (type == nullptr || !type->isSized()) {
    return 0;
  }
  return static_cast<uint64_t>(
      layout.getTypeStoreSize(type).getFixedValue());
}

struct EntryNode {
  llvm::CallInst *Call = nullptr;
  NativeRegisterBoundaryInfo Info;
};

struct ExitNode {
  llvm::CallInst *Call = nullptr;
  NativeRegisterBoundaryInfo Info;
};

struct SlotAccess {
  llvm::Instruction *Inst = nullptr;
  int64_t Offset = 0;
  uint64_t Size = 0;
};

struct FunctionIndex {
  llvm::Function *Function = nullptr;
  std::vector<llvm::ReturnInst *> Returns;
  std::map<llvm::GlobalVariable *, std::vector<EntryNode>> Entries;
  std::map<std::pair<llvm::ReturnInst *, llvm::GlobalVariable *>,
           std::vector<ExitNode>>
      Exits;
  std::map<const llvm::CallBase *, llvm::CallBase *> CallInOwner;
  std::map<const llvm::CallBase *, llvm::CallBase *> CallOutOwner;
  llvm::DenseMap<llvm::GlobalVariable *, llvm::APInt> DirectReadMasks;
  std::map<llvm::AllocaInst *, std::vector<SlotAccess>> FrameStoresByAlloca;
  std::map<llvm::AllocaInst *, std::vector<SlotAccess>> FrameLoadsByAlloca;
  std::map<llvm::AllocaInst *, std::set<int64_t>> EscapedFrameOffsets;
  std::set<llvm::GlobalVariable *> ExitGlobals;
  std::map<const llvm::Instruction *,
           std::pair<llvm::AllocaInst *, SlotAccess>>
      FrameStoreByInst;
  std::map<const llvm::Instruction *,
           std::pair<llvm::AllocaInst *, SlotAccess>>
      FrameLoadByInst;
};

bool frameSlotEscaped(const FunctionIndex &index, llvm::AllocaInst *alloca,
                      int64_t offset, uint64_t size) {
  if (alloca == nullptr || size == 0) {
    return true;
  }
  // 只按精确逃逸偏移判断固定帧槽是否逃逸：同帧其他局部数组的动态索引
  // （未知偏移逃逸）不会否决固定常量偏移上的 callee-saved 保存槽豁免。
  auto escapedIt = index.EscapedFrameOffsets.find(alloca);
  if (escapedIt != index.EscapedFrameOffsets.end()) {
    for (int64_t escaped : escapedIt->second) {
      if (escaped >= offset &&
          static_cast<uint64_t>(escaped - offset) < size) {
        return true;
      }
    }
  }
  return false;
}

struct CellMasks {
  llvm::APInt Def;
  llvm::APInt Entry;
  llvm::APInt Use;

  bool operator==(const CellMasks &other) const {
    return Def == other.Def && Entry == other.Entry && Use == other.Use;
  }
  bool operator!=(const CellMasks &other) const { return !(*this == other); }
};

struct FunctionEffect {
  bool NoReturn = false;
  std::map<llvm::GlobalVariable *, CellMasks> Registers;

  bool operator==(const FunctionEffect &other) const {
    return NoReturn == other.NoReturn && Registers == other.Registers;
  }
  bool operator!=(const FunctionEffect &other) const {
    return !(*this == other);
  }
};

// 返回 width 位整数中"必定为 0"的位掩码（1 表示已知为 0）。
llvm::APInt knownZeroBits(const llvm::Value *value, unsigned width,
                          unsigned depth = 0) {
  if (width == 0) {
    return llvm::APInt();
  }
  if (value == nullptr) {
    return zeroMask(width);
  }
  if (auto *constant = llvm::dyn_cast<llvm::ConstantInt>(value)) {
    return ~normalizeMask(constant->getValue(), width);
  }
  if (depth >= 8) {
    return zeroMask(width);
  }
  if (integerWidth(value->getType()) != width) {
    return zeroMask(width);
  }
  if (auto *zext = llvm::dyn_cast<llvm::ZExtInst>(value)) {
    unsigned sourceWidth = integerWidth(zext->getSrcTy());
    if (sourceWidth == 0 || sourceWidth > width) {
      return zeroMask(width);
    }
    llvm::APInt result = zeroMask(width);
    if (width > sourceWidth) {
      result = allOnes(width).shl(sourceWidth);
    }
    llvm::APInt low =
        knownZeroBits(zext->getOperand(0), sourceWidth, depth + 1);
    return result | normalizeMask(low, width);
  }
  if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
    switch (binary->getOpcode()) {
    case llvm::Instruction::Shl:
    case llvm::Instruction::LShr: {
      auto *constant =
          llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
      if (constant == nullptr) {
        return zeroMask(width);
      }
      uint64_t limited = constant->getValue().getLimitedValue(
          static_cast<uint64_t>(width));
      if (limited >= width) {
        return allOnes(width);
      }
      unsigned shift = static_cast<unsigned>(limited);
      llvm::APInt inner =
          knownZeroBits(binary->getOperand(0), width, depth + 1);
      if (binary->getOpcode() == llvm::Instruction::Shl) {
        llvm::APInt low =
            shift == 0 ? zeroMask(width)
                       : llvm::APInt::getLowBitsSet(width, shift);
        return low | inner.shl(shift).zextOrTrunc(width);
      }
      llvm::APInt high =
          shift == 0 ? zeroMask(width)
                     : llvm::APInt::getHighBitsSet(width, shift);
      return high | inner.lshr(shift);
    }
    case llvm::Instruction::And: {
      auto *lhsConst =
          llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(0));
      auto *rhsConst =
          llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
      if (lhsConst != nullptr && rhsConst == nullptr) {
        return (~normalizeMask(lhsConst->getValue(), width)) |
               knownZeroBits(binary->getOperand(1), width, depth + 1);
      }
      if (rhsConst != nullptr && lhsConst == nullptr) {
        return (~normalizeMask(rhsConst->getValue(), width)) |
               knownZeroBits(binary->getOperand(0), width, depth + 1);
      }
      return zeroMask(width);
    }
    case llvm::Instruction::Or:
      return knownZeroBits(binary->getOperand(0), width, depth + 1) &
             knownZeroBits(binary->getOperand(1), width, depth + 1);
    default:
      return zeroMask(width);
    }
  }
  return zeroMask(width);
}

struct CallGraphOrder {
  std::vector<llvm::Function *> Functions;
  std::map<llvm::Function *, std::vector<llvm::Function *>> Callees;
  std::vector<std::vector<llvm::Function *>> Sccs;
};

// 构造确定性调用图 SCC 排序（callee 先于 caller）。SummarySolver 与
// exit-origin 不动点共用同一套排序，避免两处各自维护 Tarjan 逻辑。
CallGraphOrder buildCallGraphOrder(
    llvm::Module &module,
    const std::function<bool(llvm::Function &)> &includeFunction) {
  CallGraphOrder order;
  for (llvm::Function &function : module) {
    if (!function.isDeclaration() && includeFunction(function)) {
      order.Functions.push_back(&function);
    }
  }
  std::map<llvm::Function *, unsigned> moduleRank;
  for (unsigned i = 0; i < order.Functions.size(); ++i) {
    moduleRank[order.Functions[i]] = i;
  }
  for (llvm::Function *function : order.Functions) {
    auto &outEdges = order.Callees[function];
    for (llvm::Instruction &inst : llvm::instructions(*function)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr || parseNativeRegisterBoundary(*call).has_value()) {
        continue;
      }
      llvm::Function *target = call->getCalledFunction();
      if (target == nullptr || target->isDeclaration() ||
          target->isIntrinsic() || target->getName().starts_with("notdec.")) {
        continue;
      }
      if (moduleRank.find(target) == moduleRank.end()) {
        continue;
      }
      outEdges.push_back(target);
    }
    std::sort(outEdges.begin(), outEdges.end(),
              [&](llvm::Function *lhs, llvm::Function *rhs) {
                return moduleRank[lhs] < moduleRank[rhs];
              });
    outEdges.erase(std::unique(outEdges.begin(), outEdges.end()),
                   outEdges.end());
  }

  std::map<llvm::Function *, unsigned> index;
  std::map<llvm::Function *, unsigned> lowlink;
  std::vector<llvm::Function *> stack;
  std::set<llvm::Function *> onStack;
  unsigned nextIndex = 0;
  std::function<void(llvm::Function *)> visit =
      [&](llvm::Function *function) {
        index[function] = nextIndex;
        lowlink[function] = nextIndex;
        ++nextIndex;
        stack.push_back(function);
        onStack.insert(function);
        for (llvm::Function *callee : order.Callees[function]) {
          if (index.find(callee) == index.end()) {
            visit(callee);
            lowlink[function] =
                std::min(lowlink[function], lowlink[callee]);
          } else if (onStack.count(callee) != 0) {
            lowlink[function] =
                std::min(lowlink[function], index[callee]);
          }
        }
        if (lowlink[function] == index[function]) {
          std::vector<llvm::Function *> component;
          while (!stack.empty()) {
            llvm::Function *member = stack.back();
            stack.pop_back();
            onStack.erase(member);
            component.push_back(member);
            if (member == function) {
              break;
            }
          }
          order.Sccs.push_back(std::move(component));
        }
      };
  for (llvm::Function *function : order.Functions) {
    if (index.find(function) == index.end()) {
      visit(function);
    }
  }
  return order;
}

struct SummarySolver {
  llvm::Module &Module;
  const std::map<llvm::GlobalVariable *, RegisterUnit> &Units;
  const AbiFacts &Abi;
  const LocalSsaEffectSummaryOptions &Options;
  std::map<llvm::Function *, FunctionIndex> Indices;
  std::map<llvm::Function *, FunctionEffect> Effects;

  SummarySolver(llvm::Module &module,
                const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
                const AbiFacts &abi,
                const LocalSsaEffectSummaryOptions &options)
      : Module(module), Units(units), Abi(abi), Options(options) {}

  bool isIgnored(const RegisterUnit &unit) const {
    return Options.IgnoredRegisters.count(unit.Name) != 0;
  }

  bool isInternalCallee(llvm::Function *callee) const {
    if (callee == nullptr || callee->isDeclaration() || callee->isIntrinsic()) {
      return false;
    }
    if (callee->getName().starts_with("notdec.")) {
      return false;
    }
    return Effects.find(callee) != Effects.end();
  }

  bool isTargetFunction(llvm::Function &function) const {
    return Options.TargetFunctions == nullptr ||
           Options.TargetFunctions->count(&function) != 0;
  }

  std::string unitNameFor(llvm::GlobalVariable *global) const {
    auto it = Units.find(global);
    return it == Units.end() ? std::string() : it->second.Name;
  }

  unsigned registerWidth(llvm::GlobalVariable *global) const {
    return globalWidth(global, Units);
  }

  CellMasks cellFor(llvm::Function *callee, llvm::GlobalVariable *global,
                    unsigned width) const {
    CellMasks cell{zeroMask(width), allOnes(width), zeroMask(width)};
    auto fnIt = Effects.find(callee);
    if (fnIt == Effects.end()) {
      return cell;
    }
    auto regIt = fnIt->second.Registers.find(global);
    if (regIt == fnIt->second.Registers.end()) {
      return cell;
    }
    cell.Def = normalizeMask(regIt->second.Def, width);
    cell.Entry = normalizeMask(regIt->second.Entry, width);
    cell.Use = normalizeMask(regIt->second.Use, width);
    return cell;
  }

  FunctionIndex &indexFor(llvm::Function &function);
  void buildIndices();
  void solve();
  void solveFunction(llvm::Function &function, FunctionEffect &out);
  llvm::APInt computeUseMask(const FunctionIndex &index,
                             llvm::GlobalVariable *global, unsigned width);
};

llvm::CallBase *
resolveBoundaryOwner(const FunctionIndex &index, llvm::CallBase &node,
                     const NativeRegisterBoundaryInfo &info,
                     const std::map<uint64_t, std::vector<llvm::CallBase *>> &callsById,
                     const llvm::DominatorTree &domTree) {
  auto isRealCall = [](llvm::CallBase *call) {
    if (call == nullptr || isNotDecRegisterHelperCall(*call) ||
        parseNativeRegisterPartialRead(*call).has_value() ||
        parseNativeRegisterPartialWrite(*call).has_value()) {
      return false;
    }
    llvm::Function *callee = call->getCalledFunction();
    return callee == nullptr || !callee->isIntrinsic();
  };
  auto idIt = info.CallsiteId == 0 ? callsById.end()
                                   : callsById.find(info.CallsiteId);
  if (idIt != callsById.end() && !idIt->second.empty()) {
    llvm::CallBase *sameBlockUnique = nullptr;
    unsigned sameBlockCount = 0;
    const llvm::BasicBlock *nodeBlock =
        llvm::dyn_cast<llvm::Instruction>(&node)->getParent();
    for (llvm::CallBase *candidate : idIt->second) {
      if (candidate == &node || !isRealCall(candidate)) {
        continue;
      }
      if (candidate->getParent() == nodeBlock) {
        sameBlockUnique = candidate;
        ++sameBlockCount;
      }
    }
    if (sameBlockCount == 1) {
      return sameBlockUnique;
    }
    if (sameBlockCount > 1) {
      for (llvm::CallBase *candidate : idIt->second) {
        if (candidate != &node && isRealCall(candidate) &&
            domTree.dominates(candidate, &node)) {
          return candidate;
        }
      }
    }
    if (nodeBlock != nullptr) {
      llvm::DomTreeNode *dtNode =
          domTree.getNode(const_cast<llvm::BasicBlock *>(nodeBlock));
      while (dtNode != nullptr) {
        llvm::BasicBlock *block = dtNode->getBlock();
        if (block != nodeBlock) {
          for (llvm::CallBase *candidate : idIt->second) {
            if (candidate != &node && isRealCall(candidate) &&
                candidate->getParent() == block &&
                domTree.dominates(candidate, &node)) {
              return candidate;
            }
          }
        }
        dtNode = dtNode->getIDom();
      }
    }
  }

  // Legacy / handwritten boundary IR without a callsite id: fall back to the
  // nearest non-boundary call in the same block.
  bool forward = info.Kind == NativeRegisterBoundaryKind::CallIn;
  llvm::Instruction *cursor = forward ? node.getNextNode()
                                      : node.getPrevNode();
  unsigned budget = 4096;
  while (cursor != nullptr && budget-- != 0) {
    if (auto *candidate = llvm::dyn_cast<llvm::CallBase>(cursor)) {
      if (!isRealCall(candidate)) {
        cursor = forward ? candidate->getNextNode()
                         : candidate->getPrevNode();
        continue;
      }
      llvm::Function *callee = candidate->getCalledFunction();
      if (callee != nullptr && callee->getName().starts_with("notdec.")) {
        cursor = forward ? candidate->getNextNode()
                         : candidate->getPrevNode();
        continue;
      }
      return candidate;
    }
    cursor = forward ? cursor->getNextNode() : cursor->getPrevNode();
  }
  return nullptr;
}

FunctionIndex &SummarySolver::indexFor(llvm::Function &function) {
  auto found = Indices.find(&function);
  if (found != Indices.end()) {
    return found->second;
  }

  FunctionIndex index;
  index.Function = &function;
  std::vector<std::pair<llvm::CallInst *, NativeRegisterBoundaryInfo>>
      boundaryNodes;
  std::map<uint64_t, std::vector<llvm::CallBase *>> callsById;
  llvm::DominatorTree domTree(function);
  auto addDirectRead = [&](llvm::GlobalVariable *global, unsigned width,
                           const llvm::APInt &bits) {
    if (global == nullptr || width == 0) {
      return;
    }
    llvm::APInt &mask = index.DirectReadMasks[global];
    if (mask.getBitWidth() == 0) {
      mask = zeroMask(width);
    }
    mask |= normalizeMask(bits, width);
  };
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *ret = llvm::dyn_cast<llvm::ReturnInst>(&inst)) {
      index.Returns.push_back(ret);
      continue;
    }
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
      if (!llvm::isInstructionTriviallyDead(load)) {
        auto *global = llvm::dyn_cast_or_null<llvm::GlobalVariable>(
            load->getPointerOperand()->stripPointerCasts());
        if (global != nullptr) {
          unsigned width = registerWidth(global);
          addDirectRead(global, width, allOnes(width));
        }
      }
    }
    auto *callBase = llvm::dyn_cast<llvm::CallBase>(&inst);
    if (callBase == nullptr) {
      continue;
    }
    if (auto info = parseNativeRegisterBoundary(*callBase)) {
      auto *call = llvm::dyn_cast<llvm::CallInst>(callBase);
      if (call == nullptr) {
        continue;
      }
      boundaryNodes.emplace_back(call, *info);
      if (info->Kind == NativeRegisterBoundaryKind::Entry) {
        index.Entries[info->Global].push_back(EntryNode{call, *info});
      } else if (info->Kind == NativeRegisterBoundaryKind::Exit) {
        llvm::ReturnInst *ret = nullptr;
        if (llvm::BasicBlock *block = call->getParent()) {
          ret = llvm::dyn_cast<llvm::ReturnInst>(block->getTerminator());
        }
        index.Exits[std::make_pair(ret, info->Global)].push_back(
            ExitNode{call, *info});
        if (ret != nullptr) {
          index.ExitGlobals.insert(info->Global);
        }
      }
      continue;
    }
    if (auto partial = parseNativeRegisterPartialRead(*callBase)) {
      if (!llvm::isInstructionTriviallyDead(callBase)) {
        unsigned width = registerWidth(partial->Global);
        addDirectRead(partial->Global, width,
                      rangeMask(width, partial->BitOffset,
                                partial->ReadWidth));
      }
    }
    uint64_t id = getNativeRegisterCallsiteId(*callBase);
    if (id != 0 && !isNotDecRegisterHelperCall(*callBase) &&
        !parseNativeRegisterPartialRead(*callBase) &&
        !parseNativeRegisterPartialWrite(*callBase) &&
        (callBase->getCalledFunction() == nullptr ||
         !callBase->getCalledFunction()->isIntrinsic())) {
      callsById[id].push_back(callBase);
    }
  }

  for (auto &[call, info] : boundaryNodes) {
    if (info.Kind == NativeRegisterBoundaryKind::CallIn) {
      index.CallInOwner[call] =
          resolveBoundaryOwner(index, *call, info, callsById, domTree);
    } else if (info.Kind == NativeRegisterBoundaryKind::CallOut) {
      index.CallOutOwner[call] =
          resolveBoundaryOwner(index, *call, info, callsById, domTree);
    }
  }

  std::vector<llvm::AllocaInst *> frameAllocas;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&inst);
    if (alloca != nullptr &&
        isNativeStackAlloca(*alloca, /*includeAligned=*/false,
                            /*includeShadow=*/false)) {
      frameAllocas.push_back(alloca);
    }
  }

  llvm::GlobalVariable *stackPointerGlobal = nullptr;
  if (const RegisterUnit *unit = unitByName(Units, Abi.StackPointer)) {
    stackPointerGlobal = unit->Global;
  }
  if (stackPointerGlobal == nullptr && !Abi.StackPointer.empty()) {
    stackPointerGlobal =
        findNativeStackPointerGlobal(Module, Abi.StackPointer);
  }
  NativeStackAddressAnalysis addresses(function, stackPointerGlobal,
                                       Abi.StackPointer);
  const llvm::DataLayout &layout = Module.getDataLayout();
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
      auto address = addresses.addressForPointer(load->getPointerOperand());
      if (!address || address->Kind != NativeStackAddressKind::NativeFrame ||
          address->Base == nullptr) {
        continue;
      }
      auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(address->Base);
      if (alloca == nullptr ||
          !isNativeStackAlloca(*alloca, /*includeAligned=*/false,
                               /*includeShadow=*/false)) {
        continue;
      }
      uint64_t size = storeSizeBytes(layout, load->getType());
      if (size == 0) {
        continue;
      }
      SlotAccess access{load, address->Offset, size};
      index.FrameLoadsByAlloca[alloca].push_back(access);
      index.FrameLoadByInst.emplace(load, std::make_pair(alloca, access));
      continue;
    }
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      auto address = addresses.addressForPointer(store->getPointerOperand());
      if (!address || address->Kind != NativeStackAddressKind::NativeFrame ||
          address->Base == nullptr) {
        continue;
      }
      auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(address->Base);
      if (alloca == nullptr ||
          !isNativeStackAlloca(*alloca, /*includeAligned=*/false,
                               /*includeShadow=*/false)) {
        continue;
      }
      uint64_t size =
          storeSizeBytes(layout, store->getValueOperand()->getType());
      if (size == 0) {
        continue;
      }
      SlotAccess access{store, address->Offset, size};
      index.FrameStoresByAlloca[alloca].push_back(access);
      index.FrameStoreByInst.emplace(store, std::make_pair(alloca, access));
    }
  }

  auto recordEscape = [&](llvm::AllocaInst *alloca, llvm::Value *escaped) {
    std::optional<NativeStackAddress> address;
    if (escaped != nullptr) {
      if (escaped->getType()->isPointerTy()) {
        address = addresses.addressForPointer(escaped);
      }
      if (!address && escaped->getType()->isIntegerTy()) {
        address = addresses.addressForIntegerValue(escaped);
      }
      if (!address) {
        address = addresses.addressForIntegerValue(escaped);
      }
      if (!address) {
        address = addresses.addressForPointer(escaped);
      }
    }
    if (address && address->Kind == NativeStackAddressKind::NativeFrame &&
        address->Base == alloca) {
      index.EscapedFrameOffsets[alloca].insert(address->Offset);
    }
  };

  for (llvm::AllocaInst *alloca : frameAllocas) {
    llvm::SmallVector<llvm::Value *, 16> worklist;
    llvm::SmallPtrSet<llvm::Value *, 32> seen;
    worklist.push_back(alloca);
    while (!worklist.empty()) {
      llvm::Value *value = worklist.pop_back_val();
      if (!seen.insert(value).second) {
        continue;
      }
      for (llvm::User *user : value->users()) {
        if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(user)) {
          worklist.push_back(gep);
          continue;
        }
        if (auto *cast = llvm::dyn_cast<llvm::CastInst>(user)) {
          if (cast->getOpcode() == llvm::Instruction::BitCast ||
              cast->getOpcode() == llvm::Instruction::AddrSpaceCast ||
              cast->getOpcode() == llvm::Instruction::PtrToInt ||
              cast->getOpcode() == llvm::Instruction::IntToPtr) {
            worklist.push_back(cast);
            continue;
          }
          recordEscape(alloca, cast);
          continue;
        }
        if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(user)) {
          if ((binary->getOpcode() == llvm::Instruction::Add ||
               binary->getOpcode() == llvm::Instruction::Sub) &&
              (llvm::isa<llvm::ConstantInt>(binary->getOperand(0)) ||
               llvm::isa<llvm::ConstantInt>(binary->getOperand(1)))) {
            worklist.push_back(binary);
            continue;
          }
          recordEscape(alloca, binary);
          continue;
        }
        if (auto *load = llvm::dyn_cast<llvm::LoadInst>(user)) {
          if (load->getPointerOperand() != value) {
            recordEscape(alloca, value);
          }
          continue;
        }
        if (auto *store = llvm::dyn_cast<llvm::StoreInst>(user)) {
          if (store->getPointerOperand() == value) {
            continue;
          }
          recordEscape(alloca, value);
          continue;
        }
        if (auto *call = llvm::dyn_cast<llvm::CallBase>(user)) {
          if (auto info = parseNativeRegisterBoundary(*call)) {
            if (info->Kind == NativeRegisterBoundaryKind::CallOut) {
              // 调用前透传值，不逃逸到 callee。
              continue;
            }
            if (info->Kind == NativeRegisterBoundaryKind::CallIn) {
              std::string unitName = unitNameFor(info->Global);
              // 纯 callee-saved 寄存器（Unaffected 且不是 ABI 输入）的
              // call_in 只把帧指针/保存槽地址交给内部 callee 自己的
              // callee-saved 保存槽语义，不应把该帧槽判成逃逸。
              if (!unitName.empty() &&
                  Abi.Unaffected.count(unitName) != 0 &&
                  Abi.Inputs.count(unitName) == 0) {
                continue;
              }
              recordEscape(alloca, value);
              continue;
            }
            recordEscape(alloca, value);
            continue;
          }
          llvm::Function *callee = call->getCalledFunction();
          if (isNotDecRegisterHelperCall(*call)) {
            continue;
          }
          if (callee != nullptr &&
              (callee->getName().starts_with("llvm.lifetime.start") ||
               callee->getName().starts_with("llvm.lifetime.end") ||
               callee->getName().starts_with("llvm.dbg."))) {
            continue;
          }
          recordEscape(alloca, value);
          continue;
        }
        if (auto *inst = llvm::dyn_cast<llvm::Instruction>(user)) {
          recordEscape(alloca, inst);
        } else {
          recordEscape(alloca, value);
        }
      }
    }
  }

  return Indices.emplace(&function, std::move(index)).first->second;
}

struct EvalResult {
  llvm::APInt Def;
  llvm::APInt Entry;
};

struct ReverseEvaluator {
  using Key = std::pair<llvm::Value *, uint64_t>;
  struct KeyLess {
    bool operator()(const Key &lhs, const Key &rhs) const {
      if (lhs.first != rhs.first) {
        return std::less<llvm::Value *>()(lhs.first, rhs.first);
      }
      return lhs.second < rhs.second;
    }
  };

  SummarySolver &Solver;
  const FunctionIndex &Index;
  llvm::GlobalVariable *TargetGlobal = nullptr;
  std::map<Key, EvalResult, KeyLess> State;
  std::map<Key, std::vector<Key>, KeyLess> Dependents;
  std::set<Key, KeyLess> Discovered;
  std::set<Key, KeyLess> InWorklist;
  std::deque<Key> Worklist;
  bool Overflowed = false;

  static constexpr uint64_t MaxBitOffset = 1024;

  ReverseEvaluator(SummarySolver &solver, const FunctionIndex &index,
                   llvm::GlobalVariable *global)
      : Solver(solver), Index(index), TargetGlobal(global) {}

  EvalResult zeroResult(unsigned width) const {
    return EvalResult{zeroMask(width), zeroMask(width)};
  }

  EvalResult defResult(unsigned width) const {
    return EvalResult{allOnes(width), zeroMask(width)};
  }

  EvalResult entryResult(unsigned width) const {
    return EvalResult{zeroMask(width), allOnes(width)};
  }

  EvalResult stateFor(llvm::Value *value, uint64_t offset) const {
    unsigned width = valueWidth(value);
    if (width == 0) {
      return zeroResult(0);
    }
    auto it = State.find(Key{value, offset});
    if (it == State.end()) {
      return zeroResult(width);
    }
    const EvalResult &result = it->second;
    if (result.Def.getBitWidth() != width ||
        result.Entry.getBitWidth() != width) {
      return EvalResult{normalizeMask(result.Def, width),
                        normalizeMask(result.Entry, width)};
    }
    return result;
  }

  EvalResult evalWithMask(llvm::Value *value, uint64_t offset,
                          const llvm::APInt &mask) {
    EvalResult full = evalFull(value, offset);
    if (Overflowed) {
      unsigned width = valueWidth(value);
      return EvalResult{allOnes(width), allOnes(width)};
    }
    unsigned width = mask.getBitWidth();
    if (full.Def.getBitWidth() != width || full.Entry.getBitWidth() != width) {
      if (width == 0) {
        return zeroResult(0);
      }
      return EvalResult{normalizeMask(full.Def, width) & mask,
                        normalizeMask(full.Entry, width) & mask};
    }
    return EvalResult{full.Def & mask, full.Entry & mask};
  }

  bool isInternal(llvm::Function *callee) const {
    return Solver.isInternalCallee(callee);
  }

  llvm::APInt localThroughMask(llvm::GlobalVariable *global, uint64_t bitOffset,
                               unsigned width) const {
    unsigned sourceWidth = Solver.registerWidth(global);
    if (sourceWidth == 0 || width == 0) {
      return zeroMask(width);
    }
    return allOnes(width);
  }

  template <typename EvalChild>
  void accumulateCallOut(llvm::CallBase &call,
                         const NativeRegisterBoundaryInfo &info,
                         unsigned width, llvm::APInt &def,
                         llvm::APInt &entry, EvalChild &&evalChild) {
    llvm::CallBase *owner = nullptr;
    auto ownerIt = Index.CallOutOwner.find(&call);
    if (ownerIt != Index.CallOutOwner.end()) {
      owner = ownerIt->second;
    }
    llvm::Function *callee = owner == nullptr ? nullptr
                                              : owner->getCalledFunction();
    if (isInternal(callee)) {
      unsigned globalWidthBits = Solver.registerWidth(info.Global);
      CellMasks calleeCell =
          Solver.cellFor(callee, info.Global, globalWidthBits);
      llvm::APInt localDef = extractSegment(calleeCell.Def, info.BitOffset,
                                            width, globalWidthBits);
      llvm::APInt localEntry = extractSegment(calleeCell.Entry, info.BitOffset,
                                              width, globalWidthBits);
      llvm::APInt localThrough =
          normalizeMask((~localDef) | localEntry, width);
      def |= width == 0 ? zeroMask(0) : localDef;
      if (maskNonZero(localThrough)) {
        llvm::Value *pre = call.getArgOperand(2);
        EvalResult preResult = evalChild(pre, info.BitOffset);
        def |= normalizeMask(preResult.Def, width) & localThrough;
        entry |= normalizeMask(preResult.Entry, width) & localThrough;
      }
      return;
    }

    unsigned globalWidthBits = Solver.registerWidth(info.Global);
    std::string unitName = Solver.unitNameFor(info.Global);
    llvm::APInt localUnaffected = zeroMask(width);
    if (!unitName.empty() && globalWidthBits != 0 &&
        Solver.Abi.Unaffected.count(unitName) != 0) {
      llvm::APInt unaffected = allOnes(globalWidthBits);
      auto unaffectedIt = Solver.Abi.UnaffectedMasks.find(unitName);
      if (unaffectedIt != Solver.Abi.UnaffectedMasks.end() &&
          unaffectedIt->second.getBitWidth() != 0) {
        unaffected = normalizeMask(unaffectedIt->second, globalWidthBits);
      }
      localUnaffected =
          extractSegment(unaffected, info.BitOffset, width, globalWidthBits);
    }
    llvm::APInt localHintPreserved = zeroMask(width);
    if (owner != nullptr && globalWidthBits != 0) {
      llvm::APInt preserved = resolveCallsitePreservedMask(
          owner, info.Global, globalWidthBits, Solver.Units, Solver.Abi,
          Solver.Options.CallsiteHints, Solver.Options.FunctionPreserves,
          Solver.Module, Solver.Options.Prototypes,
          &Solver.Options.PinnedSignatures);
      localHintPreserved =
          extractSegment(preserved, info.BitOffset, width, globalWidthBits);
    }
    llvm::APInt effectiveThrough = localUnaffected | localHintPreserved;
    def |= normalizeMask((~effectiveThrough), width);
    if (maskNonZero(effectiveThrough)) {
      llvm::Value *pre = call.getArgOperand(2);
      EvalResult preResult = evalChild(pre, info.BitOffset);
      def |= normalizeMask(preResult.Def, width) & effectiveThrough;
      entry |= normalizeMask(preResult.Entry, width) & effectiveThrough;
    }
  }

  EvalResult evaluateNode(llvm::Value *value, uint64_t offset,
                          llvm::SmallVectorImpl<Key> *children) {
    unsigned width = valueWidth(value);
    if (width == 0) {
      return zeroResult(0);
    }
    auto childState = [&](llvm::Value *child, uint64_t childOffset) {
      unsigned childWidth = valueWidth(child);
      if (childWidth == 0) {
        return zeroResult(0);
      }
      if (childOffset > MaxBitOffset) {
        return defResult(childWidth);
      }
      if (children != nullptr) {
        children->emplace_back(Key{child, childOffset});
      }
      return stateFor(child, childOffset);
    };
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(value)) {
      if (auto info = parseNativeRegisterBoundary(*call)) {
        if (info->Kind == NativeRegisterBoundaryKind::Entry) {
          if (info->Global == TargetGlobal && info->BitOffset == offset) {
            return entryResult(width);
          }
          return defResult(width);
        }
        if (info->Kind == NativeRegisterBoundaryKind::CallOut) {
          if (info->Global != TargetGlobal || info->BitOffset != offset) {
            return defResult(width);
          }
          llvm::APInt def = zeroMask(width);
          llvm::APInt entry = zeroMask(width);
          accumulateCallOut(*call, *info, width, def, entry, childState);
          return EvalResult{def, entry};
        }
      }
    }
    if (llvm::isa<llvm::PHINode>(value)) {
      auto *phi = llvm::cast<llvm::PHINode>(value);
      llvm::APInt def = zeroMask(width);
      llvm::APInt entry = zeroMask(width);
      for (llvm::Value *incoming : phi->incoming_values()) {
        EvalResult result = childState(incoming, offset);
        def |= normalizeMask(result.Def, width);
        entry |= normalizeMask(result.Entry, width);
      }
      return EvalResult{def, entry};
    }
    if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
      EvalResult trueResult = childState(select->getTrueValue(), offset);
      EvalResult falseResult = childState(select->getFalseValue(), offset);
      return EvalResult{
          normalizeMask(trueResult.Def, width) |
              normalizeMask(falseResult.Def, width),
          normalizeMask(trueResult.Entry, width) |
              normalizeMask(falseResult.Entry, width)};
    }
    if (auto *zext = llvm::dyn_cast<llvm::ZExtInst>(value)) {
      unsigned sourceWidth = valueWidth(zext->getOperand(0));
      if (sourceWidth == 0) {
        return defResult(width);
      }
      EvalResult source = childState(zext->getOperand(0), offset);
      llvm::APInt def = normalizeMask(source.Def, width);
      llvm::APInt entry = normalizeMask(source.Entry, width);
      if (width > sourceWidth) {
        llvm::APInt highMask = allOnes(width).shl(sourceWidth);
        def |= highMask;
        entry &= ~highMask;
      }
      return EvalResult{def, entry};
    }
    if (auto *trunc = llvm::dyn_cast<llvm::TruncInst>(value)) {
      unsigned sourceWidth = valueWidth(trunc->getOperand(0));
      if (sourceWidth == 0) {
        return defResult(width);
      }
      EvalResult source = childState(trunc->getOperand(0), offset);
      return EvalResult{normalizeMask(source.Def, width),
                        normalizeMask(source.Entry, width)};
    }
    if (auto *bitcast = llvm::dyn_cast<llvm::BitCastInst>(value)) {
      unsigned sourceWidth = valueWidth(bitcast->getOperand(0));
      if (sourceWidth == width && sourceWidth != 0) {
        EvalResult source = childState(bitcast->getOperand(0), offset);
        return EvalResult{normalizeMask(source.Def, width),
                          normalizeMask(source.Entry, width)};
      }
      return defResult(width);
    }
    if (auto *freeze = llvm::dyn_cast<llvm::FreezeInst>(value)) {
      EvalResult source = childState(freeze->getOperand(0), offset);
      return EvalResult{normalizeMask(source.Def, width),
                        normalizeMask(source.Entry, width)};
    }
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
      llvm::Instruction::BinaryOps opcode = binary->getOpcode();
      if (opcode == llvm::Instruction::And ||
          opcode == llvm::Instruction::Or) {
        llvm::Value *operand = nullptr;
        llvm::ConstantInt *constant = nullptr;
        auto *lhsConst =
            llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(0));
        auto *rhsConst =
            llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
        if (lhsConst != nullptr && rhsConst == nullptr) {
          constant = lhsConst;
          operand = binary->getOperand(1);
        } else if (rhsConst != nullptr && lhsConst == nullptr) {
          constant = rhsConst;
          operand = binary->getOperand(0);
        }
        if (constant != nullptr && operand != nullptr &&
            valueWidth(operand) == width) {
          llvm::APInt c = normalizeMask(constant->getValue(), width);
          EvalResult source = childState(operand, offset);
          if (opcode == llvm::Instruction::And) {
            llvm::APInt def = (~c) | (normalizeMask(source.Def, width) & c);
            llvm::APInt entry = normalizeMask(source.Entry, width) & c;
            return EvalResult{def, entry};
          }
          llvm::APInt def = c | (normalizeMask(source.Def, width) & (~c));
          llvm::APInt entry =
              normalizeMask(source.Entry, width) & (~c);
          return EvalResult{def, entry};
        }
        if (opcode == llvm::Instruction::Or && lhsConst == nullptr &&
            rhsConst == nullptr) {
          llvm::Value *lhs = binary->getOperand(0);
          llvm::Value *rhs = binary->getOperand(1);
          if (valueWidth(lhs) == width && valueWidth(rhs) == width) {
            llvm::APInt lhsZero = knownZeroBits(lhs, width);
            llvm::APInt rhsZero = knownZeroBits(rhs, width);
            if ((lhsZero | rhsZero).isAllOnes()) {
              llvm::APInt lhsActive = ~lhsZero;
              llvm::APInt rhsActive = ~rhsZero;
              llvm::APInt bothZero = lhsZero & rhsZero;
              EvalResult lhsRes = childState(lhs, offset);
              EvalResult rhsRes = childState(rhs, offset);
              llvm::APInt def =
                  (normalizeMask(lhsRes.Def, width) & lhsActive) |
                  (normalizeMask(rhsRes.Def, width) & rhsActive) | bothZero;
              llvm::APInt entry =
                  (normalizeMask(lhsRes.Entry, width) & lhsActive) |
                  (normalizeMask(rhsRes.Entry, width) & rhsActive);
              return EvalResult{def, entry};
            }
          }
        }
        return defResult(width);
      }
      if (opcode == llvm::Instruction::Shl ||
          opcode == llvm::Instruction::LShr) {
        auto *constant =
            llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
        llvm::Value *operand = binary->getOperand(0);
        if (constant == nullptr || valueWidth(operand) != width) {
          return defResult(width);
        }
        uint64_t limited =
            constant->getValue().getLimitedValue(static_cast<uint64_t>(width));
        if (limited >= width) {
          return defResult(width);
        }
        unsigned shift = static_cast<unsigned>(limited);
        if (shift == 0) {
          return childState(operand, offset);
        }
        if (opcode == llvm::Instruction::Shl) {
          EvalResult source =
              childState(operand, offset + static_cast<uint64_t>(shift));
          llvm::APInt def = llvm::APInt::getLowBitsSet(width, shift);
          llvm::APInt entry = zeroMask(width);
          llvm::APInt highMask = allOnes(width).shl(shift);
          def |= (normalizeMask(source.Def, width).shl(shift)) & highMask;
          entry |= (normalizeMask(source.Entry, width).shl(shift)) & highMask;
          return EvalResult{def, entry};
        }
        if (offset < static_cast<uint64_t>(shift)) {
          return defResult(width);
        }
        uint64_t nextOffset =
            offset - static_cast<uint64_t>(shift);
        EvalResult source = childState(operand, nextOffset);
        llvm::APInt highZero =
            shift == 0 ? zeroMask(width)
                       : allOnes(width).shl(width - shift);
        llvm::APInt def = highZero |
                          normalizeMask(source.Def, width).lshr(shift);
        llvm::APInt entry =
            normalizeMask(source.Entry, width).lshr(shift);
        return EvalResult{def, entry};
      }
      return defResult(width);
    }
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(value)) {
      std::string unitName = Solver.unitNameFor(TargetGlobal);
      if (!unitName.empty() &&
          Solver.Abi.Unaffected.count(unitName) != 0) {
        auto frameIt = Index.FrameLoadByInst.find(load);
        if (frameIt != Index.FrameLoadByInst.end()) {
          llvm::AllocaInst *alloca = frameIt->second.first;
          const SlotAccess &loadAccess = frameIt->second.second;
          if (!frameSlotEscaped(Index, alloca, loadAccess.Offset,
                                loadAccess.Size)) {
            auto storesIt = Index.FrameStoresByAlloca.find(alloca);
            if (storesIt == Index.FrameStoresByAlloca.end()) {
              return defResult(width);
            }
            llvm::APInt def = zeroMask(width);
            llvm::APInt entry = zeroMask(width);
            bool foundStore = false;
            bool allSameShape = true;
            for (const SlotAccess &access : storesIt->second) {
              if (!nativeByteRangesOverlap(
                      access.Offset, access.Size, loadAccess.Offset,
                      loadAccess.Size)) {
                continue;
              }
              auto *store = llvm::dyn_cast<llvm::StoreInst>(access.Inst);
              if (store == nullptr ||
                  access.Offset != loadAccess.Offset ||
                  access.Size != loadAccess.Size) {
                allSameShape = false;
                break;
              }
              foundStore = true;
              EvalResult stored =
                  childState(store->getValueOperand(), offset);
              def |= normalizeMask(stored.Def, width);
              entry |= normalizeMask(stored.Entry, width);
            }
            if (foundStore && allSameShape) {
              return EvalResult{def, entry};
            }
          }
        }
      }
      return defResult(width);
    }
    return defResult(width);
  }

  void discover(Key root) {
    if (Discovered.count(root) != 0) {
      return;
    }
    std::vector<Key> stack;
    stack.push_back(root);
    while (!stack.empty()) {
      Key key = stack.back();
      stack.pop_back();
      if (!Discovered.insert(key).second) {
        continue;
      }
      unsigned width = valueWidth(key.first);
      State.emplace(key, zeroResult(width));
      InWorklist.insert(key);
      Worklist.push_back(key);
      llvm::SmallVector<Key, 8> children;
      evaluateNode(key.first, key.second, &children);
      if (children.size() > 1) {
        std::sort(children.begin(), children.end(), KeyLess());
        children.erase(std::unique(children.begin(), children.end()),
                       children.end());
      }
      for (const Key &child : children) {
        Dependents[child].push_back(key);
        if (Discovered.count(child) == 0) {
          stack.push_back(child);
        }
      }
    }
  }

  void runWorklist() {
    constexpr size_t kMaxReverseSteps = 262144;
    if (Overflowed) {
      return;
    }
    size_t steps = 0;
    while (!Worklist.empty()) {
      if (++steps > kMaxReverseSteps) {
        Overflowed = true;
        Worklist.clear();
        return;
      }
      Key key = Worklist.front();
      Worklist.pop_front();
      InWorklist.erase(key);
      unsigned width = valueWidth(key.first);
      auto stateIt = State.find(key);
      if (stateIt == State.end()) {
        continue;
      }
      EvalResult next = evaluateNode(key.first, key.second, nullptr);
      llvm::APInt newDef =
          normalizeMask(stateIt->second.Def | next.Def, width);
      llvm::APInt newEntry =
          normalizeMask(stateIt->second.Entry | next.Entry, width);
      if (newDef == stateIt->second.Def &&
          newEntry == stateIt->second.Entry) {
        continue;
      }
      stateIt->second.Def = std::move(newDef);
      stateIt->second.Entry = std::move(newEntry);
      auto depsIt = Dependents.find(key);
      if (depsIt == Dependents.end()) {
        continue;
      }
      for (const Key &parent : depsIt->second) {
        if (InWorklist.insert(parent).second) {
          Worklist.push_back(parent);
        }
      }
    }
  }

  EvalResult evalFull(llvm::Value *value, uint64_t offset) {
    unsigned width = valueWidth(value);
    if (width == 0) {
      return zeroResult(0);
    }
    Key key{value, offset};
    if (Discovered.count(key) == 0) {
      discover(key);
    }
    runWorklist();
    if (Overflowed) {
      return EvalResult{allOnes(width), allOnes(width)};
    }
    auto it = State.find(key);
    if (it == State.end()) {
      return zeroResult(width);
    }
    if (it->second.Def.getBitWidth() != width ||
        it->second.Entry.getBitWidth() != width) {
      return EvalResult{normalizeMask(it->second.Def, width),
                        normalizeMask(it->second.Entry, width)};
    }
    return it->second;
  }
};

struct ForwardState {
  SummarySolver &Solver;
  const FunctionIndex &Index;
  llvm::GlobalVariable *EntryGlobal = nullptr;
  const EntryNode &Entry;
  unsigned GlobalWidth = 0;
  llvm::APInt &UseMask;
  std::map<std::pair<llvm::Value *, int64_t>, llvm::APInt> Seen;
  struct WorkItem {
    llvm::Value *Value = nullptr;
    int64_t Offset = 0;
    llvm::APInt Mask;
  };
  std::vector<WorkItem> Worklist;

  ForwardState(SummarySolver &solver, const FunctionIndex &index,
               llvm::GlobalVariable *global, const EntryNode &entry,
               unsigned width, llvm::APInt &useMask)
      : Solver(solver), Index(index), EntryGlobal(global), Entry(entry),
        GlobalWidth(width), UseMask(useMask) {}

  void recordUse(const llvm::APInt &mask, int64_t offset) {
    if (!maskNonZero(mask)) {
      return;
    }
    int64_t shift = static_cast<int64_t>(Entry.Info.BitOffset) + offset;
    for (unsigned bit = 0; bit < mask.getBitWidth(); ++bit) {
      if (!mask[bit]) {
        continue;
      }
      int64_t globalBit = static_cast<int64_t>(bit) + shift;
      if (globalBit >= 0 &&
          globalBit < static_cast<int64_t>(GlobalWidth)) {
        UseMask.setBit(static_cast<unsigned>(globalBit));
      }
    }
  }

  void push(llvm::Value *value, int64_t offset, llvm::APInt mask) {
    unsigned width = valueWidth(value);
    if (width == 0 || !maskNonZero(mask)) {
      return;
    }
    mask = normalizeMask(mask, width);
    if (mask.isZero()) {
      return;
    }
    auto key = std::make_pair(value, offset);
    auto it = Seen.find(key);
    llvm::APInt old = it == Seen.end() ? zeroMask(width) : it->second;
    llvm::APInt delta = mask & (~old);
    if (delta.isZero()) {
      return;
    }
    if (it == Seen.end()) {
      Seen.emplace(key, delta);
    } else {
      it->second |= delta;
    }
    Worklist.push_back(WorkItem{value, offset, delta});
  }

  bool valueOnlyRestoresToGlobal(
      llvm::Value *root, llvm::SmallPtrSetImpl<llvm::Value *> &seen,
      llvm::SmallPtrSetImpl<const llvm::LoadInst *> &visitedLoads) {
    llvm::SmallVector<llvm::Value *, 16> worklist;
    worklist.push_back(root);
    while (!worklist.empty()) {
      llvm::Value *current = worklist.pop_back_val();
      if (!seen.insert(current).second) {
        continue;
      }
      for (llvm::User *user : current->users()) {
        if (auto *call = llvm::dyn_cast<llvm::CallBase>(user)) {
          if (auto info = parseNativeRegisterBoundary(*call)) {
            if (info->Value == current && info->Global == EntryGlobal) {
              if (info->Kind == NativeRegisterBoundaryKind::Exit) {
                continue;
              }
              if (info->Kind == NativeRegisterBoundaryKind::CallOut) {
                // 尾调用前的 epilogue reload 会同时喂给 call_in 和
                // call_out；继续跟着 call_out 结果走，确认它只流向 exit。
                worklist.push_back(call);
                continue;
              }
              if (info->Kind == NativeRegisterBoundaryKind::CallIn) {
                llvm::CallBase *owner = nullptr;
                auto ownerIt = Index.CallInOwner.find(call);
                if (ownerIt != Index.CallInOwner.end()) {
                  owner = ownerIt->second;
                }
                llvm::Function *callee =
                    owner == nullptr ? nullptr : owner->getCalledFunction();
                if (Solver.isInternalCallee(callee) &&
                    !isNativeVarArgFunction(*callee)) {
                  unsigned callWidth = Solver.registerWidth(info->Global);
                  CellMasks calleeCell =
                      Solver.cellFor(callee, info->Global, callWidth);
                  llvm::APInt used =
                      extractSegment(calleeCell.Use, info->BitOffset,
                                     info->BitWidth, callWidth);
                  if (!maskNonZero(used)) {
                    continue;
                  }
                }
              }
            }
          }
          return false;
        }
        if (auto *phi = llvm::dyn_cast<llvm::PHINode>(user)) {
          worklist.push_back(phi);
          continue;
        }
        if (auto *cast = llvm::dyn_cast<llvm::CastInst>(user)) {
          worklist.push_back(cast);
          continue;
        }
        if (auto *freeze = llvm::dyn_cast<llvm::FreezeInst>(user)) {
          worklist.push_back(freeze);
          continue;
        }
        if (auto *select = llvm::dyn_cast<llvm::SelectInst>(user)) {
          if (select->getCondition() != current) {
            worklist.push_back(select);
            continue;
          }
        }
        if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(user)) {
          bool pureBitExtractionOrReassembly = false;
          switch (binary->getOpcode()) {
          case llvm::Instruction::LShr:
          case llvm::Instruction::Shl: {
            auto *shift =
                llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
            pureBitExtractionOrReassembly =
                shift != nullptr && binary->getOperand(0) == current &&
                shift->getValue().urem(8) == 0;
            break;
          }
          case llvm::Instruction::And:
            pureBitExtractionOrReassembly =
                llvm::isa<llvm::ConstantInt>(binary->getOperand(0)) ||
                llvm::isa<llvm::ConstantInt>(binary->getOperand(1));
            break;
          case llvm::Instruction::Or:
            pureBitExtractionOrReassembly = true;
            break;
          default:
            break;
          }
          if (pureBitExtractionOrReassembly) {
            worklist.push_back(binary);
            continue;
          }
          return false;
        }
        if (auto *store = llvm::dyn_cast<llvm::StoreInst>(user)) {
          if (store->getPointerOperand() == current) {
            return false;
          }
          auto frameStoreIt = Index.FrameStoreByInst.find(store);
          if (frameStoreIt == Index.FrameStoreByInst.end()) {
            return false;
          }
          llvm::AllocaInst *alloca = frameStoreIt->second.first;
          const SlotAccess &storeAccess = frameStoreIt->second.second;
          if (alloca == nullptr ||
              frameSlotEscaped(Index, alloca, storeAccess.Offset,
                               storeAccess.Size)) {
            return false;
          }
          auto loadsIt = Index.FrameLoadsByAlloca.find(alloca);
          if (loadsIt == Index.FrameLoadsByAlloca.end()) {
            continue;
          }
          for (const SlotAccess &access : loadsIt->second) {
            if (!nativeByteRangesOverlap(
                    access.Offset, access.Size, storeAccess.Offset,
                    storeAccess.Size)) {
              continue;
            }
            auto *targetLoad = llvm::dyn_cast<llvm::LoadInst>(access.Inst);
            if (targetLoad == nullptr) {
              return false;
            }
            if (!visitedLoads.insert(targetLoad).second) {
              continue;
            }
            if (!valueOnlyRestoresToGlobal(targetLoad, seen, visitedLoads)) {
              return false;
            }
          }
          continue;
        }
        return false;
      }
    }
    return true;
  }

  bool loadOnlyRestoresToGlobal(llvm::LoadInst *load) {
    llvm::SmallPtrSet<llvm::Value *, 16> seen;
    llvm::SmallPtrSet<const llvm::LoadInst *, 16> visitedLoads;
    if (!visitedLoads.insert(load).second) {
      return true;
    }
    return valueOnlyRestoresToGlobal(load, seen, visitedLoads);
  }

  bool storeSlotExempt(llvm::StoreInst *store, llvm::APInt mask,
                       int64_t offset) {
    std::string unitName = Solver.unitNameFor(EntryGlobal);
    if (unitName.empty() || Solver.Abi.Unaffected.count(unitName) == 0) {
      return false;
    }
    auto frameIt = Index.FrameStoreByInst.find(store);
    if (frameIt == Index.FrameStoreByInst.end()) {
      return false;
    }
    llvm::AllocaInst *alloca = frameIt->second.first;
    const SlotAccess &storeAccess = frameIt->second.second;
    if (frameSlotEscaped(Index, alloca, storeAccess.Offset,
                         storeAccess.Size)) {
      return false;
    }
    auto loadsIt = Index.FrameLoadsByAlloca.find(alloca);
    if (loadsIt == Index.FrameLoadsByAlloca.end()) {
      return true;
    }
    for (const SlotAccess &access : loadsIt->second) {
      if (!nativeByteRangesOverlap(access.Offset, access.Size,
                                   storeAccess.Offset, storeAccess.Size)) {
        continue;
      }
      auto *load = llvm::dyn_cast<llvm::LoadInst>(access.Inst);
      if (load == nullptr || !loadOnlyRestoresToGlobal(load)) {
        return false;
      }
    }
    return true;
  }

  bool boundaryPrestep(llvm::CallBase *call,
                       const NativeRegisterBoundaryInfo &info,
                       llvm::Value *value, int64_t offset,
                       const llvm::APInt &mask) {
    if (info.Kind == NativeRegisterBoundaryKind::Exit) {
      if (info.Value != value) {
        return true;
      }
      int64_t destination =
          static_cast<int64_t>(Entry.Info.BitOffset) + offset;
      if (!(info.Global == EntryGlobal &&
            destination >= 0 &&
            static_cast<uint64_t>(destination) == info.BitOffset)) {
        recordUse(mask, offset);
      }
      return true;
    }
    if (info.Kind == NativeRegisterBoundaryKind::CallIn) {
      if (info.Value != value) {
        return true;
      }
      llvm::CallBase *owner = nullptr;
      auto ownerIt = Index.CallInOwner.find(call);
      if (ownerIt != Index.CallInOwner.end()) {
        owner = ownerIt->second;
      }
      llvm::Function *callee =
          owner == nullptr ? nullptr : owner->getCalledFunction();
      if (Solver.Options.IgnoreInternalVarArgCallIns && callee != nullptr &&
          !callee->isDeclaration() && isNativeVarArgFunction(*callee)) {
        return true;
      }
      llvm::APInt usedMask = allOnes(mask.getBitWidth());
      if (Solver.isInternalCallee(callee)) {
        if (callee == nullptr || !isNativeVarArgFunction(*callee)) {
          unsigned callWidth = Solver.registerWidth(info.Global);
          CellMasks calleeCell =
              Solver.cellFor(callee, info.Global, callWidth);
          usedMask = extractSegment(calleeCell.Use, info.BitOffset,
                                    mask.getBitWidth(), callWidth);
        }
      }
      recordUse(mask & usedMask, offset);
      return true;
    }
    if (info.Kind == NativeRegisterBoundaryKind::CallOut) {
      if (info.Value != value) {
        return true;
      }
      llvm::CallBase *owner = nullptr;
      auto ownerIt = Index.CallOutOwner.find(call);
      if (ownerIt != Index.CallOutOwner.end()) {
        owner = ownerIt->second;
      }
      llvm::Function *callee =
          owner == nullptr ? nullptr : owner->getCalledFunction();
      unsigned width = valueWidth(call);
      unsigned callWidth = Solver.registerWidth(info.Global);
      llvm::APInt through = zeroMask(width);
      if (Solver.isInternalCallee(callee)) {
        CellMasks calleeCell =
            Solver.cellFor(callee, info.Global, callWidth);
        llvm::APInt localDef = extractSegment(calleeCell.Def, info.BitOffset,
                                              width, callWidth);
        llvm::APInt localEntry = extractSegment(calleeCell.Entry,
                                                info.BitOffset, width,
                                                callWidth);
        through = normalizeMask((~localDef) | localEntry, width);
      } else {
        llvm::APInt throughGlobal = zeroMask(callWidth);
        std::string unitName = Solver.unitNameFor(info.Global);
        if (!unitName.empty() && callWidth != 0 &&
            Solver.Abi.Unaffected.count(unitName) != 0) {
          llvm::APInt unaffected = allOnes(callWidth);
          auto unaffectedIt = Solver.Abi.UnaffectedMasks.find(unitName);
          if (unaffectedIt != Solver.Abi.UnaffectedMasks.end() &&
              unaffectedIt->second.getBitWidth() != 0) {
            unaffected = normalizeMask(unaffectedIt->second, callWidth);
          }
          throughGlobal |= unaffected;
        }
        if (owner != nullptr && callWidth != 0) {
          throughGlobal |= resolveCallsitePreservedMask(
              owner, info.Global, callWidth, Solver.Units, Solver.Abi,
              Solver.Options.CallsiteHints, Solver.Options.FunctionPreserves,
              Solver.Module, Solver.Options.Prototypes,
              &Solver.Options.PinnedSignatures);
        }
        through = extractSegment(throughGlobal, info.BitOffset, width,
                                 callWidth);
      }
      if (maskNonZero(through)) {
        push(call, offset, mask & through);
      }
      return true;
    }
    return true;
  }

  void processUser(llvm::Instruction *inst, llvm::Value *value,
                   int64_t offset, const llvm::APInt &mask) {
    unsigned width = mask.getBitWidth();
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(inst)) {
      if (auto info = parseNativeRegisterBoundary(*call)) {
        boundaryPrestep(call, *info, value, offset, mask);
        return;
      }
      llvm::Function *callee = call->getCalledFunction();
      if (callee != nullptr &&
          callee->getName().starts_with("llvm.dbg.")) {
        return;
      }
      if (!llvm::isInstructionTriviallyDead(call)) {
        recordUse(mask, offset);
      }
      return;
    }
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(inst)) {
      push(phi, offset, mask);
      return;
    }
    if (auto *select = llvm::dyn_cast<llvm::SelectInst>(inst)) {
      if (select->getCondition() == value) {
        if (!llvm::isInstructionTriviallyDead(select)) {
          recordUse(mask, offset);
        }
      }
      if (select->getTrueValue() == value ||
          select->getFalseValue() == value) {
        if (select->getTrueValue() == select->getFalseValue()) {
          push(select, offset, mask);
        } else if (!llvm::isInstructionTriviallyDead(select)) {
          // cmov/csel 是有条件计算，两个数据操作数都被真实观察。
          recordUse(mask, offset);
        }
      }
      return;
    }
    if (auto *trunc = llvm::dyn_cast<llvm::TruncInst>(inst)) {
      unsigned resultWidth = valueWidth(trunc);
      if (resultWidth == 0) {
        return;
      }
      push(trunc, offset, normalizeMask(mask, resultWidth));
      return;
    }
    if (auto *zext = llvm::dyn_cast<llvm::ZExtInst>(inst)) {
      unsigned resultWidth = valueWidth(zext);
      if (resultWidth == 0) {
        return;
      }
      push(zext, offset, normalizeMask(mask, resultWidth));
      return;
    }
    if (auto *bitcast = llvm::dyn_cast<llvm::BitCastInst>(inst)) {
      unsigned resultWidth = valueWidth(bitcast);
      if (resultWidth == width) {
        push(bitcast, offset, mask);
      } else if (!llvm::isInstructionTriviallyDead(bitcast)) {
        recordUse(mask, offset);
      }
      return;
    }
    if (auto *freeze = llvm::dyn_cast<llvm::FreezeInst>(inst)) {
      push(freeze, offset, mask);
      return;
    }
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(inst)) {
      llvm::Instruction::BinaryOps opcode = binary->getOpcode();
      if (opcode == llvm::Instruction::And ||
          opcode == llvm::Instruction::Or) {
        if (opcode == llvm::Instruction::Or &&
            !llvm::isa<llvm::ConstantInt>(binary->getOperand(0)) &&
            !llvm::isa<llvm::ConstantInt>(binary->getOperand(1)) &&
            valueWidth(binary) == width) {
          llvm::Value *other = binary->getOperand(0) == value
                                   ? binary->getOperand(1)
                                   : binary->getOperand(0);
          llvm::APInt selfZero = knownZeroBits(value, width);
          llvm::APInt otherZero = knownZeroBits(other, width);
          if ((selfZero | otherZero).isAllOnes()) {
            llvm::APInt projected = mask & otherZero;
            if (maskNonZero(projected)) {
              push(binary, offset, projected);
            }
            llvm::APInt used = mask & (~otherZero);
            if (maskNonZero(used)) {
              recordUse(used, offset);
            }
            return;
          }
        }
        llvm::ConstantInt *constant = nullptr;
        if (binary->getOperand(0) == value) {
          constant =
              llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
        } else if (binary->getOperand(1) == value) {
          constant =
              llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(0));
        }
        if (constant != nullptr && valueWidth(binary) == width) {
          llvm::APInt c = normalizeMask(constant->getValue(), width);
          if (opcode == llvm::Instruction::And) {
            if (maskNonZero(mask & c)) {
              push(binary, offset, mask);
            }
          } else {
            llvm::APInt selfZero = knownZeroBits(value, width);
            llvm::APInt dead = selfZero | c;
            llvm::APInt kept = mask & (~dead);
            if (maskNonZero(kept)) {
              llvm::APInt lowByte =
                  llvm::APInt::getLowBitsSet(width, std::min(width, 8u));
              if (width >= 8 && (dead & lowByte) == lowByte) {
                push(binary, offset, kept);
              } else {
                push(binary, offset, mask);
              }
            }
          }
          return;
        }
        if (!llvm::isInstructionTriviallyDead(binary)) {
          recordUse(mask, offset);
        }
        return;
      }
      if (opcode == llvm::Instruction::Shl ||
          opcode == llvm::Instruction::LShr) {
        auto *constant =
            llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
        if (binary->getOperand(0) == value && constant != nullptr &&
            valueWidth(binary) == width) {
          uint64_t limited =
              constant->getValue().getLimitedValue(
                  static_cast<uint64_t>(width));
          if (limited >= width) {
            return;
          }
          unsigned shift = static_cast<unsigned>(limited);
          if (shift == 0) {
            push(binary, offset, mask);
            return;
          }
          if (shift >= width) {
            return;
          }
          if (opcode == llvm::Instruction::Shl) {
            int64_t nextOffset = offset - static_cast<int64_t>(shift);
            if (nextOffset < -512 || nextOffset > 512) {
              recordUse(mask, offset);
              return;
            }
            llvm::APInt projected = mask.shl(shift);
            if (maskNonZero(projected)) {
              push(binary, nextOffset, projected);
            }
          } else {
            if (shift % 8 != 0) {
              if (!llvm::isInstructionTriviallyDead(binary)) {
                recordUse(mask, offset);
              }
              return;
            }
            int64_t nextOffset = offset + static_cast<int64_t>(shift);
            if (nextOffset < -512 || nextOffset > 512) {
              recordUse(mask, offset);
              return;
            }
            llvm::APInt projected = mask.lshr(shift);
            if (maskNonZero(projected)) {
              push(binary, nextOffset, projected);
            }
          }
          return;
        }
        if (!llvm::isInstructionTriviallyDead(binary)) {
          recordUse(mask, offset);
        }
        return;
      }
      if (!llvm::isInstructionTriviallyDead(binary)) {
        recordUse(mask, offset);
      }
      return;
    }
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(inst)) {
      if (store->getPointerOperand() == value) {
        recordUse(mask, offset);
        return;
      }
      if (store->getValueOperand() == value) {
        if (!storeSlotExempt(store, mask, offset)) {
          recordUse(mask, offset);
        }
        return;
      }
      return;
    }
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(inst)) {
      if (load->getPointerOperand() == value &&
          !llvm::isInstructionTriviallyDead(load)) {
        recordUse(mask, offset);
      }
      return;
    }
    if (llvm::isa<llvm::CmpInst>(inst) ||
        llvm::isa<llvm::GetElementPtrInst>(inst) ||
        llvm::isa<llvm::UnaryOperator>(inst) ||
        llvm::isa<llvm::ExtractValueInst>(inst) ||
        llvm::isa<llvm::InsertValueInst>(inst) ||
        llvm::isa<llvm::AllocaInst>(inst)) {
      if (!llvm::isInstructionTriviallyDead(inst)) {
        recordUse(mask, offset);
      }
      return;
    }
    if (inst->isTerminator()) {
      recordUse(mask, offset);
      return;
    }
    if (!llvm::isInstructionTriviallyDead(inst)) {
      recordUse(mask, offset);
    }
  }

  void run() {
    constexpr size_t kMaxForwardSteps = 262144;
    unsigned entryWidth = valueWidth(Entry.Call);
    push(Entry.Call, 0, allOnes(entryWidth));
    size_t steps = 0;
    while (!Worklist.empty()) {
      if (++steps > kMaxForwardSteps) {
        UseMask = allOnes(GlobalWidth);
        Worklist.clear();
        return;
      }
      WorkItem item = Worklist.back();
      Worklist.pop_back();
      if (!maskNonZero(item.Mask)) {
        continue;
      }
      for (llvm::User *user : item.Value->users()) {
        if (auto *inst = llvm::dyn_cast<llvm::Instruction>(user)) {
          processUser(inst, item.Value, item.Offset, item.Mask);
        } else {
          recordUse(item.Mask, item.Offset);
        }
      }
    }
  }
};

llvm::APInt SummarySolver::computeUseMask(const FunctionIndex &index,
                                          llvm::GlobalVariable *global,
                                          unsigned width) {
  llvm::APInt use = zeroMask(width);
  auto directIt = index.DirectReadMasks.find(global);
  if (directIt != index.DirectReadMasks.end()) {
    use |= normalizeMask(directIt->second, width);
  }

  auto entriesIt = index.Entries.find(global);
  if (entriesIt == index.Entries.end()) {
    return use;
  }
  for (const EntryNode &entry : entriesIt->second) {
    ForwardState state(*this, index, global, entry, width, use);
    state.run();
  }
  return use;
}

void SummarySolver::solveFunction(llvm::Function &function,
                                  FunctionEffect &out) {
  FunctionIndex &index = indexFor(function);
  out = FunctionEffect{};
  out.NoReturn = index.Returns.empty();

  for (const RegisterUnit *unitPtr : unitsInNameOrder(Units)) {
    const RegisterUnit &unit = *unitPtr;
    if (isIgnored(unit)) {
      continue;
    }
    if (Options.AbiInputsOnly && Abi.Inputs.count(unit.Name) == 0) {
      continue;
    }
    llvm::GlobalVariable *global = unitPtr->Global;
    unsigned width = registerWidth(global);
    if (width == 0) {
      continue;
    }
    llvm::APInt def = zeroMask(width);
    llvm::APInt entry = zeroMask(width);
    if (out.NoReturn || index.ExitGlobals.count(global) == 0) {
      entry = allOnes(width);
    } else {
      ReverseEvaluator evaluator{*this, index, global};
      for (llvm::ReturnInst *ret : index.Returns) {
        llvm::APInt retDef = zeroMask(width);
        llvm::APInt retEntry = zeroMask(width);
        llvm::APInt covered = zeroMask(width);
        auto exitsIt = index.Exits.find(std::make_pair(ret, global));
        if (exitsIt != index.Exits.end()) {
          for (const ExitNode &exit : exitsIt->second) {
            unsigned valueWidthBits = exit.Info.BitWidth;
            if (valueWidthBits == 0 ||
                exit.Info.BitOffset >= width) {
              continue;
            }
            EvalResult result = evaluator.evalWithMask(
                exit.Info.Value, exit.Info.BitOffset,
                allOnes(valueWidthBits));
            unsigned usable = std::min<unsigned>(
                valueWidthBits, width - static_cast<unsigned>(
                                           exit.Info.BitOffset));
            if (usable == 0) {
              continue;
            }
            llvm::APInt segmentDef =
                normalizeMask(result.Def, usable)
                    .zextOrTrunc(width)
                    .shl(static_cast<unsigned>(exit.Info.BitOffset))
                    .zextOrTrunc(width);
            llvm::APInt segmentEntry =
                normalizeMask(result.Entry, usable)
                    .zextOrTrunc(width)
                    .shl(static_cast<unsigned>(exit.Info.BitOffset))
                    .zextOrTrunc(width);
            llvm::APInt segmentMask =
                llvm::APInt::getLowBitsSet(width, usable)
                    .shl(static_cast<unsigned>(exit.Info.BitOffset))
                    .zextOrTrunc(width);
            retDef |= segmentDef;
            retEntry |= segmentEntry;
            covered |= segmentMask;
          }
        }
        retEntry |= (~covered) & allOnes(width);
        def |= retDef;
        entry |= retEntry;
      }
    }
    llvm::APInt use = zeroMask(width);
    bool hasEntry = index.Entries.find(global) != index.Entries.end();
    bool hasDirectRead =
        index.DirectReadMasks.find(global) != index.DirectReadMasks.end();
    if (hasEntry || hasDirectRead) {
      use = computeUseMask(index, global, width);
    }
    out.Registers.emplace(global, CellMasks{def, entry, use});
  }
}

void SummarySolver::buildIndices() {
  for (llvm::Function &function : Module) {
    if (!function.isDeclaration() && isTargetFunction(function)) {
      indexFor(function);
    }
  }
}

void SummarySolver::solve() {
  buildIndices();
  CallGraphOrder graph = buildCallGraphOrder(
      Module, [&](llvm::Function &function) {
        return isTargetFunction(function);
      });
  const std::vector<std::vector<llvm::Function *>> &sccs = graph.Sccs;

  FunctionEffect initial;
  initial.NoReturn = false;
  for (const RegisterUnit *unitPtr : unitsInNameOrder(Units)) {
    if (isIgnored(*unitPtr)) {
      continue;
    }
    unsigned width = registerWidth(unitPtr->Global);
    if (width == 0) {
      continue;
    }
    initial.Registers.emplace(
        unitPtr->Global, CellMasks{zeroMask(width), allOnes(width),
                                   zeroMask(width)});
  }

  for (const std::vector<llvm::Function *> &component : sccs) {
    if (component.size() == 1) {
      llvm::Function *function = component.front();
      bool selfRecursive = false;
      auto calleesIt = graph.Callees.find(function);
      if (calleesIt != graph.Callees.end()) {
        for (llvm::Function *callee : calleesIt->second) {
          if (callee == function) {
            selfRecursive = true;
            break;
          }
        }
      }
      if (!selfRecursive) {
        FunctionEffect effect;
        solveFunction(*function, effect);
        Effects[function] = std::move(effect);
        continue;
      }
    }

    for (llvm::Function *function : component) {
      Effects[function] = initial;
    }
    std::set<llvm::Function *> componentSet(component.begin(),
                                             component.end());
    std::map<llvm::Function *, std::vector<llvm::Function *>> callers;
    for (llvm::Function *function : component) {
      auto calleesIt = graph.Callees.find(function);
      if (calleesIt == graph.Callees.end()) {
        continue;
      }
      for (llvm::Function *callee : calleesIt->second) {
        if (componentSet.count(callee) != 0) {
          callers[callee].push_back(function);
        }
      }
    }
    std::deque<llvm::Function *> worklist;
    std::set<llvm::Function *> inWorklist;
    for (llvm::Function *function : component) {
      worklist.push_back(function);
      inWorklist.insert(function);
    }
    std::map<llvm::Function *, unsigned> solveRounds;
    const size_t maxSccSteps =
        std::max<size_t>(component.size() * 16, 128);
    size_t sccSteps = 0;
    bool sccOverflow = false;
    while (!worklist.empty()) {
      if (++sccSteps > maxSccSteps) {
        sccOverflow = true;
        break;
      }
      llvm::Function *function = worklist.front();
      worklist.pop_front();
      inWorklist.erase(function);
      unsigned &round = solveRounds[function];
      if (round >= 32) {
        continue;
      }
      ++round;
      FunctionEffect effect;
      solveFunction(*function, effect);
      if (effect == Effects[function]) {
        continue;
      }
      Effects[function] = std::move(effect);
      auto callersIt = callers.find(function);
      if (callersIt == callers.end()) {
        continue;
      }
      for (llvm::Function *caller : callersIt->second) {
        if (inWorklist.insert(caller).second) {
          worklist.push_back(caller);
        }
      }
    }
    if (sccOverflow) {
      for (llvm::Function *function : component) {
        FunctionEffect &effect = Effects[function];
        for (const RegisterUnit *unitPtr : unitsInNameOrder(Units)) {
          if (isIgnored(*unitPtr)) {
            continue;
          }
          unsigned width = registerWidth(unitPtr->Global);
          if (width == 0) {
            continue;
          }
          effect.Registers[unitPtr->Global] =
              CellMasks{allOnes(width), allOnes(width), allOnes(width)};
        }
      }
    }
  }
}

bool externalPrototypeReturnsNonFloat(
    const NativeExternalPrototype &prototype) {
  if (prototype.TypedReturn.has_value()) {
    switch (*prototype.TypedReturn) {
    case NativeExternalPrototype::ValueType::Float:
    case NativeExternalPrototype::ValueType::Double:
    case NativeExternalPrototype::ValueType::LongDouble:
      return false;
    default:
      return true;
    }
  }
  if (prototype.NoReturn || prototype.MaxReturnRegisters == 0) {
    return true;
  }
  if (!prototype.ReturnSlots.empty()) {
    for (const NativeRegisterSlotSpec &spec : prototype.ReturnSlots) {
      llvm::StringRef name = spec.Register;
      if (name.starts_with("XMM") || name.starts_with("YMM") ||
          name.starts_with("ZMM") || name.starts_with("ST")) {
        return false;
      }
    }
    return true;
  }
  // 只有 arity 没有返回值类型的原型：返回值是否浮点未知，保守视为可能。
  return false;
}

bool externalPrototypeReturnsNonSecondaryInt(
    const NativeExternalPrototype &prototype, const AbiFacts &abi,
    unsigned pointerSizeBytes) {
  if (!prototype.ReturnSlots.empty()) {
    std::vector<std::string> integerOutputRegisters;
    integerOutputRegisters.reserve(abi.IntegerOutputsInOrder.size());
    for (const AbiFacts::RegisterSlot &output : abi.IntegerOutputsInOrder) {
      integerOutputRegisters.push_back(output.UnitName);
    }
    for (const NativeRegisterSlotSpec &spec : prototype.ReturnSlots) {
      std::string mapped = mapLegacyX86ReturnRegisterForAbi(
          spec.Register, integerOutputRegisters);
      if (isSecondaryIntegerAbiOutputUnit(abi, mapped)) {
        return false;
      }
    }
    return true;
  }
  if (prototype.NoReturn || prototype.MaxReturnRegisters == 0) {
    return true;
  }
  if (prototype.TypedReturn.has_value()) {
    // i386 int64_t returns in EAX:EDX (two integer registers).
    if (pointerSizeBytes == 4 &&
        *prototype.TypedReturn == NativeExternalPrototype::ValueType::I64) {
      return false;
    }
    return true;
  }
  // 只有 arity 没有返回类型/返回槽的原型（MaxReturnRegisters 默认 1）：
  // 返回值是否占用次级整数寄存器未知，保守视为可能返回次级整数。
  return false;
}

namespace {

llvm::APInt prototypeSlotRangeMask(unsigned regWidth, unsigned offset,
                                   unsigned sizeBits) {
  if (regWidth == 0) {
    return llvm::APInt();
  }
  if (sizeBits == 0 || offset >= regWidth) {
    return llvm::APInt(regWidth, 0);
  }
  unsigned usable = std::min<unsigned>(sizeBits, regWidth - offset);
  return llvm::APInt::getLowBitsSet(regWidth, usable)
      .shl(offset)
      .zextOrTrunc(regWidth);
}

bool isIntegerPrototypeReturnType(
    NativeExternalPrototype::ValueType type) {
  switch (type) {
  case NativeExternalPrototype::ValueType::I8:
  case NativeExternalPrototype::ValueType::I32:
  case NativeExternalPrototype::ValueType::I64:
  case NativeExternalPrototype::ValueType::PointerSized:
    return true;
  case NativeExternalPrototype::ValueType::Float:
  case NativeExternalPrototype::ValueType::Double:
  case NativeExternalPrototype::ValueType::LongDouble:
  case NativeExternalPrototype::ValueType::Vector128:
    return false;
  }
  return false;
}

} // namespace

struct ExitOriginState {
  bool MayHaveRealNonAbiSource = false;
  bool MayHaveRealFloatSource = false;
  bool MayHaveRealSecondaryIntSource = false;

  bool operator==(const ExitOriginState &other) const {
    return MayHaveRealNonAbiSource == other.MayHaveRealNonAbiSource &&
           MayHaveRealFloatSource == other.MayHaveRealFloatSource &&
           MayHaveRealSecondaryIntSource == other.MayHaveRealSecondaryIntSource;
  }
  bool operator!=(const ExitOriginState &other) const {
    return !(*this == other);
  }
};

struct ExitOriginFunctionState {
  std::map<llvm::GlobalVariable *, ExitOriginState> Registers;

  bool operator==(const ExitOriginFunctionState &other) const {
    return Registers == other.Registers;
  }
  bool operator!=(const ExitOriginFunctionState &other) const {
    return !(*this == other);
  }
};

struct ExitOriginStaticInfo {
  bool HasExit = false;
  bool HasNonSelfRecursiveExit = false;
};

struct ExitOriginFunctionIndex {
  std::map<llvm::GlobalVariable *, std::vector<llvm::CallInst *>>
      ExitsByGlobal;
  std::map<uint64_t, std::vector<llvm::CallBase *>> CallsBySiteId;
  std::unique_ptr<llvm::DominatorTree> DomTree;
};

struct IndirectExitReturnHint {
  bool Present = false;
  std::map<llvm::GlobalVariable *, llvm::APInt> Masks;
};

// 出口来源事实（非 ABI 输出是否仅来自 clobber/入口、浮点 ABI 输出是否仅
// 来自非浮点 clobber/入口）的单调 SCC 不动点求解器。语义与原 DemandAnalyzer
// 里的递归回溯器保持一致，但跨函数依赖改成单调 May 布尔格上的不动点，
// 不再依赖手写 visitedFunctions 回边特判。
struct ExitOriginSolver {
  llvm::Module &Module;
  std::map<llvm::Function *, FunctionSummaryFacts> &Facts;
  const std::map<llvm::GlobalVariable *, RegisterUnit> &Units;
  const AbiFacts &Abi;
  const NativeExternalPrototypeMap *Prototypes;
  const std::set<std::string> &IgnoredRegisters;
  llvm::ArrayRef<NativeCallsiteHint> CallsiteHints;
  std::map<std::string, std::vector<NativeRegisterSlotSpec>>
      FunctionPreserves;
  const std::map<std::string, NativeSignaturePin> *PinnedSignatures = nullptr;
  std::map<llvm::Function *, ExitOriginFunctionIndex> Indices;
  std::map<llvm::Function *, ExitOriginFunctionState> States;
  std::map<llvm::Function *,
           std::map<llvm::GlobalVariable *, ExitOriginStaticInfo>>
      StaticInfos;
  std::map<const llvm::CallBase *, IndirectExitReturnHint> IndirectHints;
  std::map<const llvm::CallInst *, llvm::CallBase *> OwnerCache;

  ExitOriginSolver(
      llvm::Module &module,
      std::map<llvm::Function *, FunctionSummaryFacts> &facts,
      const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
      const AbiFacts &abi,
      const NativeExternalPrototypeMap *prototypes,
      const std::set<std::string> &ignoredRegisters,
      llvm::ArrayRef<NativeCallsiteHint> callsiteHints = {},
      const std::map<std::string, std::vector<NativeRegisterSlotSpec>>
          *functionPreserves = nullptr,
      const std::map<std::string, NativeSignaturePin> *pinnedSignatures =
          nullptr)
      : Module(module), Facts(facts), Units(units), Abi(abi),
        Prototypes(prototypes), IgnoredRegisters(ignoredRegisters),
        CallsiteHints(callsiteHints), PinnedSignatures(pinnedSignatures) {
    if (functionPreserves != nullptr) {
      FunctionPreserves = *functionPreserves;
    }
  }

  bool isNonAbiClobberRegister(const std::string &name) const {
    return Abi.InternalReturnRegisters.count(name) == 0 &&
           Abi.Outputs.count(name) == 0;
  }

  const SummaryRegisterFact *factFor(llvm::Function *function,
                                     llvm::GlobalVariable *global) const {
    if (function == nullptr || global == nullptr) {
      return nullptr;
    }
    auto fnIt = Facts.find(function);
    if (fnIt == Facts.end()) {
      return nullptr;
    }
    auto unitIt = Units.find(global);
    if (unitIt == Units.end()) {
      return nullptr;
    }
    auto regIt = fnIt->second.Registers.find(unitIt->second.Name);
    return regIt == fnIt->second.Registers.end() ? nullptr : &regIt->second;
  }

  bool stateMayNonAbi(llvm::Function *function,
                      llvm::GlobalVariable *global) const {
    auto fnIt = States.find(function);
    if (fnIt == States.end()) {
      return true;
    }
    auto regIt = fnIt->second.Registers.find(global);
    if (regIt == fnIt->second.Registers.end()) {
      return true;
    }
    return regIt->second.MayHaveRealNonAbiSource;
  }

  bool stateMayFloat(llvm::Function *function,
                     llvm::GlobalVariable *global) const {
    auto fnIt = States.find(function);
    if (fnIt == States.end()) {
      return false;
    }
    auto regIt = fnIt->second.Registers.find(global);
    if (regIt == fnIt->second.Registers.end()) {
      return false;
    }
    return regIt->second.MayHaveRealFloatSource;
  }

  bool stateMaySecondaryInt(llvm::Function *function,
                            llvm::GlobalVariable *global) const {
    auto fnIt = States.find(function);
    if (fnIt == States.end()) {
      return false;
    }
    auto regIt = fnIt->second.Registers.find(global);
    if (regIt == fnIt->second.Registers.end()) {
      return false;
    }
    return regIt->second.MayHaveRealSecondaryIntSource;
  }

  llvm::APInt preservedMaskForCall(const llvm::CallBase *call,
                                   llvm::GlobalVariable *global,
                                   unsigned width) const {
    if (width == 0) {
      return llvm::APInt();
    }
    llvm::APInt zero(width, 0);
    if (call == nullptr || global == nullptr) {
      return zero;
    }
    unsigned globalW = globalWidth(global, Units);
    if (globalW == 0) {
      return zero;
    }
    llvm::APInt preserved = resolveCallsitePreservedMask(
        call, global, globalW, Units, Abi, CallsiteHints, FunctionPreserves,
        Module, Prototypes, PinnedSignatures);
    return normalizeMask(preserved, width);
  }

  static llvm::APInt hintSlotMask(unsigned width, uint64_t offset,
                                  unsigned partWidth) {
    if (width == 0 || partWidth == 0 || offset + partWidth > width) {
      return llvm::APInt(width, 0);
    }
    return llvm::APInt::getLowBitsSet(width, partWidth)
        .shl(static_cast<unsigned>(offset))
        .zextOrTrunc(width);
  }

  std::optional<llvm::APInt>
  indirectHintReturnMask(const llvm::CallBase *call,
                         llvm::GlobalVariable *global, unsigned width) {
    if (call == nullptr || call->getCalledFunction() != nullptr ||
        global == nullptr) {
      return std::nullopt;
    }
    auto it = IndirectHints.find(call);
    if (it == IndirectHints.end()) {
      IndirectExitReturnHint hint;
      std::optional<std::vector<NativeRegisterSlotSpec>> specs =
          readCallsiteIndirectReturnHintMetadata(*call);
      if (specs) {
        hint.Present = true;
        bool valid = true;
        for (const NativeRegisterSlotSpec &spec : *specs) {
          std::optional<NativeSignatureSlot> slot =
              explicitRegisterSlot(spec, Units, Module);
          if (!slot || slot->Unit == nullptr) {
            valid = false;
            break;
          }
          llvm::GlobalVariable *slotGlobal = slot->Unit->Global;
          unsigned slotWidth = globalWidth(slotGlobal, Units);
          if (slotWidth == 0) {
            valid = false;
            break;
          }
          llvm::APInt mask =
              hintSlotMask(slotWidth, slot->OffsetBits, slot->SizeBits);
          auto maskIt = hint.Masks.find(slotGlobal);
          if (maskIt == hint.Masks.end()) {
            hint.Masks.emplace(slotGlobal, mask);
          } else {
            maskIt->second |= mask;
          }
        }
        if (!valid) {
          hint.Masks.clear();
        }
      }
      it = IndirectHints.emplace(call, std::move(hint)).first;
    }
    if (!it->second.Present) {
      return std::nullopt;
    }
    auto maskIt = it->second.Masks.find(global);
    if (maskIt == it->second.Masks.end()) {
      return llvm::APInt(width, 0);
    }
    return normalizeMask(maskIt->second, width);
  }

  ExitOriginFunctionIndex &indexFor(llvm::Function &function) {
    auto found = Indices.find(&function);
    if (found != Indices.end()) {
      return found->second;
    }
    ExitOriginFunctionIndex index;
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *callBase = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (callBase == nullptr) {
        continue;
      }
      if (isAnalyzableCall(*callBase)) {
        uint64_t callsiteId = getNativeRegisterCallsiteId(*callBase);
        if (callsiteId != 0) {
          index.CallsBySiteId[callsiteId].push_back(callBase);
        }
      }
      auto *call = llvm::dyn_cast<llvm::CallInst>(callBase);
      if (call == nullptr) {
        continue;
      }
      std::optional<NativeRegisterBoundaryInfo> info =
          parseNativeRegisterBoundary(*call);
      if (info && info->Kind == NativeRegisterBoundaryKind::Exit) {
        index.ExitsByGlobal[info->Global].push_back(call);
      }
    }
    return Indices.emplace(&function, std::move(index)).first->second;
  }

  llvm::CallBase *forwardInBlock(llvm::CallInst &node,
                                 uint64_t callsiteId) {
    for (llvm::Instruction *cursor = node.getNextNode(); cursor != nullptr;
         cursor = cursor->getNextNode()) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(cursor);
      if (call != nullptr && isAnalyzableCall(*call) &&
          getNativeRegisterCallsiteId(*call) == callsiteId) {
        return call;
      }
    }
    return nullptr;
  }

  llvm::CallBase *backwardInBlock(llvm::CallInst &node,
                                  uint64_t callsiteId) {
    for (llvm::Instruction *cursor = node.getPrevNode(); cursor != nullptr;
         cursor = cursor->getPrevNode()) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(cursor);
      if (call != nullptr && isAnalyzableCall(*call) &&
          getNativeRegisterCallsiteId(*call) == callsiteId) {
        return call;
      }
    }
    return nullptr;
  }

  llvm::CallBase *uniqueDominatingCallsite(
      llvm::CallInst &node, llvm::ArrayRef<llvm::CallBase *> candidates,
      ExitOriginFunctionIndex &index) {
    llvm::Function *function = node.getFunction();
    if (function == nullptr) {
      return nullptr;
    }
    if (!index.DomTree) {
      index.DomTree = std::make_unique<llvm::DominatorTree>(*function);
    }
    llvm::CallBase *found = nullptr;
    for (llvm::CallBase *candidate : candidates) {
      if (candidate == nullptr || !index.DomTree->dominates(candidate, &node)) {
        continue;
      }
      if (found != nullptr) {
        return nullptr;
      }
      found = candidate;
    }
    return found;
  }

  llvm::CallBase *owningCall(llvm::CallInst &node,
                             NativeRegisterBoundaryKind kind) {
    bool forward = kind == NativeRegisterBoundaryKind::CallIn;
    llvm::Instruction *candidate =
        forward ? node.getNextNode() : node.getPrevNode();
    unsigned budget = 4096;
    while (candidate != nullptr && budget-- != 0) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(candidate);
      if (call == nullptr) {
        if (!forward && candidate->isEHPad()) {
          return nullptr;
        }
        candidate = forward ? candidate->getNextNode()
                            : candidate->getPrevNode();
        continue;
      }
      if (parseNativeRegisterBoundary(*call).has_value()) {
        candidate =
            forward ? call->getNextNode() : call->getPrevNode();
        continue;
      }
      return isAnalyzableCall(*call) ? call : nullptr;
    }
    return nullptr;
  }

  llvm::CallBase *ownerOf(llvm::CallInst &node,
                          const NativeRegisterBoundaryInfo &info) {
    auto cached = OwnerCache.find(&node);
    if (cached != OwnerCache.end()) {
      return cached->second;
    }
    llvm::CallBase *result = nullptr;
    bool resolvedViaCallsite = false;
    llvm::Function *function = node.getFunction();
    if (info.CallsiteId != 0 && function != nullptr) {
      ExitOriginFunctionIndex &index = indexFor(*function);
      auto it = index.CallsBySiteId.find(info.CallsiteId);
      if (it != index.CallsBySiteId.end() && !it->second.empty()) {
        resolvedViaCallsite = true;
        llvm::ArrayRef<llvm::CallBase *> candidates = it->second;
        if (candidates.size() == 1) {
          result = candidates.front();
        } else if (info.Kind == NativeRegisterBoundaryKind::CallIn) {
          result = forwardInBlock(node, info.CallsiteId);
        } else if (info.Kind == NativeRegisterBoundaryKind::CallOut) {
          result = backwardInBlock(node, info.CallsiteId);
          if (result == nullptr) {
            result = uniqueDominatingCallsite(node, candidates, index);
          }
        }
      }
    }
    if (!resolvedViaCallsite) {
      result = owningCall(node, info.Kind);
    }
    OwnerCache.emplace(&node, result);
    return result;
  }

  bool exitBoundaryIsDirectSelfRecursive(
      llvm::CallInst &node, const NativeRegisterBoundaryInfo &boundary,
      llvm::Function &function) {
    llvm::Value *source = boundary.Value;
    while (auto *cast = llvm::dyn_cast_or_null<llvm::CastInst>(source)) {
      source = cast->getOperand(0);
    }
    if (auto *sourceCall = llvm::dyn_cast_or_null<llvm::CallInst>(source)) {
      if (std::optional<NativeRegisterBoundaryInfo> sourceBoundary =
              parseNativeRegisterBoundary(*sourceCall)) {
        if (sourceBoundary->Kind == NativeRegisterBoundaryKind::CallOut) {
          llvm::CallBase *owner = ownerOf(*sourceCall, *sourceBoundary);
          return owner != nullptr &&
                 owner->getCalledFunction() == &function;
        }
      }
    }
    return false;
  }

  bool valueMayHaveRealNonAbiSource(
      llvm::Value *value, llvm::Function &function,
      llvm::GlobalVariable *global, unsigned width,
      std::set<const llvm::Value *> &visited) {
    if (value == nullptr) {
      return true;
    }
    if (!visited.insert(value).second) {
      return false;
    }
    if (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
      return valueMayHaveRealNonAbiSource(cast->getOperand(0), function,
                                          global, width, visited);
    }
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
      if (phi->getNumIncomingValues() == 0) {
        return true;
      }
      for (unsigned index = 0; index < phi->getNumIncomingValues(); ++index) {
        if (valueMayHaveRealNonAbiSource(phi->getIncomingValue(index),
                                         function, global, width, visited)) {
          return true;
        }
      }
      return false;
    }
    if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
      return valueMayHaveRealNonAbiSource(select->getTrueValue(), function,
                                          global, width, visited) ||
             valueMayHaveRealNonAbiSource(select->getFalseValue(), function,
                                          global, width, visited);
    }
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
      if (binary->getOpcode() == llvm::Instruction::LShr &&
          llvm::isa<llvm::ConstantInt>(binary->getOperand(1))) {
        return valueMayHaveRealNonAbiSource(binary->getOperand(0), function,
                                            global, width, visited);
      }
      return true;
    }
    auto *call = llvm::dyn_cast<llvm::CallInst>(value);
    if (call == nullptr) {
      return true;
    }
    std::optional<NativeRegisterBoundaryInfo> boundary =
        parseNativeRegisterBoundary(*call);
    if (!boundary) {
      return true;
    }
    if (boundary->Kind == NativeRegisterBoundaryKind::Entry) {
      return boundary->Global != global;
    }
    if (boundary->Kind != NativeRegisterBoundaryKind::CallOut ||
        boundary->Global != global) {
      return true;
    }
    llvm::CallBase *owner = ownerOf(*call, *boundary);
    if (owner == nullptr || owner->getFunction() != &function) {
      return true;
    }
    llvm::Function *callee = owner->getCalledFunction();
    if (callee == nullptr || callee->isDeclaration()) {
      llvm::APInt preserved = preservedMaskForCall(owner, global, width);
      if (!preserved.isZero()) {
        if (width == 0) {
          return true;
        }
        if (preserved == llvm::APInt::getAllOnes(width)) {
          return valueMayHaveRealNonAbiSource(boundary->Value, function,
                                              global, width, visited);
        }
        return true;
      }
    }
    if (callee == nullptr) {
      if (width == 0) {
        return true;
      }
      if (std::optional<llvm::APInt> hintMask =
              indirectHintReturnMask(owner, global, width)) {
        return !normalizeMask(*hintMask, width).isZero();
      }
      return true;
    }
    if (callee->isDeclaration()) {
      return false;
    }
    const SummaryRegisterFact *fact = factFor(callee, global);
    if (fact == nullptr) {
      return true;
    }
    llvm::APInt defined = normalizeMask(fact->MayBeDefinedMask, width);
    if (defined.isZero()) {
      return valueMayHaveRealNonAbiSource(boundary->Value, function, global,
                                          width, visited);
    }
    return stateMayNonAbi(callee, global);
  }

  bool valueMayHaveRealFloatSource(
      llvm::Value *value, llvm::Function &function,
      llvm::GlobalVariable *global, unsigned width,
      std::set<const llvm::Value *> &visited) {
    if (value == nullptr) {
      return true;
    }
    if (!visited.insert(value).second) {
      return false;
    }
    if (llvm::isa<llvm::Constant>(value)) {
      return true;
    }
    if (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
      switch (cast->getOpcode()) {
      case llvm::Instruction::FPToUI:
      case llvm::Instruction::FPToSI:
      case llvm::Instruction::UIToFP:
      case llvm::Instruction::SIToFP:
      case llvm::Instruction::FPTrunc:
      case llvm::Instruction::FPExt:
        return true;
      default:
        break;
      }
      return valueMayHaveRealFloatSource(cast->getOperand(0), function,
                                         global, width, visited);
    }
    if (auto *freeze = llvm::dyn_cast<llvm::FreezeInst>(value)) {
      return valueMayHaveRealFloatSource(freeze->getOperand(0), function,
                                         global, width, visited);
    }
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
      if (phi->getNumIncomingValues() == 0) {
        return true;
      }
      for (unsigned index = 0; index < phi->getNumIncomingValues(); ++index) {
        if (valueMayHaveRealFloatSource(phi->getIncomingValue(index),
                                        function, global, width, visited)) {
          return true;
        }
      }
      return false;
    }
    if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
      return valueMayHaveRealFloatSource(select->getTrueValue(), function,
                                         global, width, visited) ||
             valueMayHaveRealFloatSource(select->getFalseValue(), function,
                                         global, width, visited);
    }
    if (auto *extract = llvm::dyn_cast<llvm::ExtractElementInst>(value)) {
      return valueMayHaveRealFloatSource(extract->getVectorOperand(), function,
                                         global, width, visited);
    }
    if (auto *insert = llvm::dyn_cast<llvm::InsertElementInst>(value)) {
      llvm::Value *vector = insert->getOperand(0);
      if (!llvm::isa<llvm::UndefValue>(vector) &&
          !llvm::isa<llvm::PoisonValue>(vector) &&
          valueMayHaveRealFloatSource(vector, function, global, width,
                                      visited)) {
        return true;
      }
      return valueMayHaveRealFloatSource(insert->getOperand(1), function,
                                         global, width, visited);
    }
    if (auto *shuffle = llvm::dyn_cast<llvm::ShuffleVectorInst>(value)) {
      bool sawSource = false;
      for (llvm::Value *operand :
           {shuffle->getOperand(0), shuffle->getOperand(1)}) {
        if (llvm::isa<llvm::UndefValue>(operand) ||
            llvm::isa<llvm::PoisonValue>(operand)) {
          continue;
        }
        sawSource = true;
        if (valueMayHaveRealFloatSource(operand, function, global, width,
                                        visited)) {
          return true;
        }
      }
      return !sawSource;
    }
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
      switch (binary->getOpcode()) {
      case llvm::Instruction::Or:
      case llvm::Instruction::And:
      case llvm::Instruction::Xor: {
        bool sawSource = false;
        for (llvm::Value *operand :
             {binary->getOperand(0), binary->getOperand(1)}) {
          if (llvm::isa<llvm::Constant>(operand)) {
            continue;
          }
          sawSource = true;
          if (valueMayHaveRealFloatSource(operand, function, global, width,
                                          visited)) {
            return true;
          }
        }
        return !sawSource;
      }
      case llvm::Instruction::Shl:
      case llvm::Instruction::LShr:
      case llvm::Instruction::AShr:
        if (llvm::isa<llvm::Constant>(binary->getOperand(0))) {
          return true;
        }
        return valueMayHaveRealFloatSource(binary->getOperand(0), function,
                                           global, width, visited);
      default:
        return true;
      }
    }
    auto *call = llvm::dyn_cast<llvm::CallInst>(value);
    if (call == nullptr) {
      return true;
    }
    std::optional<NativeRegisterBoundaryInfo> boundary =
        parseNativeRegisterBoundary(*call);
    if (!boundary) {
      return true;
    }
    if (boundary->Kind == NativeRegisterBoundaryKind::Entry) {
      return boundary->Global != global;
    }
    if (boundary->Kind != NativeRegisterBoundaryKind::CallOut ||
        boundary->Global != global) {
      return true;
    }
    llvm::CallBase *owner = ownerOf(*call, *boundary);
    if (owner == nullptr || owner->getFunction() != &function) {
      return true;
    }
    llvm::Function *callee = owner->getCalledFunction();
    if (callee == nullptr || callee->isDeclaration()) {
      llvm::APInt preserved = preservedMaskForCall(owner, global, width);
      if (!preserved.isZero()) {
        if (width == 0) {
          return true;
        }
        if (preserved == llvm::APInt::getAllOnes(width)) {
          return valueMayHaveRealFloatSource(boundary->Value, function, global,
                                             width, visited);
        }
        return true;
      }
    }
    if (callee == nullptr) {
      return true;
    }
    if (callee->isDeclaration()) {
      if (Prototypes == nullptr) {
        return true;
      }
      const NativeExternalPrototype *prototype =
          lookupNativeExternalPrototype(*Prototypes, callee->getName());
      if (prototype == nullptr) {
        return true;
      }
      return !externalPrototypeReturnsNonFloat(*prototype);
    }
    const SummaryRegisterFact *fact = factFor(callee, global);
    if (fact == nullptr) {
      return true;
    }
    llvm::APInt defined = normalizeMask(fact->MayBeDefinedMask, width);
    if (defined.isZero()) {
      return valueMayHaveRealFloatSource(boundary->Value, function, global,
                                         width, visited);
    }
    if (stateMayFloat(callee, global)) {
      return true;
    }
    llvm::APInt throughBits = llvm::APInt::getAllOnes(width) & ~defined;
    llvm::APInt mayEntry = normalizeMask(fact->MayBeEntryMask, width);
    if (!throughBits.isZero() && !mayEntry.isZero()) {
      if (valueMayHaveRealFloatSource(boundary->Value, function, global,
                                      width, visited)) {
        return true;
      }
    }
    return false;
  }

  bool valueMayHaveRealSecondaryIntSource(
      llvm::Value *value, llvm::Function &function,
      llvm::GlobalVariable *global, unsigned width,
      std::set<const llvm::Value *> &visited) {
    if (value == nullptr) {
      return true;
    }
    if (llvm::isa<llvm::Constant>(value)) {
      return true;
    }
    if (!visited.insert(value).second) {
      return false;
    }
    if (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
      return valueMayHaveRealSecondaryIntSource(cast->getOperand(0), function,
                                                global, width, visited);
    }
    if (auto *freeze = llvm::dyn_cast<llvm::FreezeInst>(value)) {
      return valueMayHaveRealSecondaryIntSource(freeze->getOperand(0),
                                                function, global, width,
                                                visited);
    }
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
      if (phi->getNumIncomingValues() == 0) {
        return true;
      }
      for (unsigned index = 0; index < phi->getNumIncomingValues(); ++index) {
        if (valueMayHaveRealSecondaryIntSource(
                phi->getIncomingValue(index), function, global, width,
                visited)) {
          return true;
        }
      }
      return false;
    }
    if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
      return valueMayHaveRealSecondaryIntSource(
                 select->getTrueValue(), function, global, width,
                 visited) ||
             valueMayHaveRealSecondaryIntSource(
                 select->getFalseValue(), function, global, width, visited);
    }
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
      switch (binary->getOpcode()) {
      case llvm::Instruction::And: {
        auto isZeroConstant = [](llvm::Value *operand) {
          auto *constant = llvm::dyn_cast<llvm::ConstantInt>(operand);
          return constant != nullptr && constant->isZero();
        };
        if (isZeroConstant(binary->getOperand(0)) ||
            isZeroConstant(binary->getOperand(1))) {
          // `x & 0` 是本地常量 0 定义，不是入口/clobber 透传。
          return true;
        }
        bool lhsConstant = llvm::isa<llvm::Constant>(binary->getOperand(0));
        bool rhsConstant = llvm::isa<llvm::Constant>(binary->getOperand(1));
        if (lhsConstant && !rhsConstant) {
          return valueMayHaveRealSecondaryIntSource(
              binary->getOperand(1), function, global, width, visited);
        }
        if (!lhsConstant && rhsConstant) {
          return valueMayHaveRealSecondaryIntSource(
              binary->getOperand(0), function, global, width, visited);
        }
        return true;
      }
      case llvm::Instruction::LShr:
        if (llvm::isa<llvm::Constant>(binary->getOperand(1))) {
          return valueMayHaveRealSecondaryIntSource(
              binary->getOperand(0), function, global, width, visited);
        }
        return true;
      case llvm::Instruction::Or: {
        auto isZeroConstant = [](llvm::Value *operand) {
          auto *constant = llvm::dyn_cast<llvm::ConstantInt>(operand);
          return constant != nullptr && constant->isZero();
        };
        if (isZeroConstant(binary->getOperand(0))) {
          return valueMayHaveRealSecondaryIntSource(
              binary->getOperand(1), function, global, width, visited);
        }
        if (isZeroConstant(binary->getOperand(1))) {
          return valueMayHaveRealSecondaryIntSource(
              binary->getOperand(0), function, global, width, visited);
        }
        return true;
      }
      case llvm::Instruction::Shl: {
        auto *shift =
            llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
        if (shift != nullptr && shift->isZero()) {
          return valueMayHaveRealSecondaryIntSource(
              binary->getOperand(0), function, global, width, visited);
        }
        return true;
      }
      default:
        return true;
      }
    }
    auto *call = llvm::dyn_cast<llvm::CallInst>(value);
    if (call == nullptr) {
      return true;
    }
    std::optional<NativeRegisterBoundaryInfo> boundary =
        parseNativeRegisterBoundary(*call);
    if (!boundary) {
      return true;
    }
    if (boundary->Kind == NativeRegisterBoundaryKind::Entry) {
      return boundary->Global != global;
    }
    if (boundary->Kind != NativeRegisterBoundaryKind::CallOut ||
        boundary->Global != global) {
      return true;
    }
    llvm::CallBase *owner = ownerOf(*call, *boundary);
    if (owner == nullptr || owner->getFunction() != &function) {
      return true;
    }
    llvm::Function *callee = owner->getCalledFunction();
    if (callee == nullptr || callee->isDeclaration()) {
      llvm::APInt preserved = preservedMaskForCall(owner, global, width);
      if (!preserved.isZero()) {
        if (width == 0) {
          return true;
        }
        if (preserved == llvm::APInt::getAllOnes(width)) {
          return valueMayHaveRealSecondaryIntSource(
              boundary->Value, function, global, width, visited);
        }
        return true;
      }
    }
    if (callee == nullptr) {
      if (width == 0) {
        return true;
      }
      if (std::optional<llvm::APInt> hintMask =
              indirectHintReturnMask(owner, global, width)) {
        return !normalizeMask(*hintMask, width).isZero();
      }
      return true;
    }
    if (callee->isDeclaration()) {
      if (Prototypes == nullptr) {
        return true;
      }
      const NativeExternalPrototype *prototype =
          lookupNativeExternalPrototype(*Prototypes, callee->getName());
      if (prototype == nullptr) {
        return true;
      }
      return !externalPrototypeReturnsNonSecondaryInt(
          *prototype, Abi, Module.getDataLayout().getPointerSize());
    }
    const SummaryRegisterFact *fact = factFor(callee, global);
    if (fact == nullptr) {
      return true;
    }
    llvm::APInt defined = normalizeMask(fact->MayBeDefinedMask, width);
    if (defined.isZero()) {
      return valueMayHaveRealSecondaryIntSource(boundary->Value, function,
                                                global, width, visited);
    }
    if (stateMaySecondaryInt(callee, global)) {
      return true;
    }
    llvm::APInt throughBits = llvm::APInt::getAllOnes(width) & ~defined;
    llvm::APInt mayEntry = normalizeMask(fact->MayBeEntryMask, width);
    if (!throughBits.isZero() && !mayEntry.isZero()) {
      if (valueMayHaveRealSecondaryIntSource(boundary->Value, function,
                                             global, width, visited)) {
        return true;
      }
    }
    return false;
  }

  ExitOriginFunctionState zeroStateFor(llvm::Function &function) const {
    ExitOriginFunctionState out;
    for (const RegisterUnit *unitPtr : unitsInNameOrder(Units)) {
      const RegisterUnit &unit = *unitPtr;
      if (IgnoredRegisters.count(unit.Name) != 0) {
        continue;
      }
      llvm::GlobalVariable *global = unitPtr->Global;
      if (globalWidth(global, Units) == 0) {
        continue;
      }
      if (!isNonAbiClobberRegister(unit.Name) &&
          !isFloatAbiOutputUnit(Abi, unit.Name) &&
          !isSecondaryIntegerAbiOutputUnit(Abi, unit.Name)) {
        continue;
      }
      out.Registers.emplace(global, ExitOriginState{});
    }
    return out;
  }

  ExitOriginFunctionState
  solveExitOriginsForFunction(llvm::Function &function) {
    ExitOriginFunctionState out;
    ExitOriginFunctionIndex &index = indexFor(function);
    auto &staticInfoMap = StaticInfos[&function];
    for (const RegisterUnit *unitPtr : unitsInNameOrder(Units)) {
      const RegisterUnit &unit = *unitPtr;
      if (IgnoredRegisters.count(unit.Name) != 0) {
        continue;
      }
      llvm::GlobalVariable *global = unitPtr->Global;
      unsigned width = globalWidth(global, Units);
      if (width == 0) {
        continue;
      }
      bool nonAbiApplicable = isNonAbiClobberRegister(unit.Name);
      bool floatApplicable = isFloatAbiOutputUnit(Abi, unit.Name);
      bool secondaryIntApplicable =
          isSecondaryIntegerAbiOutputUnit(Abi, unit.Name);
      if (!nonAbiApplicable && !floatApplicable && !secondaryIntApplicable) {
        continue;
      }
      ExitOriginStaticInfo staticInfo;
      bool sourceMayNonAbi = false;
      bool sourceMayFloat = false;
      bool sourceMaySecondaryInt = false;
      auto exitsIt = index.ExitsByGlobal.find(global);
      if (exitsIt != index.ExitsByGlobal.end()) {
        for (llvm::CallInst *node : exitsIt->second) {
          std::optional<NativeRegisterBoundaryInfo> boundary =
              parseNativeRegisterBoundary(*node);
          if (!boundary || boundary->Global != global ||
              boundary->BitWidth == 0) {
            continue;
          }
          staticInfo.HasExit = true;
          if (!exitBoundaryIsDirectSelfRecursive(*node, *boundary,
                                                 function)) {
            staticInfo.HasNonSelfRecursiveExit = true;
          }
          if (nonAbiApplicable && !sourceMayNonAbi) {
            std::set<const llvm::Value *> visited;
            if (valueMayHaveRealNonAbiSource(boundary->Value, function,
                                             global, width, visited)) {
              sourceMayNonAbi = true;
            }
          }
          if (floatApplicable && !sourceMayFloat) {
            std::set<const llvm::Value *> visited;
            if (valueMayHaveRealFloatSource(boundary->Value, function,
                                            global, width, visited)) {
              sourceMayFloat = true;
            }
          }
          if (secondaryIntApplicable && !sourceMaySecondaryInt) {
            std::set<const llvm::Value *> visited;
            if (valueMayHaveRealSecondaryIntSource(boundary->Value, function,
                                                   global, width, visited)) {
              sourceMaySecondaryInt = true;
            }
          }
        }
      }
      staticInfoMap[global] = staticInfo;
      ExitOriginState state;
      if (nonAbiApplicable) {
        state.MayHaveRealNonAbiSource =
            !staticInfo.HasExit || !staticInfo.HasNonSelfRecursiveExit ||
            sourceMayNonAbi;
      }
      if (floatApplicable) {
        state.MayHaveRealFloatSource =
            staticInfo.HasExit &&
            (sourceMayFloat || !staticInfo.HasNonSelfRecursiveExit);
      }
      if (secondaryIntApplicable) {
        state.MayHaveRealSecondaryIntSource =
            staticInfo.HasExit &&
            (sourceMaySecondaryInt || !staticInfo.HasNonSelfRecursiveExit);
      }
      out.Registers.emplace(global, state);
    }
    return out;
  }

  void solve() {
    CallGraphOrder graph =
        buildCallGraphOrder(Module, [](llvm::Function &) { return true; });
    for (const std::vector<llvm::Function *> &component : graph.Sccs) {
      if (component.size() == 1) {
        llvm::Function *function = component.front();
        bool selfRecursive = false;
        auto calleesIt = graph.Callees.find(function);
        if (calleesIt != graph.Callees.end()) {
          for (llvm::Function *callee : calleesIt->second) {
            if (callee == function) {
              selfRecursive = true;
              break;
            }
          }
        }
        if (!selfRecursive) {
          States[function] = solveExitOriginsForFunction(*function);
          continue;
        }
      }
      for (llvm::Function *function : component) {
        States[function] = zeroStateFor(*function);
      }
      std::set<llvm::Function *> componentSet(component.begin(),
                                               component.end());
      std::map<llvm::Function *, std::vector<llvm::Function *>> callers;
      for (llvm::Function *function : component) {
        auto calleesIt = graph.Callees.find(function);
        if (calleesIt == graph.Callees.end()) {
          continue;
        }
        for (llvm::Function *callee : calleesIt->second) {
          if (componentSet.count(callee) != 0) {
            callers[callee].push_back(function);
          }
        }
      }
      std::deque<llvm::Function *> worklist;
      std::set<llvm::Function *> inWorklist;
      for (llvm::Function *function : component) {
        worklist.push_back(function);
        inWorklist.insert(function);
      }
      std::map<llvm::Function *, unsigned> solveRounds;
      const size_t maxSccSteps =
          std::max<size_t>(component.size() * 16, 128);
      size_t sccSteps = 0;
      bool sccOverflow = false;
      while (!worklist.empty()) {
        if (++sccSteps > maxSccSteps) {
          sccOverflow = true;
          break;
        }
        llvm::Function *function = worklist.front();
        worklist.pop_front();
        inWorklist.erase(function);
        unsigned &round = solveRounds[function];
        if (round >= 32) {
          sccOverflow = true;
          break;
        }
        ++round;
        ExitOriginFunctionState state = solveExitOriginsForFunction(*function);
        if (state == States[function]) {
          continue;
        }
        States[function] = std::move(state);
        auto callersIt = callers.find(function);
        if (callersIt == callers.end()) {
          continue;
        }
        for (llvm::Function *caller : callersIt->second) {
          if (inWorklist.insert(caller).second) {
            worklist.push_back(caller);
          }
        }
      }
      if (sccOverflow) {
        for (llvm::Function *function : component) {
          // 先算一遍以填好 HasExit/HasNonSelfRecursiveExit 静态信息，再统一
          // 把两个 May 来源标志置 true，保证溢出回退对已存在出口是保守的。
          (void)solveExitOriginsForFunction(*function);
          for (auto &[global, state] : States[function].Registers) {
            (void)global;
            state.MayHaveRealNonAbiSource = true;
            state.MayHaveRealFloatSource = true;
            state.MayHaveRealSecondaryIntSource = true;
          }
        }
      }
    }
  }

  void applyToFacts() {
    for (auto &[function, functionFacts] : Facts) {
      if (function == nullptr || function->isDeclaration()) {
        continue;
      }
      auto stateFnIt = States.find(function);
      auto staticFnIt = StaticInfos.find(function);
      for (auto &[name, fact] : functionFacts.Registers) {
        if (IgnoredRegisters.count(name) != 0) {
          continue;
        }
        const RegisterUnit *unit = unitByName(Units, name);
        if (unit == nullptr || unit->Global == nullptr) {
          continue;
        }
        bool nonAbiApplicable = isNonAbiClobberRegister(name);
        bool floatApplicable = isFloatAbiOutputUnit(Abi, name);
        bool secondaryIntApplicable =
            isSecondaryIntegerAbiOutputUnit(Abi, name);
        if (!nonAbiApplicable && !floatApplicable && !secondaryIntApplicable) {
          continue;
        }
        ExitOriginState state;
        if (stateFnIt != States.end()) {
          auto regIt = stateFnIt->second.Registers.find(unit->Global);
          if (regIt != stateFnIt->second.Registers.end()) {
            state = regIt->second;
          }
        }
        ExitOriginStaticInfo staticInfo;
        if (staticFnIt != StaticInfos.end()) {
          auto infoIt = staticFnIt->second.find(unit->Global);
          if (infoIt != staticFnIt->second.end()) {
            staticInfo = infoIt->second;
          }
        }
        if (nonAbiApplicable) {
          fact.ExitOnlyNonAbiClobberOrEntry =
              staticInfo.HasExit && staticInfo.HasNonSelfRecursiveExit &&
              !state.MayHaveRealNonAbiSource;
        }
        if (floatApplicable) {
          fact.ExitOnlyNonFloatClobberOrEntry =
              !staticInfo.HasExit ||
              (staticInfo.HasNonSelfRecursiveExit &&
               !state.MayHaveRealFloatSource);
        }
        if (secondaryIntApplicable) {
          fact.ExitOnlySecondaryIntClobberOrEntry =
              !staticInfo.HasExit ||
              (staticInfo.HasNonSelfRecursiveExit &&
               !state.MayHaveRealSecondaryIntSource);
        }
        fact.HasExitOriginFacts = true;
      }
    }
  }
};

llvm::MDNode *registerNameNode(llvm::LLVMContext &context,
                               const RegisterUnit &unit) {
  llvm::Metadata *fields[] = {
      llvm::MDString::get(context, "name=" + unit.Name)};
  return llvm::MDNode::get(context, fields);
}

llvm::MDNode *registerSummaryNode(llvm::LLVMContext &context,
                                  const RegisterUnit &unit,
                                  const SummaryRegisterFact &fact,
                                  bool liveOut) {
  bool useNonZero = maskNonZero(fact.MayUseEntryMask) ||
                    (fact.MayUseEntryMask.getBitWidth() == 0 &&
                     fact.MayUseEntry);
  bool entryNonZero = maskNonZero(fact.MayBeEntryMask) ||
                      (fact.MayBeEntryMask.getBitWidth() == 0 &&
                       fact.MayBeEntry);
  bool definedNonZero = maskNonZero(fact.MayBeDefinedMask) ||
                        (fact.MayBeDefinedMask.getBitWidth() == 0 &&
                         fact.MayBeDefined);
  std::vector<llvm::Metadata *> fields{
      llvm::MDString::get(context, "name=" + unit.Name),
      llvm::MDString::get(context,
                          std::string("may_use_entry=") +
                              (useNonZero ? "true" : "false")),
      llvm::MDString::get(
          context, "may_use_entry_mask=0x" + hexMask(fact.MayUseEntryMask)),
      llvm::MDString::get(context,
                          std::string("may_be_entry=") +
                              (entryNonZero ? "true" : "false")),
      llvm::MDString::get(
          context, "may_be_entry_mask=0x" + hexMask(fact.MayBeEntryMask)),
      llvm::MDString::get(context,
                          std::string("may_be_defined=") +
                              (definedNonZero ? "true" : "false")),
      llvm::MDString::get(
          context, "may_be_defined_mask=0x" +
                       hexMask(fact.MayBeDefinedMask)),
      llvm::MDString::get(context,
                          std::string("live_out=") +
                              (liveOut ? "true" : "false")),
  };
  if (maskNonZero(fact.LiveInMask)) {
    fields.push_back(llvm::MDString::get(
        context, "live_in_mask=0x" + hexMask(fact.LiveInMask)));
  }
  if (maskNonZero(fact.LiveOutMask)) {
    fields.push_back(llvm::MDString::get(
        context, "live_out_mask=0x" + hexMask(fact.LiveOutMask)));
  }
  if (maskNonZero(fact.ReturnEntryMask)) {
    fields.push_back(llvm::MDString::get(
        context, "return_entry_mask=0x" + hexMask(fact.ReturnEntryMask)));
  }
  if (fact.HasExitOriginFacts) {
    fields.push_back(
        llvm::MDString::get(context, "exit_origin_facts=true"));
    if (fact.ExitOnlyNonAbiClobberOrEntry) {
      fields.push_back(llvm::MDString::get(
          context, "exit_only_non_abi_clobber=true"));
    }
    if (fact.ExitOnlyNonFloatClobberOrEntry) {
      fields.push_back(llvm::MDString::get(
          context, "exit_only_non_float_clobber=true"));
    }
    if (fact.ExitOnlySecondaryIntClobberOrEntry) {
      fields.push_back(llvm::MDString::get(
          context, "exit_only_secondary_int_clobber=true"));
    }
  }
  return llvm::MDNode::get(context, fields);
}

} // namespace

llvm::APInt explicitPrototypeReturnMask(
    const NativeExternalPrototype &prototype,
    llvm::GlobalVariable *global, unsigned regWidth,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi, llvm::Module &module) {
  if (regWidth == 0 || global == nullptr || prototype.NoReturn) {
    return regWidth == 0 ? llvm::APInt() : llvm::APInt(regWidth, 0);
  }
  llvm::APInt mask(regWidth, 0);
  if (!prototype.ReturnSlots.empty()) {
    std::vector<std::string> integerOutputRegisters;
    integerOutputRegisters.reserve(abi.IntegerOutputsInOrder.size());
    for (const AbiFacts::RegisterSlot &output : abi.IntegerOutputsInOrder) {
      integerOutputRegisters.push_back(output.UnitName);
    }
    for (const NativeRegisterSlotSpec &spec : prototype.ReturnSlots) {
      NativeRegisterSlotSpec mapped = spec;
      mapped.Register = mapLegacyX86ReturnRegisterForAbi(
          spec.Register, integerOutputRegisters);
      std::optional<NativeSignatureSlot> slot =
          explicitRegisterSlot(mapped, units, module);
      if (!slot && mapped.Register != spec.Register) {
        slot = explicitRegisterSlot(spec, units, module);
      }
      if (!slot || slot->Unit == nullptr || slot->Unit->Global != global) {
        continue;
      }
      mask |= prototypeSlotRangeMask(regWidth, slot->OffsetBits,
                                     slot->SizeBits);
    }
    return mask;
  }
  if (!prototype.TypedReturn.has_value()) {
    return mask;
  }
  const NativeExternalPrototype::ValueType type = *prototype.TypedReturn;
  const AbiFacts::RegisterSlot *returnSlot = nullptr;
  if (isIntegerPrototypeReturnType(type)) {
    if (!abi.IntegerOutputsInOrder.empty()) {
      returnSlot = &abi.IntegerOutputsInOrder.front();
    }
  } else if (type == NativeExternalPrototype::ValueType::LongDouble) {
    for (const AbiFacts::RegisterSlot &slot : abi.FloatOutputsInOrder) {
      if (slot.UnitName == "ST0" &&
          resolveRegisterUnitByName(units, slot.UnitName) != nullptr) {
        returnSlot = &slot;
        break;
      }
    }
    // AArch64 AAPCS64 returns IEEE binary128 long double in q0/z0[0:128).
    // Mirror typedReturnSlot: without ST0, use the 128-bit float output slot
    // instead of dropping the return mask and treating z0 as preserved.
    if (returnSlot == nullptr && !abi.FloatOutputsInOrder.empty() &&
        abi.FloatOutputsInOrder.front().SizeBits == 128) {
      returnSlot = &abi.FloatOutputsInOrder.front();
    }
  } else if (!abi.FloatOutputsInOrder.empty()) {
    returnSlot = &abi.FloatOutputsInOrder.front();
  }
  if (returnSlot == nullptr || returnSlot->UnitName.empty()) {
    return mask;
  }
  const RegisterUnit *unit =
      resolveRegisterUnitByName(units, returnSlot->UnitName);
  if (unit == nullptr || unit->Global != global) {
    return mask;
  }
  unsigned offset = returnSlot->OffsetBits;
  if (offset >= regWidth) {
    return mask;
  }
  unsigned typeWidth =
      static_cast<unsigned>(llvmTypeForKnownValue(module, type)
                                ->getScalarSizeInBits());
  if (type == NativeExternalPrototype::ValueType::LongDouble &&
      returnSlot->UnitName != "ST0") {
    // AArch64 q0/z0[0:128) fallback: long double is binary128, not x86_fp80.
    typeWidth = 128;
  }
  unsigned width = typeWidth;
  if (isIntegerPrototypeReturnType(type) && returnSlot->SizeBits != 0) {
    width = returnSlot->SizeBits;
  }
  return prototypeSlotRangeMask(regWidth, offset,
                                std::min<unsigned>(
                                    width, regWidth - offset));
}

void populateLocalSsaExitOriginFacts(
    llvm::Module &module,
    std::map<llvm::Function *, FunctionSummaryFacts> &facts,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi,
    const NativeExternalPrototypeMap *prototypes,
    const std::set<std::string> &ignoredRegisters,
    llvm::ArrayRef<NativeCallsiteHint> callsiteHints,
    const std::map<std::string, std::vector<NativeRegisterSlotSpec>>
        *functionPreserves,
    const std::map<std::string, NativeSignaturePin> *pinnedSignatures) {
  ExitOriginSolver solver(module, facts, units, abi, prototypes,
                          ignoredRegisters, callsiteHints, functionPreserves,
                          pinnedSignatures);
  solver.solve();
  solver.applyToFacts();
}

std::map<llvm::Function *, FunctionSummaryFacts>
computeLocalSsaEffectSummary(
    llvm::Module &module,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi,
    const LocalSsaEffectSummaryOptions &options) {
  SummarySolver solver(module, units, abi, options);
  solver.solve();

  std::map<llvm::Function *, FunctionSummaryFacts> result;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    auto effectIt = solver.Effects.find(&function);
    if (effectIt == solver.Effects.end()) {
      continue;
    }
    FunctionSummaryFacts facts;
    facts.NoReturn = effectIt->second.NoReturn;
    for (const RegisterUnit *unitPtr : unitsInNameOrder(units)) {
      const RegisterUnit &unit = *unitPtr;
      if (options.IgnoredRegisters.count(unit.Name) != 0) {
        continue;
      }
      llvm::GlobalVariable *global = unitPtr->Global;
      unsigned width = solver.registerWidth(global);
      if (width == 0) {
        continue;
      }
      CellMasks cell{zeroMask(width), allOnes(width), zeroMask(width)};
      auto regIt = effectIt->second.Registers.find(global);
      if (regIt != effectIt->second.Registers.end()) {
        cell = regIt->second;
      }
      SummaryRegisterFact fact;
      fact.MayBeDefinedMask = normalizeMask(cell.Def, width);
      fact.MayBeEntryMask = normalizeMask(cell.Entry, width);
      fact.MayUseEntryMask = normalizeMask(cell.Use, width);
      fact.RawMayUseEntryMask = fact.MayUseEntryMask;
      fact.LiveInMask = zeroMask(width);
      fact.LiveOutMask = zeroMask(width);
      fact.ReturnEntryMask = zeroMask(width);
      fact.MayUseEntry = maskNonZero(fact.MayUseEntryMask);
      fact.MayBeEntry = maskNonZero(fact.MayBeEntryMask);
      fact.MayBeDefined = maskNonZero(fact.MayBeDefinedMask);
      fact.LiveOut = false;
      facts.Registers.emplace(unit.Name, std::move(fact));
    }
    result.emplace(&function, std::move(facts));
  }
  if (!options.AbiInputsOnly && options.TargetFunctions == nullptr) {
    populateLocalSsaExitOriginFacts(module, result, units, abi,
                                    options.Prototypes,
                                    options.IgnoredRegisters,
                                    options.CallsiteHints,
                                    &options.FunctionPreserves,
                                    &options.PinnedSignatures);
  }
  return result;
}

void attachLocalSsaEffectSummaryMetadata(
    llvm::Module &module,
    const std::map<llvm::Function *, FunctionSummaryFacts> &facts,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi,
    const std::set<std::string> &ignoredRegisters) {
  llvm::LLVMContext &context = module.getContext();
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    auto factsIt = facts.find(&function);
    if (factsIt == facts.end()) {
      continue;
    }
    const FunctionSummaryFacts &functionFacts = factsIt->second;
    std::vector<llvm::Metadata *> all;
    std::vector<llvm::Metadata *> reads;
    std::vector<llvm::Metadata *> preserves;
    std::vector<llvm::Metadata *> modifies;
    std::vector<llvm::Metadata *> liveReturns;
    for (const RegisterUnit *unitPtr : unitsInNameOrder(units)) {
      const RegisterUnit &unit = *unitPtr;
      if (ignoredRegisters.count(unit.Name) != 0) {
        continue;
      }
      llvm::GlobalVariable *global = unitPtr->Global;
      unsigned width = globalWidth(global, units);
      SummaryRegisterFact fact;
      auto regIt = functionFacts.Registers.find(unit.Name);
      if (regIt != functionFacts.Registers.end()) {
        fact = regIt->second;
      } else {
        fact.MayBeEntryMask = allOnes(width);
        fact.MayBeEntry = maskNonZero(fact.MayBeEntryMask);
      }
      llvm::APInt defMask = normalizeMask(fact.MayBeDefinedMask, width);
      llvm::APInt entryMask = normalizeMask(fact.MayBeEntryMask, width);
      llvm::APInt useMask = normalizeMask(fact.MayUseEntryMask, width);
      fact.MayBeDefinedMask = defMask;
      fact.MayBeEntryMask = entryMask;
      fact.MayUseEntryMask = useMask;
      bool liveOut = fact.LiveOut || maskNonZero(fact.LiveOutMask);
      bool useNonZero = maskNonZero(useMask);
      bool entryNonZero = maskNonZero(entryMask);
      bool definedNonZero = maskNonZero(defMask);
      all.push_back(
          registerSummaryNode(context, unit, fact, liveOut));
      if (useNonZero) {
        reads.push_back(registerNameNode(context, unit));
      }
      if (entryNonZero && defMask.isZero()) {
        preserves.push_back(registerNameNode(context, unit));
      }
      if (definedNonZero) {
        modifies.push_back(registerNameNode(context, unit));
      }
      if (liveOut && definedNonZero &&
          abi.Outputs.count(unit.Name) != 0) {
        liveReturns.push_back(registerNameNode(context, unit));
      }
    }
    function.setMetadata("notdec.register.summary",
                         llvm::MDNode::get(context, all));
    function.setMetadata("notdec.register.summary.may_use_entry",
                         llvm::MDNode::get(context, reads));
    function.setMetadata("notdec.register.summary.preserves",
                         llvm::MDNode::get(context, preserves));
    function.setMetadata("notdec.register.summary.modifies",
                         llvm::MDNode::get(context, modifies));
    function.setMetadata("notdec.register.summary.live_returns",
                         llvm::MDNode::get(context, liveReturns));
    if (functionFacts.NoReturn) {
      function.addFnAttr(llvm::Attribute::NoReturn);
      function.setMetadata("notdec.register.summary.noreturn",
                           llvm::MDNode::get(context, {}));
    } else {
      function.removeFnAttr(llvm::Attribute::NoReturn);
      function.setMetadata("notdec.register.summary.noreturn", nullptr);
    }
  }
}

} // namespace notdec::bin2llvm
