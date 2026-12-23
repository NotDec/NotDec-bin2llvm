#include "RegisterSummaryInternal.h"

namespace notdec::bin2llvm {

std::optional<ValueOrigin> Analyzer::entryValueOrigin(llvm::Value *value,
                                              const State &state) const {
    // 没有任何入口值来源记录时，下面的查询与 Add/Sub 递归都只能得到
    // nullopt，直接早退（在 stripPointerCasts 之前）。
    if (state.valueOriginsEmpty()) {
      return std::nullopt;
    }
    // LLVM 保证非指针类型上 stripPointerCasts() 恒等返回 this；显式按类型
    // 跳过可省掉非指针值上不必要的调用/分支开销。
    auto normalize = [](llvm::Value *candidate) -> llvm::Value * {
      return candidate->getType()->isPointerTy()
                 ? candidate->stripPointerCasts()
                 : candidate;
    };
    value = normalize(value);

    // 缓存只绑定到当前 State 地址与 ValueOrigins 版本号。ValueOrigins 的
    // 任何修改都会分配新的单调递增版本号，因此这里既不会陈旧也不会 ABA。
    if (EntryOriginMemoState != &state ||
        EntryOriginMemoVersion != state.valueOriginsVersion()) {
      EntryOriginMemo.clear();
      EntryOriginMemoState = &state;
      EntryOriginMemoVersion = state.valueOriginsVersion();
    }
    if (auto it = EntryOriginMemo.find(value);
        it != EntryOriginMemo.end()) {
      return it->second;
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

    // 迭代 DFS + memo 替代递归：与原递归完全相同的求值顺序与短路规则，
    // 但共享 DAG 节点只求一次，且不会因深层 Add/Sub 链耗尽调用栈。
    struct Frame {
      llvm::Value *Key = nullptr;
      llvm::BinaryOperator *Binary = nullptr;
      // 1 = 等待/处理 operand0；2 = 等待/处理 operand1（仅 Add）。
      unsigned Stage = 1;
    };
    llvm::SmallVector<Frame, 16> stack;
    llvm::SmallPtrSet<const llvm::Value *, 8> visiting;
    std::optional<ValueOrigin> pending;
    bool hasPending = false;
    llvm::Value *nextRaw = value;
    while (true) {
      if (!hasPending) {
        llvm::Value *key = normalize(nextRaw);
        if (auto it = EntryOriginMemo.find(key);
            it != EntryOriginMemo.end()) {
          pending = it->second;
          hasPending = true;
        } else if (const ValueOrigin *direct = state.valueOriginFor(key)) {
          pending = *direct;
          EntryOriginMemo[key] = pending;
          hasPending = true;
        } else {
          auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(key);
          if (binary == nullptr ||
              (binary->getOpcode() != llvm::Instruction::Add &&
               binary->getOpcode() != llvm::Instruction::Sub)) {
            pending = std::nullopt;
            EntryOriginMemo[key] = pending;
            hasPending = true;
          } else if (!visiting.insert(key).second) {
            // 合法 SSA 的 Add/Sub 依赖无环；仅防御畸形输入死循环。
            pending = std::nullopt;
            hasPending = true;
          } else {
            Frame frame;
            frame.Key = key;
            frame.Binary = binary;
            frame.Stage = 1;
            stack.push_back(frame);
            nextRaw = binary->getOperand(0);
            continue;
          }
        }
      }
      if (stack.empty()) {
        return pending;
      }
      Frame &frame = stack.back();
      if (frame.Stage == 1) {
        if (pending) {
          if (auto offset = parseConstantOffset(
                  frame.Binary->getOperand(1),
                  frame.Binary->getOpcode() == llvm::Instruction::Sub)) {
            ValueOrigin origin = *pending;
            origin.Offset += *offset;
            EntryOriginMemo[frame.Key] = origin;
            visiting.erase(frame.Key);
            stack.pop_back();
            pending = std::move(origin);
            hasPending = true;
            continue;
          }
        }
        if (frame.Binary->getOpcode() == llvm::Instruction::Add) {
          frame.Stage = 2;
          nextRaw = frame.Binary->getOperand(1);
          hasPending = false;
          continue;
        }
        EntryOriginMemo[frame.Key] = std::nullopt;
        visiting.erase(frame.Key);
        stack.pop_back();
        pending = std::nullopt;
        hasPending = true;
        continue;
      }
      std::optional<ValueOrigin> result;
      if (pending) {
        if (auto offset =
                parseConstantOffset(frame.Binary->getOperand(0), false)) {
          ValueOrigin origin = *pending;
          origin.Offset += *offset;
          result = std::move(origin);
        }
      }
      EntryOriginMemo[frame.Key] = result;
      visiting.erase(frame.Key);
      stack.pop_back();
      pending = std::move(result);
      hasPending = true;
    }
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
        // 仍跳过 MayBeDefined/MayBeEntry 更新（ABI 保证原样保留），但
        // MayUseEntry 必须传播：callee 对入口值的向上暴露使用在调用者
        // 处同样成立（只限调用前可能还是入口值的位），否则 Phase 1 不
        // 在调用者记入口读、也不给上层调用点发 call_in，Phase 2 反向
        // 传播时落成 entry.gap_read。
        Cell pre = cellIn(state, global);
        Cell callee = cellIn(effect, global);
        llvm::APInt propagated = callee.MayUseEntry & pre.MayBeEntry;
        if (!propagated.isZero()) {
          Cell &cell = cellFor(state, global);
          cell.MayUseEntry = pre.MayUseEntry | propagated;
        }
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

std::map<llvm::Function *, RegisterLiveSet>
  Analyzer::analyzeCallerLiveness(llvm::Function &function) {
    // 严格只读单遍：活跃性只走寄存器层，读按 IR 声明宽度记账、写按声明范围
    // 擦除；不再跑值层 demanded bits / 宽度计划，也不回写 IR。
    std::map<llvm::BasicBlock *, RegisterLiveSet> in;
    std::map<llvm::BasicBlock *, RegisterLiveSet> out;
    std::map<llvm::Function *, RegisterLiveSet> additions;
    std::map<llvm::Instruction *, llvm::APInt> observedWrites;

    bool changed = true;
    while (changed) {
      changed = false;
      for (llvm::BasicBlock &block : llvm::reverse(function)) {
        RegisterLiveSet liveOut;
        for (llvm::BasicBlock *succ : llvm::successors(&block)) {
          mergeLive(liveOut, in[succ]);
        }
        if (llvm::isa<llvm::ReturnInst>(block.getTerminator())) {
          mergeLive(liveOut, Liveness[&function].LiveOut);
        }
        RegisterLiveSet live =
            liveBeforeBlock(block, liveOut, additions, &observedWrites);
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

    Liveness[&function].LiveIn = in[&function.getEntryBlock()];
    return additions;
  }

} // namespace notdec::bin2llvm
