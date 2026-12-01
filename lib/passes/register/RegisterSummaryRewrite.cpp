#include "RegisterSummaryInternal.h"

#include "llvm/IR/IRBuilder.h"

namespace notdec::bin2llvm {

std::optional<ValueOrigin> Analyzer::entryValueOrigin(llvm::Value *value,
                                              const State &state) const {
    value = value->stripPointerCasts();
    auto it = state.ValueOrigins.find(value);
    if (it != state.ValueOrigins.end()) {
      return it->second;
    }
    auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value);
    if (binary == nullptr || (binary->getOpcode() != llvm::Instruction::Add &&
                              binary->getOpcode() != llvm::Instruction::Sub)) {
      return std::nullopt;
    }

    auto parseConstantOffset = [](llvm::Value *constant,
                                  bool negate) -> std::optional<int64_t> {
      auto *intConstant = llvm::dyn_cast<llvm::ConstantInt>(constant);
      if (intConstant == nullptr || intConstant->getBitWidth() > 64) {
        return std::nullopt;
      }
      int64_t value = intConstant->getSExtValue();
      return negate ? -value : value;
    };

    if (auto origin = entryValueOrigin(binary->getOperand(0), state)) {
      if (auto offset = parseConstantOffset(binary->getOperand(1),
                                            binary->getOpcode() ==
                                                llvm::Instruction::Sub)) {
        origin->Offset += *offset;
        return origin;
      }
    }
    if (binary->getOpcode() == llvm::Instruction::Add) {
      if (auto origin = entryValueOrigin(binary->getOperand(1), state)) {
        if (auto offset = parseConstantOffset(binary->getOperand(0), false)) {
          origin->Offset += *offset;
          return origin;
        }
      }
    }
    return std::nullopt;
  }

RegisterOriginKind
  Analyzer::registerOriginKindForStoredValue(llvm::Value *value,
                                   const State &state,
                                   llvm::GlobalVariable *target) const {
    // 只有"原样入口值"（Offset == 0）写回**同一个**寄存器才是透传证据。
    // 入口值加常量偏移（例如 `add rdi, 8` 后写回 RDI）是本地计算出来的
    // 新值；把它记成 Entry 会让调用点推断的"前导 Entry 算实参"规则把后面的
    // 寄存器也拉成实参（hexx64 上 clear_tinfo_t 的 RSI 链就是一例）。
    //
    // 跨寄存器拷贝（`mov rdi, rsi`）同样不是"未触碰的原位透传"：目标寄存器
    // 被这条指令显式赋了值，说明这段代码在为调用准备该寄存器。若仍记成
    // Entry，`mov rdi, rsi; call f` 会被当成"RDI 从未被写"，整个前导
    // 寄存器序列都是 Entry，localCount 为 0，参数会被全部丢掉（hexx64 的
    // FUN_fb2e0 / FUN_2a8f60 调 get_func 就是这种形状）。因此跨寄存器拷贝
    // 按 LocalDefinition 记。
    if (std::optional<ValueOrigin> origin = entryValueOrigin(value, state)) {
      if (origin->Offset == 0 && origin->Base == target) {
        return RegisterOriginKind::Entry;
      }
    }
    return RegisterOriginKind::Local;
  }

void Analyzer::markEntryValueRead(llvm::Value *value, State &state) const {
    std::optional<ValueOrigin> origin = entryValueOrigin(value, state);
    if (!origin || origin->Offset != 0) {
      return;
    }
    // 按该值实际用到的位记录入口读：整寄存器值是全宽，窄 partial read
    // 值只带读到的位，避免入口读沿整寄存器扩散。
    //
    // ValueOrigin 已经证明这个 SSA 值就是函数入口处（MayBeEntry 全 1 且
    // MayBeDefined 为 0 时）读出的原始入口值；它可能在跨块消费前经过一次
    // 覆盖 / 调用，消费点当下的 MayBeEntry 已经不含这些位。此时不能再走
    // readRegister 的 `mask & MayBeEntry` 过滤，否则会把真实入口读清零
    // （`forwardCrossBlockSaves` 把序言保存/跨块恢复前向成直接入口 load 后，
    // 消费点通常已在寄存器被写掉之后）。注意这里只处理"值被普通指令消费"；
    // 写回同一个寄存器的保存/恢复仍走 restoreRegister，不会经过本函数，
    // callee-saved 的保存/恢复对不会被误记成入口读。
    llvm::APInt mask = origin->Mask.getBitWidth() == 0
                           ? fullRegisterMask(origin->Base)
                           : origin->Mask;
    cellFor(state, origin->Base).MayUseEntry |= mask;
  }

void Analyzer::markInstructionEntryValueReads(llvm::Instruction &inst,
                                      State &state) const {
    for (llvm::Value *operand : inst.operands()) {
      markEntryValueRead(operand, state);
    }
  }

NativeStackAddressAnalysis &
  Analyzer::stackAddressAnalysis(llvm::Function &function) const {
    std::unique_ptr<NativeStackAddressAnalysis> &analysis =
        StackAddressAnalyses[&function];
    if (!analysis) {
      analysis = std::make_unique<NativeStackAddressAnalysis>(
          function, stackPointerGlobal(), Abi.StackPointer);
    }
    return *analysis;
  }

std::optional<StackSlotKey>
  Analyzer::stackSlotKey(const NativeStackAddress &address) const {
    llvm::Value *base = address.Base;
    if (address.Kind == NativeStackAddressKind::EntryStackPointer) {
      base = stackPointerGlobal();
    }
    if (base == nullptr) {
      return std::nullopt;
    }
    return StackSlotKey{base, address.Offset};
  }

std::optional<StackSlotKey>
  Analyzer::callsiteStackSlot(llvm::CallBase &call,
                    const NativeRegisterCallInputSlot &slot) const {
    llvm::Function *function = call.getFunction();
    const auto *callInst = llvm::dyn_cast<llvm::CallInst>(&call);
    const bool isTailCall = callInst != nullptr && callInst->isTailCall();
    if (function == nullptr ||
        slot.StackOffset >
            static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) ||
        (!isTailCall && Abi.StackShift >
            static_cast<uint64_t>(std::numeric_limits<int64_t>::max()))) {
      return std::nullopt;
    }
    int64_t stackOffset = static_cast<int64_t>(slot.StackOffset);
    if (isTailCall) {
      // A tail jump reuses the caller's return address.  Its callee-entry stack
      // slots therefore stay in the caller's entry-SP coordinate even when a
      // relative/aligned SP value remains in the lifted epilogue.
      return stackSlotKey(NativeStackAddress{
          NativeStackAddressKind::EntryStackPointer, nullptr, stackOffset});
    }
    std::optional<NativeStackAddress> current =
        stackAddressAnalysis(*function).stackPointerBefore(call);
    if (!current) {
      return std::nullopt;
    }
    // A normal CALL pushes a return address, so cspec callee-entry offsets are
    // shifted back to caller-side stores.
    int64_t stackShift = static_cast<int64_t>(Abi.StackShift);
    int64_t delta = stackOffset >= stackShift ? stackOffset - stackShift
                                              : -(stackShift - stackOffset);
    std::optional<NativeStackAddress> address =
        nativeStackAddressWithOffset(*current, delta);
    return address ? stackSlotKey(*address) : std::nullopt;
  }

std::optional<StackSlotKey>
  Analyzer::fixedStackSlot(llvm::Value *pointer, llvm::Instruction &instruction) const {
    llvm::Function *function = instruction.getFunction();
    if (function == nullptr) {
      return std::nullopt;
    }
    std::optional<NativeStackAddress> address =
        stackAddressAnalysis(*function).addressForPointer(pointer);
    return address ? stackSlotKey(*address) : std::nullopt;
  }

bool Analyzer::hasSavedEntryRegister(const State &state,
                             llvm::GlobalVariable *global) const {
    for (const auto &[slot, saved] : state.StackSlots) {
      (void)slot;
      if (saved == global) {
        return true;
      }
    }
    return false;
  }

State Analyzer::exitStateWithSavedRegisters(const State &state) const {
    State adjusted = state;
    for (const auto &[global, unit] : Units) {
      if (isIgnored(unit, Options) || unit.Name == Abi.StackPointer ||
          Abi.Unaffected.count(unit.Name) == 0) {
        continue;
      }
      Cell cell = cellIn(adjusted, global);
      if (!cell.MayBeDefined.isZero() && hasSavedEntryRegister(state, global)) {
        restoreRegister(adjusted, global, fullRegisterMask(global));
        adjusted.EntryCopies.erase(global);
      }
    }
    return adjusted;
  }

void Analyzer::transferCall(llvm::CallBase &call, State &state) {
    llvm::Function *callee = call.getCalledFunction();
    // A trusted vararg prototype (for example the in-binary aprintf helper)
    // overrides body-derived fixed arguments.  Without this, the variadic
    // register save area makes every ABI input look like a fixed parameter and
    // the fake reads propagate back into all callers.
    if (const NativeExternalCallShape *shape = externalCallShape(call)) {
      applyExternalCallEffect(state, *shape);
      consumeCallerStackArgEvidence(state);
      if (shape->NoReturn) {
        markNoReturnExit(state);
      }
      return;
    }
    if (callee != nullptr && !callee->isDeclaration() &&
        Effects.count(callee) != 0) {
      const FunctionEffect &effect = Effects[callee];
      applyFunctionEffect(effect, state);
      consumeCallerStackArgEvidence(state);
      if (effect.NoReturn) {
        markNoReturnExit(state);
      }
      return;
    }
    applyUnknownExternalCallEffect(state);
    consumeCallerStackArgEvidence(state);
    if (callee != nullptr && callee->isDeclaration() &&
        callee->hasFnAttribute(llvm::Attribute::NoReturn)) {
      markNoReturnExit(state);
    }
  }

void Analyzer::consumeCallerStackArgEvidence(State &state) const {
    // A caller stack slot is argument evidence only for the next real call.
    // Keep StackSlots for saved-register tracking, but discard this separate
    // evidence so a reused outgoing area cannot widen a later call signature.
    state.StackSlotOrigins.clear();
    state.StackSlotStores.clear();
  }

void Analyzer::markNoReturnExit(State &state) const {
    state.Reachable = false;
    state.EndsInNoReturn = true;
  }

void Analyzer::applyFunctionEffect(const FunctionEffect &effect, State &state) {
    for (const auto &[global, unit] : Units) {
      if (isIgnored(unit, Options)) {
        continue;
      }
      // callee-saved（ABI unaffected）寄存器由 ABI 保证 callee 原样保留：callee
      // summary 里的 MayBeDefined 只说明它内部“存了又读回来”证不出相等，不能
      // 当成调用后的新值。否则调用方会为一次普通调用凭空造出 RBP/RBX 的
      // unknown（memcached FUN_16bb0 调 FUN_15820 就是这种）。对外部调用，
      // applyAbiCallClobbers 已经做同样的跳过。
      if (Abi.Unaffected.count(unit.Name) != 0) {
        continue;
      }
      Cell pre = cellIn(state, global);
      Cell callee = cellIn(effect, global);
      Cell post;
      // 三个事实都按 bit 组合：callee 只改写的位影响调用者对应位，未写
      // 位保持调用者状态。
      post.MayUseEntry = pre.MayUseEntry | (callee.MayUseEntry & pre.MayBeEntry);
      post.MayBeEntry = callee.MayBeEntry & pre.MayBeEntry;
      post.MayBeDefined =
          (callee.MayBeEntry & pre.MayBeDefined) | callee.MayBeDefined;
      state.Cells[global] = post;
      bool calleeWroteAll = callee.MayBeEntry.isZero() && !callee.MayBeDefined.isZero();
      bool calleeWroteSome =
          !callee.MayBeEntry.isZero() && !callee.MayBeDefined.isZero();
      if (calleeWroteAll) {
        setFullRegisterOrigin(state, global, RegisterOriginKind::CallClobber);
        state.EntryCopies.erase(global);
        state.ConsumedLocals.erase(global);
      } else if (calleeWroteSome) {
        setFullRegisterOrigin(state, global, RegisterOriginKind::Mixed);
        state.EntryCopies.erase(global);
        state.ConsumedLocals.erase(global);
      }
    }
  }

void Analyzer::applyCallInputs(State &state,
                       const std::vector<NativeRegisterCallInputSlot> &inputs) {
    for (const NativeRegisterCallInputSlot &input : inputs) {
      if (input.Kind != NativeRegisterCallInputSlotKind::Register) {
        continue;
      }
      auto unitIt = UnitsByName.find(input.UnitName);
      if (unitIt == UnitsByName.end()) {
        continue;
      }
      const RegisterUnit &unit = Units.at(unitIt->second);
      if (!isIgnored(unit, Options)) {
        // 只把 slot 覆盖的位当作"入口值被读过"：调用点传参只准备了自己
        // 的位，其余位是调用者自己的状态，不归 callee 读。
        readRegister(state, unit.Global,
                     registerRangeMask(unit.Global, input.OffsetBits,
                                       input.SizeBits));
      }
    }
  }

void Analyzer::applyAbiInputs(State &state) {
    for (const auto &[global, unit] : Units) {
      if (isIgnored(unit, Options)) {
        continue;
      }
      if (Abi.Inputs.count(unit.Name) != 0) {
        readRegister(state, global, fullRegisterMask(global));
      }
    }
  }

void Analyzer::applyAbiCallClobbers(State &state) {
    for (const auto &[global, unit] : Units) {
      if (isIgnored(unit, Options) || Abi.Unaffected.count(unit.Name) != 0 ||
          isSegmentBaseUnit(unit.Name)) {
        continue;
      }
      llvm::APInt clobberMask = fullMask(unit);
      if (clobberMask.getBitWidth() == 0 || clobberMask.isZero()) {
        continue;
      }
      writeRegister(state, global, clobberMask);
      setRegisterOrigin(state, global, clobberMask,
                        RegisterOriginKind::CallClobber);
      state.EntryCopies.erase(global);
    }
  }

void Analyzer::applyExternalCallEffect(State &state,
                               const NativeExternalCallShape &shape) {
    applyCallInputs(state, shape.Inputs);
    applyAbiCallClobbers(state);
  }

void Analyzer::applyUnknownExternalCallEffect(State &state) {
    if (Options.UnknownExternalInputPolicy ==
        NativeRegisterUnknownExternalInputPolicy::AbiInputs) {
      applyAbiInputs(state);
    }
    applyAbiCallClobbers(state);
  }

void Analyzer::runTopDownLiveness() {
    // carrier-first：callee 所有可能写出（MayBeDefined）的位段先全部要返回槽。
    // 合成读是 builder 运行时才知道的，这里用 MayBeDefined 做一个保守上界；
    // 入口侧由下面的 callee→caller 规则按 ReturnEntryMask 自动补形参/调用点。
    if (Options.InitializeAllWrittenLive) {
      for (llvm::Function *function : Functions) {
        if (function->isDeclaration() || function->hasExternalLinkage()) {
          continue;
        }
        auto effectIt = Effects.find(function);
        if (effectIt == Effects.end() || effectIt->second.NoReturn) {
          continue;
        }
        for (auto &[global, cell] : effectIt->second.Registers) {
          if (cell.MayBeDefined.isZero() ||
              Options.IgnoredRegisters.count(global->getName().str()) != 0) {
            continue;
          }
          // 向量寄存器不参与 carrier-first：512/128 位整块转发会让每个调用点
          // 都带巨大的向量返回槽，实测 hexx64 sound 模式 unknown 86,940、
          // 寄存器读 142,221（2026-11-28）。scalar 载体（GPR + 标志位）已经
          // 覆盖 Sound 模式要保证的“值来源不丢”，向量继续走按活跃性建槽。
          auto unitIt = Units.find(global);
          if (unitIt != Units.end() &&
              registerBitWidth(unitIt->second) > 64) {
            continue;
          }
          addLive(Liveness[function].LiveOut, global, cell.MayBeDefined);
        }
      }
    }
    // 活跃性是双向的，所以这里是一个普通的单调 worklist 定点，而不是"自顶向下扫描"：
    //   caller -> callee：调用点用到的位进 callee 的 LiveOut（callee 要返回它）；
    //   callee -> caller：调用点规则读 callee 的 LiveOut（透传Demand = LiveOut ∩
    //                     MayBeEntry ∩ MayBeDefined ∩ 调用点的 live），所以 callee 的
    //                     LiveOut 变了要重算它的所有 caller。
    // 两个方向都只置位（mergeLive / addLive 只 OR），有限格 → 一定收敛；递归、
    // 互递归也一样，每轮只会多置几位。用 inQueue 去重，避免同一函数被反复入队。
    std::set<llvm::Function *> inQueue;
    std::deque<llvm::Function *> worklist;
    auto enqueue = [&](llvm::Function *function) {
      if (function != nullptr && inQueue.insert(function).second) {
        worklist.push_back(function);
      }
    };
    for (llvm::Function *function : Functions) {
      if (Callers[function].empty()) {
        initializeAbiReturnLive(Liveness[function]);
      }
      // 每个函数至少要分析一次：LiveIn 是 caller 侧活跃性的输入。
      enqueue(function);
    }

    while (!worklist.empty()) {
      llvm::Function *function = worklist.front();
      worklist.pop_front();
      inQueue.erase(function);
      std::map<llvm::Function *, RegisterLiveSet> additions =
          analyzeCallerLiveness(*function);
      for (auto &[callee, live] : additions) {
        if (mergeLive(Liveness[callee].LiveOut, live)) {
          enqueue(callee);
          // 调用点规则也读 callee 的 LiveOut（取它和 MayBeEntry ∩ MayBeDefined 的
          // 交集当透传活跃性），所以 callee 的 LiveOut 变了，它的所有 caller 也要
          // 重算：这正是 callee → caller 那条反向Demand 边。
          auto callersIt = Callers.find(callee);
          if (callersIt != Callers.end()) {
            for (llvm::Function *caller : callersIt->second) {
              enqueue(caller);
            }
          }
        }
      }
    }
  }

void Analyzer::initializeAbiReturnLive(FunctionLiveness &liveness) const {
    auto initializeReturnLive = [&](const std::string &name) {
      auto it = UnitsByName.find(name);
      if (it == UnitsByName.end()) {
        return;
      }
      const RegisterUnit &unit = Units.at(it->second);
      addLive(liveness.LiveOut, it->second,
                namedMaskOrFull(Abi.OutputMasks, unit));
    };
    if (!Abi.IntegerOutputOrder.empty()) {
      initializeReturnLive(Abi.IntegerOutputOrder.front());
    }
    // ST0（SysV long double 返回）不初始化根函数：与 RAX 不同，根入口点
    // 几乎不会真的用 ST0 返回，初始化会让 ST0 活跃性沿调用图反向级联，给
    // 一堆只在返回路径上被调用点 clobber 的函数误加 x86_fp80 返回槽。
    // ST0 的 LiveOut 只来自真正读 @ST0 的调用点（调用方把 long double
    // 返回值接走），见 collectSummaryAbiFacts 的 ST0 输出槽补充。
  }

llvm::APInt
  Analyzer::demandedBitsFor(llvm::Value *value,
              const std::map<llvm::Value *, llvm::APInt> &demandedBits) const {
    unsigned width = valueBitWidth(value);
    if (width == 0) {
      return llvm::APInt();
    }
    auto it = demandedBits.find(value);
    if (it == demandedBits.end()) {
      return llvm::APInt::getAllOnes(width);
    }
    return it->second.zextOrTrunc(width);
  }

std::map<llvm::Function *, RegisterLiveSet>
  Analyzer::analyzeCallerLiveness(llvm::Function &function) {
    // 两种模式：
    // - UseDemandedBitsLayer = true：两层定点（Arch2 §10.1），产出的是"每条例读
    //   的Demand位宽"（宽度计划），供 NarrowPartialAccesses 生成到 IR；值层与
    //   寄存器层交替到不动点，观察位是上界、单调收窄。
    // - UseDemandedBitsLayer = false：纯寄存器层一遍。读按 IR 声明宽度记账，
    //   产出最终 facts；此时不需要值层的"读需要多少位"的初始观察值。
    std::map<llvm::BasicBlock *, RegisterLiveSet> in;
    std::map<llvm::BasicBlock *, RegisterLiveSet> out;
    std::map<llvm::Function *, RegisterLiveSet> additions;
    std::map<llvm::Instruction *, llvm::APInt> observedWrites;
    std::map<llvm::Value *, llvm::APInt> demandedBits;

    // 一般 2 轮就稳定（第二轮收窄，第三轮确认）；上限只防退化输入。纯寄存器层
    // （UseDemandedBitsLayer == false）没有两层交替，一遍就够。
    const unsigned MaxRounds = UseDemandedBitsLayer ? 8 : 1;
    for (unsigned round = 0;; ++round) {
      if (UseDemandedBitsLayer) {
        demandedBits = computeDemandedBits(
            function, Units, round == 0 ? nullptr : &observedWrites);
      }
      // 诊断（NOTDEC_TRACE_LIVENESS=<寄存器名>）：按轮打印读的位Demand 和写的观察位，
      // 用来判断两层定点是否还在收窄、卡在哪一轮。
      llvm::GlobalVariable *tracedGlobal = nullptr;
      if (UseDemandedBitsLayer) {
        if (const char *traced = ::getenv("NOTDEC_TRACE_LIVENESS")) {
          auto unitIt = UnitsByName.find(traced);
          if (unitIt != UnitsByName.end()) {
            tracedGlobal = unitIt->second;
          }
        }
      }
      if (tracedGlobal != nullptr) {
        llvm::errs() << "DEMANDROUND fn=" << function.getName()
                     << " round=" << round << "\n";
        for (llvm::BasicBlock &block : function) {
          for (llvm::Instruction &inst : block) {
            auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
            if (call == nullptr) {
              continue;
            }
            std::optional<NativeRegisterPartialReadInfo> read =
                parseNativeRegisterPartialRead(*call);
            if (read && read->Global == tracedGlobal) {
              llvm::errs() << "  READ bb=" << block.getName()
                           << " off=" << read->BitOffset
                           << " width=" << read->ReadWidth << " demanded="
                           << maskToHex(demandedBitsFor(call, demandedBits)) << "\n";
            }
          }
        }
      }
      in.clear();
      out.clear();
      additions.clear();

      std::map<llvm::Instruction *, llvm::APInt> nextObservations;
      bool changed = true;
      while (changed) {
        changed = false;
        // 只在"这一遍没有改动任何块"时采用它的观察结果：那一遍的 live 就是
        // 稳定解，否则观察位可能是中途状态的欠近似。
        nextObservations.clear();
        for (llvm::BasicBlock &block : llvm::reverse(function)) {
          RegisterLiveSet liveOut;
          for (llvm::BasicBlock *succ : llvm::successors(&block)) {
            mergeLive(liveOut, in[succ]);
          }
          if (llvm::isa<llvm::ReturnInst>(block.getTerminator())) {
            mergeLive(liveOut, Liveness[&function].LiveOut);
          }
          RegisterLiveSet live =
              liveBeforeBlock(block, liveOut, additions,
                              UseDemandedBitsLayer ? &demandedBits : nullptr,
                              &nextObservations);
          if (out[&block] != liveOut) {
            out[&block] = std::move(liveOut);
            changed = true;
          }
          if (in[&block] != live) {
            in[&block] = std::move(live);
            changed = true;
          }
        }
      }

      if (tracedGlobal != nullptr && round != 0) {
        for (llvm::BasicBlock &block : function) {
          llvm::APInt inMask = liveBits(in[&block], tracedGlobal);
          llvm::APInt outMask = liveBits(out[&block], tracedGlobal);
          if (maskNonZero(inMask) || maskNonZero(outMask)) {
            llvm::errs() << "  LIVEMASK bb=" << block.getName()
                         << " in=" << maskToHex(inMask)
                         << " out=" << maskToHex(outMask) << "\n";
          }
        }
      }
      if (nextObservations == observedWrites) {
        break;
      }
      if (tracedGlobal != nullptr) {
        for (const auto &[inst, mask] : nextObservations) {
          llvm::GlobalVariable *global = nullptr;
          if (auto *call = llvm::dyn_cast<llvm::CallBase>(inst)) {
            if (std::optional<NativeRegisterPartialWriteInfo> write =
                    parseNativeRegisterPartialWrite(*call)) {
              global = write->Global;
            }
          } else if (auto *store = llvm::dyn_cast<llvm::StoreInst>(inst)) {
            global = llvm::dyn_cast<llvm::GlobalVariable>(
                store->getPointerOperand()->stripPointerCasts());
          }
          if (global == tracedGlobal) {
            llvm::errs() << "  WRITE bb=" << inst->getParent()->getName()
                         << " observed=" << maskToHex(mask) << "\n";
          }
        }
        llvm::errs() << "  ENTRY round=" << round << " liveness="
                     << maskToHex(liveBits(in[&function.getEntryBlock()],
                                            tracedGlobal))
                     << "\n";
      }
      observedWrites = std::move(nextObservations);
      if (round + 1 >= MaxRounds) {
        // 上限兜底：最后一轮用的是上一轮的观察位，结论仍是上界。
        break;
      }
    }
    // 寄存器写观察统计（诊断）：最后一轮的观察位为 0 = 写了没人读。
    // 按函数指令顺序收集，保证 DCE 的输入顺序确定。
    uint64_t deadWrites = 0;
    uint64_t liveWrites = 0;
    DeadWritesByRegister[&function].clear();
    DeadRegisterWrites[&function].clear();
    for (llvm::BasicBlock &block : function) {
      for (llvm::Instruction &candidate : block) {
        auto it = observedWrites.find(&candidate);
        if (it == observedWrites.end()) {
          continue;
        }
        llvm::GlobalVariable *global = nullptr;
        if (auto *call = llvm::dyn_cast<llvm::CallBase>(&candidate)) {
          if (std::optional<NativeRegisterPartialWriteInfo> write =
                  parseNativeRegisterPartialWrite(*call)) {
            global = write->Global;
          }
        } else if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&candidate)) {
          global = llvm::dyn_cast<llvm::GlobalVariable>(
              store->getPointerOperand()->stripPointerCasts());
        }
        if (global == nullptr) {
          continue;
        }
        auto unitIt = Units.find(global);
        if (unitIt == Units.end() || isIgnored(unitIt->second, Options)) {
          continue;
        }
        const bool dead = it->second.getBitWidth() == 0 || it->second.isZero();
        ++(dead ? deadWrites : liveWrites);
        if (dead) {
          ++DeadWritesByRegister[&function][unitIt->second.Name];
          DeadRegisterWrites[&function].insert(&candidate);
        }
      }
    }
    WriteObservationStats[&function] = {deadWrites, liveWrites};

    // 宽度窄化计划：值层两层定点收敛后，记录"这次读实际只要 N 位 / 这个寄存器
    // 写只有 N 位被观察"。run() 在 liveness 之后把它生成到 IR，然后重跑前向分析，
    // 最后一遍 liveness 只走寄存器层（宽度已经是 IR 的事实）。
    if (UseDemandedBitsLayer && Options.NarrowPartialAccesses) {
      PartialWidthPlan plan;
      auto roundedWidth = [](unsigned needed) -> unsigned {
        if (needed == 0) {
          return 0;
        }
        if (needed <= 8) {
          return 8;
        }
        if (needed <= 16) {
          return 16;
        }
        if (needed <= 32) {
          return 32;
        }
        return 64;
      };
      auto usableUnit = [&](llvm::GlobalVariable *global) -> const RegisterUnit * {
        auto unitIt = Units.find(global);
        if (unitIt == Units.end() || isIgnored(unitIt->second, Options)) {
          return nullptr;
        }
        const RegisterUnit &unit = unitIt->second;
        // ABI 边界规则（plan §8.5）：DF 在边界上是常量 0，不走窄化。
        if (isAbiBoundaryZeroRegister(unit.Name)) {
          return nullptr;
        }
        // x87 栈是窗口模型（128 位窗口 + 空槽 poison），窄化会破坏窗口语义。
        // 名字形如 ST0..ST7（见 isX87StackRegisterName）。
        llvm::StringRef name = unit.Name;
        if (name.size() == 3 && name.starts_with("ST") && name[2] >= '0' &&
            name[2] <= '7') {
          return nullptr;
        }
        // 只窄化 64 位以内的寄存器（GPR / flag）：ZMM 等宽寄存器有专门的
        // 128 位槽/ABI 规则，读窄化收益小、风险大。
        if (registerBitWidth(unit) > 64) {
          return nullptr;
        }
        return &unit;
      };
      for (llvm::BasicBlock &block : function) {
        for (llvm::Instruction &inst : block) {
          if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
            std::optional<NativeRegisterPartialReadInfo> read =
                parseNativeRegisterPartialRead(*call);
            if (read) {
              if (usableUnit(read->Global) == nullptr) {
                continue;
              }
              llvm::APInt bits = demandedBitsFor(call, demandedBits);
              unsigned needed =
                  bits.getBitWidth() == 0 ? 0 : bits.getActiveBits();
              unsigned target = roundedWidth(needed);
              if (target == 0 || target >= read->ReadWidth) {
                continue;
              }
              plan.Reads.emplace(
                  call, PartialWidthPlan::ReadEntry{read->ReadWidth, target});
              continue;
            }
            std::optional<NativeRegisterPartialWriteInfo> write =
                parseNativeRegisterPartialWrite(*call);
            if (!write) {
              continue;
            }
            if (usableUnit(write->Global) == nullptr) {
              continue;
            }
            auto observedIt = observedWrites.find(&inst);
            if (observedIt == observedWrites.end() ||
                observedIt->second.getBitWidth() == 0) {
              continue;
            }
            llvm::APInt observedInValue =
                write->BitOffset == 0
                    ? observedIt->second.zextOrTrunc(write->WriteWidth)
                    : observedIt->second.lshr(write->BitOffset)
                          .zextOrTrunc(write->WriteWidth);
            // LiveOut 要的位不能被写窄化清零：返回槽/callee-saved 透传是
            // "函数外"的读者，函数内 liveness 看不到（plan §8.1）。
            llvm::APInt liveOutMask =
                liveBits(Liveness[&function].LiveOut, write->Global);
            llvm::APInt exitInValue;
            if (liveOutMask.getBitWidth() != 0) {
              exitInValue =
                  write->BitOffset == 0
                      ? liveOutMask.zextOrTrunc(write->WriteWidth)
                      : liveOutMask.lshr(write->BitOffset)
                            .zextOrTrunc(write->WriteWidth);
            }
            unsigned target = roundedWidth(std::max(
                observedInValue.getActiveBits(),
                exitInValue.getBitWidth() == 0 ? 0u
                                               : exitInValue.getActiveBits()));
            if (target == 0 || target >= write->WriteWidth) {
              continue;
            }
            plan.Writes.emplace(
                &inst, PartialWidthPlan::WriteEntry{write->WriteWidth, target});
            continue;
          }
          if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
            RegisterAccess access = registerLoad(*load, Units);
            if (access.Unit == nullptr ||
                usableUnit(access.Unit->Global) == nullptr) {
              continue;
            }
            // 整寄存器 load 只观察低 N 位：同样把宽度下沉成 partial_read。
            if (!load->getType()->isIntegerTy() || load->isVolatile() ||
                load->isAtomic()) {
              continue;
            }
            unsigned declared = load->getType()->getIntegerBitWidth();
            if (declared != registerBitWidth(*access.Unit)) {
              continue;
            }
            unsigned target =
                roundedWidth(demandedBitsFor(load, demandedBits).getActiveBits());
            if (target == 0 || target >= declared) {
              continue;
            }
            plan.Loads.emplace(load, PartialWidthPlan::ReadEntry{declared, target});
            continue;
          }
          auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
          if (store == nullptr) {
            continue;
          }
          RegisterAccess access = registerStore(*store, Units);
          if (access.Unit == nullptr ||
              usableUnit(access.Unit->Global) == nullptr) {
            continue;
          }
          // 只处理整寄存器 store：值宽必须等于寄存器宽度，窄化只是把写入值里
          // 没人观察的高位截掉，定义范围不变。
          unsigned declared = valueBitWidth(store->getValueOperand());
          if (declared == 0 || declared != registerBitWidth(*access.Unit)) {
            continue;
          }
          auto observedIt = observedWrites.find(&inst);
          if (observedIt == observedWrites.end() ||
              observedIt->second.getBitWidth() == 0) {
            continue;
          }
          // 整寄存器 store：LiveOut 的位同样不能被清零。
          llvm::APInt liveOutMask = liveBits(
              Liveness[&function].LiveOut, access.Unit->Global);
          unsigned requiredBits =
              liveOutMask.getBitWidth() == 0 ? 0u : liveOutMask.getActiveBits();
          unsigned target = roundedWidth(
              std::max(observedIt->second.getActiveBits(), requiredBits));
          if (target == 0 || target >= declared) {
            continue;
          }
          plan.Writes.emplace(
              &inst, PartialWidthPlan::WriteEntry{declared, target});
        }
      }
      WidthPlans[&function] = std::move(plan);
    }

    Liveness[&function].LiveIn = in[&function.getEntryBlock()];
    return additions;
  }


// 语义核对用：打印每条窄化决策（函数、寄存器、位段、改前/改后宽度、消费者）。
// NOTDEC_TRACE_NARROW_SITES=<substring> 只打印函数名匹配的站点。
void traceNarrowSite(llvm::StringRef functionName, llvm::StringRef kind,
                     llvm::StringRef unitName, uint64_t bitOffset,
                     unsigned declared, unsigned target,
                     llvm::Value *site) {
  const char *filter = ::getenv("NOTDEC_TRACE_NARROW_SITES");
  if (filter == nullptr) {
    return;
  }
  if (functionName.find(filter) == llvm::StringRef::npos) {
    return;
  }
  llvm::errs() << "NARROWSITE fn=" << functionName << " kind=" << kind
               << " reg=" << unitName << " off=" << bitOffset
               << " before=" << declared << " after=" << target;
  if (auto *inst = llvm::dyn_cast_or_null<llvm::Instruction>(site)) {
    llvm::errs() << " site=\"";
    inst->print(llvm::errs());
    llvm::errs() << '"';
    if (!inst->getType()->isVoidTy()) {
      llvm::errs() << " users=";
      unsigned count = 0;
      for (llvm::User *user : inst->users()) {
        if (count++ >= 4) {
          llvm::errs() << " | ...";
          break;
        }
        llvm::errs() << " | ";
        if (auto *userInst = llvm::dyn_cast<llvm::Instruction>(user)) {
          userInst->print(llvm::errs());
        } else {
          user->print(llvm::errs());
        }
      }
    }
  }
  llvm::errs() << '\n';
}

uint64_t Analyzer::applyPartialWidthNarrowing() {
  uint64_t changed = 0;
  uint64_t readChanges = 0;
  uint64_t loadChanges = 0;
  uint64_t writeChanges = 0;
  for (auto &[function, plan] : WidthPlans) {
    (void)function;
    for (auto &[call, entry] : plan.Reads) {
      if (call->getParent() == nullptr) {
        continue;
      }
      std::optional<NativeRegisterPartialReadInfo> read =
          parseNativeRegisterPartialRead(*call);
      if (!read || read->ReadWidth != entry.Declared) {
        continue;
      }
      llvm::Module *module = call->getModule();
      llvm::Type *narrowType =
          llvm::IntegerType::get(call->getContext(), entry.Target);
      llvm::Function *narrowRead = getOrInsertNativeRegisterPartialRead(
          *module, read->Global->getType(), narrowType, read->FullWidth,
          entry.Target);
      llvm::IRBuilder<> builder(call);
      llvm::Value *offset = builder.getInt64(read->BitOffset);
      traceNarrowSite(call->getFunction()->getName(), "read",
                      read->Global->getName(), read->BitOffset,
                      read->ReadWidth, entry.Target, call);
      llvm::CallInst *narrow =
          builder.CreateCall(narrowRead, {read->Global, offset});
      if (llvm::MDNode *metadata = call->getMetadata("notdec.register.access")) {
        narrow->setMetadata("notdec.register.access", metadata);
      }
      llvm::Value *extended = builder.CreateZExt(narrow, call->getType());
      std::string name = call->getName().str();
      call->replaceAllUsesWith(extended);
      call->eraseFromParent();
      if (!name.empty()) {
        extended->setName(name);
      }
      ++changed;
      ++readChanges;
    }
    for (auto &[load, entry] : plan.Loads) {
      if (load->getParent() == nullptr) {
        continue;
      }
      llvm::GlobalVariable *global = llvm::dyn_cast<llvm::GlobalVariable>(
          load->getPointerOperand()->stripPointerCasts());
      if (global == nullptr || !load->getType()->isIntegerTy() ||
          load->getType()->getIntegerBitWidth() != entry.Declared) {
        continue;
      }
      llvm::Function *narrowRead = getOrInsertNativeRegisterPartialRead(
          *load->getModule(), global->getType(),
          llvm::IntegerType::get(load->getContext(), entry.Target),
          entry.Declared, entry.Target);
      llvm::IRBuilder<> builder(load);
      traceNarrowSite(load->getFunction()->getName(), "load",
                      global->getName(), 0, entry.Declared, entry.Target,
                      load);
      llvm::CallInst *narrow =
          builder.CreateCall(narrowRead, {global, builder.getInt64(0)});
      if (llvm::MDNode *metadata = load->getMetadata("notdec.register.access")) {
        narrow->setMetadata("notdec.register.access", metadata);
      }
      llvm::Value *extended = builder.CreateZExt(narrow, load->getType());
      std::string name = load->getName().str();
      load->replaceAllUsesWith(extended);
      load->eraseFromParent();
      if (!name.empty()) {
        extended->setName(name);
      }
      ++changed;
      ++loadChanges;
    }
    if (!Options.NarrowPartialWriteValues) {
      continue;
    }
    for (auto &[inst, entry] : plan.Writes) {
      if (inst->getParent() == nullptr) {
        continue;
      }
      llvm::Value *value = nullptr;
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(inst)) {
        std::optional<NativeRegisterPartialWriteInfo> write =
            parseNativeRegisterPartialWrite(*call);
        if (!write) {
          continue;
        }
        value = write->Value;
      } else if (auto *store = llvm::dyn_cast<llvm::StoreInst>(inst)) {
        value = store->getValueOperand();
      }
      if (value == nullptr || !value->getType()->isIntegerTy()) {
        continue;
      }
      unsigned width = value->getType()->getIntegerBitWidth();
      unsigned target = std::min(entry.Target, width);
      if (target == 0 || target >= width) {
        continue;
      }
      llvm::IRBuilder<> builder(inst);
      if (auto *writeCall = llvm::dyn_cast<llvm::CallBase>(inst)) {
        if (std::optional<NativeRegisterPartialWriteInfo> write =
                parseNativeRegisterPartialWrite(*writeCall)) {
          traceNarrowSite(
              inst->getFunction()->getName(), "write",
              write->Global == nullptr ? "?" : write->Global->getName(),
              write->BitOffset, write->WriteWidth, target, inst);
        }
      } else if (auto *storeInst = llvm::dyn_cast<llvm::StoreInst>(inst)) {
        auto *storeGlobal = llvm::dyn_cast<llvm::GlobalVariable>(
            storeInst->getPointerOperand()->stripPointerCasts());
        traceNarrowSite(inst->getFunction()->getName(), "store",
                        storeGlobal == nullptr ? "?" : storeGlobal->getName(),
                        0, width, target, inst);
      }
      llvm::Type *targetType =
          llvm::IntegerType::get(inst->getContext(), target);
      llvm::Value *truncated = builder.CreateTrunc(value, targetType);
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(inst)) {
        std::optional<NativeRegisterPartialWriteInfo> write =
            parseNativeRegisterPartialWrite(*call);
        if (write && Options.NarrowDeclaredWriteWidth && write->Global != nullptr) {
          // B 模式：真改声明宽度。未写位保留旧值，所以只有在"这些位没人读"
          // （observed ∩ exit 已保证）时才允许。
          llvm::Function *narrowWrite =
              getOrInsertNativeRegisterPartialWrite(
                  *call->getModule(), write->Global->getType(), targetType,
                  write->FullWidth, target);
          llvm::CallInst *rewritten = builder.CreateCall(
              narrowWrite, {write->Global, truncated,
                            builder.getInt64(write->BitOffset)});
          if (llvm::MDNode *metadata =
                  call->getMetadata("notdec.register.access")) {
            rewritten->setMetadata("notdec.register.access", metadata);
          }
          call->eraseFromParent();
          ++changed;
          ++writeChanges;
          continue;
        }
        llvm::Value *extended = builder.CreateZExt(truncated, value->getType());
        call->setArgOperand(1, extended);
      } else if (auto *store = llvm::dyn_cast<llvm::StoreInst>(inst)) {
        llvm::Value *extended = builder.CreateZExt(truncated, value->getType());
        store->setOperand(0, extended);
      } else {
        continue;
      }
      ++changed;
      ++writeChanges;
    }
  }
  if (::getenv("NOTDEC_NARROW_BREAKDOWN") != nullptr) {
    llvm::errs() << "NARROWBREAKDOWN reads=" << readChanges
                 << " loads=" << loadChanges << " writes=" << writeChanges
                 << '\n';
  }
  WidthPlans.clear();
  return changed;
}

} // namespace notdec::bin2llvm
