#include "RegisterInterfaceRewriteInternal.h"

#include "notdec-bin2llvm/core/NativePipelineSpec.h"
#include "notdec-bin2llvm/passes/stack/NativeFrameUtils.h"

namespace notdec::bin2llvm {

namespace interface_rewrite_detail {


// 计算"alloca 指针 + 常量偏移"的字节偏移；解析不出来返回 false。
// 整数形态的帧地址（lifter 的 `ptrtoint(gep)` 链）：`add/sub` 常量偏移、
// `ptrtoint(帧指针)` 都能折回 (frame, offset)。用于穿透 ptrtoint/inttoptr。
// 具体解析规则统一委托公共底座 NativeFrameUtils。
bool constantAllocaOffset(llvm::Value *pointer, const llvm::AllocaInst *alloca,
                          int64_t &offset) {
  return resolveConstantAllocaOffset(pointer, alloca, offset);
}

bool integerFrameOffset(llvm::Value *value, const llvm::AllocaInst *alloca,
                        int64_t &offset) {
  return resolveIntegerFrameOffset(value, alloca, offset);
}

// 已证保留的 callee-saved 寄存器：ABI 声明为 unaffected，且 Phase 2 的
// 被观察位事实证明该函数不改写它（MayBeDefined=0）。默认模式只要求低 8 位
// 没有作为入口值被使用（中段/高位读不会成为形参）；sound 模式要求整寄存器
// MayUseEntry=0。只有这类寄存器的入口保存链才可以当作死保存清理。
std::map<std::string, std::map<std::string, llvm::APInt>>
collectPreservedCalleeSavedRegisters(const AbiFacts &abi,
                                     const NativeRegisterDemandSummary &demand,
                                     bool sound) {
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


// 逃逸指针直接指到的槽不能被当作死保存删掉。区间按 [offset, offset+size)
// 判断；escape 偏移落在这个区间内即保护整条 store。
bool storeRangeContainsEscapedPointer(
    const std::pair<int64_t, uint64_t> &range,
    llvm::ArrayRef<int64_t> escapedPtrOffsets) {
  if (range.second == 0) {
    return false;
  }
  const __int128 begin = range.first;
  const __int128 end = begin + static_cast<__int128>(range.second);
  for (int64_t offset : escapedPtrOffsets) {
    const __int128 escaped = offset;
    if (escaped >= begin && escaped < end) {
      return true;
    }
  }
  return false;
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
  bool sawVolatileOrAtomic = false;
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
          !nativeByteRangesOverlap(begin, storeSize, loadOffset, loadSize)) {
        continue;
      }
      if (store->isVolatile() || store->isAtomic()) {
        // volatile/atomic 写不是纯保存链的一部分，无法证明到达写完全封闭。
        sawVolatileOrAtomic = true;
        return false;
      }
      sawStore = true;
      outReachingStores.push_back(store);
      const __int128 storeBegin = begin;
      const __int128 storeEnd =
          storeBegin + static_cast<__int128>(storeSize);
      const __int128 loadBegin = loadOffset;
      const __int128 loadEnd =
          loadBegin + static_cast<__int128>(loadSize);
      const __int128 overlapBegin = std::max(storeBegin, loadBegin);
      const __int128 overlapEnd = std::min(storeEnd, loadEnd);
      for (__int128 byte = overlapBegin; byte < overlapEnd; ++byte) {
        mask &= ~(1ULL << static_cast<unsigned>(byte - loadBegin));
      }
      if (mask == 0) {
        return true;
      }
    }
    return false;
  };

  uint64_t mask = initialMask;
  bool covered = scanBlock(load.getParent(), &load, mask);
  if (sawVolatileOrAtomic) {
    return false;
  }
  if (covered) {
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
    bool blockCovered = scanBlock(block, nullptr, currentMask);
    if (sawVolatileOrAtomic) {
      return false;
    }
    if (blockCovered) {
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

struct RegisterParamMeta {
  llvm::GlobalVariable *Global = nullptr;
  unsigned OffsetBits = 0;
  unsigned SizeBits = 0;
};

// 解析函数级 !notdec.register.params。只接受 5 操作数 MDNode 且字段合法的
// 寄存器槽；栈槽、重复 argIndex、歧义名称或类型/位宽不匹配的条目保守丢弃。
llvm::DenseMap<unsigned, RegisterParamMeta>
collectRegisterParamMeta(
    llvm::Function &function,
    const std::map<std::string, llvm::GlobalVariable *> &unitNameToGlobal,
    const llvm::SmallPtrSetImpl<const llvm::GlobalVariable *> &liveGlobals) {
  llvm::DenseMap<unsigned, RegisterParamMeta> result;
  llvm::MDNode *metadata = function.getMetadata("notdec.register.params");
  if (metadata == nullptr) {
    return result;
  }
  auto readUnsigned = [](const llvm::MDOperand &operand,
                         unsigned &out) -> bool {
    auto *constant =
        llvm::dyn_cast_or_null<llvm::ConstantAsMetadata>(operand.get());
    if (constant == nullptr) {
      return false;
    }
    auto *integer = llvm::dyn_cast<llvm::ConstantInt>(constant->getValue());
    if (integer == nullptr) {
      return false;
    }
    const llvm::APInt &value = integer->getValue();
    if (value.isNegative() || value.getActiveBits() > 32) {
      return false;
    }
    out = static_cast<unsigned>(
        value.getLimitedValue(std::numeric_limits<unsigned>::max()));
    return true;
  };
  std::set<unsigned> seenIndices;
  std::set<unsigned> duplicateIndices;
  // 先预扫所有 index 可解析的条目（哪怕其余字段畸形），重复 argIndex 一律
  // 拒绝，避免畸形条目只被跳过而放行同索引的另一条合法条目。
  for (const llvm::MDOperand &operand : metadata->operands()) {
    auto *entry = llvm::dyn_cast_or_null<llvm::MDNode>(operand.get());
    if (entry == nullptr || entry->getNumOperands() == 0) {
      continue;
    }
    unsigned index = 0;
    if (!readUnsigned(entry->getOperand(0), index)) {
      continue;
    }
    if (!seenIndices.insert(index).second) {
      duplicateIndices.insert(index);
    }
  }
  for (const llvm::MDOperand &operand : metadata->operands()) {
    auto *entry = llvm::dyn_cast_or_null<llvm::MDNode>(operand.get());
    if (entry == nullptr || entry->getNumOperands() != 5) {
      continue;
    }
    unsigned index = 0;
    if (!readUnsigned(entry->getOperand(0), index)) {
      continue;
    }
    if (duplicateIndices.count(index) != 0) {
      continue;
    }
    unsigned kind = 0;
    unsigned offsetBits = 0;
    unsigned sizeBits = 0;
    if (!readUnsigned(entry->getOperand(1), kind) ||
        !readUnsigned(entry->getOperand(3), offsetBits) ||
        !readUnsigned(entry->getOperand(4), sizeBits)) {
      continue;
    }
    if (kind != static_cast<unsigned>(
                    NativeSignatureSlotKind::IntegerRegister) &&
        kind != static_cast<unsigned>(
                    NativeSignatureSlotKind::FloatRegister)) {
      continue;
    }
    auto *unitNameNode =
        llvm::dyn_cast_or_null<llvm::MDString>(entry->getOperand(2).get());
    if (unitNameNode == nullptr || index >= function.arg_size()) {
      continue;
    }
    auto *argIntegerType = llvm::dyn_cast<llvm::IntegerType>(
        function.getArg(index)->getType());
    if (argIntegerType == nullptr || sizeBits == 0 ||
        argIntegerType->getBitWidth() != sizeBits) {
      continue;
    }
    const std::string wantedUnitName = unitNameNode->getString().str();
    auto globalIt = unitNameToGlobal.find(wantedUnitName);
    if (globalIt == unitNameToGlobal.end() || globalIt->second == nullptr) {
      continue;
    }
    llvm::GlobalVariable *matchedGlobal = globalIt->second;
    if (liveGlobals.count(matchedGlobal) == 0) {
      continue;
    }
    // Units 在早期快照里可能还保留已经删除的声明全局；只有仍挂在模块中的
    // 全局才能安全解引用，且元数据名字必须与存活对象一致。
    if (matchedGlobal->getMetadata("notdec.register") == nullptr ||
        unitName(*matchedGlobal) != wantedUnitName) {
      continue;
    }
    auto *registerType =
        llvm::dyn_cast<llvm::IntegerType>(matchedGlobal->getValueType());
    if (registerType == nullptr || registerType->getBitWidth() == 0) {
      continue;
    }
    unsigned fullWidth = registerType->getBitWidth();
    if (offsetBits > fullWidth || sizeBits > fullWidth - offsetBits) {
      continue;
    }
    result.try_emplace(index,
                       RegisterParamMeta{matchedGlobal, offsetBits, sizeBits});
  }
  return result;
}

// 识别 Phase 3 位精确拆拼重组表达式：整型纯 Or 树，每个叶子只能是
// `zext(notdec.partial_read(@G, off, width))` 或 `shl(zext(partial_read), off)`，
// 或者对应的 `zext(%arg)` / `shl(zext(%arg), off)`（`%arg` 必须由
// `!notdec.register.params` 精确映射到同一寄存器全宽切片）。只有所有叶子
// 解析为同一已证保留寄存器 G、至少同时含一个 partial_read 叶和一个参数叶、
// 各位段两两不重叠且精确覆盖 [0, exprWidth) 全部位、preservedMask 为全 1 时，
// 才把整个表达式作为原子 ValidLeaf 返回。任何不符合该精确形态的节点都返回
// NotALeaf，让 CalleeSavedSaveAnalysis 沿原有 Or/load/partial_read 路径继续。
CalleeSavedLeafMatch matchPreservedSplitEntryReassembly(
    llvm::Value *candidate, const llvm::Function &function,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const std::map<std::string, llvm::APInt> &preserved,
    const llvm::DenseMap<unsigned, RegisterParamMeta> &paramMetaByArg,
    unsigned maxObservedBits) {
  auto *root = llvm::dyn_cast_or_null<llvm::BinaryOperator>(candidate);
  if (root == nullptr || root->getOpcode() != llvm::Instruction::Or ||
      !root->getType()->isIntegerTy()) {
    return {};
  }
  const unsigned exprWidth = root->getType()->getIntegerBitWidth();
  if (exprWidth == 0) {
    return {};
  }
  // 该表达式必须把寄存器全宽保存槽完整覆盖；更窄观察位宽意味着外层有截断/
  // 掩码等非重组包装，不能当作原子全宽保存。
  if (maxObservedBits != 0 && maxObservedBits != exprWidth) {
    return {};
  }

  constexpr unsigned kMaxSplitOrDepth = 32;
  constexpr unsigned kMaxSplitOrNodes = 32;
  llvm::SmallVector<llvm::Value *, 8> leaves;
  unsigned visitedNodes = 0;
  auto flattenOr = [&](auto &&self, llvm::Value *node,
                       unsigned depth) -> bool {
    if (node == nullptr || depth > kMaxSplitOrDepth ||
        visitedNodes >= kMaxSplitOrNodes) {
      return false;
    }
    ++visitedNodes;
    // 零常量 `or(x, 0)` 是恒等操作，跳过；非零常量和其他常量直接拒绝。
    if (auto *constant = llvm::dyn_cast<llvm::ConstantInt>(node)) {
      return constant->isZero();
    }
    if (llvm::isa<llvm::Constant>(node)) {
      return false;
    }
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(node)) {
      if (binary->getOpcode() == llvm::Instruction::Or) {
        return self(self, binary->getOperand(0), depth + 1) &&
               self(self, binary->getOperand(1), depth + 1);
      }
    }
    if (llvm::isa<llvm::PHINode>(node) ||
        llvm::isa<llvm::SelectInst>(node)) {
      return false;
    }
    leaves.push_back(node);
    return true;
  };
  if (!flattenOr(flattenOr, root, 0) || leaves.empty()) {
    return {};
  }

  struct SplitSlice {
    llvm::GlobalVariable *Global = nullptr;
    unsigned OffsetBits = 0;
    unsigned SizeBits = 0;
    bool IsReadLeaf = false;
  };
  auto readShift = [&](llvm::ConstantInt *constant,
                       unsigned &shift) -> bool {
    const llvm::APInt &value = constant->getValue();
    if (value.isNegative() || value.getActiveBits() > 32) {
      return false;
    }
    const uint64_t raw =
        value.getLimitedValue(static_cast<uint64_t>(exprWidth));
    if (raw >= exprWidth) {
      return false;
    }
    shift = static_cast<unsigned>(raw);
    return true;
  };
  auto parseLeaf = [&](llvm::Value *leaf, SplitSlice &slice) -> bool {
    if (leaf == nullptr || !leaf->getType()->isIntegerTy() ||
        leaf->getType()->getIntegerBitWidth() != exprWidth) {
      return false;
    }
    unsigned shift = 0;
    llvm::Value *inner = leaf;
    if (auto *shl = llvm::dyn_cast<llvm::BinaryOperator>(leaf);
        shl != nullptr && shl->getOpcode() == llvm::Instruction::Shl) {
      if (shl->hasNoSignedWrap()) {
        return false;
      }
      auto *shiftConstant =
          llvm::dyn_cast<llvm::ConstantInt>(shl->getOperand(1));
      if (shiftConstant == nullptr || !readShift(shiftConstant, shift)) {
        return false;
      }
      inner = shl->getOperand(0);
    }
    auto *zext = llvm::dyn_cast<llvm::ZExtInst>(inner);
    if (zext == nullptr || !zext->getType()->isIntegerTy() ||
        zext->getType()->getIntegerBitWidth() != exprWidth ||
        zext->getSrcTy() == nullptr || !zext->getSrcTy()->isIntegerTy()) {
      return false;
    }
    const unsigned leafWidth = zext->getSrcTy()->getIntegerBitWidth();
    if (leafWidth == 0) {
      return false;
    }
    llvm::Value *source = zext->getOperand(0);
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(source)) {
      std::optional<NativeRegisterPartialReadInfo> partial =
          parseNativeRegisterPartialRead(*call);
      if (!partial || partial->Global == nullptr ||
          partial->FullWidth != exprWidth ||
          partial->ReadWidth != leafWidth ||
          partial->BitOffset >= exprWidth ||
          static_cast<uint64_t>(partial->ReadWidth) >
              static_cast<uint64_t>(exprWidth) - partial->BitOffset ||
          static_cast<uint64_t>(shift) != partial->BitOffset) {
        return false;
      }
      if (!call->getType()->isIntegerTy() ||
          call->getType()->getIntegerBitWidth() != leafWidth) {
        return false;
      }
      slice = SplitSlice{partial->Global,
                         static_cast<unsigned>(partial->BitOffset),
                         leafWidth, true};
      return true;
    }
    if (auto *arg = llvm::dyn_cast<llvm::Argument>(source)) {
      if (arg->getParent() != &function) {
        return false;
      }
      auto metaIt = paramMetaByArg.find(arg->getArgNo());
      if (metaIt == paramMetaByArg.end()) {
        return false;
      }
      const RegisterParamMeta &meta = metaIt->second;
      if (meta.Global == nullptr) {
        return false;
      }
      auto *globalType =
          llvm::dyn_cast<llvm::IntegerType>(meta.Global->getValueType());
      if (globalType == nullptr || globalType->getBitWidth() != exprWidth ||
          meta.SizeBits != leafWidth || meta.SizeBits == 0 ||
          meta.OffsetBits >= exprWidth ||
          meta.SizeBits > exprWidth - meta.OffsetBits ||
          shift != meta.OffsetBits) {
        return false;
      }
      slice = SplitSlice{meta.Global, meta.OffsetBits, meta.SizeBits, false};
      return true;
    }
    return false;
  };

  llvm::GlobalVariable *sharedGlobal = nullptr;
  bool sawReadLeaf = false;
  bool sawArgLeaf = false;
  llvm::APInt coveredMask = llvm::APInt::getZero(exprWidth);
  for (llvm::Value *leaf : leaves) {
    SplitSlice slice;
    if (!parseLeaf(leaf, slice)) {
      return {};
    }
    if (slice.Global == nullptr ||
        (sharedGlobal != nullptr && sharedGlobal != slice.Global)) {
      return {};
    }
    sharedGlobal = slice.Global;
    if (slice.IsReadLeaf) {
      sawReadLeaf = true;
    } else {
      sawArgLeaf = true;
    }
    if (slice.SizeBits == 0 || slice.OffsetBits >= exprWidth ||
        slice.SizeBits > exprWidth - slice.OffsetBits) {
      return {};
    }
    llvm::APInt sliceMask =
        llvm::APInt::getLowBitsSet(exprWidth, slice.SizeBits)
            .shl(slice.OffsetBits);
    if ((coveredMask & sliceMask) != 0) {
      return {};
    }
    coveredMask |= sliceMask;
  }
  if (!sawReadLeaf || !sawArgLeaf || sharedGlobal == nullptr ||
      !coveredMask.isAllOnes()) {
    return {};
  }
  auto unitIt = units.find(sharedGlobal);
  if (unitIt == units.end()) {
    return {};
  }
  auto preservedIt = preserved.find(unitIt->second.Name);
  if (preservedIt == preserved.end()) {
    return {};
  }
  const llvm::APInt &preservedMask = preservedIt->second;
  if (preservedMask.getBitWidth() != exprWidth ||
      !preservedMask.isAllOnes()) {
    return {};
  }
  const unsigned effectiveBits =
      (maxObservedBits > 0 && maxObservedBits < exprWidth)
          ? maxObservedBits
          : exprWidth;
  const llvm::APInt effectiveMask =
      llvm::APInt::getLowBitsSet(exprWidth, effectiveBits);
  if ((preservedMask & effectiveMask) != effectiveMask) {
    return {};
  }
  return {CalleeSavedLeafMatchKind::ValidLeaf, sharedGlobal};
}

bool orChainContainsNonZeroConstantOrOverflow(const llvm::Value *root) {
  if (root == nullptr) {
    return false;
  }
  constexpr unsigned kMaxOrNodes = 64;
  llvm::SmallPtrSet<const llvm::Value *, 32> visited;
  llvm::SmallVector<const llvm::Value *, 16> worklist;
  worklist.push_back(root);
  while (!worklist.empty()) {
    const llvm::Value *node = worklist.pop_back_val();
    if (!visited.insert(node).second) {
      continue;
    }
    if (visited.size() > kMaxOrNodes) {
      // 预算耗尽必须 fail-closed，绝不能放行尚未检查的子树。
      return true;
    }
    if (auto *constant = llvm::dyn_cast<llvm::ConstantInt>(node)) {
      if (!constant->isZero()) {
        return true;
      }
      continue;
    }
    auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(node);
    if (binary == nullptr || binary->getOpcode() != llvm::Instruction::Or) {
      continue;
    }
    worklist.push_back(binary->getOperand(0));
    worklist.push_back(binary->getOperand(1));
  }
  return false;
}

// native frame 的死保存消除：入口寄存器只被保存进帧槽、而该槽从来没有被读过
// 时，这条 store（和它的入口读）没有任何语义。
uint64_t eraseDeadNativeFrameSaves(
    llvm::Module &module,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const std::map<std::string, std::map<std::string, llvm::APInt>>
        &preservedCalleeSaved) {
  uint64_t erased = 0;
  // 循环只删除指令、不删除全局变量，存活全局集合与寄存器名映射可在循环外
  // 建一次，避免每轮都遍历 module.globals() 或线性扫描 units。
  llvm::SmallPtrSet<const llvm::GlobalVariable *, 16> liveGlobals;
  for (llvm::GlobalVariable &global : module.globals()) {
    liveGlobals.insert(&global);
  }
  std::map<std::string, llvm::GlobalVariable *> unitNameToGlobal;
  for (const auto &[global, unit] : units) {
    auto [it, inserted] = unitNameToGlobal.emplace(unit.Name, global);
    if (!inserted) {
      // 同名歧义寄存器名绝不能被元数据唯一解析到某一个全局。
      it->second = nullptr;
    }
  }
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
    const llvm::DenseMap<unsigned, RegisterParamMeta> paramMetaByArg =
        collectRegisterParamMeta(function, unitNameToGlobal, liveGlobals);
    std::vector<llvm::AllocaInst *> frames;
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&inst);
      if (alloca == nullptr) {
        continue;
      }
      for (llvm::User *user : alloca->users()) {
        auto *call = llvm::dyn_cast<llvm::CallInst>(user);
        if (call != nullptr && isNativeFrameKeepCall(*call)) {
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
            if (isNativeFrameKeepCall(*call)) {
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
        if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(candidate)) {
          if (binary->getOpcode() == llvm::Instruction::Or &&
              preserved != nullptr) {
            CalleeSavedLeafMatch split =
                matchPreservedSplitEntryReassembly(
                    candidate, function, units, *preserved, paramMetaByArg,
                    maxObservedBits);
            if (split.Kind != CalleeSavedLeafMatchKind::NotALeaf) {
              return split;
            }
            // Or 树中出现非零常量或节点数超限时保守拒绝整个表达式，避免
            // 通用 Or 逻辑跳过常量后继续接受内层重组。
            if (orChainContainsNonZeroConstantOrOverflow(candidate)) {
              return {CalleeSavedLeafMatchKind::InvalidLeaf, nullptr};
            }
          }
        }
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
          if (partial->Global == nullptr || partial->ReadWidth == 0) {
            return {CalleeSavedLeafMatchKind::InvalidLeaf, nullptr};
          }
          if (!call->getType()->isIntegerTy() ||
              call->getType()->getIntegerBitWidth() != partial->ReadWidth) {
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
          const llvm::APInt &preservedMask = preservedIt->second;
          unsigned fullWidth = preservedMask.getBitWidth();
          if (fullWidth == 0 || partial->FullWidth != fullWidth ||
              partial->BitOffset >= fullWidth ||
              static_cast<uint64_t>(partial->ReadWidth) >
                  static_cast<uint64_t>(fullWidth) - partial->BitOffset) {
            return {CalleeSavedLeafMatchKind::InvalidLeaf, nullptr};
          }
          unsigned effectiveBits =
              (maxObservedBits > 0 &&
               maxObservedBits < partial->ReadWidth)
                  ? maxObservedBits
                  : partial->ReadWidth;
          llvm::APInt effectiveMask = registerRangeMask(
              partial->Global, static_cast<unsigned>(partial->BitOffset),
              effectiveBits);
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
      auto proveDeadPreservedSave =
          [&](llvm::Value *storedValue,
              const std::pair<int64_t, uint64_t> &range) -> bool {
        llvm::GlobalVariable *provenGlobal =
            provePreservedCalleeSavedSaveGlobal(
                storedValue, matchLeaf, collectFrameReachingStoresForLoad);
        if (provenGlobal == nullptr) {
          return false;
        }
        llvm::Type *provenType = provenGlobal->getValueType();
        llvm::Type *storedType = storedValue->getType();
        if (provenType->isIntegerTy() && storedType->isIntegerTy()) {
          const unsigned registerWidth =
              llvm::cast<llvm::IntegerType>(provenType)->getBitWidth();
          const unsigned storedWidth =
              llvm::cast<llvm::IntegerType>(storedType)->getBitWidth();
          if (registerWidth == 0 || storedWidth == 0 ||
              storedWidth > registerWidth) {
            return false;
          }
          if (storedWidth == registerWidth) {
            return static_cast<unsigned __int128>(range.second) * 8 ==
                   registerWidth;
          }
          return true;
        }
        // 非整型标量/向量（如 <2 x i64>）按 DataLayout 存储字节与寄存器
        // 全局的存储字节精确匹配；不可固定大小或位宽不匹配均 fail-closed。
        const llvm::DataLayout &dataLayout = module.getDataLayout();
        const llvm::TypeSize registerSize =
            dataLayout.getTypeStoreSize(provenType);
        const llvm::TypeSize storedSize =
            dataLayout.getTypeStoreSize(storedType);
        if (registerSize.isScalable() || storedSize.isScalable()) {
          return false;
        }
        const uint64_t registerBytes = registerSize.getFixedValue();
        const uint64_t storedBytes = storedSize.getFixedValue();
        if (registerBytes == 0 || storedBytes == 0 ||
            storedBytes != range.second) {
          return false;
        }
        return range.second == registerBytes;
      };
      bool erasedPlainStore = false;
      for (auto &[store, range] : stores) {
        if (store->isVolatile() || store->isAtomic()) {
          continue;
        }
        bool read = false;
        for (auto &[load, loadRange] : frameLoads) {
          (void)load;
          if (nativeByteRangesOverlap(range.first, range.second,
                                      loadRange.first, loadRange.second)) {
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
        if (!proveDeadPreservedSave(storedValue, range)) {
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
        if (!proveDeadPreservedSave(store->getValueOperand(), range)) {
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
            if (nativeByteRangesOverlap(range.first, range.second,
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
            if (!nativeByteRangesOverlap(range.first, range.second,
                                         loadRange.first, loadRange.second)) {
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
          if (nativeByteRangesOverlap(entry.second.first, entry.second.second,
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
      "notdec.callsite_preserves_hint",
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

const NativeCallsiteHint *findCallsiteHint(
    const llvm::CallBase &call,
    llvm::ArrayRef<NativeCallsiteHint> hints) {
  return findNativeCallsiteHint(call, hints);
}

void warnUnmatchedCallsiteHints(llvm::Module &module,
                                llvm::ArrayRef<NativeCallsiteHint> hints) {
  warnUnmatchedNativeCallsiteHints(
      module, hints, [](const NativeCallsiteHint &hint) {
        return hint.Params.has_value() || hint.Returns.has_value() ||
               hint.Preserves.has_value() || hint.NoReturn.has_value() ||
               hint.VarArgIntArgs.has_value() ||
               hint.VarArgFloatArgs.has_value();
      });
}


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

} // namespace interface_rewrite_detail

using namespace interface_rewrite_detail;

void InterfaceRewriter::finalize() {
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
      canaryCleanup.FailFunctionsRemoved != 0 ||
      canaryCleanup.OrphanStoresRemoved != 0;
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
    dieOptions.AbiOutputRegisters = &Abi.InternalReturnRegisters;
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
  // !notdec.canary.check_removed 只是 Phase 1 → Phase 3 之间 canary 相位
  // 交接的临时函数级标记，绝不泄漏到最终 IR。
  for (llvm::Function &function : Module) {
    if (function.isDeclaration()) {
      continue;
    }
    if (function.getMetadata("notdec.canary.check_removed") != nullptr) {
      function.setMetadata("notdec.canary.check_removed", nullptr);
    }
  }
}

} // namespace notdec::bin2llvm
