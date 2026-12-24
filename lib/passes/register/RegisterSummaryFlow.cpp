#include "RegisterSummaryInternal.h"

namespace notdec::bin2llvm {

namespace {

bool isZeroConstant(const llvm::Value *value) {
  if (auto *integer = llvm::dyn_cast<llvm::ConstantInt>(value)) {
    return integer->isZero();
  }
  return llvm::isa<llvm::ConstantPointerNull>(value);
}

// 函数/全局地址（`ptrtoint @FUN_...`、`@FUN_...`）：devirtualization 比较
// 的对端通常就是这种常量。
bool isGlobalAddressConstant(const llvm::Value *value) {
  const llvm::Value *inner = value;
  if (auto *expression = llvm::dyn_cast<llvm::ConstantExpr>(inner)) {
    if (expression->getNumOperands() != 1) {
      return false;
    }
    inner = expression->getOperand(0);
  }
  return llvm::isa<llvm::GlobalValue>(inner);
}

// 比较的对端只认函数/全局地址常量（devirtualization 检查的对端）。
// 与普通整数立即数的比较（符号位测试、位测试）和与变量的比较（循环边界、
// 排序比较等）都不算消费——那类比较之后寄存器值仍然要传给 callee；
// 把它们当消费会在 hexx64 上误删 bitcount / _ZdlPv / _Rb_tree_* 的真实实参。
bool isAddressConstantCounterpart(const llvm::Value *other) {
  return !isZeroConstant(other) && llvm::isa<llvm::Constant>(other) &&
         isGlobalAddressConstant(other);
}

// 非判零比较（`cmp rax, rdx` / 与函数地址常量比较）说明这个值被比较消费
// 了；普通整数立即数比较只是测试位，不算。
bool isNonNullComparisonConsumer(const llvm::Value &value) {
  for (const llvm::User *user : value.users()) {
    auto *compare = llvm::dyn_cast<llvm::ICmpInst>(user);
    if (compare == nullptr) {
      continue;
    }
    for (unsigned index = 0; index < 2; ++index) {
      if (compare->getOperand(index) != &value) {
        continue;
      }
      if (isAddressConstantCounterpart(compare->getOperand(1 - index))) {
        return true;
      }
    }
  }
  return false;
}

// GCC devirtualization 在 lift 后常常是：`store <函数地址常量>, @RDX` 紧跟
// `icmp eq %target, <同一个常量>`（常量被直接折进 icmp，寄存器 load 被折掉）。
// 这种写只是为了那次比较，寄存器值是死定义，不是调用实参；用"同一个函数地址
// 常量在本块后面被比较读过"来识别。普通整数常量（清零、符号位测试等）不参与。
bool constantIsComparedAfter(const llvm::StoreInst &store) {
  auto *constant = llvm::dyn_cast<llvm::Constant>(store.getValueOperand());
  if (constant == nullptr || !isGlobalAddressConstant(constant)) {
    return false;
  }
  const llvm::BasicBlock *block = store.getParent();
  for (auto it = std::next(store.getIterator()); it != block->end(); ++it) {
    auto *compare = llvm::dyn_cast<llvm::ICmpInst>(&*it);
    if (compare == nullptr) {
      continue;
    }
    for (unsigned index = 0; index < 2; ++index) {
      if (compare->getOperand(index) != constant) {
        continue;
      }
      // devirtualization：比较的另一侧通常是"调用目标"这个变量（lift 后
      // 是加载出来的值），所以这里只排除与 0 的比较。
      if (!isZeroConstant(compare->getOperand(1 - index))) {
        return true;
      }
    }
  }
  return false;
}

} // namespace

NativeRegisterCallsiteValueOrigin
  Analyzer::callsiteOrigin(const State &state, llvm::CallBase &call,
                 const NativeRegisterCallInputSlot &slot,
                 StackSlotKey *resolvedKey ) const {
    if (slot.Kind == NativeRegisterCallInputSlotKind::Stack) {
      std::optional<StackSlotKey> key = callsiteStackSlot(call, slot);
      if (!key) {
        return NativeRegisterCallsiteValueOrigin::Unknown;
      }
      auto originFor = [&](const StackSlotKey &candidate)
          -> std::optional<NativeRegisterCallsiteValueOrigin> {
        auto originIt = state.StackSlotOrigins.find(candidate);
        if (originIt != state.StackSlotOrigins.end()) {
          return originIt->second;
        }
        if (state.StackSlots.count(candidate) != 0) {
          return NativeRegisterCallsiteValueOrigin::ForwardedEntry;
        }
        return std::nullopt;
      };
      if (std::optional<NativeRegisterCallsiteValueOrigin> origin =
              originFor(*key)) {
        if (resolvedKey != nullptr) {
          *resolvedKey = *key;
        }
        return *origin;
      }
      // After the stack frame rewrite, outgoing argument stores live in
      // notdec_stack.native under alloca-relative offsets.  Try that coordinate
      // space as a fallback so cspec stack slots still see their stores.
      if (std::optional<StackSlotKey> frameKey =
              this->entrySlotToNativeFrameKey(*call.getFunction(), *key)) {
        if (std::optional<NativeRegisterCallsiteValueOrigin> origin =
                originFor(*frameKey)) {
          if (resolvedKey != nullptr) {
            *resolvedKey = *frameKey;
          }
          return *origin;
        }
      }
      return NativeRegisterCallsiteValueOrigin::Unknown;
    }
    auto unitIt = UnitsByName.find(slot.UnitName);
    if (unitIt == UnitsByName.end()) {
      return NativeRegisterCallsiteValueOrigin::Unknown;
    }
    llvm::GlobalVariable *global = unitIt->second;
    llvm::APInt mask =
        registerRangeMask(global, slot.OffsetBits, slot.SizeBits);
    if (mask.getBitWidth() == 0 || mask.isZero()) {
      return NativeRegisterCallsiteValueOrigin::Unknown;
    }
    RegisterOriginBits bits = originIn(state, global);
    if ((bits.Local & mask) == mask) {
      // 浮点参数证据只认最后一次写是浮点指令的 Local 槽；movq/punpcklqdq
      // 整数打包写的 XMM 槽会退化成 Mixed，不参与参数推断。
      if (slot.Float && (bits.FloatLocal & mask) != mask) {
        return NativeRegisterCallsiteValueOrigin::Mixed;
      }
      return NativeRegisterCallsiteValueOrigin::LocalDefinition;
    }
    if ((bits.Entry & mask) == mask) {
      return NativeRegisterCallsiteValueOrigin::ForwardedEntry;
    }
    if ((bits.CallClobber & mask) == mask) {
      return NativeRegisterCallsiteValueOrigin::CallClobber;
    }
    return NativeRegisterCallsiteValueOrigin::Mixed;
  }

std::vector<NativeRegisterCallsiteSlotEvidence>
  Analyzer::callsiteEvidence(const State &state, llvm::CallBase &call,
                   llvm::ArrayRef<NativeRegisterCallInputSlot> slots) const {
    std::vector<NativeRegisterCallsiteSlotEvidence> result;
    result.reserve(slots.size());
    for (auto [index, slot] : llvm::enumerate(slots)) {
      NativeRegisterCallsiteSlotEvidence evidence;
      evidence.Index = index;
      evidence.Kind = slot.Kind;
      evidence.UnitName = slot.UnitName;
      evidence.StackSpace = slot.StackSpace;
      evidence.StackOffset = slot.StackOffset;
      evidence.StackSize = slot.StackSize;
      evidence.StackAlign = slot.StackAlign;
      evidence.OffsetBits = slot.OffsetBits;
      evidence.SizeBits = slot.SizeBits;
      evidence.Float = slot.Float;
      StackSlotKey resolvedKey;
      evidence.Origin =
          callsiteOrigin(state, call, slot, &resolvedKey);
      if (slot.Kind != NativeRegisterCallInputSlotKind::Stack) {
        auto unitIt = UnitsByName.find(slot.UnitName);
        if (unitIt != UnitsByName.end()) {
          llvm::GlobalVariable *global = unitIt->second;
          llvm::APInt mask =
              registerRangeMask(global, slot.OffsetBits, slot.SizeBits);
          if (mask.getBitWidth() != 0 && !mask.isZero()) {
            RegisterOriginBits bits = originIn(state, global);
            const bool copied = state.EntryCopies.count(global) != 0;
            // 整寄存器入口拷贝：值还是透传值，但目标寄存器被显式写。
            evidence.ExplicitCopy = copied;
            evidence.ForwardedEntryLike =
                copied || (bits.Entry & mask) == mask;
            evidence.CallerInput =
                (cellIn(state, global).MayUseEntry & mask) == mask;
          }
        }
      }
      if (evidence.Origin ==
              NativeRegisterCallsiteValueOrigin::LocalDefinition &&
          slot.Kind != NativeRegisterCallInputSlotKind::Stack) {
        auto unitIt = UnitsByName.find(slot.UnitName);
        evidence.ConsumedLocal =
            unitIt != UnitsByName.end() &&
            (state.ConsumedLocals.count(unitIt->second) != 0 ||
             !registerValuePendingAtCall(*unitIt->second, call));
      }
      if (slot.Kind == NativeRegisterCallInputSlotKind::Stack &&
          evidence.Origin == NativeRegisterCallsiteValueOrigin::LocalDefinition) {
        auto storeIt = state.StackSlotStores.find(resolvedKey);
        if (storeIt != state.StackSlotStores.end()) {
          evidence.StoreSizeBytes = storeIt->second.SizeBytes;
          evidence.StoreIsFloat = storeIt->second.IsFloat;
        }
      }
      result.push_back(std::move(evidence));
    }
    return result;
  }

void Analyzer::recordExternalCallsite(llvm::Function &caller, llvm::CallBase &call,
                              const State &state,
                              std::vector<NativeRegisterExternalCallsite>
                                  &callsites) {
    NativeRegisterExternalCallsite evidence;
    evidence.Call = &call;
    evidence.CallerName = caller.getName().str();
    llvm::Function *callee = call.getCalledFunction();
    evidence.Indirect = callee == nullptr;
    evidence.CalleeName =
        callee == nullptr ? "<indirect>" : callee->getName().str();

    if (const NativeExternalCallShape *shape = knownVarArgExternalShape(call)) {
      evidence.Kind = NativeRegisterExternalCallsiteKind::KnownVarArg;
      evidence.FixedInputs = shape->Inputs;
      evidence.FixedArgs = shape->FixedArgs;
      evidence.MaxArgs = shape->MaxArgs;
      evidence.FixedInputsComplete = shape->FixedInputsComplete;
      evidence.Slots = callsiteEvidence(state, call, shape->VarArgInputs);
    } else if (callee != nullptr && !callee->isDeclaration() &&
               isNativeVarArgFunction(*callee)) {
      evidence.Kind = NativeRegisterExternalCallsiteKind::InternalVarArg;
      evidence.Slots =
          callsiteEvidence(state, call, Options.ExternalEvidenceSlots);
    } else {
      evidence.Kind = NativeRegisterExternalCallsiteKind::UnknownExternal;
      evidence.Slots =
          callsiteEvidence(state, call, Options.ExternalEvidenceSlots);
    }
    callsites.push_back(std::move(evidence));
  }

void Analyzer::collectExternalCallsiteEvidenceForFunction(
    llvm::Function &function, const FunctionFlow &flow,
    std::vector<NativeRegisterExternalCallsite> &callsites) {
    auto isEvidenceCandidate = [this](llvm::Instruction &inst) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr || !isAnalyzableCall(inst)) {
        return false;
      }
      llvm::Function *callee = call->getCalledFunction();
      const bool isInternalVarArg = callee != nullptr &&
                                    !callee->isDeclaration() &&
                                    isNativeVarArgFunction(*callee);
      return isUnknownExternalCall(*call) ||
             knownVarArgExternalShape(*call) != nullptr || isInternalVarArg;
    };
    for (llvm::BasicBlock &block : function) {
      auto stateIt = flow.In.find(&block);
      if (stateIt == flow.In.end() || !stateIt->second.Reachable) {
        continue;
      }
      bool hasCandidate = false;
      for (llvm::Instruction &inst : block) {
        if (isEvidenceCandidate(inst)) {
          hasCandidate = true;
          break;
        }
      }
      if (!hasCandidate) {
        continue;
      }
      State state = stateIt->second;
      for (llvm::Instruction &inst : block) {
        if (!state.Reachable) {
          break;
        }
        if (isEvidenceCandidate(inst)) {
          recordExternalCallsite(function,
                                 llvm::cast<llvm::CallBase>(inst), state,
                                 callsites);
        }
        transferInstruction(inst, state);
      }
    }
  }

void Analyzer::collectExternalCallsiteEvidence() {
    ExternalCallsites.clear();
    for (llvm::Function *function : Functions) {
      auto callsiteIt = ExternalCallsitesByFunction.find(function);
      if (callsiteIt == ExternalCallsitesByFunction.end()) {
        continue;
      }
      for (NativeRegisterExternalCallsite &callsite : callsiteIt->second) {
        ExternalCallsites.push_back(std::move(callsite));
      }
    }
    ExternalCallsitesByFunction.clear();
  }

State Analyzer::transferBlock(llvm::BasicBlock &block, State state) {
    if (!state.Reachable) {
      return state;
    }
    for (llvm::Instruction &inst : block) {
      if (!state.Reachable) {
        break;
      }
      transferInstruction(inst, state);
    }
    pruneBlockLocalValueFacts(block, state);
    return state;
  }

void Analyzer::pruneBlockLocalValueFacts(llvm::BasicBlock &block, State &state) const {
    if (state.valueOriginsEmpty()) {
      return;
    }
    for (llvm::Instruction &inst : block) {
      if (state.valueOriginFor(&inst) != nullptr &&
          CrossBlockValues.count(&inst) == 0) {
        state.eraseValueOrigin(&inst);
      }
    }
}

void Analyzer::transferInstruction(llvm::Instruction &inst, State &state) {
    // 入口值的窄拷贝证据：直接值、以及 zext/trunc 后的值（mov %esi,%edx
    // 在 lift 里是 partial_read -> 帧槽 -> load -> partial_write，中间可能
    // 多一层 zext）都应能追到入口寄存器。entryValueOrigin 只跟直接值和
    // add/sub，这里按位宽裁剪 origin 的 mask 后复用它。
    auto narrowEntryCopyOrigin =
        [this, &state](llvm::Value *value) -> std::optional<ValueOrigin> {
      llvm::Value *inner = value->stripPointerCasts();
      if (auto *cast = llvm::dyn_cast<llvm::CastInst>(inner)) {
        if (cast->getOpcode() == llvm::Instruction::ZExt ||
            cast->getOpcode() == llvm::Instruction::Trunc) {
          std::optional<ValueOrigin> origin =
              entryValueOrigin(cast->getOperand(0), state);
          if (!origin || origin->Offset != 0) {
            return std::nullopt;
          }
          unsigned baseWidth = registerBitWidth(origin->Base);
          unsigned resultBits =
              static_cast<unsigned>(cast->getType()->getScalarSizeInBits());
          if (origin->Mask.getBitWidth() == baseWidth && baseWidth != 0) {
            origin->Mask &= llvm::APInt::getLowBitsSet(
                baseWidth, std::min(resultBits, baseWidth));
          }
          return origin;
        }
      }
      return entryValueOrigin(value, state);
    };
    auto markNarrowEntryValueRead = [this, &state,
                                     &narrowEntryCopyOrigin](llvm::Value *value) {
      std::optional<ValueOrigin> origin = narrowEntryCopyOrigin(value);
      if (!origin || origin->Offset != 0) {
        return;
      }
      llvm::APInt mask = origin->Mask.getBitWidth() == 0
                             ? fullRegisterMask(origin->Base)
                             : origin->Mask;
      cellFor(state, origin->Base).MayUseEntry |= mask;
    };
    // partialReadFeedsOnlyDeadFrameSlots 按"指针 SSA 值"判断帧槽是否被
    // load：每条访问各自建 GEP 时，存入槽的指针值没有 load 用户，会把
    // "mov %esi,slot; mov slot,%edx"这类窄拷贝误判成死喂。这里按固定
    // 栈槽键补查：同函数里有 load 命中同一槽，就不是死喂。
    auto partialReadFeedsLoadedFrameSlot =
        [this](llvm::CallBase &read) {
          llvm::Function *function = read.getFunction();
          if (function == nullptr) {
            return false;
          }
          for (llvm::User *user : read.users()) {
            llvm::Value *value = user;
            while (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
              if (!cast->hasOneUse()) {
                break;
              }
              value = *cast->user_begin();
            }
            auto *store = llvm::dyn_cast<llvm::StoreInst>(value);
            if (store == nullptr) {
              continue;
            }
            std::optional<StackSlotKey> slot =
                fixedStackSlot(store->getPointerOperand(), *store);
            if (!slot) {
              continue;
            }
            for (llvm::BasicBlock &block : *function)
            for (llvm::Instruction &candidate : block) {
              auto *load = llvm::dyn_cast<llvm::LoadInst>(&candidate);
              if (load == nullptr) {
                continue;
              }
              std::optional<StackSlotKey> loadSlot =
                  fixedStackSlot(load->getPointerOperand(), *load);
              if (loadSlot && *loadSlot == *slot) {
                return true;
              }
            }
          }
          return false;
        };
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
      RegisterAccess access = registerLoad(*load, Units);
      if (access.Unit != nullptr) {
        Cell before = cellIn(state, access.Unit->Global);
        bool keepHighUse = isKeepHighPartialLoadUse(*load, access.Unit->Global);
        // 整寄存器 load 只有在所有位都可能仍是入口值时，load 结果才是纯
        // 入口值（ValueOrigins 只按整寄存器追踪）。
        bool pureEntryValue =
            before.MayBeEntry.getBitWidth() != 0 &&
            before.MayBeEntry.isAllOnes() && before.MayBeDefined.isZero();
        if (!isIgnored(*access.Unit, Options) && !keepHighUse &&
            !pureEntryValue) {
          readRegister(state, access.Unit->Global,
                       fullRegisterMask(access.Unit->Global));
        }
        if (pureEntryValue) {
          if (access.Unit->Global != stackPointerGlobal()) {
            state.setValueOrigin(
                load, ValueOrigin{access.Unit->Global, 0,
                                  fullRegisterMask(access.Unit->Global)});
          }
        } else {
          state.eraseValueOrigin(load);
        }
        // 只把"与函数地址比较"算作跨块的消费证据。`loadValueIsMovedAway`
        // （读到值后搬到栈上）跨块传播会误伤 spill/reload：编译器把寄存器
        // 存到栈上再读回来，寄存器值仍然要传给 callee（hexx64 FUN_1cc580
        // 的 `_Rb_tree_rebalance_for_erase` 第二实参就是这样被误删的）。
        // 同块的 moved-away 判定仍由 registerValuePendingAtCall 负责。
        if (isNonNullComparisonConsumer(*load)) {
          state.ConsumedLocals.insert(access.Unit->Global);
        }
        return;
      }
      if (std::optional<StackSlotKey> slot =
              fixedStackSlot(load->getPointerOperand(), *load)) {
        auto saved = state.StackSlots.find(*slot);
        if (saved != state.StackSlots.end() &&
            stackAdjustmentSlots(*load->getFunction()).count(*slot) == 0) {
          // 槽里存的可能只是窄值（mov %esi,slot 只存低 32 位）：origin 的
          // mask 按实际 load 位宽与已存字节数裁剪，避免窄值沿整寄存器
          // 扩散成全宽入口读。
          unsigned width = registerBitWidth(saved->second);
          unsigned bits = width;
          if (auto *intType =
                  llvm::dyn_cast<llvm::IntegerType>(load->getType())) {
            bits = std::min(bits,
                            static_cast<unsigned>(intType->getBitWidth()));
          }
          auto storeIt = state.StackSlotStores.find(*slot);
          if (storeIt != state.StackSlotStores.end() &&
              storeIt->second.SizeBytes != 0) {
            bits = std::min(bits, storeIt->second.SizeBytes * 8);
          }
          state.setValueOrigin(
              load, ValueOrigin{saved->second, 0,
                                bits == width
                                    ? fullRegisterMask(saved->second)
                                    : registerRangeMask(saved->second, 0,
                                                        bits)});
        } else {
          state.eraseValueOrigin(load);
        }
      }
      return;
    }
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      RegisterAccess access = registerStore(*store, Units);
      if (access.Unit != nullptr) {
        if (isIgnored(*access.Unit, Options)) {
          state.eraseValueOrigin(store);
          return;
        }
        if (isKeepHighPartialStoreValue(store->getValueOperand(),
                                        access.Unit->Global)) {
          writeRegister(state, access.Unit->Global,
                        fullRegisterMask(access.Unit->Global));
          setFullRegisterOrigin(state, access.Unit->Global,
                                RegisterOriginKind::Mixed);
          state.EntryCopies.erase(access.Unit->Global);
          state.eraseValueOrigin(store);
          return;
        }
        std::optional<ValueOrigin> origin =
            entryValueOrigin(store->getValueOperand(), state);
        if (origin && origin->Base == access.Unit->Global &&
            origin->Offset == 0 &&
            canTrackSavedEntryRegister(origin->Base)) {
          // 入口值写回：只恢复该值实际覆盖的位（整寄存器值全宽，窄值只
          // 恢复窄位）。这条"保存/恢复"语义只对 ABI Unaffected
          // （callee-saved）寄存器成立：caller-saved 寄存器经局部帧槽
          // 重载回自身（-O0 的 mov %edi,-4(%rbp); mov -4(%rbp),%edi）
          // 是一次真实写，必须走下面的 else 分支记成 LocalDefinition，
          // 否则未知外部调用会失去参数证据而被推断为 0 参。
          llvm::APInt restoreMask =
              origin->Mask.getBitWidth() == 0
                  ? fullRegisterMask(access.Unit->Global)
                  : origin->Mask;
          restoreRegister(state, access.Unit->Global, restoreMask);
          setFullRegisterOrigin(state, access.Unit->Global,
                                RegisterOriginKind::Entry);
          state.EntryCopies.erase(access.Unit->Global);
        } else {
          markNarrowEntryValueRead(store->getValueOperand());
          writeRegister(state, access.Unit->Global,
                        fullRegisterMask(access.Unit->Global));
          RegisterOriginKind storedKind =
              registerOriginKindForStoredValue(store->getValueOperand(),
                                               state,
                                               access.Unit->Global);
          // registerOriginKindForStoredValue 对"入口值写回同一寄存器"
          // 返回 Entry；caller-saved 寄存器没有 ABI 保存/恢复语义，
          // 经帧槽重载回自身应降级为 Local（跨寄存器拷贝本就由该
          // 函数返回 Local，不受影响，ExplicitCopy 另行记录）。
          if (storedKind == RegisterOriginKind::Entry &&
              !canTrackSavedEntryRegister(access.Unit->Global)) {
            storedKind = RegisterOriginKind::Local;
          }
          setFullRegisterOrigin(state, access.Unit->Global, storedKind);
          // 整寄存器拷贝入口值（源寄存器 != 目标寄存器）：值仍是透传的，
          // 但目标寄存器被显式写过，调用点推断两边都要用这条事实。
          std::optional<ValueOrigin> copyOrigin =
              origin ? origin
                     : narrowEntryCopyOrigin(store->getValueOperand());
          if (copyOrigin && copyOrigin->Offset == 0 &&
              copyOrigin->Base != access.Unit->Global) {
            state.EntryCopies.insert(access.Unit->Global);
          } else {
            state.EntryCopies.erase(access.Unit->Global);
          }
          // lift 把 devirtualization 比较折成"常量直接进 icmp"时，寄存器
          // 里只剩一个死常量；它不是调用实参。
          if (constantIsComparedAfter(*store)) {
            state.ConsumedLocals.insert(access.Unit->Global);
          }
          if (storedKind == RegisterOriginKind::Local) {
            recordRegisterFloatWrite(
                state, access.Unit->Global,
                llvm::APInt::getAllOnes(
                    registerBitWidth(access.Unit->Global)),
                hasFloatWriteMetadata(*store));
          }
        }
        state.eraseValueOrigin(store);
        return;
      }
      if (std::optional<StackSlotKey> slot =
              fixedStackSlot(store->getPointerOperand(), *store)) {
        State::StackSlotStoreInfo storeInfo;
        if (llvm::Type *valueType = store->getValueOperand()->getType();
            valueType != nullptr && valueType->isSized() &&
            (valueType->isIntegerTy() || valueType->isFloatingPointTy())) {
          storeInfo.SizeBytes =
              static_cast<uint32_t>(valueType->getScalarSizeInBits() / 8);
          storeInfo.IsFloat = valueType->isFloatingPointTy();
        }
        std::optional<ValueOrigin> origin =
            entryValueOrigin(store->getValueOperand(), state);
        if (stackAdjustmentSlots(*store->getFunction()).count(*slot) != 0) {
          // 栈对齐 push：push 的值是 undef（LLVM 源码里就是 getUndefRegState），
          // 不是"保存入口值"，所以不计入口读；也不登记保存槽，load 侧自然不挂
          // 保存值来源。
          state.StackSlots.erase(*slot);
          state.StackSlotOrigins.erase(*slot);
        } else if (origin && origin->Offset == 0 &&
                   origin->Base != stackPointerGlobal()) {
          // 调用方保存寄存器的窄入口值经帧槽转发（mov %esi,slot）同样要
          // 在 StackSlots 里留 Base，load 侧才能恢复 ValueOrigin；出口处
          // "保存值恢复"只对 ABI Unaffected 寄存器生效
          // （exitStateWithSavedRegisters 按此过滤），不会把这类槽误当
          // 保存/恢复对。
          if (!canTrackSavedEntryRegister(origin->Base)) {
            // 调用方保存寄存器的保存不是 ABI 保存/恢复对：把值存进槽就是
            // 一次真实入口读，load 后被消费时要算 MayUseEntry（与旧的
            // else 分支行为一致）。
            markNarrowEntryValueRead(store->getValueOperand());
          }
          state.StackSlots[*slot] = origin->Base;
          // 只有 ABI Unaffected 的 callee-saved 保存槽才是入口值透传
          // （ForwardedEntry）。caller-saved 入口值（如 -O0 的
          // mov %r9d,slot，经帧槽转发到 (%rsp)）写槽是一次本地定义：
          // 标 ForwardedEntry 会让传出栈实参证据被误判为未写透传而丢失
          // 第 7 个栈实参；StackSlots 仍留 Base，load 侧的 ExplicitCopy
          // 链（mov %esi,slot; mov slot,%edx）不受影响。
          state.StackSlotOrigins[*slot] =
              canTrackSavedEntryRegister(origin->Base)
                  ? NativeRegisterCallsiteValueOrigin::ForwardedEntry
                  : NativeRegisterCallsiteValueOrigin::LocalDefinition;
        } else {
          markNarrowEntryValueRead(store->getValueOperand());
          state.StackSlots.erase(*slot);
          state.StackSlotOrigins[*slot] =
              (origin && canTrackSavedEntryRegister(origin->Base))
                  ? NativeRegisterCallsiteValueOrigin::ForwardedEntry
                  : NativeRegisterCallsiteValueOrigin::LocalDefinition;
        }
        state.StackSlotStores[*slot] = storeInfo;
      } else {
        markInstructionEntryValueReads(inst, state);
      }
      return;
    }
    if (isAnalyzableCall(inst)) {
      transferCall(llvm::cast<llvm::CallBase>(inst), state);
      return;
    }
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
      std::optional<NativeRegisterPartialReadInfo> partialRead =
          parseNativeRegisterPartialRead(*call);
      if (partialRead) {
        auto unitIt = Units.find(partialRead->Global);
        bool feedsDeadFrameSlot =
            canTrackSavedEntryRegister(partialRead->Global) &&
            partialReadFeedsOnlyDeadFrameSlots(*call) &&
            !partialReadFeedsLoadedFrameSlot(*call);
        if (unitIt != Units.end() && !isIgnored(unitIt->second, Options) &&
            !feedsDeadFrameSlot) {
          Cell before = cellIn(state, partialRead->Global);
          llvm::APInt readMask =
              registerRangeMask(partialRead->Global, partialRead->BitOffset,
                                partialRead->ReadWidth);
          llvm::APInt unaffectedMask = fullMask(unitIt->second);
          auto unaffectedIt = Abi.UnaffectedMasks.find(unitIt->second.Name);
          if (unaffectedIt != Abi.UnaffectedMasks.end() &&
              unaffectedIt->second.getBitWidth() != 0 &&
              readMask.getBitWidth() != 0) {
            unaffectedMask =
                unaffectedIt->second.zextOrTrunc(readMask.getBitWidth());
          }
          bool unaffectedSubrange =
              canTrackSavedEntryRegister(partialRead->Global) &&
              partialRead->BitOffset == 0 && readMask.getBitWidth() != 0 &&
              !readMask.isZero() &&
              unaffectedMask.getBitWidth() == readMask.getBitWidth() &&
              (unaffectedMask & readMask) == readMask;
          if (unaffectedSubrange) {
            bool pureEntryBits =
                before.MayBeEntry.getBitWidth() == readMask.getBitWidth() &&
                before.MayBeDefined.getBitWidth() == readMask.getBitWidth() &&
                (before.MayBeEntry & readMask) == readMask &&
                (before.MayBeDefined & readMask).isZero();
            if (pureEntryBits) {
              if (isNonNullComparisonConsumer(*call)) {
                state.ConsumedLocals.insert(partialRead->Global);
              }
              state.setValueOrigin(
                  &inst, ValueOrigin{partialRead->Global, 0, readMask});
              return;
            }
          }
          bool pureEntryValue =
              before.MayBeEntry.getBitWidth() != 0 &&
              before.MayBeEntry.isAllOnes() &&
              before.MayBeDefined.isZero();
          // 无论是否纯入口值，都按读到的位记录入口读（被覆盖的位不会
          // 置位）；纯入口时才把值标记成入口派生，供后续 store 转发。
          readRegister(state, partialRead->Global, readMask);
          if (isNonNullComparisonConsumer(*call)) {
            state.ConsumedLocals.insert(partialRead->Global);
          }
          if (pureEntryValue) {
            state.setValueOrigin(
                &inst, ValueOrigin{partialRead->Global, 0, readMask});
          } else {
            state.eraseValueOrigin(&inst);
          }
        } else {
          state.eraseValueOrigin(&inst);
        }
        return;
      }
      std::optional<NativeRegisterPartialWriteInfo> partial =
          parseNativeRegisterPartialWrite(*call);
      if (partial) {
        auto unitIt = Units.find(partial->Global);
        if (unitIt != Units.end() && !isIgnored(unitIt->second, Options)) {
          // 部分写之后寄存器不再是"另一个入口值的整寄存器拷贝"。
          state.EntryCopies.erase(partial->Global);
          llvm::APInt writeMask = registerRangeMask(
              partial->Global, partial->BitOffset, partial->WriteWidth);
          if (std::optional<ValueOrigin> origin =
                  entryValueOrigin(partial->Value, state);
              origin && origin->Base == partial->Global && origin->Offset == 0 &&
              partial->BitOffset == 0 &&
              canTrackSavedEntryRegister(origin->Base)) {
            llvm::APInt unaffectedMask = fullMask(unitIt->second);
            auto unaffectedIt =
                Abi.UnaffectedMasks.find(unitIt->second.Name);
            if (unaffectedIt != Abi.UnaffectedMasks.end() &&
                unaffectedIt->second.getBitWidth() != 0 &&
                writeMask.getBitWidth() != 0) {
              unaffectedMask =
                  unaffectedIt->second.zextOrTrunc(writeMask.getBitWidth());
            }
            llvm::APInt originMask =
                origin->Mask.getBitWidth() == 0
                    ? fullRegisterMask(partial->Global)
                    : origin->Mask.zextOrTrunc(
                          registerBitWidth(partial->Global));
            if (writeMask.getBitWidth() != 0 && !writeMask.isZero() &&
                unaffectedMask.getBitWidth() == writeMask.getBitWidth() &&
                (unaffectedMask & writeMask) == writeMask &&
                originMask.getBitWidth() == writeMask.getBitWidth() &&
                (originMask & writeMask) == writeMask) {
              restoreRegister(state, partial->Global, writeMask);
              setRegisterOrigin(state, partial->Global, writeMask,
                                RegisterOriginKind::Entry);
              state.eraseValueOrigin(&inst);
              return;
            }
          }
          markNarrowEntryValueRead(partial->Value);
          RegisterOriginKind partialKind =
              registerOriginKindForStoredValue(partial->Value, state,
                                               partial->Global);
          // 同整寄存器 store：caller-saved 寄存器经帧槽以窄写回自身
          // （mov %edi,slot; mov slot,%edi）时写到的位是 Local 定义，
          // 不能保留 Entry，否则调用点会判成 ForwardedEntry 并丢弃
          // 参数证据。跨寄存器窄拷贝返回 Local 且在下方另记
          // ExplicitCopy，不受此降级影响。
          if (partialKind == RegisterOriginKind::Entry &&
              !canTrackSavedEntryRegister(partial->Global)) {
            partialKind = RegisterOriginKind::Local;
          }
          bool floatWrite = hasFloatWriteMetadata(*call);
          // 窄入口拷贝（mov %esi,%edx 一段）：写值追到入口寄存器且覆盖
          // 本次写入位时，目标寄存器同样留显式拷贝证据，供调用点尾参
          // 推断接纳；写的是计算值则不留。
          if (std::optional<ValueOrigin> copyOrigin =
                  narrowEntryCopyOrigin(partial->Value)) {
            if (copyOrigin->Offset == 0 &&
                copyOrigin->Base != partial->Global &&
                writeMask.getBitWidth() != 0 &&
                copyOrigin->Mask.getBitWidth() != 0 &&
                (copyOrigin->Mask.zextOrTrunc(writeMask.getBitWidth()) &
                 writeMask) == writeMask) {
              state.EntryCopies.insert(partial->Global);
            }
          }
          if (isX64Low32GprWrite(*partial, unitIt->second)) {
            // 写 EAX 会清零 RAX 高 32 位，整寄存器都变成非入口定义。
            writeRegister(state, partial->Global,
                          fullRegisterMask(partial->Global));
            setFullRegisterOrigin(state, partial->Global, partialKind);
            if (partialKind == RegisterOriginKind::Local) {
              recordRegisterFloatWrite(
                  state, partial->Global,
                  llvm::APInt::getAllOnes(
                      registerBitWidth(partial->Global)),
                  floatWrite);
            }
          } else {
            // 部分写只覆盖写到的位：未写位保留入口值，只有写到的位变成
            // 非入口定义。整寄存器粒度的保守 MayBeEntry 保留不再需要。
            writeRegister(state, partial->Global, writeMask);
            setRegisterOrigin(state, partial->Global, writeMask, partialKind);
            if (partialKind == RegisterOriginKind::Local) {
              recordRegisterFloatWrite(state, partial->Global, writeMask,
                                       floatWrite);
            }
          }
        }
        state.eraseValueOrigin(&inst);
        return;
      }
    }
    markInstructionEntryValueReads(inst, state);
  }

} // namespace notdec::bin2llvm
