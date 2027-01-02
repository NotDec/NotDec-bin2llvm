#include "RegisterInterfaceRewriteInternal.h"

#include "notdec-bin2llvm/passes/stack/NativeFrameUtils.h"

#include "llvm/IR/Operator.h"

namespace notdec::bin2llvm {

using namespace interface_rewrite_detail;

unsigned InterfaceRewriter::AbiSlotSizeBits(const AbiFacts::RegisterSlot &slot,
                                unsigned registerBits) {
  return slot.SizeBits == 0 ? registerBits : slot.SizeBits;
}

bool InterfaceRewriter::unitIsAbiOutput(llvm::GlobalVariable *global, bool isFloat) const {
  const auto &slots = isFloat ? Abi.FloatOutputsInOrder
                              : Abi.IntegerOutputsInOrder;
  for (const AbiFacts::RegisterSlot &slot : slots) {
    if (unitForGlobalName(slot.UnitName) == global) {
      return true;
    }
  }
  return false;
}

bool InterfaceRewriter::isCallsiteCandidate(const llvm::CallBase &call,
                         uint64_t callsiteId) const {
  return isAnalyzableCall(call) &&
         getNativeRegisterCallsiteId(call) == callsiteId;
}

llvm::CallBase *InterfaceRewriter::callsiteForwardInBlock(llvm::CallInst &node,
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

llvm::CallBase *InterfaceRewriter::callsiteBackwardInBlock(llvm::CallInst &node,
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

llvm::DominatorTree &InterfaceRewriter::dominatorTree(llvm::Function &function) {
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
InterfaceRewriter::uniqueDominatingCallsite(llvm::CallInst &node,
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
InterfaceRewriter::resolveCallsiteOwner(llvm::CallInst &node,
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

void InterfaceRewriter::indexCallsiteBindings() {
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

// 调用点之前连续的一批 call_in（同一调用按 range 生成多条）。
std::vector<llvm::CallInst *> InterfaceRewriter::callInsBefore(llvm::Instruction *call) {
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

std::vector<llvm::CallInst *> InterfaceRewriter::callOutsAfter(llvm::Instruction *call) {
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
bool InterfaceRewriter::callInScopedToCall(llvm::CallInst &node, llvm::CallBase &call) {
  llvm::Function *function = node.getFunction();
  if (function == nullptr || function != call.getFunction()) {
    return false;
  }
  if (node.getParent() == call.getParent()) {
    return true;
  }
  return dominatorTree(*function).dominates(&node, &call);
}

// Phase 1 固化的调用点 SP 偏移（相对 notdec_stack.native）。局部 SSA 之后
// @RSP 写已经不存在，这个 metadata 是唯一还能复原栈实参槽的证据。
std::optional<int64_t>
InterfaceRewriter::callsiteStackPointerOffset(llvm::CallBase &call) const {
  return readNativeCallsiteSpOffset(call);
}

std::optional<std::pair<llvm::AllocaInst *, int64_t>>
InterfaceRewriter::callerFrameSlotForStackSlot(
    llvm::CallBase &call, const NativeSignatureSlot &slot) {
  llvm::Function *function = call.getFunction();
  if (function == nullptr) {
    return std::nullopt;
  }
  if (slot.StackOffset >
      static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
    return std::nullopt;
  }
  if (Abi.StackShift >
      static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
    return std::nullopt;
  }
  const bool hasDynamicCallsiteSp = CallsiteSpByOwner.count(&call) != 0;
  const std::optional<NativeCallsiteSpInfo> spInfo =
      readNativeCallsiteSpInfo(call);
  const NativeStackAddressAnalysis *analysis = nullptr;
  if (!hasDynamicCallsiteSp && !spInfo) {
    analysis = stackAnalysis(*function);
  }
  std::optional<NativeCallsiteSpInfo> slotInfo =
      resolveNativeCallerFrameStackSlot(
          call, static_cast<int64_t>(slot.StackOffset),
          static_cast<int64_t>(Abi.StackShift), hasDynamicCallsiteSp, analysis);
  if (!slotInfo) {
    return std::nullopt;
  }
  if (slotInfo->Aligned) {
    std::optional<std::pair<llvm::AllocaInst *, int64_t>> origin =
        alignedFrameOrigin(*function);
    if (!origin || slotInfo->Offset < 0 ||
        slotInfo->Offset >= -origin->second) {
      return std::nullopt;
    }
    return std::make_pair(origin->first, slotInfo->Offset);
  }
  std::optional<std::pair<llvm::AllocaInst *, int64_t>> origin =
      nativeFrameOrigin(*function);
  return std::make_pair(origin ? origin->first : nullptr, slotInfo->Offset);
}

llvm::Value *InterfaceRewriter::buildStackArgForSlot(
    llvm::IRBuilder<> &builder, const NativeSignatureSlot &slot,
    llvm::CallBase &call,
    llvm::SmallVectorImpl<ConsumedTailStackStore> *consumedStores) {
  llvm::Value *spValue = nullptr;
  int64_t delta = 0;
  uint64_t dynamicSize = 0;
  if (dynamicSpForSlot(call, slot, spValue, delta, dynamicSize)) {
    if (llvm::StoreInst *store = findDynamicStackStoreBefore(
            call, spValue, delta, dynamicSize)) {
      llvm::Value *coerced = coerceStackValue(builder, store->getValueOperand(),
                                              slotType(slot),
                                              "stack.arg.cast");
      // 只在 coercion 成功时记录候选清理；失败时调用方不会用这个 store 的
      // 值，绝不能借清理删掉它。记录 [delta, delta + dynamicSize) 字节区间，
      // 供清理阶段验证完整覆盖整条 store。
      if (coerced != nullptr && consumedStores != nullptr) {
        int64_t consumedEnd = 0;
        if (dynamicSize <=
                static_cast<uint64_t>(
                    std::numeric_limits<int64_t>::max()) &&
            !__builtin_add_overflow(delta,
                                    static_cast<int64_t>(dynamicSize),
                                    &consumedEnd)) {
          consumedStores->push_back(
              ConsumedTailStackStore{store, delta, consumedEnd});
        }
      }
      return coerced;
    }
    if (!canLoadDynamicStackSlotBefore(call, spValue, delta,
                                       dynamicSize)) {
      return nullptr;
    }
    llvm::Type *target = slotType(slot);
    if (target == nullptr || !target->isSized()) {
      return nullptr;
    }
    llvm::TypeSize targetSize =
        Module.getDataLayout().getTypeStoreSize(target);
    if (targetSize.isScalable() ||
        targetSize.getFixedValue() != dynamicSize) {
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
  llvm::AllocaInst *expectedFrame = nullptr;
  llvm::StoreInst *store =
      stackStoreForSlot(call, slot, frameOffset, size, &relativeBytes,
                        &expectedFrame);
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
  if (size == 0 || !canLoadStackSlotFromFrameBefore(
                       call, frameOffset, size, frame, expectedFrame)) {
    return nullptr;
  }
  llvm::Type *target = slotType(slot);
  if (target == nullptr || !target->isSized()) {
    return nullptr;
  }
  llvm::TypeSize targetSize =
      Module.getDataLayout().getTypeStoreSize(target);
  if (targetSize.isScalable() || targetSize.getFixedValue() != size) {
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

llvm::Value *InterfaceRewriter::buildArgForSlot(
    llvm::IRBuilder<> &builder, llvm::ArrayRef<llvm::CallInst *> callIns,
    const NativeSignatureSlot &slot, llvm::CallBase *targetCall,
    llvm::SmallVectorImpl<ConsumedTailStackStore> *consumedStores) {
  if (slot.Unit == nullptr) {
    if (targetCall == nullptr) {
      return nullptr;
    }
    return buildStackArgForSlot(builder, slot, *targetCall, consumedStores);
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

// 100% sound 护栏：判断被尾调用栈实参消费的入口栈槽 store 是否可删除。
// 仅当 store 与尾调用同块且 store 先于尾调用、非 volatile/atomic、从该块
// 沿无条件 BranchInst 最多经过 4 个基本块（含起始块）到达 ReturnInst 终结
// 的块、地址解析为 EntryStackPointer 且 Offset >= ABI.StackShift，并且
// store 之后到最终 ret 之间没有任何可能读取该内存的 load、重叠写、其他
// 可分析调用或地址逃逸时，才允许删除。任何不确定情况都保守保留 store。
bool InterfaceRewriter::canEraseTailOutgoingStackStore(
    llvm::StoreInst &store, llvm::Instruction *rewrittenCall,
    llvm::Function &function,
    llvm::ArrayRef<std::pair<int64_t, int64_t>> consumedRanges) {
  llvm::DenseMap<unsigned, bool> onlyAddressSpaceCache;
  auto onlyAddressSpace = [&](unsigned addressSpace) {
    auto [it, inserted] =
        onlyAddressSpaceCache.try_emplace(addressSpace, false);
    if (inserted) {
      it->second = functionUsesOnlyAddressSpace(function, addressSpace);
    }
    return it->second;
  };
  llvm::BasicBlock *block = store.getParent();
  if (block == nullptr || rewrittenCall == nullptr ||
      rewrittenCall->getParent() != block || store.isVolatile() ||
      store.isAtomic() || !store.comesBefore(rewrittenCall)) {
    return false;
  }
  // SimplifyCFG may merge the tail-call block with a shared `common.ret`
  // block via unconditional branches.  Follow at most 4 blocks (including
  // the starting block) and require the chain to end in a ReturnInst block.
  llvm::SmallVector<llvm::BasicBlock *, 4> tailChain;
  llvm::SmallPtrSet<const llvm::BasicBlock *, 8> visitedBlocks;
  llvm::BasicBlock *cursorBlock = block;
  bool foundReturnBlock = false;
  while (cursorBlock != nullptr && tailChain.size() < 4) {
    if (!visitedBlocks.insert(cursorBlock).second) {
      return false;
    }
    tailChain.push_back(cursorBlock);
    llvm::Instruction *blockTerminator = cursorBlock->getTerminator();
    if (llvm::isa_and_nonnull<llvm::ReturnInst>(blockTerminator)) {
      foundReturnBlock = true;
      break;
    }
    auto *branch = llvm::dyn_cast_or_null<llvm::BranchInst>(blockTerminator);
    if (branch == nullptr || !branch->isUnconditional()) {
      return false;
    }
    cursorBlock = branch->getSuccessor(0);
  }
  if (!foundReturnBlock) {
    return false;
  }
  if (Abi.StackShift >
      static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
    return false;
  }
  NativeStackAddressAnalysis *analysis = stackAnalysis(function);
  if (analysis == nullptr) {
    return false;
  }
  std::optional<NativeStackAddress> address =
      analysis->addressForPointer(store.getPointerOperand());
  if (!address ||
      address->Kind != NativeStackAddressKind::EntryStackPointer ||
      address->Offset < static_cast<int64_t>(Abi.StackShift)) {
    return false;
  }
  const llvm::DataLayout &layout = Module.getDataLayout();
  uint64_t storeSize =
      layout.getTypeStoreSize(store.getValueOperand()->getType())
          .getFixedValue();
  if (storeSize == 0 ||
      storeSize >
          static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
    return false;
  }
  const int64_t storeBegin = address->Offset;
  int64_t storeEnd = 0;
  if (__builtin_add_overflow(storeBegin, static_cast<int64_t>(storeSize),
                             &storeEnd)) {
    return false;
  }
  // 仅当被消费区间的并集完整覆盖整条 store 时才允许删除：宽 store 被窄
  // 栈形参只消费一部分时，剩余字节仍可能被后续使用，不能误删整条 store。
  {
    llvm::SmallVector<std::pair<int64_t, int64_t>, 4> intervals(
        consumedRanges.begin(), consumedRanges.end());
    std::sort(intervals.begin(), intervals.end());
    int64_t coveredUntil = storeBegin;
    for (const auto &interval : intervals) {
      if (interval.second <= interval.first ||
          interval.second <= coveredUntil) {
        continue;
      }
      if (interval.first > coveredUntil) {
        return false;
      }
      coveredUntil = interval.second;
      if (coveredUntil >= storeEnd) {
        break;
      }
    }
    if (coveredUntil < storeEnd) {
      return false;
    }
  }
  auto isAllowedBoundaryHelper = [](const llvm::CallBase &call) {
    return isNotDecRegisterHelperCall(call) ||
           parseNativeRegisterPartialRead(call).has_value() ||
           parseNativeRegisterPartialWrite(call).has_value();
  };
  llvm::GlobalVariable *stackPointerGlobal =
      findNativeStackPointerGlobal(Module, Abi.StackPointer);
  auto storeUpdatesStackPointer = [&](const llvm::StoreInst &candidate) {
    const llvm::Value *pointer = candidate.getPointerOperand();
    if (pointer == nullptr) {
      return false;
    }
    pointer = pointer->stripPointerCasts();
    if (auto *global = llvm::dyn_cast<llvm::GlobalVariable>(pointer)) {
      if (stackPointerGlobal != nullptr) {
        return global == stackPointerGlobal;
      }
      return global->getName() == Abi.StackPointer;
    }
    return false;
  };
  // store 之后到最终 ReturnInst 之间（含后续无条件后继块中 terminator
  // 之前的指令，跳过 PHINode）不得有非寄存器全局 load、重叠写或其他可
  // 分析调用（notdec.reg.* / notdec.register.callsite_sp.* 等辅助锚点除外）。
  auto instructionSafeAfterStore = [&](llvm::Instruction *cursor) -> bool {
    if (llvm::isa<llvm::AtomicRMWInst>(cursor) ||
        llvm::isa<llvm::AtomicCmpXchgInst>(cursor) ||
        llvm::isa<llvm::FenceInst>(cursor)) {
      return false;
    }
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(cursor)) {
      if (registerGlobalReferencedBy(load->getPointerOperand()) != nullptr) {
        return true;
      }
      if (load->isVolatile() || load->isAtomic()) {
        return false;
      }
      // 本地 native/aligned 帧对象位于 EntryStackPointer 之下，与调用者入口
      // 栈槽 [RSP.entry + off]（off >= Abi.StackShift）严格不相交。仅当
      // load 指针解析到固定大小 native/aligned alloca 的合法常量偏移，且
      // 整条访问区间溢出安全地落在 [0, frameBytes) 内时放行（如尾调用前
      // 从本地帧恢复 callee-saved 的 reload）。
      std::optional<std::pair<llvm::AllocaInst *, int64_t>> frameSlot =
          resolveNativeFrameConstantOffset(load->getPointerOperand(), layout,
                                           /*includeAligned=*/true,
                                           /*includeShadow=*/false);
      if (!frameSlot || frameSlot->second < 0) {
        return false;
      }
      llvm::AllocaInst *frame = frameSlot->first;
      if (frame == nullptr || frame->getFunction() != &function ||
          load->getPointerAddressSpace() != frame->getAddressSpace() ||
          !(onlyAddressSpace(frame->getAddressSpace()) ||
            valueExpressionStaysInAddressSpace(load->getPointerOperand(),
                                               frame->getAddressSpace()))) {
        return false;
      }
      std::optional<llvm::TypeSize> frameSize =
          frame->getAllocationSize(layout);
      if (!frameSize || !frameSize->isFixed()) {
        return false;
      }
      llvm::TypeSize loadTypeSize = layout.getTypeStoreSize(load->getType());
      if (loadTypeSize.isScalable()) {
        return false;
      }
      uint64_t loadSize = loadTypeSize.getFixedValue();
      if (loadSize == 0) {
        return false;
      }
      uint64_t slotBegin = static_cast<uint64_t>(frameSlot->second);
      uint64_t slotEnd = 0;
      if (__builtin_add_overflow(slotBegin, loadSize, &slotEnd)) {
        return false;
      }
      if (slotEnd > frameSize->getFixedValue()) {
        return false;
      }
      return true;
    }
    if (auto *otherStore = llvm::dyn_cast<llvm::StoreInst>(cursor)) {
      if (registerGlobalReferencedBy(otherStore->getPointerOperand()) !=
          nullptr) {
        return true;
      }
      std::optional<NativeStackAddress> otherAddress =
          analysis->addressForPointer(otherStore->getPointerOperand());
      if (!otherAddress ||
          otherAddress->Kind != NativeStackAddressKind::EntryStackPointer) {
        // 无法证明不重叠（动态/帧/未知地址写）——保守保留。
        return false;
      }
      uint64_t otherSize =
          layout.getTypeStoreSize(otherStore->getValueOperand()->getType())
              .getFixedValue();
      if (otherSize == 0 ||
          otherSize >
              static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
        return false;
      }
      int64_t otherBegin = otherAddress->Offset;
      int64_t otherEnd = 0;
      if (__builtin_add_overflow(otherBegin, static_cast<int64_t>(otherSize),
                                 &otherEnd)) {
        return false;
      }
      if (nativeByteRangesOverlap(storeBegin, storeSize, otherBegin,
                                  otherSize)) {
        return false;
      }
      return true;
    }
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(cursor)) {
      if (call == rewrittenCall || isAllowedBoundaryHelper(*call)) {
        return true;
      }
      // 纯只读调用（如尾声标志计算里的 llvm.ctpop）不读写内存，无法观察
      // 被清理的栈槽，放行其副作用检查。
      if (call->doesNotAccessMemory() && call->willReturn() &&
          call->doesNotThrow()) {
        return true;
      }
      return false;
    }
    // 任何其他可能读内存的指令（既非寄存器访问，也非 rewrittenCall 或
    // 允许的边界辅助调用）都保守阻止删除。
    if (cursor->mayReadFromMemory()) {
      return false;
    }
    return true;
  };
  for (size_t chainIndex = 0; chainIndex < tailChain.size(); ++chainIndex) {
    llvm::BasicBlock *chainBlock = tailChain[chainIndex];
    llvm::Instruction *chainTerminator = chainBlock->getTerminator();
    llvm::Instruction *cursor =
        chainIndex == 0 ? store.getNextNode() : &chainBlock->front();
    for (; cursor != nullptr && cursor != chainTerminator;
         cursor = cursor->getNextNode()) {
      if (chainIndex != 0 && llvm::isa<llvm::PHINode>(cursor)) {
        continue;
      }
      if (!instructionSafeAfterStore(cursor)) {
        return false;
      }
    }
  }
  // 全函数范围的入口栈地址逃逸检查：任何解析为 EntryStackPointer 的值都
  // 不得在 store 之前或之后逃逸（作为真实调用实参、写入普通内存、返回、
  // 进入 PHI/Select 等）。允许 load/store 指针操作数（重叠由线性扫描
  // 负责）、写 @RSP 的值、边界辅助调用与纯常量地址算术/转换。
  auto entryStackPointerAddressOf =
      [&](llvm::Value *value) -> std::optional<NativeStackAddress> {
    if (value == nullptr) {
      return std::nullopt;
    }
    if (std::optional<NativeStackAddress> address =
            analysis->addressForIntegerValue(value);
        address && address->Kind == NativeStackAddressKind::EntryStackPointer) {
      return address;
    }
    if (std::optional<NativeStackAddress> address =
            analysis->addressForPointer(value);
        address && address->Kind == NativeStackAddressKind::EntryStackPointer) {
      return address;
    }
    return std::nullopt;
  };
  auto isNarrowInteger = [](const llvm::Value *value) {
    return value != nullptr && value->getType()->isIntegerTy() &&
           value->getType()->getIntegerBitWidth() <= 8;
  };
  auto isNarrowFlagGlobal = [](const llvm::GlobalVariable *global) {
    if (global == nullptr) {
      return false;
    }
    llvm::Type *valueType = global->getValueType();
    return valueType != nullptr && valueType->isIntegerTy() &&
           valueType->getIntegerBitWidth() <= 8;
  };
  auto isEpilogueFlagOpUser = [&](llvm::Instruction *user,
                                  llvm::Use &use) -> bool {
    if (user == nullptr) {
      return false;
    }
    if (auto *icmp = llvm::dyn_cast<llvm::ICmpInst>(user)) {
      return icmp->getType()->isIntegerTy(1);
    }
    if (auto *trunc = llvm::dyn_cast<llvm::TruncInst>(user)) {
      return trunc->getType()->isIntegerTy() &&
             trunc->getType()->getIntegerBitWidth() <= 8;
    }
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(user)) {
      if (binary->getOpcode() != llvm::Instruction::LShr ||
          use.getOperandNo() != 0 || binary->getOperand(0) != use.get()) {
        return false;
      }
      auto *shift = llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
      if (shift == nullptr || !binary->getType()->isIntegerTy()) {
        return false;
      }
      unsigned width = binary->getType()->getIntegerBitWidth();
      return static_cast<int64_t>(shift->getZExtValue()) >=
             static_cast<int64_t>(width) - 8;
    }
    return false;
  };
  // 追踪尾声标志位标量运算链（上限 32 节点）：只允许 <=8 位标量整型值在
  // ZExt/Trunc/And/Or/Xor/ICmp/llvm.ctpop.* 之间传播；允许的叶落点仅限
  // 死指令、写入 <=8 位标志寄存器全局的 StoreInst，或目标寄存器全局位宽
  // <=8 的 CallOut/Exit 边界节点。严禁落入 64 位 GPR、call_in 或其它调用。
  auto traceEpilogueFlagChain = [&](llvm::Instruction *start) -> bool {
    llvm::SmallVector<llvm::Instruction *, 8> worklist{start};
    llvm::SmallPtrSet<llvm::Instruction *, 16> visited;
    unsigned budget = 32;
    while (!worklist.empty()) {
      llvm::Instruction *node = worklist.pop_back_val();
      if (node == nullptr || !visited.insert(node).second) {
        continue;
      }
      if (budget-- == 0) {
        return false;
      }
      if (!node->getType()->isIntegerTy()) {
        return false;
      }
      // 首运算 LShr 丢弃高位后可能仍是整型大类型，但其有效值只占低 <=8 位；
      // 之后的传播节点必须严格是 <=8 位标量整型。
      if (node != start && !isNarrowInteger(node)) {
        return false;
      }
      if (node->use_empty()) {
        continue;
      }
      for (llvm::Use &use : node->uses()) {
        auto *user = llvm::dyn_cast<llvm::Instruction>(use.getUser());
        if (user == nullptr) {
          return false;
        }
        if (auto *call = llvm::dyn_cast<llvm::CallBase>(user)) {
          if (std::optional<NativeRegisterBoundaryInfo> info =
                  parseNativeRegisterBoundary(*call)) {
            if ((info->Kind == NativeRegisterBoundaryKind::CallOut ||
                 info->Kind == NativeRegisterBoundaryKind::Exit) &&
                use.getOperandNo() == 2 && isNarrowInteger(node) &&
                isNarrowFlagGlobal(info->Global)) {
              continue;
            }
            return false;
          }
          llvm::Function *callee = call->getCalledFunction();
          if (callee != nullptr &&
              callee->getName().starts_with("llvm.ctpop.") &&
              isNarrowInteger(user)) {
            worklist.push_back(user);
            continue;
          }
          return false;
        }
        if (llvm::isa<llvm::ReturnInst>(user) ||
            llvm::isa<llvm::IntToPtrInst>(user)) {
          return false;
        }
        if (auto *otherStore = llvm::dyn_cast<llvm::StoreInst>(user)) {
          llvm::GlobalVariable *target =
              registerGlobalReferencedBy(otherStore->getPointerOperand());
          if (use.getOperandNo() == 0 && isNarrowInteger(node) &&
              isNarrowInteger(otherStore->getValueOperand()) &&
              isNarrowFlagGlobal(target)) {
            continue;
          }
          return false;
        }
        bool isPassthrough = false;
        if (isNarrowInteger(user)) {
          if (llvm::isa<llvm::ZExtInst>(user) ||
              llvm::isa<llvm::TruncInst>(user) ||
              llvm::isa<llvm::ICmpInst>(user) ||
              llvm::isa<llvm::PHINode>(user)) {
            isPassthrough = true;
          } else if (auto *binary =
                         llvm::dyn_cast<llvm::BinaryOperator>(user)) {
            llvm::Instruction::BinaryOps opcode = binary->getOpcode();
            isPassthrough = opcode == llvm::Instruction::And ||
                            opcode == llvm::Instruction::Or ||
                            opcode == llvm::Instruction::Xor;
          }
        }
        if (!isPassthrough) {
          return false;
        }
        worklist.push_back(user);
      }
    }
    return true;
  };
  auto isPureAddressUser = [](llvm::User *user, llvm::Use &use) -> bool {
    if (llvm::isa<llvm::BitCastInst>(user) ||
        llvm::isa<llvm::AddrSpaceCastInst>(user) ||
        llvm::isa<llvm::IntToPtrInst>(user) ||
        llvm::isa<llvm::PtrToIntInst>(user)) {
      return use.getOperandNo() == 0;
    }
    if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(user)) {
      return use.getOperandNo() == 0 && gep->getPointerOperand() == use.get();
    }
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(user)) {
      return (binary->getOpcode() == llvm::Instruction::Add ||
              binary->getOpcode() == llvm::Instruction::Sub) &&
             (llvm::isa<llvm::ConstantInt>(binary->getOperand(0)) ||
              llvm::isa<llvm::ConstantInt>(binary->getOperand(1)));
    }
    return false;
  };
  llvm::SmallVector<llvm::Instruction *, 32> entryStackPointerValues;
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    if (entryStackPointerAddressOf(&instruction)) {
      entryStackPointerValues.push_back(&instruction);
    }
  }
  for (llvm::Instruction *value : entryStackPointerValues) {
    std::optional<NativeStackAddress> valueAddress =
        entryStackPointerAddressOf(value);
    if (!valueAddress) {
      continue;
    }
    const bool baseRelativeEntry =
        valueAddress->Kind == NativeStackAddressKind::EntryStackPointer &&
        valueAddress->Base == nullptr;
    for (llvm::Use &use : value->uses()) {
      llvm::User *rawUser = use.getUser();
      auto *user = llvm::dyn_cast<llvm::Instruction>(rawUser);
      if (user == nullptr) {
        return false;
      }
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(user)) {
        if (use.getOperandNo() == 0 &&
            use.get() == load->getPointerOperand()) {
          continue;
        }
        return false;
      }
      if (auto *otherStore = llvm::dyn_cast<llvm::StoreInst>(user)) {
        if (use.getOperandNo() == 1 &&
            use.get() == otherStore->getPointerOperand()) {
          continue;
        }
        if (storeUpdatesStackPointer(*otherStore)) {
          continue;
        }
        return false;
      }
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(user)) {
        if (parseNativeCallsiteSp(*call).has_value()) {
          continue;
        }
        if (parseNativeRegisterBoundary(*call).has_value()) {
          // 仅允许寄存器全局地址指针操作数（op0）；作为 call_in / call_out /
          // exit 的值操作数（op2）出现即构成入口栈地址逃逸。
          if (use.getOperandNo() == 0) {
            continue;
          }
          return false;
        }
        if (parseNativeRegisterPartialWrite(*call).has_value()) {
          // partial_write 同样只允许全局地址指针操作数（op0）；值操作数
          // 出现入口栈地址一律判定逃逸。
          if (use.getOperandNo() == 0) {
            continue;
          }
          return false;
        }
        return false;
      }
      if (llvm::isa<llvm::PHINode>(user) &&
          entryStackPointerAddressOf(user).has_value()) {
        // entryStackPointerAddressOf 仅在 PHI 全部非自环入边归一到同一精确
        // EntryStackPointer 时返回有值，此时该 PHI 本身也进入
        // entryStackPointerValues，它的全部后继使用者会在同一循环中受检，
        // 不会漏掉逃逸；偏移不同或未知则返回 std::nullopt 并保守拒绝。
        continue;
      }
      if (isPureAddressUser(user, use)) {
        // 结果仍是 EntryStackPointer 时会在同一全函数遍历中继续检查；
        // 否则只有无使用者（死指令）才安全，其余保守拒绝。
        if (entryStackPointerAddressOf(user) || user->use_empty()) {
          continue;
        }
        return false;
      }
      if (baseRelativeEntry && isEpilogueFlagOpUser(user, use) &&
          traceEpilogueFlagChain(user)) {
        continue;
      }
      return false;
    }
  }
  return true;
}

// buildEntryValue 只给 EntryObserved 里未被 shape 形参覆盖的位落 gap
// registerRead；EntryObserved 为零时整条入口边界填 0，不会碰 @REG。
// 这里用与 buildEntryValue 相同的 FactIndex/FactIndexByName 回退查事实。
bool InterfaceRewriter::entryBoundaryNeedsRegisterRead(llvm::Function &function,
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
InterfaceRewriter::registerGlobalReferencedBy(llvm::Value *value) const {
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
void InterfaceRewriter::collectInternalActiveCalleeGlobalReads() {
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

bool InterfaceRewriter::internalActiveCalleeReadsGlobalAtEntry(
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
void InterfaceRewriter::refineInternalStackParams() {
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

void InterfaceRewriter::rewriteInternalCalls() {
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
           ActiveShapes.count(callee) == 0 &&
           CallsitePreservedMasks.count(call) == 0)) {
        continue;
      }
      calls.push_back(call);
    }
  }
  for (llvm::CallBase *call : calls) {
    rewriteInternalCall(*call);
  }
}

bool InterfaceRewriter::registerConsumedByFixedSlot(llvm::GlobalVariable *global,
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
void InterfaceRewriter::appendVarArgTails(llvm::IRBuilder<> &builder,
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
          if (isNativeFrameKeepCall(*callUser) &&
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

void InterfaceRewriter::rewriteInternalCall(llvm::CallBase &call) {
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
  // Copy the preserved masks keyed by the old CallBase* before any rewrite
  // path erases the call; rewriteCallOuts must never receive a dangling key.
  std::map<llvm::GlobalVariable *, llvm::APInt> preservedMasks;
  auto preservedIt = CallsitePreservedMasks.find(&call);
  if (preservedIt != CallsitePreservedMasks.end()) {
    preservedMasks = preservedIt->second;
  }
  if (shape == nullptr) {
    // 0 参/空 shape 的声明调用（如 declare void @asm_nop()）没有可重写的
    // 签名槽，但 preserves 掩码非空时 call_out 仍必须走 throughMask 直通，
    // 不能留给 rewriteBody 落成 clobber_read；保留原 call 与声明签名。
    if (callee == nullptr || !callee->isDeclaration() ||
        preservedMasks.empty()) {
      return;
    }
    std::vector<llvm::CallInst *> callIns = callInsBefore(&call);
    std::vector<llvm::CallInst *> callOuts = callOutsAfter(&call);
    for (llvm::CallInst *node : callIns) {
      node->eraseFromParent();
    }
    SignatureShape emptyShape;
    rewriteCallOuts(callee, emptyShape, &call, /*externalCallee=*/true,
                    callOuts, &preservedMasks);
    ++Summary.CallsRewritten;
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
                        callOuts, &preservedMasks);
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
    rewriteCallOuts(callee, *shape, &call, externalCallee, callOuts,
                    &preservedMasks);
    ++Summary.CallsRewritten;
    return;
  }
  llvm::Function *newCallee = newIt->second;
  const auto *oldCallInst = llvm::dyn_cast<llvm::CallInst>(&call);
  const bool isTailCall = oldCallInst != nullptr && oldCallInst->isTailCall();
  llvm::SmallVector<ConsumedTailStackStore, 4> consumedTailStores;
  llvm::IRBuilder<> builder(&call);
  std::vector<llvm::Value *> args;
  args.reserve(shape->Params.size());
  for (const NativeSignatureSlot &slot : shape->Params) {
    llvm::Value *arg =
        buildArgForSlot(builder, callIns, slot, &call, &consumedTailStores);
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
  newCall->setDebugLoc(call.getDebugLoc());
  if (auto *oldCall = llvm::dyn_cast<llvm::CallInst>(&call)) {
    newCall->setTailCallKind(oldCall->getTailCallKind());
  }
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
  rewriteCallOuts(newCallee, *shape, callPointer, externalCallee, callOuts,
                  &preservedMasks);
  // 新调用已提交并替换旧调用：此时才允许按 100% sound 护栏清理被尾调用
  // 栈实参消费的入口栈槽 store。同一 store 可能被多个子槽共享，按 store
  // 聚合所有被消费字节区间，只有并集完整覆盖整条 store 才允许删除。
  if (isTailCall && !consumedTailStores.empty()) {
    llvm::SmallVector<llvm::StoreInst *, 4> orderedStores;
    llvm::SmallPtrSet<llvm::StoreInst *, 8> seenStores;
    std::map<llvm::StoreInst *,
             llvm::SmallVector<std::pair<int64_t, int64_t>, 2>>
        rangesByStore;
    for (const ConsumedTailStackStore &record : consumedTailStores) {
      if (record.Store == nullptr || record.Store->getParent() == nullptr) {
        continue;
      }
      auto &ranges = rangesByStore[record.Store];
      if (seenStores.insert(record.Store).second) {
        orderedStores.push_back(record.Store);
      }
      if (record.End > record.Begin) {
        ranges.push_back({record.Begin, record.End});
      }
    }
    for (llvm::StoreInst *store : orderedStores) {
      const auto &ranges = rangesByStore[store];
      if (ranges.empty()) {
        continue;
      }
      llvm::Function *function = callPointer->getFunction();
      if (function != nullptr &&
          canEraseTailOutgoingStackStore(*store, callPointer, *function,
                                         ranges)) {
        store->eraseFromParent();
      }
    }
  }
}

void InterfaceRewriter::rewriteIndirectCalls() {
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

void InterfaceRewriter::rewriteIndirectCall(llvm::CallBase &call) {
  auto shapeIt = IndirectCallShapes.find(&call);
  if (shapeIt == IndirectCallShapes.end()) {
    return;
  }
  const SignatureShape &shape = shapeIt->second;
  std::map<llvm::GlobalVariable *, llvm::APInt> preservedMasks;
  auto preservedIt = CallsitePreservedMasks.find(&call);
  if (preservedIt != CallsitePreservedMasks.end()) {
    preservedMasks = preservedIt->second;
  }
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
  rewriteCallOuts(nullptr, shape, newCall, /*externalCallee=*/true, callOuts,
                  &preservedMasks);
}

void InterfaceRewriter::rewriteCallOuts(llvm::Function *callee, const SignatureShape &shape,
                     llvm::Instruction *newCall, bool externalCallee,
                     llvm::ArrayRef<llvm::CallInst *> outs,
                     const std::map<llvm::GlobalVariable *, llvm::APInt>
                         *preservedMasks) {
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
      llvm::APInt preserved(regWidth, 0);
      if (preservedMasks != nullptr) {
        auto maskIt = preservedMasks->find(info->Global);
        if (maskIt != preservedMasks->end()) {
          preserved = maskIt->second.zextOrTrunc(regWidth);
        }
      }
      defined = llvm::APInt::getAllOnes(regWidth) & ~preserved;
      // 返回槽位永远按返回提取，绝不被 throughMask 覆盖。
      llvm::APInt explicitReturnSlotMask(regWidth, 0);
      for (const NativeSignatureSlot &slot : shape.Returns) {
        if (slot.Unit == nullptr || slot.Unit->Global != info->Global ||
            slot.SizeBits == 0 || slot.OffsetBits >= regWidth) {
          continue;
        }
        unsigned usable = std::min<unsigned>(
            slot.SizeBits, regWidth - slot.OffsetBits);
        explicitReturnSlotMask |=
            llvm::APInt::getLowBitsSet(regWidth, usable)
                .shl(slot.OffsetBits)
                .zextOrTrunc(regWidth);
      }
      defined |= explicitReturnSlotMask;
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
        if (fallback != nullptr) {
          // 全宽 masked-pre part 会被 assembleBits 记成覆盖整宽，单靠
          // fallback 参数会被跳过；这里显式按未覆盖位掩码并成独立 part，
          // 保证部分位 preserved、部分位 clobbered 时绝不用 0 冒充当
          // clobber 位。
          llvm::Value *fallbackBits = bitsOf(builder, fallback, width);
          if (fallbackBits != nullptr) {
            llvm::Value *maskedFallback = builder.CreateAnd(
                fallbackBits,
                llvm::ConstantInt::get(
                    llvm::IntegerType::get(Module.getContext(), width),
                    uncovered),
                unitName(info->Global) + ".clobber_read.mask");
            parts.emplace_back(maskedFallback, 0, width);
            for (unsigned bit = 0; bit < width; ++bit) {
              if (uncovered[bit]) {
                coveredBits.insert(bit);
              }
            }
            fallback = nullptr;
          }
        }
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

llvm::Value *InterfaceRewriter::extractSlotResult(llvm::IRBuilder<> &builder,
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

std::string InterfaceRewriter::unitName(llvm::GlobalVariable *global) const {
  for (auto &[candidate, unit] : Units) {
    if (candidate == global) {
      return unit.Name;
    }
  }
  return {};
}

} // namespace notdec::bin2llvm
