#include "RegisterSummaryInternal.h"

namespace notdec::bin2llvm {

bool isNativeFrameSlotPointer(llvm::Value *value) {
  value = value->stripPointerCasts();
  if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(value)) {
    return alloca->hasName() &&
           (alloca->getName().starts_with("notdec_stack.native") ||
            alloca->getName().starts_with("notdec_stack.shadow"));
  }
  if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(value)) {
    return isNativeFrameSlotPointer(gep->getPointerOperand());
  }
  return false;
}

bool frameSlotPointerIsNeverLoaded(llvm::Value *pointer) {
  pointer = pointer->stripPointerCasts();
  for (llvm::User *user : pointer->users()) {
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(user)) {
      if (load->getPointerOperand()->stripPointerCasts() == pointer) {
        return false;
      }
      continue;
    }
    if (llvm::isa<llvm::GetElementPtrInst>(user) ||
        llvm::isa<llvm::CastInst>(user)) {
      return false;
    }
  }
  return true;
}

bool partialReadFeedsOnlyDeadFrameSlots(llvm::CallBase &call) {
  if (call.use_empty()) {
    return true;
  }
  bool sawStore = false;
  for (llvm::User *user : call.users()) {
    llvm::Value *value = user;
    while (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
      if (!cast->hasOneUse()) {
        break;
      }
      value = *cast->user_begin();
    }
    auto *store = llvm::dyn_cast<llvm::StoreInst>(value);
    if (store == nullptr) {
      return false;
    }
    llvm::Value *pointer = store->getPointerOperand()->stripPointerCasts();
    if (!isNativeFrameSlotPointer(pointer) ||
        !frameSlotPointerIsNeverLoaded(pointer)) {
      return false;
    }
    sawStore = true;
  }
  return sawStore;
}

std::optional<std::pair<llvm::AllocaInst *, int64_t>>
nativeFrameOrigin(llvm::Function &function) {
  llvm::AllocaInst *native = nullptr;
  std::vector<llvm::AllocaInst *> shadowAllocas;
  for (llvm::BasicBlock &block : function) {
    for (llvm::Instruction &inst : block) {
      auto *candidate = llvm::dyn_cast<llvm::AllocaInst>(&inst);
      if (candidate == nullptr || !candidate->hasName()) {
        continue;
      }
      if (candidate->getName().starts_with("notdec_stack.native")) {
        if (native != nullptr) {
          return std::nullopt;
        }
        native = candidate;
      } else if (candidate->getName().starts_with("notdec_stack.shadow")) {
        shadowAllocas.push_back(candidate);
      }
    }
  }
  llvm::AllocaInst *alloca = native;
  if (alloca == nullptr) {
    if (shadowAllocas.size() != 1) {
      return std::nullopt;
    }
    alloca = shadowAllocas.front();
  }
  if (alloca == nullptr) {
    return std::nullopt;
  }
  auto *array = llvm::dyn_cast<llvm::ArrayType>(alloca->getAllocatedType());
  if (array == nullptr || !array->getElementType()->isIntegerTy(8)) {
    return std::nullopt;
  }
  uint64_t frameSize = array->getNumElements();
  if (frameSize > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
    return std::nullopt;
  }
  if (native == nullptr) {
    llvm::StringRef name = alloca->getName();
    if (name == "notdec_stack.shadow") {
      if (frameSize != 32) {
        return std::nullopt;
      }
      return std::make_pair(alloca, static_cast<int64_t>(8));
    }
    if (!name.starts_with("notdec_stack.shadow.")) {
      return std::nullopt;
    }
    llvm::StringRef suffix =
        name.drop_front(llvm::StringRef("notdec_stack.shadow.").size());
    int64_t base = 0;
    if (frameSize != 8 || suffix.getAsInteger(10, base)) {
      return std::nullopt;
    }
    if (base != 8 && base != 16 && base != 24 && base != 32) {
      return std::nullopt;
    }
    return std::make_pair(alloca, base);
  }
  return std::make_pair(alloca, -static_cast<int64_t>(frameSize));
}

namespace {

std::optional<StackSlotKey> entrySlotToNativeFrameKeyWithFrame(
    llvm::Function &function, const StackSlotKey &entryKey,
    const std::optional<std::pair<llvm::AllocaInst *, int64_t>> &frame) {
  if (frame && frame->second <= 0) {
    if (entryKey.Offset >= frame->second && entryKey.Offset < 0) {
      int64_t allocaOffset = entryKey.Offset - frame->second;
      if (allocaOffset < 0) {
        return std::nullopt;
      }
      return StackSlotKey{frame->first, allocaOffset};
    }
    if (entryKey.Offset < frame->second) {
      return std::nullopt;
    }
    // Non-negative entry offsets are above the native frame and may belong to
    // one of the localized shadow buckets; fall through to the scan below.
  }
  // Functions can have multiple independent 8-byte shadow buckets.  Map an
  // entry-stack offset into whichever bucket (or the whole fallback) covers it.
  for (llvm::BasicBlock &block : function) {
    for (llvm::Instruction &inst : block) {
      auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(&inst);
      if (alloca == nullptr || !alloca->hasName() ||
          !alloca->getName().starts_with("notdec_stack.shadow")) {
        continue;
      }
      auto *array = llvm::dyn_cast<llvm::ArrayType>(alloca->getAllocatedType());
      if (array == nullptr || !array->getElementType()->isIntegerTy(8)) {
        continue;
      }
      uint64_t size = array->getNumElements();
      int64_t base = 0;
      if (alloca->getName() == "notdec_stack.shadow") {
        if (size != 32) {
          continue;
        }
        base = 8;
      } else if (alloca->getName().starts_with(
                     "notdec_stack.shadow.")) {
        llvm::StringRef suffix = alloca->getName().drop_front(
            llvm::StringRef("notdec_stack.shadow.").size());
        if (size != 8 || suffix.getAsInteger(10, base)) {
          continue;
        }
        if (base != 8 && base != 16 && base != 24 && base != 32) {
          continue;
        }
      }
      if (entryKey.Offset < base ||
          entryKey.Offset >= base + static_cast<int64_t>(size)) {
        continue;
      }
      return StackSlotKey{alloca, entryKey.Offset - base};
    }
  }
  return std::nullopt;
}

} // namespace

std::optional<StackSlotKey>
entrySlotToNativeFrameKey(llvm::Function &function,
                          const StackSlotKey &entryKey) {
  return entrySlotToNativeFrameKeyWithFrame(function, entryKey,
                                            nativeFrameOrigin(function));
}

std::optional<std::pair<llvm::AllocaInst *, int64_t>>
Analyzer::frameOrigin(llvm::Function &function) const {
  auto it = FrameOriginCache.find(&function);
  if (it != FrameOriginCache.end()) {
    return it->second;
  }
  std::optional<std::pair<llvm::AllocaInst *, int64_t>> origin =
      nativeFrameOrigin(function);
  FrameOriginCache[&function] = origin;
  return origin;
}

std::optional<StackSlotKey>
Analyzer::entrySlotToNativeFrameKey(llvm::Function &function,
                                    const StackSlotKey &entryKey) const {
  return entrySlotToNativeFrameKeyWithFrame(function, entryKey,
                                            frameOrigin(function));
}

Cell defaultCell(llvm::GlobalVariable *global) {
  Cell cell;
  unsigned width = registerBitWidth(global);
  if (width != 0) {
    cell.MayBeEntry = llvm::APInt::getAllOnes(width);
    cell.MayBeDefined = llvm::APInt(width, 0);
    cell.MayUseEntry = llvm::APInt(width, 0);
  }
  return cell;
}

std::map<std::string, llvm::GlobalVariable *>
registersByName(const std::map<llvm::GlobalVariable *, RegisterUnit> &units) {
  std::map<std::string, llvm::GlobalVariable *> byName;
  for (const auto &[global, unit] : units) {
    byName.emplace(unit.Name, global);
  }
  return byName;
}

unsigned registerBitWidth(const RegisterUnit &unit) {
  llvm::Type *type = unit.Global->getValueType();
  if (auto *integer = llvm::dyn_cast<llvm::IntegerType>(type)) {
    return integer->getBitWidth();
  }
  if (type != nullptr && type->isSized()) {
    return type->getScalarSizeInBits();
  }
  return static_cast<unsigned>(unit.Size * 8);
}

llvm::APInt fullMask(const RegisterUnit &unit) {
  unsigned width = registerBitWidth(unit);
  if (width == 0) {
    return llvm::APInt();
  }
  return llvm::APInt::getAllOnes(width);
}

llvm::APInt storageMaskForUnit(const NativeAbiStorage &storage,
                               const RegisterUnit &unit, uint64_t sizeBytes) {
  unsigned width = registerBitWidth(unit);
  if (width == 0) {
    return llvm::APInt();
  }
  if (sizeBytes == 0) {
    return llvm::APInt::getAllOnes(width);
  }
  uint64_t offsetBits = 0;
  if (storage.Space.empty()) {
    // ABI aliases like XMM0_Qa are mapped to the lifted ZMM0 unit by name.
    // Cspec metadata often omits the storage space for those aliases, so treat
    // them as low-lane accesses instead of falling back to whole-ZMM liveness.
    offsetBits = 0;
  } else if (storage.Space == unit.Space && storage.Offset >= unit.Offset &&
             storage.Offset < unit.Offset + unit.Size) {
    offsetBits = (storage.Offset - unit.Offset) * 8;
  } else {
    return llvm::APInt::getAllOnes(width);
  }
  uint64_t sizeBits = sizeBytes * 8;
  if (offsetBits >= width || sizeBits == 0) {
    return llvm::APInt(width, 0);
  }
  uint64_t count = std::min<uint64_t>(sizeBits, width - offsetBits);
  return llvm::APInt::getBitsSet(width, offsetBits, offsetBits + count);
}

std::string maskToHex(const llvm::APInt &mask) {
  if (mask.getBitWidth() == 0 || mask.isZero()) {
    return "";
  }
  llvm::SmallVector<char, 64> text;
  mask.toStringUnsigned(text, 16);
  return std::string(text.begin(), text.end());
}

bool maskNonZero(const llvm::APInt &mask) {
  return mask.getBitWidth() != 0 && !mask.isZero();
}

unsigned globalBitWidth(llvm::GlobalVariable *global) {
  if (global == nullptr) {
    return 0;
  }
  llvm::Type *type = global->getValueType();
  if (auto *integer = llvm::dyn_cast<llvm::IntegerType>(type)) {
    return integer->getBitWidth();
  }
  if (type != nullptr && type->isSized()) {
    return type->getScalarSizeInBits();
  }
  return 0;
}

bool addLive(RegisterLiveSet &liveness, llvm::GlobalVariable *global,
               llvm::APInt mask) {
  unsigned width = globalBitWidth(global);
  if (width != 0) {
    mask = mask.zextOrTrunc(width);
  }
  if (global == nullptr || mask.getBitWidth() == 0 || mask.isZero()) {
    return false;
  }
  auto it = liveness.find(global);
  if (it == liveness.end()) {
    liveness.emplace(global, std::move(mask));
    return true;
  }
  if (it->second.getBitWidth() == 0) {
    it->second = std::move(mask);
    return true;
  }
  llvm::APInt old = it->second;
  it->second |= mask.zextOrTrunc(it->second.getBitWidth());
  return it->second != old;
}

void killLive(RegisterLiveSet &liveness, llvm::GlobalVariable *global) {
  liveness.erase(global);
}

void killLive(RegisterLiveSet &liveness, llvm::GlobalVariable *global,
                 llvm::APInt mask) {
  auto it = liveness.find(global);
  if (it == liveness.end() || mask.getBitWidth() == 0 || mask.isZero()) {
    return;
  }
  mask = mask.zextOrTrunc(it->second.getBitWidth());
  it->second &= ~mask;
  if (it->second.isZero()) {
    liveness.erase(it);
  }
}

llvm::APInt liveBits(const RegisterLiveSet &liveness,
                      llvm::GlobalVariable *global) {
  auto it = liveness.find(global);
  if (it == liveness.end()) {
    return llvm::APInt();
  }
  return it->second;
}

bool mergeLive(RegisterLiveSet &target, const RegisterLiveSet &source) {
  bool changed = false;
  for (const auto &[global, mask] : source) {
    changed |= addLive(target, global, mask);
  }
  return changed;
}

void mergeNamedMask(std::map<std::string, llvm::APInt> &masks,
                    const std::string &name, const llvm::APInt &mask) {
  if (mask.getBitWidth() == 0 || mask.isZero()) {
    return;
  }
  auto it = masks.find(name);
  if (it == masks.end() || it->second.getBitWidth() == 0) {
    masks[name] = mask;
    return;
  }
  it->second |= mask.zextOrTrunc(it->second.getBitWidth());
}

llvm::APInt namedMaskOrFull(const std::map<std::string, llvm::APInt> &masks,
                            const RegisterUnit &unit) {
  auto it = masks.find(unit.Name);
  if (it != masks.end() && it->second.getBitWidth() != 0) {
    return it->second.zextOrTrunc(registerBitWidth(unit));
  }
  return fullMask(unit);
}

unsigned valueBitWidth(llvm::Value *value) {
  if (value == nullptr || value->getType() == nullptr ||
      !value->getType()->isSized()) {
    return 0;
  }
  if (auto *integer = llvm::dyn_cast<llvm::IntegerType>(value->getType())) {
    return integer->getBitWidth();
  }
  return value->getType()->getScalarSizeInBits();
}

llvm::APInt fullMaskForValue(llvm::Value *value) {
  unsigned width = valueBitWidth(value);
  if (width == 0) {
    return llvm::APInt();
  }
  return llvm::APInt::getAllOnes(width);
}

llvm::APInt lowBitsMask(unsigned width, unsigned bits) {
  if (width == 0 || bits == 0) {
    return llvm::APInt(width, 0);
  }
  return llvm::APInt::getLowBitsSet(width, std::min(width, bits));
}

llvm::APInt trimmedMask(const llvm::APInt &mask, unsigned width) {
  if (width == 0) {
    return llvm::APInt();
  }
  return mask.zextOrTrunc(width);
}

namespace {
// 寄存器坐标掩码（寄存器位 0 起）-> 写入值坐标（结果位 0 起）。
// partial_write 的 BitOffset 是写入位段在寄存器里的起点；值本身从 bit 0 起。
llvm::APInt observedValueMask(const llvm::APInt &registerMask,
                              uint64_t offsetBits, unsigned valueWidth) {
  if (valueWidth == 0) {
    return llvm::APInt();
  }
  if (offsetBits >= registerMask.getBitWidth()) {
    return llvm::APInt(valueWidth, 0);
  }
  return trimmedMask(registerMask.lshr(offsetBits), valueWidth);
}
} // namespace

std::map<llvm::Value *, llvm::APInt> computeDemandedBits(
    llvm::Function &function,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const std::map<llvm::Instruction *, llvm::APInt> *observedWrites) {
  std::map<llvm::Value *, llvm::APInt> demandedBitMap;
  std::vector<llvm::Value *> worklist;

  // 上一轮寄存器走查的反馈：这个寄存器写之后还有哪些位会被读。
  // nullptr = 第一轮（或该写没被记录），按满宽保守处理。
  auto observedWrite = [&](llvm::Instruction &inst) -> const llvm::APInt * {
    if (observedWrites == nullptr) {
      return nullptr;
    }
    auto it = observedWrites->find(&inst);
    return it == observedWrites->end() ? nullptr : &it->second;
  };

  auto enqueue = [&](llvm::Value *value, llvm::APInt bits) {
    unsigned width = valueBitWidth(value);
    if (value == nullptr || width == 0 || bits.getBitWidth() == 0) {
      return;
    }
    bits = trimmedMask(bits, width);
    if (bits.isZero()) {
      return;
    }
    auto it = demandedBitMap.find(value);
    if (it == demandedBitMap.end()) {
      demandedBitMap.emplace(value, bits);
      worklist.push_back(value);
      return;
    }
    llvm::APInt merged =
        it->second | bits.zextOrTrunc(it->second.getBitWidth());
    if (merged != it->second) {
      it->second = merged;
      worklist.push_back(value);
    }
  };

  auto initializeObservation = [&](llvm::Value *value) {
    enqueue(value, fullMaskForValue(value));
  };

  // 地址链满宽（plan §8.3）：任何进入地址计算的整数位都必须满宽活跃性，否则
  // 宽度窄化会把参与地址计算的高位截掉、生成错误地址。指针类型的值沿操作数
  // 往下走（getelementptr 的 base/下标、bitcast、select、phi、inttoptr 的源），
  // 走到整数就把整条整数链按满宽作为初始观察值。
  llvm::SmallPtrSet<llvm::Value *, 32> initializedAddresses;
  std::function<void(llvm::Value *)> initializeAddressObservation = [&](llvm::Value *value) {
    if (value == nullptr || !initializedAddresses.insert(value).second) {
      return;
    }
    value = value->stripPointerCasts();
    if (value->getType()->isIntegerTy()) {
      initializeObservation(value);
      return;
    }
    if (value->getType()->isPointerTy()) {
      if (auto *user = llvm::dyn_cast<llvm::User>(value)) {
        for (llvm::Value *operand : user->operand_values()) {
          initializeAddressObservation(operand);
        }
      }
    }
  };

  for (llvm::Instruction &inst : llvm::instructions(function)) {
    if (auto *ret = llvm::dyn_cast<llvm::ReturnInst>(&inst)) {
      if (llvm::Value *value = ret->getReturnValue()) {
        initializeObservation(value);
      }
      continue;
    }
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
      if (parseNativeRegisterValueExtract(*call) ||
          parseNativeRegisterValueInsert(*call)) {
        continue;
      }
      if (parseNativeRegisterPartialRead(*call)) {
        continue;
      }
      if (std::optional<NativeRegisterPartialWriteInfo> partial =
              parseNativeRegisterPartialWrite(*call)) {
        // 写进寄存器的值：只有该寄存器后续真被读的位才需要它。第一轮没有
        // 反馈（observedWrite == nullptr）时按满宽作为初始观察值，作为定点迭代的上界。
        if (const llvm::APInt *observed = observedWrite(inst)) {
          enqueue(partial->Value,
                  observedValueMask(*observed, partial->BitOffset,
                                    valueBitWidth(partial->Value)));
        } else {
          enqueue(partial->Value, fullMaskForValue(partial->Value));
        }
        continue;
      }
      for (llvm::Use &arg : call->args()) {
        initializeObservation(arg.get());
      }
      continue;
    }
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
      initializeAddressObservation(load->getPointerOperand());
      continue;
    }
    if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(&inst)) {
      initializeAddressObservation(gep->getPointerOperand());
      continue;
    }
    if (auto *intToPtr = llvm::dyn_cast<llvm::IntToPtrInst>(&inst)) {
      initializeAddressObservation(intToPtr->getOperand(0));
      continue;
    }
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      RegisterAccess access = registerStore(*store, units);
      initializeAddressObservation(store->getPointerOperand());
      llvm::Value *stored = store->getValueOperand();
      if (access.Unit == nullptr) {
        initializeObservation(stored);
        continue;
      }
      // 整寄存器写同理：寄存器层告诉我们写完之后哪些位还会被读（写之前
      // 被覆盖的旧Demand 不算）。第一轮按满宽。
      if (const llvm::APInt *observed = observedWrite(inst)) {
        enqueue(stored, trimmedMask(*observed, valueBitWidth(stored)));
      } else {
        initializeObservation(stored);
      }
      continue;
    }
    if (auto *branch = llvm::dyn_cast<llvm::BranchInst>(&inst)) {
      if (!branch->isUnconditional()) {
        initializeObservation(branch->getCondition());
      }
      continue;
    }
    if (auto *sw = llvm::dyn_cast<llvm::SwitchInst>(&inst)) {
      initializeObservation(sw->getCondition());
      continue;
    }
  }

  while (!worklist.empty()) {
    llvm::Value *value = worklist.back();
    worklist.pop_back();
    llvm::APInt bits = demandedBitMap[value];
    auto *inst = llvm::dyn_cast<llvm::Instruction>(value);
    if (inst == nullptr) {
      continue;
    }

    switch (inst->getOpcode()) {
    case llvm::Instruction::Trunc:
      enqueue(inst->getOperand(0), bits);
      break;
    case llvm::Instruction::ZExt:
      enqueue(inst->getOperand(0),
              trimmedMask(bits, valueBitWidth(inst->getOperand(0))));
      break;
    case llvm::Instruction::SExt: {
      unsigned srcWidth = valueBitWidth(inst->getOperand(0));
      llvm::APInt srcBits = trimmedMask(bits, srcWidth);
      llvm::APInt high = bits & ~lowBitsMask(valueBitWidth(inst), srcWidth);
      if (!high.isZero() && srcWidth != 0) {
        srcBits |= llvm::APInt::getSignMask(srcWidth);
      }
      enqueue(inst->getOperand(0), srcBits);
      break;
    }
    case llvm::Instruction::BitCast:
    case llvm::Instruction::Freeze:
      enqueue(inst->getOperand(0), bits);
      break;
    case llvm::Instruction::PHI:
      for (llvm::Value *incoming : inst->operand_values()) {
        enqueue(incoming, bits);
      }
      break;
    case llvm::Instruction::Select:
      // 条件本身也是被观察的值：漏掉它，select 条件上的比较链就收不到Demand。
      enqueue(inst->getOperand(0), llvm::APInt::getAllOnes(1));
      enqueue(inst->getOperand(1), bits);
      enqueue(inst->getOperand(2), bits);
      break;
    case llvm::Instruction::ICmp:
    case llvm::Instruction::FCmp:
      // 比较结果被需要（1 位）就意味着两个操作数的所有位都被需要；结果没有
      // 被观察位时不能作为初始观察值——否则死标志位的计算链会把寄存器读重新拉成全宽
      // （FUN_1d01c0 的 R11 高 24 位就是这么来的）。
      enqueue(inst->getOperand(0), fullMaskForValue(inst->getOperand(0)));
      enqueue(inst->getOperand(1), fullMaskForValue(inst->getOperand(1)));
      break;
    case llvm::Instruction::And:
      if (auto *lhs = llvm::dyn_cast<llvm::ConstantInt>(inst->getOperand(0))) {
        enqueue(inst->getOperand(1), bits & lhs->getValue());
      } else if (auto *rhs =
                     llvm::dyn_cast<llvm::ConstantInt>(inst->getOperand(1))) {
        enqueue(inst->getOperand(0), bits & rhs->getValue());
      } else {
        enqueue(inst->getOperand(0), bits);
        enqueue(inst->getOperand(1), bits);
      }
      break;
    case llvm::Instruction::LShr:
      if (auto *shift =
              llvm::dyn_cast<llvm::ConstantInt>(inst->getOperand(1))) {
        unsigned srcWidth = valueBitWidth(inst->getOperand(0));
        unsigned amount = shift->getLimitedValue();
        if (amount < srcWidth) {
          enqueue(inst->getOperand(0),
                  bits.shl(amount).zextOrTrunc(srcWidth));
        }
      } else {
        enqueue(inst->getOperand(0), bits);
      }
      break;
    case llvm::Instruction::Shl:
      // 左移 c 位：结果 [c, c+n) 来自源 [0, n)，所以源的Demand 要右移 c
      // （默认规则会把结果的Demand原样套到源上，既多要高位、又漏掉低 c 位）。
      if (auto *shift =
              llvm::dyn_cast<llvm::ConstantInt>(inst->getOperand(1))) {
        unsigned srcWidth = valueBitWidth(inst->getOperand(0));
        unsigned amount = shift->getLimitedValue();
        if (amount < srcWidth) {
          enqueue(inst->getOperand(0),
                  bits.lshr(amount).zextOrTrunc(srcWidth));
        }
      } else {
        for (llvm::Value *operand : inst->operand_values()) {
          enqueue(operand, fullMaskForValue(operand));
        }
      }
      break;
    case llvm::Instruction::AShr:
      // 算术右移：结果低位来自源 [c, ...)，高位是符号扩展，所以源至少要
      // 符号位；保守地按 bits 左移 c 再并上符号位。
      if (auto *shift =
              llvm::dyn_cast<llvm::ConstantInt>(inst->getOperand(1))) {
        unsigned srcWidth = valueBitWidth(inst->getOperand(0));
        unsigned amount = shift->getLimitedValue();
        if (amount < srcWidth && srcWidth != 0) {
          llvm::APInt srcBits = bits.shl(amount).zextOrTrunc(srcWidth);
          if (!bits.isZero()) {
            srcBits |= llvm::APInt::getSignMask(srcWidth);
          }
          enqueue(inst->getOperand(0), srcBits);
        }
      } else {
        for (llvm::Value *operand : inst->operand_values()) {
          enqueue(operand, fullMaskForValue(operand));
        }
      }
      break;
    case llvm::Instruction::UDiv:
    case llvm::Instruction::SDiv:
    case llvm::Instruction::URem:
    case llvm::Instruction::SRem:
      // 除数/被除数只要有一位不同，商/余数就可能整条变化：两边都按满宽
      // 活跃性，绝不窄化（与 pre-summary peephole 的 testWidthNarrowSkipsDivision
      // 同一条规则）。
      for (llvm::Value *operand : inst->operand_values()) {
        enqueue(operand, fullMaskForValue(operand));
      }
      break;
    case llvm::Instruction::Xor:
      // `xor x, x` is a pure zeroing idiom.  Treating it like a normal binary
      // op would make the cleared register look like a real entry-register
      // input, especially for XMM/ZMM lanes.
      if (inst->getOperand(0) != inst->getOperand(1)) {
        enqueue(inst->getOperand(0), bits);
        enqueue(inst->getOperand(1), bits);
      }
      break;
    default:
      for (llvm::Value *operand : inst->operand_values()) {
        enqueue(operand, bits);
      }
      break;
    }
  }
  return demandedBitMap;
}

std::optional<std::pair<std::string, llvm::APInt>>
storageUnitMask(const NativeAbiStorage &storage, uint64_t sizeBytes,
                const std::map<llvm::GlobalVariable *, RegisterUnit> &units) {
  std::string name = storageUnitName(storage, units);
  for (const auto &[global, unit] : units) {
    (void)global;
    if (unit.Name == name) {
      return std::make_pair(name, storageMaskForUnit(storage, unit, sizeBytes));
    }
  }
  return std::nullopt;
}

// ABI 寄存器名所指向的视图宽度：AArch64 的 d8/q8 是提升后 z8 的窄视图，
// Win64 的 XMM6 是 ZMM6 的低 128 位视图。标量名（x19/RBX 等）不是窄视图，
// 返回整个 lifted 寄存器单元的宽度。
static unsigned abiStorageViewWidth(const NativeAbiStorage &storage,
                                    const RegisterUnit &unit) {
  llvm::StringRef name(storage.Name);
  if (name.starts_with("XMM")) {
    return 128;
  }
  if (name.starts_with("YMM")) {
    return 256;
  }
  if (name.starts_with("ZMM")) {
    return 512;
  }
  if (name.size() >= 2 && name.size() <= 3) {
    char prefix = name[0];
    llvm::StringRef digits = name.drop_front(1);
    bool valid = !digits.empty() && digits.size() <= 2 &&
                 !(digits.size() > 1 && digits[0] == '0');
    unsigned index = 0;
    if (valid) {
      for (char ch : digits) {
        if (ch < '0' || ch > '9') {
          valid = false;
          break;
        }
        index = index * 10 + static_cast<unsigned>(ch - '0');
      }
      if (index > 31) {
        valid = false;
      }
    }
    if (valid) {
      switch (prefix) {
      case 'q':
      case 'v':
        return 128;
      case 'd':
        return 64;
      case 's':
        return 32;
      case 'h':
        return 16;
      case 'b':
        return 8;
      case 'z':
        return 256;
      default:
        break;
      }
    }
  }
  return registerBitWidth(unit);
}

SummaryAbiFacts
collectSummaryAbiFacts(const llvm::Module &module,
                const std::map<llvm::GlobalVariable *, RegisterUnit> &units) {
  SummaryAbiFacts facts;
  std::optional<NativeAbiSpec> abi = readNativeAbiMetadata(module);
  if (!abi) {
    return facts;
  }
  for (const NativeAbiParamEntry &entry : abi->Inputs) {
    if (entry.Storage.Kind == NativeAbiStorageKind::Register &&
        !entry.Storage.Name.empty()) {
      if (auto slot = storageUnitMask(entry.Storage, entry.MaxSize, units)) {
        facts.Inputs.insert(slot->first);
        mergeNamedMask(facts.InputMasks, slot->first, slot->second);
        if (std::find(facts.InputOrder.begin(), facts.InputOrder.end(),
                      slot->first) == facts.InputOrder.end()) {
          facts.InputOrder.push_back(slot->first);
        }
      }
    }
  }
  for (const NativeAbiParamEntry &entry : abi->Outputs) {
    if (entry.Storage.Kind == NativeAbiStorageKind::Register &&
        !entry.Storage.Name.empty()) {
      if (auto slot = storageUnitMask(entry.Storage, entry.MaxSize, units)) {
        facts.Outputs.insert(slot->first);
        mergeNamedMask(facts.OutputMasks, slot->first, slot->second);
        facts.OutputOrder.push_back(slot->first);
        if (entry.MetaType != "float") {
          facts.IntegerOutputOrder.push_back(slot->first);
        }
      }
    }
  }
  for (const NativeAbiEffect &effect : abi->Effects) {
    if (effect.Storage.Kind != NativeAbiStorageKind::Register ||
        effect.Storage.Name.empty()) {
      continue;
    }
    if (effect.Kind == NativeAbiEffectKind::Unaffected) {
      std::string name = storageUnitName(effect.Storage, units);
      facts.Unaffected.insert(name);
      for (const auto &[global, unit] : units) {
        (void)global;
        if (unit.Name != name) {
          continue;
        }
        unsigned viewWidth = abiStorageViewWidth(effect.Storage, unit);
        uint64_t sizeBytes = (static_cast<uint64_t>(viewWidth) + 7) / 8;
        std::optional<std::pair<std::string, llvm::APInt>> slot =
            storageUnitMask(effect.Storage, sizeBytes, units);
        if (!slot || slot->second.getBitWidth() == 0) {
          llvm::APInt full = fullMask(unit);
          if (full.getBitWidth() != 0) {
            slot = std::make_pair(name, full);
          }
        }
        if (slot) {
          mergeNamedMask(facts.UnaffectedMasks, slot->first, slot->second);
        }
        break;
      }
    } else if (effect.Kind == NativeAbiEffectKind::KilledByCall) {
      if (auto slot = storageUnitMask(effect.Storage, 0, units)) {
        facts.KilledByCall.insert(slot->first);
        mergeNamedMask(facts.KilledByCallMasks, slot->first, slot->second);
      }
    }
  }
  // SysV 的 cspec 不写 x87 寄存器，但 long double 返回约定把结果留在 ST0
  // （80 位）。手工补进输出集合，让根函数初始化 LiveOut、调用点把 ST0
  // 当作返回/破坏寄存器处理；ST1 只是窗口内部状态，不参与 ABI。
  for (const auto &[global, unit] : units) {
    (void)global;
    if (unit.Name != "ST0") {
      continue;
    }
    facts.Outputs.insert("ST0");
    mergeNamedMask(facts.OutputMasks, "ST0", fullMask(unit));
    facts.OutputOrder.push_back("ST0");
    break;
  }
  facts.StackPointer = abi->StackPointerRegister;
  facts.StackShift = abi->StackShift;
  return facts;
}

Cell &cellFor(State &state, llvm::GlobalVariable *global) {
  auto [it, inserted] = state.Cells.try_emplace(global);
  if (inserted) {
    it->second = defaultCell(global);
  }
  return it->second;
}

Cell cellIn(const State &state, llvm::GlobalVariable *global) {
  auto it = state.Cells.find(global);
  if (it == state.Cells.end()) {
    return defaultCell(global);
  }
  return it->second;
}

Cell cellIn(const FunctionEffect &effect, llvm::GlobalVariable *global) {
  auto it = effect.Registers.find(global);
  if (it == effect.Registers.end()) {
    return defaultCell(global);
  }
  return it->second;
}

namespace {

bool unionAPIntInPlace(llvm::APInt &dst, const llvm::APInt &src) {
  if (dst.getBitWidth() != src.getBitWidth()) {
    llvm::APInt bounded = src.zextOrTrunc(dst.getBitWidth());
    if (bounded.isSubsetOf(dst)) {
      return false;
    }
    dst |= bounded;
    return true;
  }
  if (src.isSubsetOf(dst)) {
    return false;
  }
  dst |= src;
  return true;
}

bool intersectAPIntInPlace(llvm::APInt &dst, const llvm::APInt &src) {
  if (dst.getBitWidth() != src.getBitWidth()) {
    llvm::APInt bounded = src.zextOrTrunc(dst.getBitWidth());
    if (dst.isSubsetOf(bounded)) {
      return false;
    }
    dst &= bounded;
    return true;
  }
  if (dst.isSubsetOf(src)) {
    return false;
  }
  dst &= src;
  return true;
}

// dst &= ~mask without materializing a temporary inverted APInt.
void clearAPIntMaskInPlace(llvm::APInt &dst, const llvm::APInt &mask) {
  assert(dst.getBitWidth() == mask.getBitWidth() &&
         "Bit widths must be the same");
  if (mask.isZero()) {
    return;
  }
  dst.flipAllBits();
  dst |= mask;
  dst.flipAllBits();
}

// dst |= (lhs & rhs) without materializing the `lhs & rhs` temporary APInt.
void orAndAPIntInPlace(llvm::APInt &dst, const llvm::APInt &lhs,
                       const llvm::APInt &rhs) {
  assert(dst.getBitWidth() == lhs.getBitWidth() &&
         dst.getBitWidth() == rhs.getBitWidth() &&
         "Bit widths must be the same");
  unsigned width = dst.getBitWidth();
  if (width == 0) {
    return;
  }
  unsigned numWords = dst.getNumWords();
  const uint64_t *lhsData = lhs.getRawData();
  const uint64_t *rhsData = rhs.getRawData();
  const uint64_t *dstData = dst.getRawData();
  for (unsigned word = 0; word < numWords; ++word) {
    uint64_t added = (lhsData[word] & rhsData[word]) & ~dstData[word];
    if (added == 0) {
      continue;
    }
    unsigned base = word * 64;
    while (added != 0) {
      unsigned lo = llvm::countr_zero(added);
      unsigned run = llvm::countr_one(added >> lo);
      unsigned hi = std::min<unsigned>(base + lo + run, width);
      dst.setBits(base + lo, hi);
      if (lo + run >= 64) {
        break;
      }
      added &= ~(((uint64_t(1) << run) - 1) << lo);
    }
  }
}

template <typename MapTy>
void intersectMapInPlace(MapTy &target, const MapTy &source, bool &changed) {
  auto sourceIt = source.begin();
  for (auto targetIt = target.begin(); targetIt != target.end();) {
    while (sourceIt != source.end() && sourceIt->first < targetIt->first) {
      ++sourceIt;
    }
    if (sourceIt == source.end() || targetIt->first < sourceIt->first ||
        !(sourceIt->second == targetIt->second)) {
      targetIt = target.erase(targetIt);
      changed = true;
    } else {
      ++targetIt;
      ++sourceIt;
    }
  }
}

} // namespace

bool joinCell(Cell &lhs, const Cell &rhs) {
  bool changed = false;
  changed |= unionAPIntInPlace(lhs.MayBeEntry, rhs.MayBeEntry);
  changed |= unionAPIntInPlace(lhs.MayBeDefined, rhs.MayBeDefined);
  changed |= unionAPIntInPlace(lhs.MayUseEntry, rhs.MayUseEntry);
  return changed;
}

void joinMayUseEntryOnly(llvm::DenseMap<llvm::GlobalVariable *, Cell> &target,
                       const State &source) {
  for (const auto &[global, cell] : source.Cells) {
    if (cell.MayUseEntry.getBitWidth() == 0 || cell.MayUseEntry.isZero()) {
      continue;
    }
    auto [it, inserted] = target.try_emplace(global);
    if (inserted) {
      it->second = defaultCell(global);
      it->second.MayUseEntry = cell.MayUseEntry;
    } else {
      it->second.MayUseEntry |= cell.MayUseEntry;
    }
  }
}

unsigned registerBitWidth(llvm::GlobalVariable *global) {
  if (global == nullptr) {
    return 0;
  }
  llvm::Type *type = global->getValueType();
  if (auto *integer = llvm::dyn_cast<llvm::IntegerType>(type)) {
    return integer->getBitWidth();
  }
  return type->isSized() ? type->getScalarSizeInBits() : 0;
}

RegisterOriginBits defaultOrigin(llvm::GlobalVariable *global) {
  unsigned width = registerBitWidth(global);
  if (width == 0) {
    return {llvm::APInt(), llvm::APInt(), llvm::APInt(), llvm::APInt()};
  }
  return {llvm::APInt::getAllOnes(width), llvm::APInt(width, 0),
          llvm::APInt(width, 0), llvm::APInt(width, 0)};
}

RegisterOriginBits originIn(const State &state, llvm::GlobalVariable *global) {
  auto it = state.Origins.find(global);
  return it == state.Origins.end() ? defaultOrigin(global) : it->second;
}

llvm::APInt registerRangeMask(llvm::GlobalVariable *global, unsigned offsetBits,
                              unsigned sizeBits) {
  unsigned width = registerBitWidth(global);
  if (width == 0 || offsetBits >= width) {
    return llvm::APInt();
  }
  unsigned boundedSize = sizeBits == 0 ? width - offsetBits
                                       : std::min(sizeBits, width - offsetBits);
  return llvm::APInt::getLowBitsSet(width, boundedSize).shl(offsetBits);
}

llvm::APInt fullRegisterMask(llvm::GlobalVariable *global) {
  unsigned width = registerBitWidth(global);
  return width == 0 ? llvm::APInt() : llvm::APInt::getAllOnes(width);
}

void setRegisterOrigin(State &state, llvm::GlobalVariable *global,
                       const llvm::APInt &mask, RegisterOriginKind kind) {
  unsigned width = registerBitWidth(global);
  if (width == 0 || mask.getBitWidth() == 0 || mask.isZero()) {
    return;
  }
  const llvm::APInt *boundedMask = &mask;
  llvm::APInt boundedStorage;
  if (mask.getBitWidth() != width) {
    boundedStorage = mask.zextOrTrunc(width);
    boundedMask = &boundedStorage;
  }
  auto [it, inserted] = state.Origins.try_emplace(global);
  if (inserted) {
    it->second = defaultOrigin(global);
  }
  RegisterOriginBits &bits = it->second;
  if (!boundedMask->isZero()) {
    clearAPIntMaskInPlace(bits.Entry, *boundedMask);
    clearAPIntMaskInPlace(bits.Local, *boundedMask);
    clearAPIntMaskInPlace(bits.CallClobber, *boundedMask);
    if (kind == RegisterOriginKind::Entry) {
      bits.Entry |= *boundedMask;
    } else if (kind == RegisterOriginKind::Local) {
      bits.Local |= *boundedMask;
    } else if (kind == RegisterOriginKind::CallClobber) {
      bits.CallClobber |= *boundedMask;
    }
  }
}

void setFullRegisterOrigin(State &state, llvm::GlobalVariable *global,
                           RegisterOriginKind kind) {
  unsigned width = registerBitWidth(global);
  if (width != 0) {
    setRegisterOrigin(state, global, llvm::APInt::getAllOnes(width), kind);
  }
}

bool hasFloatWriteMetadata(const llvm::Instruction &inst) {
  return inst.getMetadata("notdec.register.float_write") != nullptr;
}

void recordRegisterFloatWrite(State &state, llvm::GlobalVariable *global,
                              const llvm::APInt &mask, bool isFloatWrite) {
  unsigned width = registerBitWidth(global);
  if (width == 0 || mask.getBitWidth() == 0 || mask.isZero()) {
    return;
  }
  const llvm::APInt *boundedMask = &mask;
  llvm::APInt boundedStorage;
  if (mask.getBitWidth() != width) {
    boundedStorage = mask.zextOrTrunc(width);
    boundedMask = &boundedStorage;
  }
  auto [it, inserted] = state.Origins.try_emplace(global);
  if (inserted) {
    it->second = defaultOrigin(global);
  }
  RegisterOriginBits &bits = it->second;
  if (isFloatWrite) {
    bits.FloatLocal |= *boundedMask;
  } else {
    clearAPIntMaskInPlace(bits.FloatLocal, *boundedMask);
  }
}

bool joinState(State &target, const State &source) {
  if (!source.Reachable) {
    return false;
  }
  if (!target.Reachable) {
    target = source;
    return true;
  }
  bool changed = false;
  // Sparse maps treat missing cells as untouched.  When target lacks a key its
  // implicit cell is defaultCell (MayBeEntry = all ones), so the join result is
  // the source cell with MayBeEntry forced to all ones; no default Cell needs
  // to be constructed.
  for (const auto &[global, cell] : source.Cells) {
    auto targetIt = target.Cells.find(global);
    if (targetIt == target.Cells.end()) {
      Cell &joined = target.Cells.try_emplace(global, cell).first->second;
      if (joined.MayBeEntry.getBitWidth() != 0) {
        joined.MayBeEntry.setAllBits();
      }
      changed |= !joined.MayBeDefined.isZero() || !joined.MayUseEntry.isZero();
    } else {
      changed |= joinCell(targetIt->second, cell);
    }
  }
  // Registers present only in target still have to include the default
  // untouched source path: joining with defaultCell only forces MayBeEntry to
  // all ones, leaving MayBeDefined / MayUseEntry unchanged.
  for (auto &[global, cell] : target.Cells) {
    if (source.Cells.find(global) == source.Cells.end()) {
      if (cell.MayBeEntry.getBitWidth() != 0 &&
          !cell.MayBeEntry.isAllOnes()) {
        cell.MayBeEntry.setAllBits();
        changed = true;
      }
    }
  }
  // Origins join is a bitwise intersection.  Missing source origin is
  // defaultOrigin (Entry = all ones, other groups = 0): target-only entries
  // keep Entry and clear Local/FloatLocal/CallClobber; source-only entries
  // contribute only their Entry bits (and are skipped when equal to default).
  for (auto &[global, bits] : target.Origins) {
    auto sourceIt = source.Origins.find(global);
    if (sourceIt == source.Origins.end()) {
      if (!bits.Local.isZero() || !bits.FloatLocal.isZero() ||
          !bits.CallClobber.isZero()) {
        bits.Local.clearAllBits();
        bits.FloatLocal.clearAllBits();
        bits.CallClobber.clearAllBits();
        changed = true;
      }
      continue;
    }
    const RegisterOriginBits &incoming = sourceIt->second;
    changed |= intersectAPIntInPlace(bits.Entry, incoming.Entry);
    changed |= intersectAPIntInPlace(bits.Local, incoming.Local);
    changed |= intersectAPIntInPlace(bits.FloatLocal, incoming.FloatLocal);
    changed |= intersectAPIntInPlace(bits.CallClobber, incoming.CallClobber);
  }
  for (const auto &[global, incoming] : source.Origins) {
    if (incoming.Entry.isAllOnes()) {
      continue;
    }
    auto [it, inserted] = target.Origins.try_emplace(global, incoming);
    if (!inserted) {
      continue;
    }
    it->second.Local.clearAllBits();
    it->second.FloatLocal.clearAllBits();
    it->second.CallClobber.clearAllBits();
    changed = true;
  }
  changed |= target.EntryCopies.remove_if(
      [&](llvm::GlobalVariable *global) {
        return source.EntryCopies.count(global) == 0;
      });
  changed |= target.ConsumedLocals.remove_if(
      [&](llvm::GlobalVariable *global) {
        return source.ConsumedLocals.count(global) == 0;
      });
  intersectMapInPlace(target.StackSlots, source.StackSlots, changed);
  intersectMapInPlace(target.StackSlotOrigins, source.StackSlotOrigins, changed);
  intersectMapInPlace(target.StackSlotStores, source.StackSlotStores, changed);
  changed |= target.retainValueOrigins(source);
  return changed;
}

void readRegister(State &state, llvm::GlobalVariable *global,
                  const llvm::APInt &readMask) {
  if (readMask.getBitWidth() == 0 || readMask.isZero()) {
    return;
  }
  Cell &cell = cellFor(state, global);
  unsigned width = cell.MayBeEntry.getBitWidth();
  if (width == 0 || cell.MayBeEntry.isZero()) {
    return;
  }
  const llvm::APInt *bounded = &readMask;
  llvm::APInt boundedStorage;
  if (readMask.getBitWidth() != width) {
    boundedStorage = readMask.zextOrTrunc(width);
    bounded = &boundedStorage;
    if (boundedStorage.isZero()) {
      return;
    }
  }
  if (bounded->isAllOnes()) {
    cell.MayUseEntry |= cell.MayBeEntry;
    return;
  }
  orAndAPIntInPlace(cell.MayUseEntry, cell.MayBeEntry, *bounded);
}

void writeRegister(State &state, llvm::GlobalVariable *global,
                   const llvm::APInt &writeMask) {
  if (writeMask.getBitWidth() == 0 || writeMask.isZero()) {
    return;
  }
  Cell &cell = cellFor(state, global);
  unsigned width = cell.MayBeEntry.getBitWidth();
  if (width != 0) {
    const llvm::APInt *bounded = &writeMask;
    llvm::APInt boundedStorage;
    if (writeMask.getBitWidth() != width) {
      boundedStorage = writeMask.zextOrTrunc(width);
      bounded = &boundedStorage;
    }
    if (!bounded->isZero()) {
      if (bounded->isAllOnes()) {
        cell.MayBeEntry.clearAllBits();
      } else {
        clearAPIntMaskInPlace(cell.MayBeEntry, *bounded);
      }
      cell.MayBeDefined |= *bounded;
    }
  }
  // 新写出的值还没有被消费。
  state.ConsumedLocals.erase(global);
}

bool isX64GprName(llvm::StringRef name) {
  if (name == "RAX" || name == "RBX" || name == "RCX" || name == "RDX" ||
      name == "RSI" || name == "RDI" || name == "RBP" || name == "RSP" ||
      name == "R8" || name == "R9" || name == "R10" || name == "R11" ||
      name == "R12" || name == "R13" || name == "R14" || name == "R15") {
    return true;
  }
  // AArch64 x0..x30: writing the 32-bit wN view zero-extends into xN.
  if (name.size() >= 2 && name[0] == 'x') {
    llvm::StringRef digits = name.drop_front(1);
    if (digits.size() > 2 || (digits.size() > 1 && digits[0] == '0')) {
      return false;
    }
    unsigned index = 0;
    for (char ch : digits) {
      if (ch < '0' || ch > '9') {
        return false;
      }
      index = index * 10 + static_cast<unsigned>(ch - '0');
    }
    return index <= 30;
  }
  return false;
}

bool isX64Low32GprWrite(const NativeRegisterPartialWriteInfo &partial,
                        const RegisterUnit &unit) {
  // In x86-64, writing an E* register clears the high 32 bits of the matching
  // R* register.  Treat this as a full non-entry definition for the coarse
  // whole-register summary; otherwise zeroing idioms keep a fake entry high
  // half alive and can turn callee-saved registers into function parameters.
  return partial.FullWidth == 64 && partial.WriteWidth == 32 &&
         partial.BitOffset == 0 && registerBitWidth(unit) == 64 &&
         isX64GprName(unit.Name);
}

void restoreRegister(State &state, llvm::GlobalVariable *global,
                     const llvm::APInt &restoreMask) {
  if (restoreMask.getBitWidth() == 0 || restoreMask.isZero()) {
    return;
  }
  Cell &cell = cellFor(state, global);
  cell.MayBeEntry |= restoreMask;
  cell.MayBeDefined &= ~restoreMask;
  state.ConsumedLocals.erase(global);
}

bool isKeepHighPartialStoreValue(llvm::Value *value,
                                 llvm::GlobalVariable *global) {
  // RegisterStorage lowers a partial write as:
  //   old = load @REG
  //   keep = and old, KEEP_MASK
  //   insert = and (shl new, shift), WRITE_MASK
  //   store (or keep, insert), @REG
  // The old load is not a semantic function input if it only preserves lanes
  // outside the partial write.
  auto *orOp = llvm::dyn_cast<llvm::Operator>(value);
  if (orOp == nullptr || orOp->getOpcode() != llvm::Instruction::Or) {
    return false;
  }
  for (llvm::Value *operand : orOp->operands()) {
    auto *andOp = llvm::dyn_cast<llvm::Operator>(operand);
    if (andOp == nullptr || andOp->getOpcode() != llvm::Instruction::And) {
      continue;
    }
    for (llvm::Value *andOperand : andOp->operands()) {
      auto *load = llvm::dyn_cast<llvm::LoadInst>(andOperand);
      if (load != nullptr &&
          load->getPointerOperand()->stripPointerCasts() == global) {
        return true;
      }
    }
  }
  return false;
}

bool isKeepHighPartialLoadUse(llvm::LoadInst &load,
                              llvm::GlobalVariable *global) {
  if (load.getPointerOperand()->stripPointerCasts() != global ||
      load.user_empty()) {
    return false;
  }
  for (llvm::User *loadUser : load.users()) {
    auto *andOp = llvm::dyn_cast<llvm::Operator>(loadUser);
    if (andOp == nullptr || andOp->getOpcode() != llvm::Instruction::And) {
      return false;
    }
    bool hasStore = false;
    for (llvm::User *andUser : andOp->users()) {
      auto *orOp = llvm::dyn_cast<llvm::Operator>(andUser);
      if (orOp == nullptr || orOp->getOpcode() != llvm::Instruction::Or) {
        return false;
      }
      for (llvm::User *orUser : orOp->users()) {
        auto *store = llvm::dyn_cast<llvm::StoreInst>(orUser);
        if (store == nullptr ||
            store->getPointerOperand()->stripPointerCasts() != global ||
            store->getValueOperand() != orOp) {
          return false;
        }
        hasStore = true;
      }
    }
    if (!hasStore) {
      return false;
    }
  }
  return true;
}

bool isIgnored(const RegisterUnit &unit,
               const NativeRegisterSummaryOptions &options) {
  return options.IgnoredRegisters.count(unit.Name) != 0;
}

} // namespace notdec::bin2llvm
