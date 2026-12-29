#include "RegisterDemandInternal.h"

namespace notdec::bin2llvm {

namespace demand_detail {

// 未逃逸 native frame 的识别。Phase 2 的未逃逸帧槽 store 不是观察点，只有
// 同帧存在被观察的 load、或该槽是某个可分析调用点的传出栈实参时，store 的
// value 才进入使用闭包。所以逃逸判定必须沿整数派生的地址链完整走到叶子：
// 只要帧地址可能交给 callee、存进内存或返回，整个函数就不能按未逃逸帧处理。
// 允许穿透常量地址派生（cast/GEP/ptrtoint/inttoptr/zext/trunc/add/sub/or），
// 只接受 load/store 的指针操作数与 native_frame.keep 作为终端使用。
bool nativeFrameEscapes(llvm::AllocaInst &frame) {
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
      if (llvm::isa<llvm::ICmpInst>(user)) {
        // 比较只产生 i1，既不捕获指针，也不会经该指针写内存。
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
            ((callee->getName() == "notdec.register.native_frame.keep" &&
              llvm::is_contained(call->args(), value)) ||
             isNativeCallsiteSpName(callee->getName()))) {
          continue;
        }
        return true;
      }
      // ret / phi / select / call_in / 普通 call / 其他内建：一律逃逸。
      return true;
    }
  }
  return false;
}

FrameEscapeInfo computeFrameEscapeInfo(llvm::AllocaInst &frame,
                                       const llvm::DataLayout &DL) {
  FrameEscapeInfo info;
  bool hasEscape = false;
  bool unboundedEscape = false;
  std::optional<int64_t> minEscapedOffset;

  auto recordEscape = [&](std::optional<int64_t> escapedOffset) {
    hasEscape = true;
    if (!escapedOffset) {
      unboundedEscape = true;
      return;
    }
    if (!minEscapedOffset || *escapedOffset < *minEscapedOffset) {
      minEscapedOffset = escapedOffset;
    }
  };

  // exact: 指针语义的精确偏移（GEP/Add/Sub/trunc 指针宽等保持）；
  // origin: 位操作派生值的来源帧偏移（trunc/lshr/ZExt/Or 等只降级
  // exact，来源不变）。逃逸点优先用 exact，无 exact 时用 origin；
  // 多路径冲突或非常量混合使两者分别降级，动态 GEP 使 origin 也未知。
  std::map<llvm::Value *, std::optional<int64_t>> offsetByValue;
  std::map<llvm::Value *, std::optional<int64_t>> originByValue;
  llvm::SmallVector<llvm::Value *, 16> worklist;
  offsetByValue[&frame] = 0;
  originByValue[&frame] = 0;
  worklist.push_back(&frame);

  auto enqueueDerived = [&](llvm::Value *derived,
                            std::optional<int64_t> newExact,
                            std::optional<int64_t> newOrigin) {
    auto exactIt = offsetByValue.find(derived);
    auto originIt = originByValue.find(derived);
    if (exactIt == offsetByValue.end()) {
      offsetByValue.emplace(derived, newExact);
      originByValue.emplace(derived, newOrigin);
      worklist.push_back(derived);
      return;
    }
    bool degraded = false;
    if (exactIt->second != newExact && exactIt->second.has_value()) {
      exactIt->second = std::nullopt;
      degraded = true;
    }
    if (originIt->second != newOrigin && originIt->second.has_value()) {
      originIt->second = std::nullopt;
      degraded = true;
    }
    if (degraded) {
      worklist.push_back(derived);
    }
  };

  auto addOffset = [](std::optional<int64_t> base,
                      int64_t delta) -> std::optional<int64_t> {
    if (!base) {
      return std::nullopt;
    }
    if ((delta > 0 &&
         *base > std::numeric_limits<int64_t>::max() - delta) ||
        (delta < 0 &&
         *base < std::numeric_limits<int64_t>::min() - delta)) {
      return std::nullopt;
    }
    return *base + delta;
  };

  auto constOffsetOf = [](llvm::Value *operand, int64_t &result) -> bool {
    auto *constant = llvm::dyn_cast_or_null<llvm::ConstantInt>(operand);
    if (constant == nullptr || constant->getBitWidth() > 64) {
      return false;
    }
    result = constant->getSExtValue();
    return true;
  };

  while (!worklist.empty()) {
    llvm::Value *value = worklist.pop_back_val();
    auto offsetIt = offsetByValue.find(value);
    std::optional<int64_t> exactOffset =
        offsetIt == offsetByValue.end() ? std::nullopt : offsetIt->second;
    auto originIt = originByValue.find(value);
    std::optional<int64_t> originOffset =
        originIt == originByValue.end() ? std::nullopt : originIt->second;
    std::optional<int64_t> escapeOffset =
        exactOffset ? exactOffset : originOffset;
    for (llvm::User *user : value->users()) {
      if (auto *cast = llvm::dyn_cast<llvm::BitCastInst>(user)) {
        if (cast->getOperand(0) != value) {
          recordEscape(std::nullopt);
        } else {
          enqueueDerived(cast, exactOffset, originOffset);
        }
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::AddrSpaceCastInst>(user)) {
        if (cast->getOperand(0) != value) {
          recordEscape(std::nullopt);
        } else {
          enqueueDerived(cast, exactOffset, originOffset);
        }
        continue;
      }
      if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(user)) {
        if (gep->getPointerOperand() != value) {
          recordEscape(std::nullopt);
          continue;
        }
        std::optional<int64_t> newOffset;
        if (exactOffset) {
          llvm::APInt apOff(DL.getIndexSizeInBits(
                                gep->getPointerAddressSpace()),
                            0);
          if (gep->accumulateConstantOffset(DL, apOff) &&
              apOff.getBitWidth() <= 64) {
            newOffset = addOffset(exactOffset, apOff.getSExtValue());
          }
        }
        enqueueDerived(gep, newOffset, newOffset);
        continue;
      }
      if (llvm::isa<llvm::ICmpInst>(user)) {
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::PtrToIntInst>(user)) {
        if (cast->getOperand(0) != value) {
          recordEscape(std::nullopt);
        } else {
          enqueueDerived(cast, exactOffset, originOffset);
        }
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::IntToPtrInst>(user)) {
        if (cast->getOperand(0) != value) {
          recordEscape(std::nullopt);
        } else {
          enqueueDerived(cast, exactOffset, originOffset);
        }
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::ZExtInst>(user)) {
        if (cast->getOperand(0) != value) {
          recordEscape(std::nullopt);
        } else {
          enqueueDerived(cast, exactOffset, originOffset);
        }
        continue;
      }
      if (auto *cast = llvm::dyn_cast<llvm::TruncInst>(user)) {
        if (cast->getOperand(0) != value) {
          recordEscape(std::nullopt);
          continue;
        }
        unsigned destBits = 0;
        if (auto *destInt =
                llvm::dyn_cast<llvm::IntegerType>(cast->getType())) {
          destBits = destInt->getBitWidth();
        }
        unsigned pointerBits = DL.getIndexSizeInBits(0);
        enqueueDerived(cast,
                       destBits == pointerBits ? exactOffset : std::nullopt,
                       originOffset);
        continue;
      }
      if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(user)) {
        bool valueIsOp0 = binary->getOperand(0) == value;
        bool valueIsOp1 = binary->getOperand(1) == value;
        llvm::Value *other = nullptr;
        if (valueIsOp0 && !valueIsOp1) {
          other = binary->getOperand(1);
        } else if (valueIsOp1 && !valueIsOp0) {
          other = binary->getOperand(0);
        }
        int64_t constVal = 0;
        if (!constOffsetOf(other, constVal)) {
          // 同源分段的 Or 重组只保留来源，不记未知逃逸；其余非常量
          // 混合视为未知偏移逃逸。
          auto otherOriginIt =
              other != nullptr ? originByValue.find(other)
                               : originByValue.end();
          if (binary->getOpcode() == llvm::Instruction::Or &&
               otherOriginIt != originByValue.end() &&
               otherOriginIt->second.has_value() &&
               originOffset.has_value() &&
               *otherOriginIt->second == *originOffset) {
            enqueueDerived(binary, std::nullopt, originOffset);
          } else {
            recordEscape(std::nullopt);
          }
          continue;
        }
        if (binary->getOpcode() == llvm::Instruction::Add) {
          std::optional<int64_t> newExact = addOffset(exactOffset, constVal);
          enqueueDerived(binary, newExact, newExact);
        } else if (binary->getOpcode() == llvm::Instruction::Sub) {
          if (valueIsOp0 &&
              constVal != std::numeric_limits<int64_t>::min()) {
            std::optional<int64_t> newExact =
                addOffset(exactOffset, -constVal);
            enqueueDerived(binary, newExact, newExact);
          } else {
            enqueueDerived(binary, std::nullopt, std::nullopt);
          }
        } else if (binary->getOpcode() == llvm::Instruction::Or) {
          enqueueDerived(binary, std::nullopt, originOffset);
        } else if (binary->getOpcode() == llvm::Instruction::LShr ||
                   binary->getOpcode() == llvm::Instruction::Shl ||
                   binary->getOpcode() == llvm::Instruction::And) {
          // 常量移位/掩码等位切片操作本身是逃逸点，按来源偏移记录，并把
          // 来源继续传给分段派生值。
          recordEscape(escapeOffset);
          enqueueDerived(binary, std::nullopt, originOffset);
        } else {
          // 其余算术/位运算（如 Mul/UDiv/SDiv/Xor）：结果与来源帧无
          // 可靠偏移关系，按未知偏移逃逸且不传播 originOffset。
          recordEscape(std::nullopt);
          enqueueDerived(binary, std::nullopt, std::nullopt);
        }
        continue;
      }
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(user)) {
        if (load->getPointerOperand() != value) {
          recordEscape(std::nullopt);
        } else if (!exactOffset) {
          unboundedEscape = true;
        }
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(user)) {
        if (store->getPointerOperand() == value &&
            store->getValueOperand() != value) {
          if (!exactOffset) {
            unboundedEscape = true;
          }
        } else {
          recordEscape(escapeOffset);
        }
        continue;
      }
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(user)) {
        llvm::Function *callee = call->getCalledFunction();
        if (callee != nullptr &&
            ((callee->getName() == "notdec.register.native_frame.keep" &&
              llvm::is_contained(call->args(), value)) ||
             isNativeCallsiteSpName(callee->getName()))) {
          continue;
        }
        if (call->getCalledOperand() == value) {
          recordEscape(std::nullopt);
        } else {
          recordEscape(escapeOffset);
        }
        continue;
      }
      if (llvm::isa<llvm::PHINode>(user) ||
          llvm::isa<llvm::SelectInst>(user) ||
          llvm::isa<llvm::FreezeInst>(user) ||
          llvm::isa<llvm::ReturnInst>(user)) {
        recordEscape(escapeOffset);
      } else {
        recordEscape(std::nullopt);
      }
    }
  }

  info.Escapes = hasEscape;
  if (hasEscape && !unboundedEscape && minEscapedOffset &&
      *minEscapedOffset > 0) {
    info.HasSafeLowBound = true;
    info.SafeLowBound = *minEscapedOffset;
  }
  return info;
}

bool nativeFrameObjectEscapes(llvm::Function &function) {
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&instruction);
    if (alloca == nullptr || !alloca->hasName() ||
        !(alloca->getName().starts_with("notdec_stack.native") ||
          alloca->getName().starts_with("notdec_stack.shadow"))) {
      continue;
    }
    if (nativeFrameEscapes(*alloca)) {
      return true;
    }
  }
  return false;
}

bool loadOnlyFeedsPreservedExit(llvm::LoadInst &load,
                                const llvm::GlobalVariable *preservedGlobal) {
  // 契约：调用方负责先豁免 use_empty() 的普通死 load；本函数只接受非
  // volatile、非 atomic、存在真实用户链、且全部用户链最终命中至少一条
  // 匹配 preservedGlobal 的 Exit 边界的 load。任何其它使用均视为语义读者。
  if (load.isVolatile() || load.isAtomic() || load.use_empty() ||
      preservedGlobal == nullptr) {
    return false;
  }
  constexpr unsigned kMaxNodes = 32;
  llvm::SmallVector<llvm::Value *, 16> worklist;
  llvm::SmallPtrSet<llvm::Value *, 16> visited;
  worklist.push_back(&load);
  visited.insert(&load);
  unsigned nodeCount = 1;
  bool sawExit = false;
  while (!worklist.empty()) {
    llvm::Value *value = worklist.pop_back_val();
    for (llvm::User *user : value->users()) {
      if (llvm::isa<llvm::PHINode>(user) ||
          llvm::isa<llvm::BitCastInst>(user) ||
          llvm::isa<llvm::ZExtInst>(user) ||
          llvm::isa<llvm::TruncInst>(user) ||
          llvm::isa<llvm::FreezeInst>(user)) {
        if (visited.insert(user).second) {
          if (++nodeCount > kMaxNodes) {
            return false;
          }
          worklist.push_back(user);
        }
        continue;
      }
      if (auto *call = llvm::dyn_cast<llvm::CallInst>(user)) {
        std::optional<NativeRegisterBoundaryInfo> boundary =
            parseNativeRegisterBoundary(*call);
        if (boundary &&
            boundary->Kind == NativeRegisterBoundaryKind::Exit &&
            boundary->Global == preservedGlobal && boundary->Value == value) {
          sawExit = true;
          continue;
        }
      }
      return false;
    }
  }
  return sawExit;
}

bool collectDerivedFrameAllocas(
    const llvm::Value *ptr, llvm::SmallVectorImpl<llvm::AllocaInst *> &out) {
  constexpr unsigned kMaxNodes = 64;
  if (ptr == nullptr) {
    return true;
  }
  llvm::SmallPtrSet<const llvm::Value *, 32> visited;
  llvm::SmallVector<const llvm::Value *, 16> worklist;
  worklist.push_back(ptr);
  auto enqueue = [&](const llvm::Value *operand) {
    if (operand != nullptr) {
      worklist.push_back(operand);
    }
  };
  while (!worklist.empty()) {
    const llvm::Value *value = worklist.pop_back_val();
    if (!visited.insert(value).second) {
      continue;
    }
    if (visited.size() > kMaxNodes) {
      return false;
    }
    if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(value)) {
      out.push_back(const_cast<llvm::AllocaInst *>(alloca));
      continue;
    }
    if (auto *gep = llvm::dyn_cast<llvm::GEPOperator>(value)) {
      enqueue(gep->getPointerOperand());
      continue;
    }
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
      for (const llvm::Use &use : phi->operands()) {
        enqueue(use.get());
      }
      continue;
    }
    if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
      enqueue(select->getCondition());
      enqueue(select->getTrueValue());
      enqueue(select->getFalseValue());
      continue;
    }
    if (auto *freeze = llvm::dyn_cast<llvm::FreezeInst>(value)) {
      enqueue(freeze->getOperand(0));
      continue;
    }
    if (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
      // 覆盖 BitCast/AddrSpaceCast/PtrToInt/IntToPtr/ZExt/SExt/Trunc 等。
      enqueue(cast->getOperand(0));
      continue;
    }
    if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
      // 整数地址算术（Add/Sub/And/Or/Shl/LShr 等）都按双向可达保守回溯。
      enqueue(binary->getOperand(0));
      enqueue(binary->getOperand(1));
      continue;
    }
    if (auto *constant = llvm::dyn_cast<llvm::ConstantExpr>(value)) {
      // 常量表达式同样可能承载 GEP/cast/地址算术派生的指针或整数。
      for (const llvm::Use &use : constant->operands()) {
        enqueue(use.get());
      }
      continue;
    }
  }
  return true;
}

} // namespace demand_detail

using namespace demand_detail;

NativeStackAddressAnalysis *DemandAnalyzer::stackAnalysis(llvm::Function &function) {
  if (StackPointer == nullptr) {
    return nullptr;
  }
  auto it = StackAnalyses.find(&function);
  if (it == StackAnalyses.end()) {
    it = StackAnalyses
             .emplace(&function,
                      std::make_unique<NativeStackAddressAnalysis>(
                          function, StackPointer, Abi.StackPointer))
             .first;
  }
  return it->second.get();
}

// 解析指针落在哪个 native frame 的常量偏移上，不判断帧是否逃逸。逃逸帧上
// 的序言保存仍需要这个偏移来确认它没有被同帧的地址取整使用真正观察。
std::optional<NativeStackAddress>
DemandAnalyzer::frameAddress(llvm::Instruction &instruction, llvm::Value *pointer) {
  llvm::Function *function = instruction.getFunction();
  if (function == nullptr) {
    return std::nullopt;
  }
  NativeStackAddressAnalysis *analysis = stackAnalysis(*function);
  if (analysis == nullptr) {
    return std::nullopt;
  }
  std::optional<NativeStackAddress> address =
      analysis->addressForPointer(pointer);
  if (!address || address->Kind != NativeStackAddressKind::NativeFrame) {
    return std::nullopt;
  }
  auto *base = llvm::dyn_cast_or_null<llvm::AllocaInst>(address->Base);
  if (base == nullptr) {
    return std::nullopt;
  }
  return address;
}

std::optional<NativeStackAddress>
DemandAnalyzer::nonEscapingFrameAddress(llvm::Instruction &instruction, llvm::Value *pointer) {
  std::optional<NativeStackAddress> address =
      frameAddress(instruction, pointer);
  if (!address) {
    return std::nullopt;
  }
  auto *base = llvm::cast<llvm::AllocaInst>(address->Base);
  if (NonEscapingFrames.count(base) == 0) {
    return std::nullopt;
  }
  return address;
}

void DemandAnalyzer::collectPtrToIntActualUses(llvm::PtrToIntInst &ptrToInt,
                               IndexedPtrToIntUse &entry) {
  constexpr unsigned kMaxDepth = 32;
  constexpr unsigned kMaxNodes = 256;
  struct WorkItem {
    llvm::Value *Value;
    unsigned Depth;
  };
  llvm::SmallPtrSet<llvm::Value *, 32> visited;
  llvm::SmallVector<WorkItem, 16> worklist;
  visited.insert(&ptrToInt);
  worklist.push_back({&ptrToInt, 0});
  unsigned nodeCount = 0;
  while (!worklist.empty()) {
    WorkItem item = worklist.pop_back_val();
    for (llvm::User *user : item.Value->users()) {
      if (++nodeCount > kMaxNodes) {
        entry.ImmediateEscape = true;
        entry.ActualUses.clear();
        return;
      }
      auto *inst = llvm::dyn_cast<llvm::Instruction>(user);
      if (inst == nullptr) {
        entry.ImmediateEscape = true;
        entry.ActualUses.clear();
        return;
      }
      if (!visited.insert(inst).second) {
        continue;
      }
      bool penetrable = false;
      if (llvm::isa<llvm::CastInst>(inst) ||
          llvm::isa<llvm::GetElementPtrInst>(inst)) {
        penetrable = true;
      } else if (auto *binOp = llvm::dyn_cast<llvm::BinaryOperator>(inst)) {
        unsigned opcode = binOp->getOpcode();
        if (opcode == llvm::Instruction::Add ||
            opcode == llvm::Instruction::Sub ||
            opcode == llvm::Instruction::Or ||
            opcode == llvm::Instruction::And) {
          llvm::Value *other = binOp->getOperand(0) == item.Value
                                   ? binOp->getOperand(1)
                                   : binOp->getOperand(0);
          penetrable = llvm::isa<llvm::Constant>(other);
        }
      }
      if (penetrable) {
        if (item.Depth >= kMaxDepth) {
          entry.ImmediateEscape = true;
          entry.ActualUses.clear();
          return;
        }
        worklist.push_back({inst, item.Depth + 1});
      } else {
        entry.ActualUses.push_back(inst);
      }
    }
  }
}

void DemandAnalyzer::indexPtrToIntAccess(
    llvm::PtrToIntInst &ptrToInt,
    llvm::SmallPtrSetImpl<llvm::AllocaInst *> &touchedBases) {
  std::optional<NativeStackAddress> address =
      frameAddress(ptrToInt, ptrToInt.getOperand(0));
  if (!address) {
    return;
  }
  auto *base = llvm::dyn_cast_or_null<llvm::AllocaInst>(address->Base);
  if (base == nullptr) {
    return;
  }
  IndexedPtrToIntUse entry;
  entry.Offset = address->Offset;
  collectPtrToIntActualUses(ptrToInt, entry);
  FrameAccessIndexes[base].PtrToInts.push_back(std::move(entry));
  touchedBases.insert(base);
}

void DemandAnalyzer::indexLoadAccess(llvm::LoadInst &load,
                     llvm::SmallPtrSetImpl<llvm::AllocaInst *> &touchedBases) {
  std::optional<NativeStackAddress> address =
      frameAddress(load, load.getPointerOperand());
  llvm::AllocaInst *resolvedBase = nullptr;
  if (address) {
    resolvedBase = llvm::dyn_cast_or_null<llvm::AllocaInst>(address->Base);
    if (resolvedBase != nullptr) {
      uint64_t loadSize = Module.getDataLayout()
                              .getTypeStoreSize(load.getType())
                              .getFixedValue();
      FrameAccessIndexes[resolvedBase].Loads.push_back(
          IndexedLoadAccess{address->Offset, loadSize, &load});
      touchedBases.insert(resolvedBase);
    }
  }
  if (resolvedBase == nullptr) {
    // M1：指针无法解析为唯一 (base, offset)（PHI/Select 合并、动态 inttoptr
    // 加法等）时，旧版只沿 stripPointerCasts/GEP 链找单一 alloca 会漏检。
    // 有界回溯收集所有可达 alloca，对每个都保守标记未解析 load。
    llvm::SmallVector<llvm::AllocaInst *, 8> derivedBases;
    bool converged = collectDerivedFrameAllocas(load.getPointerOperand(),
                                                derivedBases);
    if (!converged) {
      // 节点预算耗尽：按 fail-closed 对函数内全部已知帧 alloca 标记。
      llvm::Function *function = load.getFunction();
      if (function != nullptr) {
        for (llvm::Instruction &instruction : llvm::instructions(*function)) {
          auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&instruction);
          if (alloca != nullptr && alloca->hasName() &&
              (alloca->getName().starts_with("notdec_stack.native") ||
               alloca->getName().starts_with("notdec_stack.shadow") ||
               alloca->getName().starts_with("notdec_stack.aligned"))) {
            FrameAccessIndexes[alloca].HasUnresolvedLoad = true;
            touchedBases.insert(alloca);
          }
        }
        auto basesIt = FrameBases.find(function);
        if (basesIt != FrameBases.end()) {
          for (llvm::AllocaInst *base : basesIt->second) {
            FrameAccessIndexes[base].HasUnresolvedLoad = true;
            touchedBases.insert(base);
          }
        }
      }
      for (auto &[base, index] : FrameAccessIndexes) {
        if (base != nullptr && base->getFunction() == load.getFunction()) {
          index.HasUnresolvedLoad = true;
          touchedBases.insert(base);
        }
      }
    } else {
      for (llvm::AllocaInst *base : derivedBases) {
        if (base == nullptr || base == resolvedBase) {
          continue;
        }
        FrameAccessIndexes[base].HasUnresolvedLoad = true;
        touchedBases.insert(base);
      }
    }
    return;
  }
  // 已解析 load 保留旧行为：若 stripPointerCasts/GEP 链指向另一 alloca，
  // 该 alloca 上的同址 load 仍可能未解析，继续保守标记。
  llvm::Value *derived = load.getPointerOperand();
  while (true) {
    derived = derived->stripPointerCasts();
    auto *gep = llvm::dyn_cast<llvm::GEPOperator>(derived);
    if (gep == nullptr) {
      break;
    }
    derived = gep->getPointerOperand();
  }
  auto *derivedBase = llvm::dyn_cast<llvm::AllocaInst>(derived);
  if (derivedBase != nullptr && derivedBase != resolvedBase) {
    FrameAccessIndexes[derivedBase].HasUnresolvedLoad = true;
    touchedBases.insert(derivedBase);
  }
}

void DemandAnalyzer::sortPtrToIntAccessIndexes(
    const llvm::SmallPtrSetImpl<llvm::AllocaInst *> &touchedBases) {
  for (llvm::AllocaInst *base : touchedBases) {
    auto it = FrameAccessIndexes.find(base);
    if (it == FrameAccessIndexes.end()) {
      continue;
    }
    llvm::sort(it->second.PtrToInts,
               [](const IndexedPtrToIntUse &left,
                  const IndexedPtrToIntUse &right) {
                 return left.Offset < right.Offset;
               });
  }
}

void DemandAnalyzer::ensureFrameAccessIndex(llvm::Function &function) {
  if (!FrameAccessIndexedFunctions.insert(&function).second) {
    return;
  }
  llvm::SmallPtrSet<llvm::AllocaInst *, 8> touchedBases;
  for (llvm::Instruction &instruction : llvm::instructions(function)) {
    if (auto *ptrToInt = llvm::dyn_cast<llvm::PtrToIntInst>(&instruction)) {
      indexPtrToIntAccess(*ptrToInt, touchedBases);
    } else if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
      indexLoadAccess(*load, touchedBases);
    }
  }
  sortPtrToIntAccessIndexes(touchedBases);
}

DemandAnalyzer::FunctionBlockReachability &
DemandAnalyzer::functionBlockReachability(llvm::Function &function) {
  auto &info = BlockReachabilities[&function];
  if (!info.Initialized) {
    info.Initialized = true;
    unsigned nextId = 0;
    for (llvm::BasicBlock &block : function) {
      info.BlockIds[&block] = nextId++;
    }
    info.BlockCount = nextId;
  }
  return info;
}

const DemandAnalyzer::BlockReachability &
DemandAnalyzer::anchorBlockReachability(FunctionBlockReachability &info,
                                        llvm::BasicBlock *anchorBlock) {
  auto existing = info.ByAnchor.find(anchorBlock);
  if (existing != info.ByAnchor.end()) {
    return existing->second;
  }
  BlockReachability entry;
  entry.Forward.resize(info.BlockCount);
  entry.Backward.resize(info.BlockCount);
  auto anchorIdIt = info.BlockIds.find(anchorBlock);
  if (anchorIdIt != info.BlockIds.end()) {
    entry.Forward.set(anchorIdIt->second);
    entry.Backward.set(anchorIdIt->second);
    llvm::SmallVector<llvm::BasicBlock *, 32> worklist;
    worklist.push_back(anchorBlock);
    while (!worklist.empty()) {
      llvm::BasicBlock *block = worklist.pop_back_val();
      for (auto it = llvm::succ_begin(block); it != llvm::succ_end(block);
           ++it) {
        llvm::BasicBlock *succ = *it;
        auto succId = info.BlockIds.find(succ);
        if (succId == info.BlockIds.end() ||
            entry.Forward.test(succId->second)) {
          continue;
        }
        entry.Forward.set(succId->second);
        worklist.push_back(succ);
      }
    }
    worklist.clear();
    worklist.push_back(anchorBlock);
    while (!worklist.empty()) {
      llvm::BasicBlock *block = worklist.pop_back_val();
      for (auto it = llvm::pred_begin(block); it != llvm::pred_end(block);
           ++it) {
        llvm::BasicBlock *pred = *it;
        auto predId = info.BlockIds.find(pred);
        if (predId == info.BlockIds.end() ||
            entry.Backward.test(predId->second)) {
          continue;
        }
        entry.Backward.set(predId->second);
        worklist.push_back(pred);
      }
    }
  }
  auto inserted = info.ByAnchor.try_emplace(anchorBlock, std::move(entry));
  return inserted.first->second;
}

// anchor == nullptr 时保持全函数流不敏感语义：任意落在
// [offset, offset+size) 内的 ptrtoint 都算逃逸。anchor != nullptr 时只
// 当某个 ptrtoint 的实际使用点与 anchor 可能同路径共现（同块，或 CFG
// 上任一方向可达）时才算对 anchor 的逃逸；全部实际使用点与 anchor
// 严格互不可达（互斥分支）时，该 ptrtoint 不构成对 anchor 的逃逸。
bool DemandAnalyzer::frameSlotHasPtrToIntEscape(llvm::Function &function,
                               llvm::AllocaInst *base, int64_t offset,
                               uint64_t size,
                               const llvm::Instruction *anchor) {
  ensureFrameAccessIndex(function);
  auto indexIt = FrameAccessIndexes.find(base);
  if (indexIt == FrameAccessIndexes.end()) {
    return false;
  }
  const int64_t begin = offset;
  const int64_t end = offset + static_cast<int64_t>(size);
  llvm::BasicBlock *anchorBlock = nullptr;
  if (anchor != nullptr) {
    anchorBlock = const_cast<llvm::BasicBlock *>(anchor->getParent());
  }
  FunctionBlockReachability *reachabilityInfo = nullptr;
  const BlockReachability *anchorReachability = nullptr;
  auto &candidates = indexIt->second.PtrToInts;
  auto candidateIt = std::lower_bound(
      candidates.begin(), candidates.end(), begin,
      [](const IndexedPtrToIntUse &entry, int64_t value) {
        return entry.Offset < value;
      });
  for (; candidateIt != candidates.end() && candidateIt->Offset < end;
       ++candidateIt) {
    if (anchor == nullptr || anchorBlock == nullptr) {
      return true;
    }
    if (candidateIt->ImmediateEscape) {
      return true;
    }
    if (candidateIt->ActualUses.empty()) {
      continue;
    }
    for (llvm::Instruction *useInst : candidateIt->ActualUses) {
      llvm::BasicBlock *useBlock = useInst->getParent();
      if (useBlock == nullptr || useBlock == anchorBlock) {
        return true;
      }
      if (reachabilityInfo == nullptr) {
        llvm::Function *anchorFunction = anchorBlock->getParent();
        if (anchorFunction == nullptr) {
          continue;
        }
        reachabilityInfo = &functionBlockReachability(*anchorFunction);
        anchorReachability =
            &anchorBlockReachability(*reachabilityInfo, anchorBlock);
      }
      auto useIdIt = reachabilityInfo->BlockIds.find(useBlock);
      if (useIdIt == reachabilityInfo->BlockIds.end()) {
        continue;
      }
      unsigned useId = useIdIt->second;
      if (anchorReachability->Forward.test(useId) ||
          anchorReachability->Backward.test(useId)) {
        return true;
      }
    }
  }
  return false;
}

// 全函数内是否存在与 [offset, offset+size) 重叠的常量偏移 load，或同 base
// 派生但无法解析为常量偏移的 load。后者保守视为可能重读该槽；寄存器
// spill/reload 必为常量帧偏移，与 frameSlotHasPtrToIntEscape 的判据一致
// （Os/install FUN_b1a6 / Os/mv FUN_a11e 已核实：无来自 base 的动态
// 偏移 load，R14 保存槽 offset 576 无任何 load）。
bool DemandAnalyzer::frameSlotHasOverlappingLoad(llvm::Function &function,
                                 llvm::AllocaInst *base, int64_t offset,
                                 uint64_t size) {
  ensureFrameAccessIndex(function);
  auto indexIt = FrameAccessIndexes.find(base);
  if (indexIt == FrameAccessIndexes.end()) {
    return false;
  }
  if (indexIt->second.HasUnresolvedLoad) {
    return true;
  }
  const int64_t begin = offset;
  const int64_t end = offset + static_cast<int64_t>(size);
  for (const IndexedLoadAccess &load : indexIt->second.Loads) {
    int64_t loadBegin = load.Offset;
    int64_t loadEnd = loadBegin + static_cast<int64_t>(load.Size);
    if (loadBegin < end && begin < loadEnd) {
      return true;
    }
  }
  return false;
}

// 与 frameSlotHasOverlappingLoad 相同的重叠判据，但仅流向尾声恢复边界
// notdec.reg.exit(@preservedGlobal) 的 load 不算语义读者：若 LiveOut 观察位
// 非零，exit 边界本身会沿值链把观察位反向传回保存值；若 LiveOut 为零，
// 该恢复 load 在 Phase 3 会被删除。未解析 load 仍保守视为语义读者。
bool DemandAnalyzer::frameSlotHasOverlappingSemanticLoad(
    llvm::Function &function, llvm::AllocaInst *base, int64_t offset,
    uint64_t size, const llvm::GlobalVariable *preservedGlobal) {
  ensureFrameAccessIndex(function);
  auto indexIt = FrameAccessIndexes.find(base);
  if (indexIt == FrameAccessIndexes.end()) {
    return false;
  }
  if (indexIt->second.HasUnresolvedLoad) {
    return true;
  }
  const int64_t begin = offset;
  const int64_t end = offset + static_cast<int64_t>(size);
  for (const IndexedLoadAccess &load : indexIt->second.Loads) {
    int64_t loadBegin = load.Offset;
    int64_t loadEnd = loadBegin + static_cast<int64_t>(load.Size);
    if (loadBegin < end && begin < loadEnd) {
      if (load.Load != nullptr) {
        // 普通（非 volatile、非 atomic）死 load 不读值也无副作用，直接豁免；
        // 其余 load 必须通过 loadOnlyFeedsPreservedExit 的严格 Exit-only 契约。
        if (!load.Load->isVolatile() && !load.Load->isAtomic() &&
            load.Load->use_empty()) {
          continue;
        }
        if (loadOnlyFeedsPreservedExit(*load.Load, preservedGlobal)) {
          continue;
        }
      }
      return true;
    }
  }
  return false;
}

// 返回该值最终唯一对应的、已证保留的寄存器 GlobalVariable；无法证明、
// 纯环无基例或混入多个不同寄存器时返回 nullptr。共享单调反向 Worklist
// 求解器消除了 Phase 2/3 两份递归 DFS 的语义漂移与菱形 DAG 指数复杂度。
llvm::GlobalVariable *DemandAnalyzer::provenPreservedCalleeSavedGlobal(
    llvm::Value *value, llvm::Function &function, llvm::AllocaInst *frame,
    bool allowLowByteUsed) {
  PreservedCalleeSavedGlobalCacheKey key{value, &function, frame,
                                         allowLowByteUsed};
  auto cacheIt = ProvenPreservedCalleeSavedGlobalCache.find(key);
  if (cacheIt != ProvenPreservedCalleeSavedGlobalCache.end()) {
    return cacheIt->second;
  }
  llvm::GlobalVariable *result = computeProvenPreservedCalleeSavedGlobal(
      value, function, frame, allowLowByteUsed);
  ProvenPreservedCalleeSavedGlobalCache.try_emplace(key, result);
  return result;
}

llvm::GlobalVariable *DemandAnalyzer::computeProvenPreservedCalleeSavedGlobal(
    llvm::Value *value, llvm::Function &function, llvm::AllocaInst *frame,
    bool allowLowByteUsed) {
  auto matchLeaf = [&](llvm::Value *candidate,
                       unsigned maxObservedBits) -> CalleeSavedLeafMatch {
    auto *call = llvm::dyn_cast<llvm::CallInst>(candidate);
    if (call == nullptr) {
      return {};
    }
    std::optional<NativeRegisterBoundaryInfo> boundary =
        parseNativeRegisterBoundary(*call);
    if (!boundary ||
        boundary->Kind != NativeRegisterBoundaryKind::Entry) {
      return {};
    }
    if (boundary->Global == nullptr || boundary->BitWidth == 0) {
      return {CalleeSavedLeafMatchKind::InvalidLeaf, nullptr};
    }
    if (!call->getType()->isIntegerTy() ||
        call->getType()->getIntegerBitWidth() != boundary->BitWidth) {
      return {CalleeSavedLeafMatchKind::InvalidLeaf, nullptr};
    }
    auto widthIt = Widths.find(boundary->Global);
    if (widthIt == Widths.end() || widthIt->second == 0) {
      return {CalleeSavedLeafMatchKind::InvalidLeaf, nullptr};
    }
    unsigned width = widthIt->second;
    if (boundary->BitOffset >= width ||
        static_cast<uint64_t>(boundary->BitWidth) >
            static_cast<uint64_t>(width) - boundary->BitOffset) {
      return {CalleeSavedLeafMatchKind::InvalidLeaf, nullptr};
    }
    auto unitIt = Units.find(boundary->Global);
    if (unitIt == Units.end() ||
        Abi.Unaffected.count(unitIt->second.Name) == 0) {
      return {CalleeSavedLeafMatchKind::InvalidLeaf, nullptr};
    }
    unsigned effectiveBits = boundary->BitWidth;
    if (maxObservedBits > 0 && maxObservedBits < effectiveBits) {
      effectiveBits = maxObservedBits;
    }
    llvm::APInt effectiveMask =
        rangeMask(width, boundary->BitOffset, effectiveBits);
    if (effectiveMask.isZero()) {
      return {CalleeSavedLeafMatchKind::InvalidLeaf, nullptr};
    }
    llvm::APInt unaffectedMask = llvm::APInt::getAllOnes(width);
    auto unaffectedIt = Abi.UnaffectedMasks.find(unitIt->second.Name);
    if (unaffectedIt != Abi.UnaffectedMasks.end() &&
        unaffectedIt->second.getBitWidth() != 0) {
      unaffectedMask = normalize(unaffectedIt->second, width);
    }
    if ((unaffectedMask & effectiveMask) != effectiveMask) {
      return {CalleeSavedLeafMatchKind::InvalidLeaf, nullptr};
    }
    const SummaryRegisterFact *fact = factFor(&function, boundary->Global);
    if (fact == nullptr) {
      return {CalleeSavedLeafMatchKind::InvalidLeaf, nullptr};
    }
    llvm::APInt rawUse = normalize(
        fact->RawMayUseEntryMask.getBitWidth() != 0
            ? fact->RawMayUseEntryMask
            : fact->MayUseEntryMask,
        width);
    llvm::APInt lowByte =
        llvm::APInt::getLowBitsSet(width, std::min(width, 8u));
    llvm::APInt leafMask =
        rangeMask(width, boundary->BitOffset, boundary->BitWidth);
    bool lowByteUsed =
        Options.Sound ? !rawUse.isZero()
                      : !(rawUse & (lowByte | leafMask)).isZero();
    // allowLowByteUsed 只由 isProvenCalleeSavedFrameStore 在已确认该帧槽
    // 无语义读者时开启：低字节入口读存在于别处时，这条死序言保存仍不
    // 是任何观察者的来源。Sound 模式禁止任何放宽。
    if ((lowByteUsed && !(allowLowByteUsed && !Options.Sound)) ||
        !(normalize(fact->MayBeDefinedMask, width) & effectiveMask).isZero()) {
      return {CalleeSavedLeafMatchKind::InvalidLeaf, nullptr};
    }
    return {CalleeSavedLeafMatchKind::ValidLeaf, boundary->Global};
  };
  auto collectFrameReachingStoresForValue =
      [&](llvm::LoadInst &load,
          llvm::SmallVectorImpl<llvm::StoreInst *> &out) -> bool {
    // frame==nullptr 是 EntryStackPointer fallback，其槽 Base 也是
    // nullptr；不要混同，经入口栈槽的 load 不是已证同帧重读。
    if (frame == nullptr) {
      return false;
    }
    std::optional<NativeStackAddress> address =
        frameAddress(load, load.getPointerOperand());
    if (!address || address->Base != frame) {
      return false;
    }
    uint64_t size = Module.getDataLayout()
                        .getTypeStoreSize(load.getType())
                        .getFixedValue();
    if (size == 0 ||
        frameSlotHasPtrToIntEscape(function, frame, address->Offset, size,
                                   &load)) {
      return false;
    }
    return collectReachingFrameStores(load, frame, address->Offset, size,
                                      out);
  };
  return provePreservedCalleeSavedSaveGlobal(
      value, matchLeaf, collectFrameReachingStoresForValue);
}

// 是否有解析到 [offset, offset+size) 的 EntryStackPointer 整数地址逃逸到
// 该保存槽之外。常量 Add/Sub 派生与经 inttoptr 的 load/store 指针操作数
// 不算逃逸（派生值若仍落在区间内会被单独检查）；其余任何使用（call 实参、
// ret、phi、select、store 值操作数、非 load/store 指针等）都保守判逃逸。
bool DemandAnalyzer::entryStackSlotHasEscape(llvm::Function &function,
                             const NativeStackAddressAnalysis &analysis,
                             int64_t offset, uint64_t size) {
  const int64_t end = offset + static_cast<int64_t>(size);
  for (llvm::Instruction &candidate : llvm::instructions(function)) {
    if (!candidate.getType()->isIntegerTy()) {
      continue;
    }
    std::optional<NativeStackAddress> address =
        analysis.addressForIntegerValue(&candidate);
    if (!address ||
        address->Kind != NativeStackAddressKind::EntryStackPointer ||
        address->Offset < offset || address->Offset >= end) {
      continue;
    }
    for (llvm::User *user : candidate.users()) {
      if (auto *intToPtr = llvm::dyn_cast<llvm::IntToPtrInst>(user)) {
        for (llvm::User *pointerUser : intToPtr->users()) {
          if (auto *load = llvm::dyn_cast<llvm::LoadInst>(pointerUser)) {
            if (load->getPointerOperand() == intToPtr) {
              continue;
            }
          } else if (auto *store =
                         llvm::dyn_cast<llvm::StoreInst>(pointerUser)) {
            if (store->getPointerOperand() == intToPtr) {
              continue;
            }
          }
          return true;
        }
        continue;
      }
      if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(user)) {
        if ((binary->getOpcode() == llvm::Instruction::Add ||
             binary->getOpcode() == llvm::Instruction::Sub) &&
            (llvm::isa<llvm::ConstantInt>(binary->getOperand(0)) ||
             llvm::isa<llvm::ConstantInt>(binary->getOperand(1)))) {
          continue;
        }
      }
      return true;
    }
  }
  return false;
}

// 逃逸帧上已证保留的 callee-saved 保存：值最终只来自某个 ABI Unaffected
// 寄存器入口（允许经多跳 PHI / Select / 位拆分重组 / 同帧安全槽位的到达
// 写），且本函数的结构效应事实表明它从不定义该入口值（只保存/恢复）。
// 若帧内没有 ptrtoint 的常量偏移落在该 store 的字节区间内，该保存不会
// 成为任何观察者的值来源，跳过它以免把死保存拉进入口活跃性。入口低位
// 被别处使用（lowByteUsed）时，只有非 Sound 模式且该槽没有语义读者
// （未解析 load，或除尾声恢复 notdec.reg.exit 之外的重叠 load）时，才允许
// 放宽跳过。
bool DemandAnalyzer::isProvenCalleeSavedFrameStore(llvm::StoreInst &store) {
  auto cacheIt = ProvenCalleeSavedFrameStoreCache.find(&store);
  if (cacheIt != ProvenCalleeSavedFrameStoreCache.end()) {
    return cacheIt->second;
  }
  bool result = computeIsProvenCalleeSavedFrameStore(store);
  ProvenCalleeSavedFrameStoreCache.try_emplace(&store, result);
  return result;
}

bool DemandAnalyzer::computeIsProvenCalleeSavedFrameStore(llvm::StoreInst &store) {
  llvm::Function *function = store.getFunction();
  if (function == nullptr) {
    return false;
  }
  std::optional<NativeStackAddress> address =
      frameAddress(store, store.getPointerOperand());
  if (!address) {
    // EntryStackPointer fallback: entry-block callee-saved saves that
    // stack-frame-rewrite never localized (e.g. leave then a second
    // prologue push below the entry RSP). Only a slot strictly below the
    // entry stack pointer, with no escape of that slot address, and a
    // strictly proven preserved entry value may be skipped.
    NativeStackAddressAnalysis *analysis = stackAnalysis(*function);
    if (analysis == nullptr) {
      return false;
    }
    std::optional<NativeStackAddress> entryAddress =
        analysis->addressForPointer(store.getPointerOperand());
    if (!entryAddress ||
        entryAddress->Kind != NativeStackAddressKind::EntryStackPointer) {
      return false;
    }
    uint64_t entrySize = Module.getDataLayout()
                             .getTypeStoreSize(store.getValueOperand()->getType())
                             .getFixedValue();
    if (entrySize == 0 ||
        entrySize > static_cast<uint64_t>(
                        std::numeric_limits<int64_t>::max())) {
      return false;
    }
    if (entryAddress->Offset >= 0 ||
        entryAddress->Offset >
            -static_cast<int64_t>(entrySize)) {
      return false;
    }
    if (entryStackSlotHasEscape(*function, *analysis, entryAddress->Offset,
                                entrySize)) {
      return false;
    }
    return provenPreservedCalleeSavedGlobal(
               store.getValueOperand(), *function, /*frame=*/nullptr,
               /*allowLowByteUsed=*/false) !=
           nullptr;
  }
  auto *base = llvm::cast<llvm::AllocaInst>(address->Base);
  uint64_t size = Module.getDataLayout()
                      .getTypeStoreSize(store.getValueOperand()->getType())
                      .getFixedValue();
  if (size == 0 ||
      frameSlotHasPtrToIntEscape(*function, base, address->Offset, size,
                                 &store)) {
    return false;
  }
  if (provenPreservedCalleeSavedGlobal(store.getValueOperand(), *function,
                                       base,
                                       /*allowLowByteUsed=*/false) !=
      nullptr) {
    return true;
  }
  // 严格判据因入口低字节被使用而拒绝时，仅非 Sound 模式允许放宽；且只有
  // 槽内不存在语义读者（未解析 load 或非尾声恢复 load）时才能跳过：死序言
  // 保存无人观察，跳过它不会丢掉高 32 位入口观察。
  if (Options.Sound) {
    return false;
  }
  llvm::GlobalVariable *preservedGlobal = provenPreservedCalleeSavedGlobal(
      store.getValueOperand(), *function, base,
      /*allowLowByteUsed=*/true);
  if (preservedGlobal == nullptr) {
    return false;
  }
  // B1 护栏：放宽跳过的前提是该保存槽没有语义读者，但逃逸帧（不在
  // SafeLowFrameBounds 内）上 observeFrameLoad 不会把 Exit 的 LiveOut 位
  // 反向传回保存 store；若 Exit 在 Phase 2 定点里收到任何观察位，跳过
  // 序言保存就会静默丢位。仅当以下条件同时成立时，Exit-only load 才可
  // 豁免：
  //   1) 函数不在 PinnedSignatures 中（否则 initializePinnedSignature
  //      会直接 addLiveOut 钉死的返回寄存器）；
  //   2) global 不是 ABI 输出寄存器（不在 Abi.Outputs 且 abiOutputMask
  //      为零），也不是非 Unaffected 的 Abi.InternalReturnRegisters
  //      （Unaffected 本身会被 RegisterEliminationModel 收入
  //      InternalReturnRegisters；initializeAbiReturnLive 只初始化 Abi
  //      输出槽 / InternalReturnRegisters 语义的返回槽，不能因 Unaffected
  //      成员身份阻断 FUN_1f8ca0 的正常放行）；
  //   3) MayBeDefinedMask == 0（严格证明已保证叶区间不被定义；再要求
  //      整掩码为零后，任何调用者 processCallOut 里
  //      writeBits = wanted & defined 恒为 0，绝不会调用 addLiveOut）。
  // Sound 模式已在上面早退（initializeCarrierFirst 仅 Sound 开启）。
  // 满足 1)–3) 时整个 Phase 2 中 LiveOut[function][global] 数学上恒为 0，
  // Exit 永远收不到反向观察需求；否则回退原 frameSlotHasOverlappingLoad，
  // 不豁免任何重叠 load（包括仅流向 Exit 的恢复 load）。
  const SummaryRegisterFact *fact = factFor(function, preservedGlobal);
  const auto widthIt = Widths.find(preservedGlobal);
  const std::string unitName = unitNameForGlobal(preservedGlobal);
  const bool nonPreservedInternalReturn =
      Abi.InternalReturnRegisters.count(unitName) != 0 &&
      Abi.Unaffected.count(unitName) == 0;
  const bool liveOutProvablyZero =
      Options.PinnedSignatures.count(function->getName().str()) == 0 &&
      !nonPreservedInternalReturn && Abi.Outputs.count(unitName) == 0 &&
      abiOutputMask(preservedGlobal).isZero() && fact != nullptr &&
      widthIt != Widths.end() &&
      (fact->MayBeDefinedMask.getBitWidth() == 0 ||
       normalize(fact->MayBeDefinedMask, widthIt->second).isZero());
  if (liveOutProvablyZero) {
    if (frameSlotHasOverlappingSemanticLoad(*function, base, address->Offset,
                                            size, preservedGlobal)) {
      return false;
    }
  } else if (frameSlotHasOverlappingLoad(*function, base, address->Offset,
                                         size)) {
    return false;
  }
  return true;
}

// 逃逸帧安全低区局部 store：严格低于所有逃逸偏移、函数内有重叠 load，
// 且同块其后没有可能读取未建模栈实参的调用时，才跳过全位宽初始观察。
bool DemandAnalyzer::isSafeLowLocalFrameStore(llvm::StoreInst &store) {
  llvm::Function *function = store.getFunction();
  if (function == nullptr) {
    return false;
  }
  std::optional<NativeStackAddress> address =
      frameAddress(store, store.getPointerOperand());
  if (!address) {
    return false;
  }
  auto *base = llvm::cast<llvm::AllocaInst>(address->Base);
  auto boundIt = SafeLowFrameBounds.find(base);
  if (boundIt == SafeLowFrameBounds.end()) {
    return false;
  }
  uint64_t size = Module.getDataLayout()
                      .getTypeStoreSize(store.getValueOperand()->getType())
                      .getFixedValue();
  if (size == 0 || address->Offset < 0 ||
      address->Offset > boundIt->second ||
      size > static_cast<uint64_t>(boundIt->second - address->Offset)) {
    return false;
  }
  if (!frameSlotHasOverlappingLoad(*function, base, address->Offset,
                                   size)) {
    return false;
  }
  for (llvm::Instruction *cursor = store.getNextNode(); cursor != nullptr;
       cursor = cursor->getNextNode()) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(cursor);
    if (call == nullptr || !isAnalyzableCall(*call)) {
      continue;
    }
    llvm::Function *callee = call->getCalledFunction();
    // 内部变参 callee 在接口重建前只能靠 !notdec.vararg 元数据识别：
    // 只查类型 isVarArg 会漏掉已识别但尚未重类型化的内部变参，于是它
    // 溢出栈槽（overflow_arg_area）上的 store 被当成安全低区死 store，
    // 生产该值的调用（如 proper_name_lite 的返回）被误裁为 void。
    if (callee == nullptr || callee->isVarArg() ||
        isNativeVarArgFunction(*callee)) {
      return false;
    }
    if (callee->isDeclaration()) {
      const NativeExternalPrototype *prototype =
          Prototypes != nullptr ? lookupNativeExternalPrototype(
                                      *Prototypes, callee->getName())
                                : nullptr;
      if (prototype == nullptr || prototype->VarArg) {
        return false;
      }
    }
  }
  return true;
}

// 逃逸帧不在 indexFrameAccesses 的常规索引里（那里的 FrameStores 只服务
// 未逃逸帧使用闭包）。多跳 preserved 保存链需要按到达写回溯同一帧的
// load，因此在第一次需要时只针对该 frame 惰性建索引，避免给所有逃逸帧
// 平白增加一次全函数扫描。
void DemandAnalyzer::indexFrameStoresForBase(llvm::AllocaInst *base) {
  if (base == nullptr || FrameStoresByBlock.count(base) != 0) {
    return;
  }
  auto &byBlock = FrameStoresByBlock[base];
  llvm::Function *function = base->getFunction();
  if (function == nullptr) {
    return;
  }
  NativeStackAddressAnalysis *analysis = stackAnalysis(*function);
  if (analysis == nullptr) {
    return;
  }
  for (llvm::Instruction &instruction : llvm::instructions(*function)) {
    auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction);
    if (store == nullptr) {
      continue;
    }
    std::optional<NativeStackAddress> address =
        frameAddress(*store, store->getPointerOperand());
    if (!address || address->Base != base) {
      continue;
    }
    uint64_t size = Module.getDataLayout()
                        .getTypeStoreSize(store->getValueOperand()->getType())
                        .getFixedValue();
    if (size == 0) {
      continue;
    }
    FrameStore frameStore{store, base, address->Offset, size};
    FrameStores[base].push_back(frameStore);
    byBlock[store->getParent()].push_back(frameStore);
  }
  // 指令按函数/基本块/指令链顺序扫描，追加即为块内顺序，无需额外排序。
}

void DemandAnalyzer::indexFrameAccesses() {
  if (StackPointer == nullptr) {
    return;
  }
  for (llvm::Function &function : Module) {
    if (function.isDeclaration()) {
      continue;
    }
    std::vector<llvm::AllocaInst *> frames;
    for (llvm::Instruction &instruction : llvm::instructions(function)) {
      auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&instruction);
      if (alloca != nullptr && alloca->hasName() &&
          (alloca->getName().starts_with("notdec_stack.native") ||
           alloca->getName().starts_with("notdec_stack.shadow"))) {
        frames.push_back(alloca);
      }
    }
    if (frames.empty()) {
      continue;
    }
    if (nativeFrameObjectEscapes(function)) {
      // 同一函数里可能同时有逃逸帧（如 Win64 shadow 参数/保存区）和
      // 未逃逸帧（独立的 callee-saved shadow 桶）；逐帧分类，未逃逸帧
      // 仍按本地帧槽处理，不能因同函数另一帧逃逸而整体放弃。
      for (llvm::AllocaInst *frame : frames) {
        FrameEscapeInfo escapeInfo =
            computeFrameEscapeInfo(*frame, Module.getDataLayout());
        if (!escapeInfo.Escapes) {
          NonEscapingFrames.insert(frame);
          FrameBases[&function].push_back(frame);
        } else if (escapeInfo.HasSafeLowBound) {
          SafeLowFrameBounds[frame] = escapeInfo.SafeLowBound;
          FrameBases[&function].push_back(frame);
        }
      }
    } else {
      for (llvm::AllocaInst *frame : frames) {
        NonEscapingFrames.insert(frame);
        FrameBases[&function].push_back(frame);
      }
    }
    NativeStackAddressAnalysis *analysis = stackAnalysis(function);
    if (analysis == nullptr) {
      continue;
    }
    llvm::SmallPtrSet<llvm::AllocaInst *, 8> storeBases;
    auto frameBasesIt = FrameBases.find(&function);
    if (frameBasesIt != FrameBases.end()) {
      for (llvm::AllocaInst *base : frameBasesIt->second) {
        storeBases.insert(base);
        FrameStoresByBlock.try_emplace(base);
      }
    }
    llvm::SmallPtrSet<llvm::AllocaInst *, 8> touchedAccessBases;
    for (llvm::Instruction &instruction : llvm::instructions(function)) {
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
        if (storeBases.empty()) {
          continue;
        }
        std::optional<NativeStackAddress> address =
            frameAddress(instruction, store->getPointerOperand());
        if (!address) {
          continue;
        }
        auto *base = llvm::cast<llvm::AllocaInst>(address->Base);
        if (storeBases.count(base) == 0) {
          continue;
        }
        if (NonEscapingFrames.count(base) != 0) {
          NonEscapingFrameStores.insert(store);
        }
        uint64_t size = Module.getDataLayout()
                            .getTypeStoreSize(store->getValueOperand()
                                                  ->getType())
                            .getFixedValue();
        if (size == 0) {
          continue;
        }
        FrameStore frameStore{store, base, address->Offset, size};
        FrameStores[base].push_back(frameStore);
        FrameStoresByBlock[base][store->getParent()].push_back(frameStore);
        continue;
      }
      if (auto *ptrToInt =
              llvm::dyn_cast<llvm::PtrToIntInst>(&instruction)) {
        indexPtrToIntAccess(*ptrToInt, touchedAccessBases);
        continue;
      }
      // Loads themselves are handled on demand in transferInstruction();
      // here we only build the read-only frame access index.
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
        indexLoadAccess(*load, touchedAccessBases);
      }
    }
    sortPtrToIntAccessIndexes(touchedAccessBases);
    FrameAccessIndexedFunctions.insert(&function);
  }
}

bool DemandAnalyzer::frameStoreOverlaps(const FrameStore &candidate, int64_t offset,
                        uint64_t size) const {
  int64_t wantedEnd = offset + static_cast<int64_t>(size);
  int64_t candidateEnd =
      candidate.Offset + static_cast<int64_t>(candidate.Size);
  return candidate.Offset < wantedEnd && offset < candidateEnd;
}

bool DemandAnalyzer::frameStoreCovers(const FrameStore &candidate, int64_t offset,
                      uint64_t size) const {
  int64_t wantedEnd = offset + static_cast<int64_t>(size);
  int64_t candidateEnd =
      candidate.Offset + static_cast<int64_t>(candidate.Size);
  return candidate.Offset <= offset && candidateEnd >= wantedEnd;
}

// 有界反向 CFG 到达写收集：从 before 所在块反向扫描，沿前驱块继续，直到
// 每条路径都被一条完全覆盖目标区间的 store 杀死。分支内的帧写入不支配
// 合并块，但仍然是到达写，必须进入使用闭包。返回 true 表示反向遍历完整；
// 返回 false 表示块预算耗尽后已退回“该帧全部重叠 store”，调用方若要求
// 精确到达写（preserved 保存链）必须放弃证明。
bool DemandAnalyzer::collectReachingFrameStores(llvm::Instruction &before,
                                llvm::AllocaInst *base, int64_t offset,
                                uint64_t size,
                                llvm::SmallVectorImpl<llvm::StoreInst *> &out) {
  if (size == 0) {
    return true;
  }
  if (FrameStoresByBlock.count(base) == 0) {
    indexFrameStoresForBase(base);
  }
  auto baseIt = FrameStoresByBlock.find(base);
  if (baseIt == FrameStoresByBlock.end()) {
    return true;
  }
  llvm::SmallVector<llvm::BasicBlock *, 32> worklist;
  llvm::SmallPtrSet<llvm::BasicBlock *, 32> visitedBlocks;
  llvm::SmallPtrSet<llvm::StoreInst *, 32> emitted;
  auto emit = [&](llvm::StoreInst *store) {
    if (store != nullptr && emitted.insert(store).second) {
      out.push_back(store);
    }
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
    auto blockIt = baseIt->second.find(block);
    if (blockIt == baseIt->second.end()) {
      return false;
    }
    for (auto it = blockIt->second.rbegin(); it != blockIt->second.rend();
         ++it) {
      const FrameStore &candidate = *it;
      if (onlyBefore && !candidate.Store->comesBefore(&before)) {
        continue;
      }
      if (!frameStoreOverlaps(candidate, offset, size)) {
        continue;
      }
      emit(candidate.Store);
      if (frameStoreCovers(candidate, offset, size)) {
        killed = true;
        break;
      }
    }
    return killed;
  };
  llvm::BasicBlock *initialBlock = before.getParent();
  if (initialBlock == nullptr) {
    return true;
  }
  // 先只扫 load/store 之前的部分，判断本迭代内是否已被完全覆盖。这里不能
  // 把 initialBlock 放进 visitedBlocks：若块尾存在循环携带 store，后续沿
  // 回边回到同一块时仍需完整扫描块尾。
  if (scanBlock(initialBlock, /*onlyBefore=*/true)) {
    return true;
  }
  if (!budgetExhausted) {
    for (llvm::BasicBlock *predecessor :
         llvm::predecessors(initialBlock)) {
      worklist.push_back(predecessor);
    }
  }
  while (!worklist.empty() && !budgetExhausted) {
    llvm::BasicBlock *block = worklist.pop_back_val();
    if (block == nullptr || !visitedBlocks.insert(block).second) {
      continue;
    }
    // 前驱块（含回边回到 initialBlock 自身）按块尾完整扫描，才能看到
    // before 之后、下一轮迭代才到达的循环携带 store。
    bool killed = scanBlock(block, /*onlyBefore=*/false);
    if (budgetExhausted || killed) {
      continue;
    }
    for (llvm::BasicBlock *predecessor : llvm::predecessors(block)) {
      worklist.push_back(predecessor);
    }
  }
  if (!budgetExhausted) {
    return true;
  }
  // 反向遍历超过块预算：不能漏掉可能到达的写，退回收集该帧所有重叠
  // store（保守 sound）。
  auto storesIt = FrameStores.find(base);
  if (storesIt == FrameStores.end()) {
    return false;
  }
  for (const FrameStore &candidate : storesIt->second) {
    if (frameStoreOverlaps(candidate, offset, size)) {
      emit(candidate.Store);
    }
  }
  return false;
}

// 被观察的帧 load 把使用闭包反向传播到同帧重叠 store 的 value。未逃逸帧的
// store 不再直接作为初始观察值，避免 callee-saved 序言保存把入口寄存器拉进
// 形参。
// 小端下把 load 被观察位按重叠字节区间投影到 store value 的位坐标；
// 条件不满足时返回 nullopt，调用方保守退回全宽。
std::optional<llvm::APInt> DemandAnalyzer::projectFrameLoadDemandBits(
    llvm::LoadInst &load, const llvm::APInt &loadBits,
    llvm::StoreInst &store, llvm::AllocaInst *base, int64_t loadOffset,
    uint64_t loadSize) {
  const llvm::DataLayout &layout = Module.getDataLayout();
  if (!layout.isLittleEndian()) {
    return std::nullopt;
  }
  llvm::Type *loadType = load.getType();
  llvm::Value *storeVal = store.getValueOperand();
  if (llvm::dyn_cast<llvm::IntegerType>(loadType) == nullptr ||
      llvm::dyn_cast<llvm::IntegerType>(storeVal->getType()) == nullptr) {
    return std::nullopt;
  }
  unsigned storeWidth = valueBitWidth(storeVal);
  if (storeWidth == 0 ||
      loadSize > std::numeric_limits<uint64_t>::max() / 8 ||
      loadBits.getBitWidth() != loadSize * 8) {
    return std::nullopt;
  }
  uint64_t storeSize =
      layout.getTypeStoreSize(storeVal->getType()).getFixedValue();
  if (storeSize == 0 ||
      storeSize > std::numeric_limits<uint64_t>::max() / 8 ||
      storeWidth != storeSize * 8) {
    return std::nullopt;
  }
  std::optional<NativeStackAddress> storeAddress =
      frameAddress(store, store.getPointerOperand());
  if (!storeAddress || storeAddress->Base != base) {
    return std::nullopt;
  }
  __int128 loadBegin = loadOffset;
  __int128 loadEnd = loadBegin + static_cast<__int128>(loadSize);
  __int128 storeBegin = storeAddress->Offset;
  __int128 storeEnd = storeBegin + static_cast<__int128>(storeSize);
  __int128 overlapBegin = loadBegin > storeBegin ? loadBegin : storeBegin;
  __int128 overlapEnd = loadEnd < storeEnd ? loadEnd : storeEnd;
  if (overlapEnd <= overlapBegin) {
    return llvm::APInt(storeWidth, 0);
  }
  uint64_t relBeginBytes = static_cast<uint64_t>(overlapBegin - loadBegin);
  uint64_t relEndBytes = static_cast<uint64_t>(overlapEnd - loadBegin);
  uint64_t storeShiftBytes =
      static_cast<uint64_t>(overlapBegin - storeBegin);
  if (relEndBytes > std::numeric_limits<unsigned>::max() / 8 ||
      storeShiftBytes > std::numeric_limits<unsigned>::max() / 8) {
    return std::nullopt;
  }
  unsigned sliceWidth =
      static_cast<unsigned>((relEndBytes - relBeginBytes) * 8);
  unsigned storeShift = static_cast<unsigned>(storeShiftBytes * 8);
  if (sliceWidth == 0 || storeShift >= storeWidth) {
    return llvm::APInt(storeWidth, 0);
  }
  llvm::APInt slice = loadBits
                          .lshr(static_cast<unsigned>(relBeginBytes * 8))
                          .zextOrTrunc(sliceWidth);
  return slice.zextOrTrunc(storeWidth).shl(storeShift);
}

bool DemandAnalyzer::observeFrameLoad(llvm::LoadInst &load, const llvm::APInt &bits,
                      bool hard) {
  if (bits.getBitWidth() == 0 || bits.isZero()) {
    return false;
  }
  std::optional<NativeStackAddress> address =
      frameAddress(load, load.getPointerOperand());
  if (!address) {
    return false;
  }
  auto *base = llvm::cast<llvm::AllocaInst>(address->Base);
  uint64_t size =
      Module.getDataLayout().getTypeStoreSize(load.getType()).getFixedValue();
  bool eligible = NonEscapingFrames.count(base) != 0;
  if (!eligible) {
    auto boundIt = SafeLowFrameBounds.find(base);
    if (boundIt == SafeLowFrameBounds.end() || address->Offset < 0 ||
        address->Offset > boundIt->second ||
        size > static_cast<uint64_t>(boundIt->second - address->Offset)) {
      return false;
    }
  }
  if (size == 0) {
    return true;
  }
  llvm::SmallVector<llvm::StoreInst *, 8> reachingStores;
  collectReachingFrameStores(load, base, address->Offset, size,
                             reachingStores);
  for (llvm::StoreInst *store : reachingStores) {
    std::optional<llvm::APInt> projected = projectFrameLoadDemandBits(
        load, bits, *store, base, address->Offset, size);
    if (!projected) {
      enqueue(store->getValueOperand(),
              fullMaskFor(store->getValueOperand()), hard);
    } else if (!projected->isZero()) {
      enqueue(store->getValueOperand(), *projected, hard);
    }
  }
  return true;
}

// Phase 1 固化的调用点 SP 偏移（相对 notdec_stack.native）。局部 SSA 之后
// @RSP 写已经不存在，这个 metadata 是唯一还能复原栈实参槽的证据。
std::optional<int64_t>
DemandAnalyzer::callsiteStackPointerOffset(llvm::CallBase &call) const {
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
DemandAnalyzer::callerFrameOffsetForStackSlot(llvm::CallBase &call,
                              const NativeSignatureSlot &slot) {
  llvm::Function *function = call.getFunction();
  if (function == nullptr) {
    return std::nullopt;
  }
  // 动态 SP 调用点没有可静态映射到 native frame 的偏移：绝不能回退到
  // `return delta`（那把调用点 SP 假定成 frame+0，会把无关局部变量的
  // store 误传成栈实参）。实参值由 initializeOutgoingStackArguments
  // 的动态分支按锚点 SP 仿射偏移单独播种。
  if (CallsiteSpByOwner.count(&call) != 0) {
    return std::nullopt;
  }
  // 尾调用（jmp）不压返回地址，callee 的栈形参 [RSP_callee + StackOffset]
  // 对应 caller 调用点 SP + StackOffset，不能再减 ABI.StackShift。
  const auto *callInst = llvm::dyn_cast<llvm::CallInst>(&call);
  const bool isTailCall = callInst != nullptr && callInst->isTailCall();
  std::optional<int64_t> delta =
      stackOffsetToCallerDelta(slot.StackOffset, Abi.StackShift, isTailCall);
  if (!delta) {
    return std::nullopt;
  }
  if (std::optional<int64_t> spOffset = callsiteStackPointerOffset(call)) {
    int64_t total = 0;
    if (__builtin_add_overflow(*spOffset, *delta, &total)) {
      return std::nullopt;
    }
    return total;
  }
  NativeStackAddressAnalysis *analysis = stackAnalysis(*function);
  if (analysis == nullptr) {
    return *delta;
  }
  std::optional<NativeStackAddress> stack = analysis->stackPointerBefore(call);
  if (stack && stack->Kind == NativeStackAddressKind::NativeFrame) {
    int64_t total = 0;
    if (__builtin_add_overflow(stack->Offset, *delta, &total)) {
      return std::nullopt;
    }
    return total;
  }
  // The rewritten frame alloca starts at the function's deepest localized
  // stack pointer; at a call point that base is the current SP.  Entry /
  // relative SP states therefore map the ABI slot directly onto the frame.
  return *delta;
}

llvm::ArrayRef<NativeSignatureSlot>
DemandAnalyzer::outgoingStackSlots(llvm::CallBase &call) {
  llvm::Function *callee = call.getCalledFunction();
  if (callee == nullptr) {
    return {};
  }
  auto cached = CalleeStackParams.find(callee);
  if (cached == CalleeStackParams.end()) {
    SignatureShape shape;
    if (!callee->isDeclaration()) {
      appendInternalStackParams(shape, *callee, Units, Abi);
    } else {
      // 声明型 callee（例如 lift 时被跳过的 FUN_de40）：没有函数体可供
      // appendInternalStackParams 收集栈形参，唯一的槽位证据是已知外部
      // 原型或 Phase 1 交接的 !notdec.external_inputs。必须与
      // externalShapeForCall 走同一条路径——只查已知原型会漏掉推断形状
      // 里的 IntegerStack 槽（如 fixed=7 的第 7 参 S 槽，size=8），调用点
      // 的窄写 store（store i32 4B 同起点写入 8B 槽）便永远不会被
      // initializeOutgoingStackArguments 入队观察，入口值（如 %R9 的低
      // 32 位）随之被丢弃。
      shape = externalShapeForCall(*callee);
    }
    std::vector<NativeSignatureSlot> stackSlots;
    for (const NativeSignatureSlot &slot : shape.Params) {
      if (slot.Kind == NativeSignatureSlotKind::IntegerStack ||
          slot.Kind == NativeSignatureSlotKind::FloatStack) {
        stackSlots.push_back(slot);
      }
    }
    cached =
        CalleeStackParams.emplace(callee, std::move(stackSlots)).first;
  }
  return cached->second;
}

// 仿射整数分解：剥离带常量操作数的 add/sub（最多 16 层，带溢出检查），
// 返回 {基底值, 常量偏移}，使 base = root + constOffset。
std::pair<llvm::Value *, int64_t> DemandAnalyzer::decomposeAffineInt(llvm::Value *value) {
  llvm::Value *root = value;
  int64_t offset = 0;
  for (unsigned depth = 0; depth < 16; ++depth) {
    auto *binary = llvm::dyn_cast_or_null<llvm::BinaryOperator>(root);
    if (binary == nullptr) {
      break;
    }
    auto signedConstant = [](llvm::Value *operand,
                             int64_t &result) -> bool {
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
        if ((constant > 0 && offset > std::numeric_limits<int64_t>::max() - constant) ||
            (constant < 0 && offset < std::numeric_limits<int64_t>::min() - constant)) {
          break;
        }
        offset += constant;
        root = binary->getOperand(0);
        continue;
      }
      if (signedConstant(binary->getOperand(0), constant)) {
        if ((constant > 0 && offset > std::numeric_limits<int64_t>::max() - constant) ||
            (constant < 0 && offset < std::numeric_limits<int64_t>::min() - constant)) {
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
      if ((constant > 0 && offset < std::numeric_limits<int64_t>::min() + constant) ||
          (constant < 0 && offset > std::numeric_limits<int64_t>::max() + constant)) {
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
std::optional<int64_t> DemandAnalyzer::resolveDynamicSpAddress(llvm::Value *pointer,
                                                llvm::Value *spRoot,
                                                int64_t spConst,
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
      if ((delta > 0 && gepOffset > std::numeric_limits<int64_t>::max() - delta) ||
          (delta < 0 && gepOffset < std::numeric_limits<int64_t>::min() - delta)) {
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

// 动态 SP 调用点的到达写收集：有界反向 CFG（budget=256），遇到任何
// 中间可分析调用立即停住该路径（保守视为 clobber，绝不跨调用窃取
// 旧 push）；解析不到 SP 仿射基底、也非 NativeFrame 的未知 RAM store
// 同样停住该路径。
void DemandAnalyzer::collectDynamicStackStoresBefore(llvm::CallBase &call,
                                     llvm::Value *spValue, int64_t delta,
                                     uint64_t size,
                                     llvm::SmallVectorImpl<llvm::StoreInst *>
                                         &out) {
  llvm::Function *function = call.getFunction();
  if (function == nullptr || spValue == nullptr || size == 0 ||
      call.getParent() == nullptr) {
    return;
  }
  const llvm::DataLayout &layout = Module.getDataLayout();
  auto [spRoot, spConst] = decomposeAffineInt(spValue);
  const int64_t wantedEnd = delta + static_cast<int64_t>(size);
  NativeStackAddressAnalysis *analysis = stackAnalysis(*function);
  llvm::SmallPtrSet<llvm::StoreInst *, 16> emitted;
  auto emit = [&](llvm::StoreInst *store) {
    if (store != nullptr && emitted.insert(store).second) {
      out.push_back(store);
    }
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
          emit(store);
          if (begin <= delta && end >= wantedEnd) {
            return Path::Killed;
          }
        }
        continue;
      }
      // @SP 全局本身的写不是 RAM 写，不 clobber 栈实参区。
      if (StackPointer != nullptr &&
          store->getPointerOperand()->stripPointerCasts() ==
              StackPointer) {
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
      // 未知 RAM store 可能别名动态栈槽：保守停住该路径。
      return Path::Blocked;
    }
    return Path::Open;
  };
  llvm::BasicBlock *initialBlock = call.getParent();
  Path initial = scanBlock(initialBlock, /*onlyBefore=*/true);
  if (initial != Path::Open || budgetExhausted) {
    return;
  }
  llvm::SmallVector<llvm::BasicBlock *, 32> worklist;
  llvm::SmallPtrSet<llvm::BasicBlock *, 32> visitedBlocks;
  for (llvm::BasicBlock *predecessor : llvm::predecessors(initialBlock)) {
    worklist.push_back(predecessor);
  }
  while (!worklist.empty() && !budgetExhausted) {
    llvm::BasicBlock *block = worklist.pop_back_val();
    if (block == nullptr || !visitedBlocks.insert(block).second) {
      continue;
    }
    if (scanBlock(block, /*onlyBefore=*/false) != Path::Open ||
        budgetExhausted) {
      continue;
    }
    for (llvm::BasicBlock *predecessor : llvm::predecessors(block)) {
      worklist.push_back(predecessor);
    }
  }
}

// 内部变参 callee 的第一个溢出栈槽紧跟最后一个固定栈槽（SysV 按 8 字节
// 对齐）；没有固定栈槽时从 Abi.StackShift 起。溢出槽不在固定栈形参枚举
// 里，appendInternalStackParams 只收集 callee 直接读的入口栈槽。
uint64_t DemandAnalyzer::firstVarArgOverflowStackOffset(llvm::CallBase &call) {
  uint64_t end = Abi.StackShift;
  // Win64 变参的第一个栈溢出槽在 32B shadow space 之后（入口 RSP+40）。
  if (Win64Abi) {
    end = std::max<uint64_t>(end, Abi.StackShift + 32);
  }
  for (const NativeSignatureSlot &slot : outgoingStackSlots(call)) {
    const uint64_t slotEnd = slot.StackOffset + slot.StackSize;
    if (slotEnd > end) {
      end = slotEnd;
    }
  }
  return (end + 7) / 8 * 8;
}

bool DemandAnalyzer::isInternalVarArgCallee(llvm::Function *callee) {
  return callee != nullptr && !callee->isDeclaration() &&
         (callee->isVarArg() || isNativeVarArgFunction(*callee));
}

// 以 8 字节为步长逐槽探测内部变参调用点的溢出传出区：调用点真正写过
// 的槽才把到达 store 的 value 入队，第一跳空槽即停（传出区连续），
// 最多探测 64 个槽。已证保留的 callee-saved 序言保存不算溢出实参。
void DemandAnalyzer::initializeInternalVarArgOverflowArguments(llvm::CallBase &call,
                                               bool hard) {
  if (!isInternalVarArgCallee(call.getCalledFunction())) {
    return;
  }
  llvm::Function *function = call.getFunction();
  if (function == nullptr || !isAnalyzableCall(call)) {
    return;
  }
  constexpr unsigned MaxOverflowProbes = 64;
  constexpr uint64_t OverflowSlotSize = 8;
  const uint64_t firstOffset = firstVarArgOverflowStackOffset(call);
  const auto *callInst = llvm::dyn_cast<llvm::CallInst>(&call);
  const bool isTailCall = callInst != nullptr && callInst->isTailCall();
  if (auto ownerIt = CallsiteSpByOwner.find(&call);
      ownerIt != CallsiteSpByOwner.end()) {
    std::optional<std::pair<llvm::Value *, uint64_t>> spInfo =
        parseNativeCallsiteSp(*ownerIt->second);
    if (!spInfo || spInfo->first == nullptr) {
      return;
    }
    for (unsigned probe = 0; probe < MaxOverflowProbes; ++probe) {
      const uint64_t stackOffset = firstOffset + probe * OverflowSlotSize;
      std::optional<int64_t> delta =
          stackOffsetToCallerDelta(stackOffset, Abi.StackShift, isTailCall);
      if (!delta) {
        return;
      }
      llvm::SmallVector<llvm::StoreInst *, 8> reachingStores;
      collectDynamicStackStoresBefore(call, spInfo->first, *delta,
                                      OverflowSlotSize, reachingStores);
      if (reachingStores.empty()) {
        break;
      }
      for (llvm::StoreInst *store : reachingStores) {
        enqueue(store->getValueOperand(),
                fullMaskFor(store->getValueOperand()), hard);
      }
    }
    return;
  }
  auto framesIt = FrameBases.find(function);
  if (framesIt == FrameBases.end()) {
    return;
  }
  for (unsigned probe = 0; probe < MaxOverflowProbes; ++probe) {
    NativeSignatureSlot overflowSlot;
    overflowSlot.Kind = NativeSignatureSlotKind::IntegerStack;
    overflowSlot.StackOffset = firstOffset + probe * OverflowSlotSize;
    overflowSlot.StackSize = static_cast<uint32_t>(OverflowSlotSize);
    std::optional<int64_t> frameOffset =
        callerFrameOffsetForStackSlot(call, overflowSlot);
    if (!frameOffset) {
      break;
    }
    bool found = false;
    for (llvm::AllocaInst *base : framesIt->second) {
      llvm::SmallVector<llvm::StoreInst *, 8> reachingStores;
      collectReachingFrameStores(call, base, *frameOffset, OverflowSlotSize,
                                 reachingStores);
      for (llvm::StoreInst *store : reachingStores) {
        if (isProvenCalleeSavedFrameStore(*store)) {
          continue;
        }
        enqueue(store->getValueOperand(),
                fullMaskFor(store->getValueOperand()), hard);
        found = true;
      }
    }
    if (!found) {
      break;
    }
  }
}

// 调用点的传出栈实参槽是 store 的另一类观察者：槽位在 callee 入口坐标
// [StackOffset, StackOffset+Size) 上。按调用点的当前 SP 映射回 caller 的
// native frame，再把最近到达 store 的 value 纳入使用闭包。
void DemandAnalyzer::initializeOutgoingStackArguments(llvm::CallBase &call, bool hard) {
  llvm::Function *function = call.getFunction();
  if (function == nullptr || !isAnalyzableCall(call)) {
    return;
  }
  // 尾调用（jmp）不压返回地址：callee 栈形参相对调用点 SP 的偏移是
  // StackOffset 本身，而不是 StackOffset - ABI.StackShift。
  const auto *callInst = llvm::dyn_cast<llvm::CallInst>(&call);
  const bool isTailCall = callInst != nullptr && callInst->isTailCall();
  // 动态 SP 调用点：没有静态帧映射，按锚点固化的 %sp_at_call 仿射偏移
  // 找到达 store，把其 value 纳入观察根（不跨中间可分析调用）。
  if (auto ownerIt = CallsiteSpByOwner.find(&call);
      ownerIt != CallsiteSpByOwner.end()) {
    std::optional<std::pair<llvm::Value *, uint64_t>> spInfo =
        parseNativeCallsiteSp(*ownerIt->second);
    if (!spInfo || spInfo->first == nullptr) {
      return;
    }
    for (const NativeSignatureSlot &slot : outgoingStackSlots(call)) {
      std::optional<int64_t> delta =
          stackOffsetToCallerDelta(slot.StackOffset, Abi.StackShift, isTailCall);
      if (!delta) {
        continue;
      }
      uint64_t size = slot.StackSize;
      if (size == 0) {
        llvm::Type *type = slotType(slot);
        if (type == nullptr || !type->isSized()) {
          continue;
        }
        size = Module.getDataLayout()
                   .getTypeStoreSize(type)
                   .getFixedValue();
      }
      if (size == 0) {
        continue;
      }
      llvm::SmallVector<llvm::StoreInst *, 8> reachingStores;
      collectDynamicStackStoresBefore(call, spInfo->first, *delta, size,
                                      reachingStores);
      for (llvm::StoreInst *store : reachingStores) {
        enqueue(store->getValueOperand(),
                fullMaskFor(store->getValueOperand()), hard);
      }
    }
    initializeInternalVarArgOverflowArguments(call, hard);
    return;
  }
  auto framesIt = FrameBases.find(function);
  if (framesIt == FrameBases.end()) {
    return;
  }
  for (const NativeSignatureSlot &slot : outgoingStackSlots(call)) {
    std::optional<int64_t> frameOffset =
        callerFrameOffsetForStackSlot(call, slot);
    if (!frameOffset) {
      continue;
    }
    uint64_t size = slot.StackSize;
    if (size == 0) {
      llvm::Type *type = slotType(slot);
      if (type == nullptr || !type->isSized()) {
        continue;
      }
      size = Module.getDataLayout().getTypeStoreSize(type).getFixedValue();
    }
    if (size == 0) {
      continue;
    }
    for (llvm::AllocaInst *base : framesIt->second) {
      llvm::SmallVector<llvm::StoreInst *, 8> reachingStores;
      // collectReachingFrameStores 按路径反向收集到达写：只有整槽
      // 完全覆盖的 store 才杀死该路径，写到槽起点、窄于槽宽的 store
      // （如 4B `store i32` 写入 8B SysV 栈槽）同样是到达写，必须把
      // 它的 value 按自身全宽入队观察——这正是窄写传出栈实参仅限
      // 传出槽位、不放宽普通帧 load 精确宽度的路径。
      collectReachingFrameStores(call, base, *frameOffset, size,
                                 reachingStores);
      for (llvm::StoreInst *store : reachingStores) {
        enqueue(store->getValueOperand(),
                fullMaskFor(store->getValueOperand()), hard);
      }
    }
  }
  initializeInternalVarArgOverflowArguments(call, hard);
}

} // namespace notdec::bin2llvm
