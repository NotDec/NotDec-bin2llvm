#include "RegisterSummaryInternal.h"

namespace notdec::bin2llvm {

namespace {
// 临时诊断（NOTDEC_TRACE_ZMM0_LIVENESS=1）：打印 ZMM0 活跃性的初始读和
// "沿调用边传给 callee 的 LiveOut"，用来回答"这个 128 位活跃性到底从哪来"。
const char *tracedLivenessRegister() {
  static const char *name = ::getenv("NOTDEC_TRACE_LIVENESS");
  return name;
}

bool traceLivenessFor(const std::string &registerName) {
  const char *traced = tracedLivenessRegister();
  return traced != nullptr && registerName == traced;
}
} // namespace

RegisterLiveSet
  Analyzer::liveBeforeBlock(llvm::BasicBlock &block, RegisterLiveSet live,
                  std::map<llvm::Function *, RegisterLiveSet> &additions,
                  const std::map<llvm::Value *, llvm::APInt> *demandedBits,
                  std::map<llvm::Instruction *, llvm::APInt> *observedWrites) {
    for (llvm::Instruction &inst : llvm::reverse(block)) {
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
        if (std::optional<NativeRegisterPartialReadInfo> partial =
                parseNativeRegisterPartialRead(*call)) {
          // 只喂给"没人读"的帧槽的死读不产生Demand（见 helper 注释）。
          if (!partialReadFeedsOnlyDeadFrameSlots(*call)) {
            // demandedBitsFor 是"读结果"的按位Demand（结果坐标，从 bit 0 起）；寄存器
            // 活跃位要放到 partial->BitOffset 处。少了这个移位，读 DH（offset=8）
            // 会把Demand 记到 DL 上，调用点之后真正被读的位永远进不了 callee 的
            // LiveOut，签名就不给返回槽 → call_effect_mixed unknown。
            // demandedBits == nullptr：纯寄存器层，读按声明宽度整段记账（宽度
            // 已经是窄化 pass 生成过的真实宽度，不再需要值层的"读需要多少位"）。
            llvm::APInt mask =
                demandedBits != nullptr
                    ? demandedBitsFor(call, *demandedBits)
                    : llvm::APInt::getAllOnes(partial->ReadWidth);
            if (partial->BitOffset != 0 && mask.getBitWidth() != 0) {
              mask = mask.zext(mask.getBitWidth() + partial->BitOffset)
                         .shl(partial->BitOffset);
            }
            // DF 在 ABI 边界上按约定就是 0（isAbiBoundaryZeroRegister），
            // 值侧已经由入口/调用点直接给常量，活跃性侧不该再向 callee 要：
            // 否则每个读 DF 的 cmp*/sca*/movs* 循环都会给"上一个调用"记一笔
            // LiveOut，再沿返回槽透传放大（hexx64 上 1450 个函数）。
            if (auto unitIt = Units.find(partial->Global);
                unitIt != Units.end() &&
                isAbiBoundaryZeroRegister(unitIt->second.Name)) {
              continue;
            }
            addLive(live, partial->Global, mask);
            if (tracedLivenessRegister() != nullptr) {
              auto unitIt = Units.find(partial->Global);
              if (unitIt != Units.end() &&
                  traceLivenessFor(unitIt->second.Name)) {
                llvm::errs() << "LIVEREAD reg=" << unitIt->second.Name
                             << " fn=" << block.getParent()->getName()
                             << " bb=" << block.getName()
                             << " off=" << partial->BitOffset
                             << " width=" << partial->ReadWidth
                             << " mask=" << maskToHex(mask) << "\n";
              }
            }
          }
          continue;
        }
        if (std::optional<NativeRegisterPartialWriteInfo> partial =
                parseNativeRegisterPartialWrite(*call)) {
          auto unitIt = Units.find(partial->Global);
          const bool low32 =
              unitIt != Units.end() &&
              isX64Low32GprWrite(*partial, unitIt->second);
          llvm::APInt writeMask =
              low32 ? registerRangeMask(partial->Global, 0, 32)
                    : registerRangeMask(partial->Global, partial->BitOffset,
                                        partial->WriteWidth);
          // 反馈给值层：这次写之后该寄存器还有哪些位会被读（写覆盖的位里
          // 只有这些位需要写入值；低位段写的高位在 x86-64 上被清零，不算）。
          if (observedWrites != nullptr) {
            (*observedWrites)[&inst] =
                liveBits(live, partial->Global) & writeMask;
          }
          if (low32) {
            // 32 位写把高 32 位清零，整个寄存器都有确定值了。
            killLive(live, partial->Global);
          } else {
            // partial write 定义写入位：擦除这些位的 live 集（写覆盖旧
            // 活跃性），未写位保留（读改写需要旧值）。写入值自己的被观察位由
            // value 链上的显式 load 追踪，不能反过来加到 global 上——否则
            // 调用点之后的传参写（如 lua_pushnumber 的 double 参数写 ZMM0）
            // 会把 ZMM0 活跃位误传给更早的 callee，给不返回 double 的函数
            // 误加 ZMM0 返回槽。
            killLive(live, partial->Global, writeMask);
          }
          continue;
        }
        llvm::Function *calleeF = call->getCalledFunction();
        if (!isNotDecRegisterHelperCall(*call) &&
            (calleeF == nullptr || !calleeF->isIntrinsic())) {
          applyCallLiveness(*call, live, additions);
        }
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        RegisterAccess access = registerStore(*store, Units);
        if (access.Unit != nullptr) {
          // 整寄存器写：写完之后该寄存器还被读的位就是这次写要提供的值。
          // ignored 寄存器不产生Demand（读侧也跳过），记 0 即可，避免值层
          // 因为"没有反馈"退回满宽初始观察值。
          if (observedWrites != nullptr) {
            llvm::APInt observed = liveBits(live, access.Unit->Global);
            if (observed.getBitWidth() == 0) {
              observed = llvm::APInt(registerBitWidth(*access.Unit), 0);
            }
            (*observedWrites)[&inst] = std::move(observed);
          }
          if (!isIgnored(*access.Unit, Options)) {
            killLive(live, access.Unit->Global);
          }
        }
        continue;
      }
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        RegisterAccess access = registerLoad(*load, Units);
        if (access.Unit != nullptr && !isIgnored(*access.Unit, Options) &&
            !isAbiBoundaryZeroRegister(access.Unit->Name)) {
          addLive(live, access.Unit->Global,
                    demandedBits != nullptr
                        ? demandedBitsFor(load, *demandedBits)
                        : llvm::APInt::getAllOnes(
                              registerBitWidth(*access.Unit)));
        }
      }
    }
    return live;
  }

void Analyzer::applyCallLiveness(
      llvm::CallBase &call, RegisterLiveSet &live,
      std::map<llvm::Function *, RegisterLiveSet> &additions) {
    llvm::Function *callee = call.getCalledFunction();
    if (callee != nullptr && !callee->isDeclaration() &&
        Effects.count(callee) != 0) {
      const FunctionEffect &effect = Effects[callee];
      if (effect.NoReturn) {
        // 调用点之后没有"之后"：清掉返回后的 live 位。但**不能**直接 return：
        // 调用点本身还是要读 callee 的入口位（实参寄存器），那段Demand必须继续
        // 往下走。否则调用前的实参准备会被当成"没人读"（hexx64/fortune 上
        // FUN_4db0 对 noreturn FUN_27a0 的 RDI 实参就是这种情况）。
        live.clear();
      } else {
        for (const auto &[global, unit] : Units) {
          llvm::APInt mask = liveBits(live, global);
          if (isIgnored(unit, Options) || mask.getBitWidth() == 0 ||
              mask.isZero()) {
            continue;
          }
          Cell calleeCell = cellIn(effect, global);
          // 只把 callee 实际改写（MayBeDefined）的位加进 callee 的LiveOut；
          // 调用后仍可能是入口值（MayBeEntry）的位，live 位保留。
          llvm::APInt nonEntryBits = calleeCell.MayBeDefined & mask;
          if (maskNonZero(nonEntryBits)) {
            addLive(additions[callee], global, nonEntryBits);
            LivenessEdges[unit.Name][call.getFunction()].insert(callee);
            if (traceLivenessFor(unit.Name)) {
              llvm::errs() << "LIVEOUT reg=" << unit.Name << " caller="
                           << call.getParent()->getParent()->getName()
                           << " callee=" << callee->getName()
                           << " bits=" << maskToHex(nonEntryBits)
                           << " live=" << maskToHex(mask) << "\n";
            }
          }
          llvm::APInt killedBits = ~calleeCell.MayBeEntry & mask;
          if (maskNonZero(killedBits)) {
            killLive(live, global, killedBits);
          }
        }
      }
      // callee 在入口需要的位，调用点必须已经有值——但只要求"签名确实会带进来的位"，
      // 也就是镜像 shapeForInternalFunction 的入口形参判据：
      //   MayUseEntryMask                —— callee 真读的入口位；
      //   ReturnEntryMask ∩ live        —— callee 出口透传、而调用点之后还要用的位
      //                                    （不被需要的透传位是 don't-care，调用点用
      //                                    入口读兜底即可，不必为它造接口值）。
      // 不用 LiveInMask：它含 partial write 的写保留位等垃圾位（见
      // shapeForInternalFunction 的注释），拿它传播会把假Demand放大到整条调用链。
      // 已知外部 callee 的 addInputLive 做的是同一件事（那边用静态 shape）。
      // ReturnEntryMask 依赖 callee 的 LiveOut，所以这个函数不再是"只读自己的
      // LiveOut"；LiveOut 变化由 runTopDownLiveness 的 worklist 重新入队 caller。
      auto calleeLivenessIt = Liveness.find(callee);
      for (const auto &[global, unit] : Units) {
        if (isIgnored(unit, Options)) {
          continue;
        }
        Cell calleeCell = cellIn(effect, global);
        // DF 同理：值由 ABI 边界给 0，callee 读入口 DF 不需要调用点准备值，
        // 否则"读 DF 的函数"会把Demand 逆向传给所有调用者（hexx64 上 1384 个函数）。
        if (isAbiBoundaryZeroRegister(unit.Name)) {
          continue;
        }
        llvm::APInt entryNeeds = calleeCell.MayUseEntry;
        // 浮点返回寄存器（XMM/ZMM/ST0）不做入口侧闭合（和
        // shapeForInternalFunction 的取舍一致）：调用点还答不出整条向量。
        bool floatReturnUnit =
            Abi.Outputs.count(unit.Name) != 0 &&
            std::find(Abi.IntegerOutputOrder.begin(),
                      Abi.IntegerOutputOrder.end(),
                      unit.Name) == Abi.IntegerOutputOrder.end();
        llvm::APInt liveMask = liveBits(live, global);
        llvm::APInt liveOutMask =
            calleeLivenessIt == Liveness.end()
                ? llvm::APInt()
                : liveBits(calleeLivenessIt->second.LiveOut, global);
        if (!floatReturnUnit && !isNativeVarArgFunction(*callee) &&
            liveOutMask.getBitWidth() != 0 && liveMask.getBitWidth() != 0 &&
            liveOutMask.getBitWidth() == liveMask.getBitWidth() &&
            calleeCell.MayBeEntry.getBitWidth() == liveOutMask.getBitWidth()) {
          // callee 出口透传（MayBeEntry ∩ MayBeDefined）∩ 调用点之后还需要（live）
          llvm::APInt returnEntry =
              calleeCell.MayBeEntry & calleeCell.MayBeDefined & liveOutMask & liveMask;
          if (maskNonZero(returnEntry)) {
            ReturnEntryLivenessEdges[unit.Name][callee].insert(call.getFunction());
            entryNeeds = entryNeeds.getBitWidth() == 0
                             ? returnEntry
                             : entryNeeds | returnEntry;
          }
        }
        if (maskNonZero(entryNeeds)) {
          addLive(live, global, entryNeeds);
        }
      }
      return;
    }

    for (const auto &[global, unit] : Units) {
      if (isIgnored(unit, Options) || Abi.Unaffected.count(unit.Name) != 0 ||
          isSegmentBaseUnit(unit.Name)) {
        continue;
      }
      llvm::APInt clobberMask = fullMask(unit);
      if (clobberMask.getBitWidth() != 0 && !clobberMask.isZero()) {
        killLive(live, global, clobberMask);
      }
    }

    auto addInputLive = [&](const NativeRegisterCallInputSlot &input) {
      if (input.Kind != NativeRegisterCallInputSlotKind::Register) {
        return;
      }
      auto unitIt = UnitsByName.find(input.UnitName);
      if (unitIt == UnitsByName.end()) {
        return;
      }
      llvm::GlobalVariable *global = unitIt->second;
      const RegisterUnit &unit = Units.at(global);
      if (isIgnored(unit, Options)) {
        return;
      }
      llvm::APInt mask =
          registerRangeMask(global, input.OffsetBits, input.SizeBits);
      addLive(live, global, mask);
    };

    if (const NativeExternalCallShape *shape = externalCallShape(call)) {
      if (shape->NoReturn) {
        live.clear();
      }
      for (const NativeRegisterCallInputSlot &input : shape->Inputs) {
        addInputLive(input);
      }
      return;
    }
    if (callee != nullptr && callee->isDeclaration() &&
        callee->hasFnAttribute(llvm::Attribute::NoReturn)) {
      live.clear();
    }
    if (Options.UnknownExternalInputPolicy !=
        NativeRegisterUnknownExternalInputPolicy::AbiInputs) {
      return;
    }
    for (const std::string &name : Abi.InputOrder) {
      auto unitIt = UnitsByName.find(name);
      if (unitIt == UnitsByName.end()) {
        continue;
      }
      const RegisterUnit &unit = Units.at(unitIt->second);
      if (!isIgnored(unit, Options)) {
        addLive(live, unit.Global, namedMaskOrFull(Abi.InputMasks, unit));
      }
    }
  }

llvm::MDNode *Analyzer::registerNode(llvm::LLVMContext &context,
                             const RegisterUnit &unit) const {
    llvm::Metadata *fields[] = {
        llvm::MDString::get(context, "name=" + unit.Name),
    };
    return llvm::MDNode::get(context, fields);
  }

llvm::MDNode *Analyzer::registerSummaryNode(llvm::LLVMContext &context,
                                    llvm::GlobalVariable *global,
                                    const Cell &cell,
                                    const FunctionLiveness &liveness) const {
    const RegisterUnit &unit = Units.at(global);
    bool liveOut = liveness.LiveOut.count(global) != 0;
    // bool 字段是 mask 的投影（mask 非零），mask 字段给出按位信息。
    std::vector<llvm::Metadata *> fields{
        llvm::MDString::get(context, "name=" + unit.Name),
        llvm::MDString::get(context, std::string("may_use_entry=") +
                                         (maskNonZero(cell.MayUseEntry)
                                              ? "true"
                                              : "false")),
        llvm::MDString::get(context, "may_use_entry_mask=0x" +
                                         maskToHex(cell.MayUseEntry)),
        llvm::MDString::get(context, std::string("may_be_entry=") +
                                         (maskNonZero(cell.MayBeEntry) ? "true"
                                                                     : "false")),
        llvm::MDString::get(context,
                            "may_be_entry_mask=0x" + maskToHex(cell.MayBeEntry)),
        llvm::MDString::get(context,
                            std::string("may_be_defined=") +
                                (maskNonZero(cell.MayBeDefined) ? "true"
                                                               : "false")),
        llvm::MDString::get(context, "may_be_defined_mask=0x" +
                                         maskToHex(cell.MayBeDefined)),
        llvm::MDString::get(context, std::string("live_out=") +
                                         (liveOut ? "true" : "false")),
    };
    llvm::APInt entryMask = liveBits(liveness.LiveIn, global);
    if (entryMask.getBitWidth() != 0 && !entryMask.isZero()) {
      fields.push_back(llvm::MDString::get(context, "live_in_mask=0x" +
                                                        maskToHex(entryMask)));
    }
    llvm::APInt exitMask = liveBits(liveness.LiveOut, global);
    if (exitMask.getBitWidth() != 0 && !exitMask.isZero()) {
      fields.push_back(llvm::MDString::get(context, "live_out_mask=0x" +
                                                        maskToHex(exitMask)));
    }
    // 双向位：返回槽要交回、但有些路径上还是入口值的位。出口靠返回槽，入口必须
    // 靠形参，否则按位 SSA 只能寄存器读 global（Arch2.md 第 13 节）。
    llvm::APInt returnEntryMask =
        intersectBitMasks({exitMask, cell.MayBeEntry, cell.MayBeDefined});
    if (returnEntryMask.getBitWidth() != 0 && !returnEntryMask.isZero()) {
      fields.push_back(llvm::MDString::get(context, "return_entry_mask=0x" +
                                                        maskToHex(returnEntryMask)));
    }
    return llvm::MDNode::get(context, fields);
  }

void Analyzer::attachMetadata() {
    llvm::LLVMContext &context = Module.getContext();
    for (llvm::Function *function : Functions) {
      std::vector<llvm::Metadata *> all;
      std::vector<llvm::Metadata *> reads;
      std::vector<llvm::Metadata *> preserves;
      std::vector<llvm::Metadata *> modifies;
      std::vector<llvm::Metadata *> liveReturns;
      FunctionEffect &effect = Effects[function];
      FunctionLiveness &liveness = Liveness[function];
      for (const RegisterUnit *unitPtr : unitsInNameOrder(Units)) {
        llvm::GlobalVariable *global = unitPtr->Global;
        const RegisterUnit &unit = *unitPtr;
        if (isIgnored(unit, Options)) {
          continue;
        }
        Cell cell = cellIn(effect, global);
        bool liveOut = liveness.LiveOut.count(global) != 0;
        all.push_back(registerSummaryNode(context, global, cell, liveness));
        if (maskNonZero(cell.MayUseEntry)) {
          reads.push_back(registerNode(context, unit));
        }
        if (maskNonZero(cell.MayBeEntry) && cell.MayBeDefined.isZero()) {
          preserves.push_back(registerNode(context, unit));
        }
        if (maskNonZero(cell.MayBeDefined)) {
          modifies.push_back(registerNode(context, unit));
        }
        if (liveOut && maskNonZero(cell.MayBeDefined) &&
            Abi.Outputs.count(unit.Name) != 0) {
          liveReturns.push_back(registerNode(context, unit));
        }
      }
      function->setMetadata("notdec.register.summary",
                            llvm::MDNode::get(context, all));
      function->setMetadata("notdec.register.summary.may_use_entry",
                            llvm::MDNode::get(context, reads));
      function->setMetadata("notdec.register.summary.preserves",
                            llvm::MDNode::get(context, preserves));
      function->setMetadata("notdec.register.summary.modifies",
                            llvm::MDNode::get(context, modifies));
      function->setMetadata("notdec.register.summary.live_returns",
                            llvm::MDNode::get(context, liveReturns));
      if (effect.NoReturn) {
        function->addFnAttr(llvm::Attribute::NoReturn);
        function->setMetadata("notdec.register.summary.noreturn",
                              llvm::MDNode::get(context, {}));
      }
    }
  }


// (functionTouchesRegister removed; liveness origin analysis uses exact per-register backward attribution)

namespace {

// 从"可观察 sink"反向收集所有被需要的 SSA 值。
// 和 computeDemandedBits 的区别：这里去掉两个会放大活跃性的初始观察值——
//   * partial_write 的值（写回寄存器不等于被观察，只有寄存器后续被可观察读才算）
//   * icmp 的操作数（比较结果可能只喂给死掉的 flag store）
// 保留的 sink 都是"函数外可见"的：ret、br/switch 条件、store 到非寄存器内存。
// 内部 callee 的实参由 usedInputs 定点决定；外部调用没有显式实参（参数在寄存器
// 里），用 callsExternal 标记，由 computeUsedInputs 把 ABI 输入寄存器整体算 used。
std::set<llvm::Value *>
observableValuesInFunction(llvm::Function &function,
                           const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
                           bool &callsExternal) {
  std::set<llvm::Value *> needed;
  std::vector<llvm::Value *> worklist;
  auto mark = [&](llvm::Value *value) {
    if (value == nullptr || llvm::isa<llvm::Constant>(value)) {
      return;
    }
    if (needed.insert(value).second) {
      worklist.push_back(value);
    }
  };
  for (llvm::BasicBlock &block : function) {
    for (llvm::Instruction &inst : block) {
      if (auto *ret = llvm::dyn_cast<llvm::ReturnInst>(&inst)) {
        mark(ret->getReturnValue());
        continue;
      }
      if (auto *branch = llvm::dyn_cast<llvm::BranchInst>(&inst)) {
        if (branch->isConditional()) {
          mark(branch->getCondition());
        }
        continue;
      }
      if (auto *sw = llvm::dyn_cast<llvm::SwitchInst>(&inst)) {
        mark(sw->getCondition());
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        if (registerStore(*store, units).Unit == nullptr) {
          mark(store->getValueOperand());
        }
        continue;
      }
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr || isNotDecRegisterHelperCall(*call)) {
        continue;
      }
      llvm::Function *callee = call->getCalledFunction();
      if (callee == nullptr || callee->isDeclaration()) {
        callsExternal = true;
      }
    }
  }
  while (!worklist.empty()) {
    llvm::Value *value = worklist.back();
    worklist.pop_back();
    auto *inst = llvm::dyn_cast<llvm::Instruction>(value);
    if (inst == nullptr) {
      continue;
    }
    for (llvm::Value *operand : inst->operand_values()) {
      mark(operand);
    }
  }
  return needed;
}

std::vector<llvm::Value *>
registerReadsInFunction(llvm::Function &function,
                        llvm::GlobalVariable *global) {
  std::vector<llvm::Value *> reads;
  for (llvm::BasicBlock &block : function) {
    for (llvm::Instruction &inst : block) {
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        if (load->getPointerOperand()->stripPointerCasts() == global) {
          reads.push_back(load);
        }
        continue;
      }
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr) {
        continue;
      }
      if (std::optional<NativeRegisterPartialReadInfo> read =
              parseNativeRegisterPartialRead(*call);
          read && read->Global == global) {
        reads.push_back(call);
      }
    }
  }
  return reads;
}

} // namespace

void Analyzer::computeUsedInputs() {
  std::map<llvm::Function *, std::set<llvm::GlobalVariable *>> localUsed;
  std::map<llvm::Function *, bool> callsExternal;
  std::map<llvm::Function *, std::set<llvm::Function *>> internalCallees;
  const std::set<llvm::Function *> defined(Functions.begin(), Functions.end());

  for (llvm::Function *function : Functions) {
    bool external = false;
    std::set<llvm::Value *> needed =
        observableValuesInFunction(*function, Units, external);
    callsExternal[function] = external;
    for (const auto &[global, unit] : Units) {
      if (isIgnored(unit, Options)) {
        continue;
      }
      for (llvm::Value *read : registerReadsInFunction(*function, global)) {
        if (needed.find(read) != needed.end()) {
          localUsed[function].insert(global);
          break;
        }
      }
    }
    for (llvm::BasicBlock &block : *function) {
      for (llvm::Instruction &inst : block) {
        auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
        if (call == nullptr || isNotDecRegisterHelperCall(*call)) {
          continue;
        }
        llvm::Function *callee = call->getCalledFunction();
        if (callee != nullptr && !callee->isDeclaration() &&
            defined.count(callee) != 0) {
          internalCallees[function].insert(callee);
        }
      }
    }
  }

  std::deque<llvm::Function *> worklist;
  std::set<llvm::Function *> inQueue;
  auto enqueue = [&](llvm::Function *function) {
    if (function != nullptr && inQueue.insert(function).second) {
      worklist.push_back(function);
    }
  };
  for (llvm::Function *function : Functions) {
    // 接口不可改（地址被取，可能被我们看不到的代码调用）：整条保守算 used。
    const bool interfaceFixed = function->hasAddressTaken();
    for (const auto &[global, unit] : Units) {
      if (isIgnored(unit, Options)) {
        continue;
      }
      const bool abiInputAndCallsOut =
          callsExternal[function] != 0 && Abi.Inputs.count(unit.Name) != 0;
      if (localUsed[function].count(global) != 0 || interfaceFixed ||
          abiInputAndCallsOut) {
        UsedInputs[function].insert(unit.Name);
      }
    }
    enqueue(function);
  }

  while (!worklist.empty()) {
    llvm::Function *function = worklist.front();
    worklist.pop_front();
    inQueue.erase(function);
    bool changed = false;
    for (llvm::Function *callee : internalCallees[function]) {
      const auto calleeIt = UsedInputs.find(callee);
      if (calleeIt == UsedInputs.end()) {
        continue;
      }
      for (const std::string &name : calleeIt->second) {
        if (UsedInputs[function].insert(name).second) {
          changed = true;
        }
      }
    }
    if (changed) {
      const auto callersIt = Callers.find(function);
      if (callersIt != Callers.end()) {
        for (llvm::Function *caller : callersIt->second) {
          enqueue(caller);
        }
      }
    }
  }
}

void Analyzer::reportUnobservableInputs() {
  for (const auto &[global, unit] : Units) {
    if (isIgnored(unit, Options)) {
      continue;
    }
    std::vector<std::string> unobservable;
    for (llvm::Function *function : Functions) {
      const auto factIt = Effects.find(function);
      if (factIt == Effects.end()) {
        continue;
      }
      const Cell cell = cellIn(factIt->second, global);
      if (!maskNonZero(cell.MayUseEntry)) {
        continue;
      }
      const auto usedIt = UsedInputs.find(function);
      if (usedIt != UsedInputs.end() &&
          usedIt->second.count(unit.Name) != 0) {
        continue;
      }
      unobservable.push_back(function->getName().str());
    }
    // 调用点：callee 读入口、但读到的值没人观察 ⇒ 调用点不需要为它准备值。
    uint64_t cuttableCallSites = 0;
    for (const auto &[caller, callees] : Calls) {
      (void)caller;
      for (llvm::Function *callee : callees) {
        const auto factIt = Effects.find(callee);
        if (factIt == Effects.end()) {
          continue;
        }
        if (!maskNonZero(cellIn(factIt->second, global).MayUseEntry)) {
          continue;
        }
        const auto usedIt = UsedInputs.find(callee);
        if (usedIt != UsedInputs.end() &&
            usedIt->second.count(unit.Name) != 0) {
          continue;
        }
        ++cuttableCallSites;
      }
    }
    if (unobservable.empty() && cuttableCallSites == 0) {
      continue;
    }
    llvm::errs() << "Native register observable inputs: " << unit.Name
                 << " may_use_entry_functions=" << unobservable.size()
                 << " cuttable_callsites=" << cuttableCallSites;
    if (!unobservable.empty()) {
      llvm::errs() << " examples:";
      const size_t limit = std::min<size_t>(unobservable.size(), 6);
      for (size_t index = 0; index < limit; ++index) {
        llvm::errs() << ' ' << unobservable[index];
      }
      if (unobservable.size() > limit) {
        llvm::errs() << " ...(+" << unobservable.size() - limit << ')';
      }
    }
    llvm::errs() << '\n';
  }
}

void Analyzer::reportWriteObservations() {
  uint64_t deadWrites = 0;
  uint64_t liveWrites = 0;
  for (const auto &[function, stats] : WriteObservationStats) {
    (void)function;
    deadWrites += stats.first;
    liveWrites += stats.second;
  }
  if (deadWrites == 0 && liveWrites == 0) {
    return;
  }
  llvm::errs() << "Native register write observations: dead=" << deadWrites
               << " live=" << liveWrites;
  std::map<std::string, uint64_t> byRegister;
  for (const auto &[function, counts] : DeadWritesByRegister) {
    (void)function;
    for (const auto &[name, count] : counts) {
      byRegister[name] += count;
    }
  }
  std::vector<std::pair<std::string, uint64_t>> top(byRegister.begin(),
                                                    byRegister.end());
  std::sort(top.begin(), top.end(), [](const auto &lhs, const auto &rhs) {
    if (lhs.second != rhs.second) {
      return lhs.second > rhs.second;
    }
    return lhs.first < rhs.first;
  });
  const size_t limit = std::min<size_t>(top.size(), 8);
  for (size_t i = 0; i < limit; ++i) {
    llvm::errs() << ' ' << top[i].first << ':' << top[i].second;
  }
  llvm::errs() << '\n';
}

namespace {

struct LivenessOriginKey {
  enum class Kind {
    AbiRoot,
    LocalRead,
    ExternalArg,
    CalleeMayUseEntry,
  } OriginKind = Kind::LocalRead;
  llvm::Function *Callee = nullptr;
  const llvm::Instruction *Site = nullptr;

  bool operator<(const LivenessOriginKey &other) const {
    if (OriginKind != other.OriginKind) {
      return OriginKind < other.OriginKind;
    }
    if (Callee != other.Callee) {
      return Callee < other.Callee;
    }
    return Site < other.Site;
  }
  bool operator==(const LivenessOriginKey &other) const {
    return OriginKind == other.OriginKind && Callee == other.Callee &&
           Site == other.Site;
  }
};

using SingleRegisterOriginState = std::map<LivenessOriginKey, llvm::APInt>;

constexpr size_t kMaxTrackedOriginSitesPerKind = 8;

void mergeOriginMask(SingleRegisterOriginState &state,
                     const LivenessOriginKey &key, const llvm::APInt &mask) {
  if (mask.getBitWidth() == 0 || mask.isZero()) {
    return;
  }
  LivenessOriginKey effectiveKey = key;
  if (effectiveKey.Site != nullptr && state.find(effectiveKey) == state.end()) {
    size_t sameKindSites = 0;
    for (const auto &[existingKey, _] : state) {
      if (existingKey.OriginKind == effectiveKey.OriginKind &&
          existingKey.Callee == effectiveKey.Callee &&
          existingKey.Site != nullptr) {
        ++sameKindSites;
      }
    }
    if (sameKindSites >= kMaxTrackedOriginSitesPerKind) {
      effectiveKey.Site = nullptr;
    }
  }
  auto it = state.find(effectiveKey);
  if (it == state.end()) {
    state.emplace(effectiveKey, mask);
    return;
  }
  if (it->second.getBitWidth() != mask.getBitWidth()) {
    unsigned width = std::max(it->second.getBitWidth(), mask.getBitWidth());
    it->second = it->second.zext(width) | mask.zext(width);
    return;
  }
  it->second |= mask;
}

std::string formatOriginBitRange(const llvm::APInt &mask) {
  if (mask.getBitWidth() == 0 || mask.isZero()) {
    return "[empty]";
  }
  const unsigned lo = mask.countr_zero();
  const unsigned hi = mask.getBitWidth() - mask.countl_zero();
  const unsigned span = hi - lo;
  if (mask.popcount() == span) {
    return "[" + std::to_string(lo) + ":" + std::to_string(hi) + ")";
  }
  return "0x" + maskToHex(mask);
}

std::string originBlockName(const llvm::Instruction *inst) {
  if (inst == nullptr || inst->getParent() == nullptr) {
    return "<unknown>";
  }
  const llvm::BasicBlock *bb = inst->getParent();
  if (bb->hasName()) {
    return bb->getName().str();
  }
  if (bb == &bb->getParent()->getEntryBlock()) {
    return "<entry>";
  }
  return "<unnamed>";
}

bool isStackLikePointer(const llvm::Value *ptr, unsigned depth = 0) {
  if (ptr == nullptr || depth > 4) {
    return false;
  }
  ptr = ptr->stripPointerCasts();
  if (llvm::isa<llvm::AllocaInst>(ptr)) {
    return true;
  }
  if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(ptr)) {
    return isStackLikePointer(gep->getPointerOperand(), depth + 1);
  }
  if (auto *i2p = llvm::dyn_cast<llvm::IntToPtrInst>(ptr)) {
    return isStackLikePointer(i2p->getOperand(0), depth + 1);
  }
  if (auto *bin = llvm::dyn_cast<llvm::BinaryOperator>(ptr)) {
    return isStackLikePointer(bin->getOperand(0), depth + 1) ||
           isStackLikePointer(bin->getOperand(1), depth + 1);
  }
  if (auto *load = llvm::dyn_cast<llvm::LoadInst>(ptr)) {
    if (auto *gv = llvm::dyn_cast<llvm::GlobalVariable>(
            load->getPointerOperand()->stripPointerCasts())) {
      llvm::StringRef name = gv->getName();
      return name == "RSP" || name == "ESP" || name == "SP" || name == "RBP" ||
             name == "EBP";
    }
  }
  return false;
}

bool isPureValueForwardingOp(const llvm::Instruction &inst) {
  return llvm::isa<llvm::BinaryOperator>(&inst) ||
         llvm::isa<llvm::CastInst>(&inst) ||
         llvm::isa<llvm::SelectInst>(&inst) ||
         llvm::isa<llvm::PHINode>(&inst) ||
         llvm::isa<llvm::FreezeInst>(&inst);
}

std::string formatDeadWriteTarget(const llvm::Instruction &inst) {
  if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
    if (auto partial = parseNativeRegisterPartialWrite(*call)) {
      if (partial->Global != nullptr) {
        return "dead@" + partial->Global->getName().str() + "[" +
               std::to_string(partial->BitOffset) + ":" +
               std::to_string(partial->BitOffset + partial->WriteWidth) + ")";
      }
    }
  }
  if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
    if (auto *gv = llvm::dyn_cast<llvm::GlobalVariable>(
            store->getPointerOperand()->stripPointerCasts())) {
      return "dead@" + gv->getName().str();
    }
  }
  return "dead_write";
}

bool feedsOnlyDeadRegisterWrites(
    const llvm::Instruction &readInst,
    const std::set<const llvm::Instruction *> *deadWrites,
    std::string &deadTargetOut) {
  if (deadWrites == nullptr || deadWrites->empty() || readInst.use_empty()) {
    return false;
  }
  std::set<const llvm::Instruction *> visited;
  std::deque<const llvm::Instruction *> worklist;
  visited.insert(&readInst);
  worklist.push_back(&readInst);
  unsigned deadCount = 0;
  constexpr unsigned MaxVisited = 32;
  while (!worklist.empty()) {
    const llvm::Instruction *cur = worklist.front();
    worklist.pop_front();
    for (const llvm::User *user : cur->users()) {
      const auto *inst = llvm::dyn_cast<llvm::Instruction>(user);
      if (inst == nullptr) {
        return false;
      }
      if (deadWrites->count(inst) != 0) {
        if (deadTargetOut.empty()) {
          deadTargetOut = formatDeadWriteTarget(*inst);
        }
        ++deadCount;
        continue;
      }
      if (isPureValueForwardingOp(*inst)) {
        if (visited.insert(inst).second) {
          if (visited.size() > MaxVisited) {
            return false;
          }
          worklist.push_back(inst);
        }
        continue;
      }
      return false;
    }
  }
  return deadCount > 0;
}

std::string describeReadConsumer(
    const llvm::Instruction &readInst,
    const std::set<const llvm::Instruction *> *deadWrites,
    std::string &subKindOut, bool &feedsDeadWriteOnlyOut) {
  feedsDeadWriteOnlyOut = false;
  bool isPartial = false;
  if (auto *call = llvm::dyn_cast<llvm::CallBase>(&readInst)) {
    isPartial = parseNativeRegisterPartialRead(*call).has_value();
  }
  subKindOut = isPartial ? "partial_read" : "full_load";

  std::string deadTarget;
  if (feedsOnlyDeadRegisterWrites(readInst, deadWrites, deadTarget)) {
    feedsDeadWriteOnlyOut = true;
    subKindOut = "dead_write";
    for (const llvm::User *user : readInst.users()) {
      if (auto *inst = llvm::dyn_cast<llvm::Instruction>(user)) {
        if (deadWrites != nullptr && deadWrites->count(inst) != 0) {
          return deadTarget;
        }
        return std::string(inst->getOpcodeName()) + "->" + deadTarget;
      }
    }
    return deadTarget;
  }

  const llvm::Instruction *firstUser = nullptr;
  for (const llvm::User *user : readInst.users()) {
    auto *inst = llvm::dyn_cast<llvm::Instruction>(user);
    if (inst == nullptr) {
      continue;
    }
    if (firstUser == nullptr) {
      firstUser = inst;
    }
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(inst)) {
      if (store->getValueOperand() == &readInst) {
        const llvm::Value *dst = store->getPointerOperand()->stripPointerCasts();
        if (auto *gv = llvm::dyn_cast<llvm::GlobalVariable>(dst)) {
          if (gv->hasMetadata("notdec.register")) {
            subKindOut = "reg_copy";
            return "store@" + gv->getName().str();
          }
        }
        if (isStackLikePointer(dst)) {
          subKindOut = "stack_store";
          return "store->stack";
        }
        return "store";
      }
    }
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(inst)) {
      if (auto partial = parseNativeRegisterPartialWrite(*call)) {
        if (partial->Value == &readInst && partial->Global != nullptr) {
          subKindOut = "reg_copy";
          return "partial_write@" + partial->Global->getName().str() + "[" +
                 std::to_string(partial->BitOffset) + ":" +
                 std::to_string(partial->BitOffset + partial->WriteWidth) + ")";
        }
      }
      if (llvm::Function *callee = call->getCalledFunction()) {
        return "call@" + callee->getName().str();
      }
      return "call<indirect>";
    }
  }
  if (firstUser != nullptr) {
    return firstUser->getOpcodeName();
  }
  return "dead";
}

NativeRegisterLivenessOriginSite buildOriginSite(
    const LivenessOriginKey &key, const llvm::APInt &mask,
    const std::set<const llvm::Instruction *> *deadWrites) {
  NativeRegisterLivenessOriginSite site;
  site.BitMaskHex = maskToHex(mask);
  site.BitRange = formatOriginBitRange(mask);
  site.BlockName = originBlockName(key.Site);
  switch (key.OriginKind) {
  case LivenessOriginKey::Kind::LocalRead:
    site.Kind = "local_read";
    if (key.Site != nullptr) {
      site.Detail = describeReadConsumer(*key.Site, deadWrites, site.SubKind,
                                         site.FeedsDeadWriteOnly);
    } else {
      site.SubKind = "overflow";
      site.Detail = "multiple_sites";
    }
    break;
  case LivenessOriginKey::Kind::ExternalArg:
    site.Kind = "external_arg";
    site.SubKind = "external_call";
    if (auto *call = llvm::dyn_cast_or_null<llvm::CallBase>(key.Site)) {
      if (llvm::Function *callee = call->getCalledFunction()) {
        site.Detail = callee->getName().str();
      } else {
        site.Detail = "<indirect>";
      }
    } else {
      site.Detail = "<multiple>";
    }
    break;
  case LivenessOriginKey::Kind::AbiRoot:
    site.Kind = "abi_root";
    site.SubKind = "abi_return";
    site.Detail = "ret";
    break;
  case LivenessOriginKey::Kind::CalleeMayUseEntry:
    site.Kind = "callee_entry";
    site.SubKind = "callee_entry";
    site.Detail = key.Callee != nullptr ? key.Callee->getName().str() : "";
    break;
  }
  return site;
}

std::string formatOriginSite(const NativeRegisterLivenessOriginSite &site) {
  std::string out = site.BlockName;
  out += site.BitRange;
  out += ' ';
  out += site.Kind;
  if (!site.SubKind.empty()) {
    out += '/';
    out += site.SubKind;
  }
  if (!site.Detail.empty()) {
    out += '(';
    out += site.Detail;
    out += ')';
  }
  return out;
}

void mergeOriginState(SingleRegisterOriginState &dest,
                      const SingleRegisterOriginState &src) {
  for (const auto &[key, mask] : src) {
    mergeOriginMask(dest, key, mask);
  }
}

void eraseOriginBits(SingleRegisterOriginState &state,
                     const llvm::APInt &killMask) {
  if (killMask.getBitWidth() == 0 || killMask.isZero()) {
    return;
  }
  for (auto it = state.begin(); it != state.end();) {
    llvm::APInt remaining = it->second;
    if (remaining.getBitWidth() == killMask.getBitWidth()) {
      remaining &= ~killMask;
    } else {
      unsigned width =
          std::max(remaining.getBitWidth(), killMask.getBitWidth());
      remaining = remaining.zext(width) & ~killMask.zext(width);
    }
    if (remaining.isZero()) {
      it = state.erase(it);
    } else {
      it->second = std::move(remaining);
      ++it;
    }
  }
}

std::string formatOriginSource(const NativeRegisterLivenessOriginSource &src) {
  std::string tags;
  auto appendTag = [&](const char *tag) {
    if (!tags.empty()) {
      tags += '+';
    }
    tags += tag;
  };
  if (src.LocalRead) {
    appendTag(src.DeadWriteOnly ? "dead_write" : "local_read");
  }
  if (src.ExternalArg) {
    appendTag("external_arg");
  }
  if (src.AbiRoot) {
    appendTag("abi_root");
  }
  std::string out = src.FunctionName;
  out += '(';
  out += tags;
  out += ",reach=";
  out += std::to_string(src.ReachableNodes);
  out += ')';
  return out;
}

} // namespace

std::vector<NativeRegisterLivenessOriginReport>
Analyzer::computeLivenessOrigins() const {
  std::vector<NativeRegisterLivenessOriginReport> reports;

  // 收集要报告的寄存器：
  //   1. 所有在 LivenessEdges 里有 caller->callee LiveOut 边的寄存器（主路径）；
  //   2. 没有 LiveOut 边、但存在“异常入口读透传”（非 ABI 输入寄存器或中段位段
  //      countr_zero != 0 且至少有一个内部 caller 透传它）的寄存器（entry_only），
  //      避免 RSI[32:64) / R15 等不触发 LiveOut 边的虚假链进入盲区。
  struct CandidateRegister {
    std::string Name;
    bool EntryOnly = false;
    std::vector<llvm::Function *> EntrySeeds;
  };
  std::vector<CandidateRegister> candidates;
  std::set<std::string> seenRegisters;
  for (const auto &[registerName, rawEdges] : LivenessEdges) {
    if (rawEdges.empty()) {
      continue;
    }
    candidates.push_back({registerName, false, {}});
    seenRegisters.insert(registerName);
  }
  for (const auto &[registerName, global] : UnitsByName) {
    if (seenRegisters.count(registerName) != 0) {
      continue;
    }
    const RegisterUnit &unit = Units.at(global);
    if (isIgnored(unit, Options) || isAbiBoundaryZeroRegister(unit.Name) ||
        isSegmentBaseUnit(unit.Name)) {
      continue;
    }
    const bool isAbiInputRegister =
        std::find(Abi.InputOrder.begin(), Abi.InputOrder.end(), unit.Name) !=
        Abi.InputOrder.end();
    std::vector<llvm::Function *> seeds;
    for (llvm::Function *fn : Functions) {
      auto effIt = Effects.find(fn);
      if (effIt == Effects.end()) {
        continue;
      }
      llvm::APInt mayUse = cellIn(effIt->second, global).MayUseEntry;
      if (!maskNonZero(mayUse)) {
        continue;
      }
      const bool isMidSegment = mayUse.countr_zero() != 0;
      if (isAbiInputRegister && !isMidSegment) {
        continue;
      }
      auto callersIt = Callers.find(fn);
      if (callersIt == Callers.end() || callersIt->second.empty()) {
        continue;
      }
      // 至少有一个 caller 也把这部分位透传到了自己的入口，或从该 callee 拿了入口需要。
      bool hasCallerNeed = false;
      for (llvm::Function *caller : callersIt->second) {
        auto callerEffIt = Effects.find(caller);
        if (callerEffIt == Effects.end()) {
          continue;
        }
        llvm::APInt callerMayUse = cellIn(callerEffIt->second, global).MayUseEntry;
        if (callerMayUse.getBitWidth() == mayUse.getBitWidth() &&
            maskNonZero(callerMayUse & mayUse)) {
          hasCallerNeed = true;
          break;
        }
      }
      if (hasCallerNeed) {
        seeds.push_back(fn);
      }
    }
    if (!seeds.empty()) {
      candidates.push_back({registerName, true, std::move(seeds)});
      seenRegisters.insert(registerName);
    }
  }
  std::sort(candidates.begin(), candidates.end(),
            [](const CandidateRegister &lhs, const CandidateRegister &rhs) {
              return lhs.Name < rhs.Name;
            });

  for (const CandidateRegister &cand : candidates) {
    const std::string &registerName = cand.Name;
    auto unitIt = UnitsByName.find(registerName);
    if (unitIt == UnitsByName.end()) {
      continue;
    }
    llvm::GlobalVariable *global = unitIt->second;
    const RegisterUnit &unit = Units.at(global);
    if (isIgnored(unit, Options)) {
      continue;
    }

    // 统一活跃性流向图：
    //   - caller -> callee：caller 在调用点把 LiveOut 推给 callee
    //   - callee -> caller：callee 的 MayUseEntry 经 caller 反向传给更早的调用或 caller 入口
    std::set<llvm::Function *> nodes;
    std::map<llvm::Function *, std::set<llvm::Function *>> graphEdges;
    if (!cand.EntryOnly) {
      const auto &rawEdges = LivenessEdges.at(registerName);
      for (const auto &[caller, callees] : rawEdges) {
        nodes.insert(caller);
        for (llvm::Function *callee : callees) {
          nodes.insert(callee);
          graphEdges[caller].insert(callee);
        }
      }
    }

    struct FunctionOriginFlags {
      bool LocalRead = false;
      bool ExternalArg = false;
      bool AbiRoot = false;
      llvm::APInt ContributedMask;
      std::map<LivenessOriginKey, llvm::APInt> Sites;
      bool any() const { return LocalRead || ExternalArg || AbiRoot; }
    };
    std::map<llvm::Function *, FunctionOriginFlags> originFlags;

    // 追踪需要分析的函数：
    //   needEntry=false：来自 LivenessEdges（只关心能到达某条 LiveOut 调用边的来源）
    //   needEntry=true ：因 MayUseEntry 边被拉入（也关心能到达本函数入口的来源）
    std::map<llvm::Function *, bool> analyzedNeedEntry;
    std::deque<std::pair<llvm::Function *, bool>> worklist;
    auto schedule = [&](llvm::Function *fn, bool needEntry) {
      if (fn == nullptr || fn->isDeclaration()) {
        return;
      }
      auto it = analyzedNeedEntry.find(fn);
      if (it == analyzedNeedEntry.end()) {
        analyzedNeedEntry.emplace(fn, needEntry);
        worklist.emplace_back(fn, needEntry);
      } else if (needEntry && !it->second) {
        it->second = true;
        worklist.emplace_back(fn, true);
      }
    };
    if (!cand.EntryOnly) {
      const auto &rawEdges = LivenessEdges.at(registerName);
      for (const auto &[caller, callees] : rawEdges) {
        if (!callees.empty()) {
          schedule(caller, false);
        }
      }
    } else {
      // entry_only 模式：从异常 MayUseEntry 函数及其透传 caller 链起跑。
      std::deque<llvm::Function *> upQueue;
      std::set<llvm::Function *> upVisited;
      for (llvm::Function *seed : cand.EntrySeeds) {
        if (upVisited.insert(seed).second) {
          upQueue.push_back(seed);
        }
      }
      while (!upQueue.empty()) {
        llvm::Function *cur = upQueue.front();
        upQueue.pop_front();
        schedule(cur, /*needEntry=*/true);
        nodes.insert(cur);
        auto callersIt = Callers.find(cur);
        if (callersIt == Callers.end()) {
          continue;
        }
        auto curEffIt = Effects.find(cur);
        if (curEffIt == Effects.end()) {
          continue;
        }
        llvm::APInt curMayUse = cellIn(curEffIt->second, global).MayUseEntry;
        for (llvm::Function *caller : callersIt->second) {
          auto callerEffIt = Effects.find(caller);
          if (callerEffIt == Effects.end()) {
            continue;
          }
          llvm::APInt callerMayUse =
              cellIn(callerEffIt->second, global).MayUseEntry;
          if (callerMayUse.getBitWidth() == curMayUse.getBitWidth() &&
              maskNonZero(callerMayUse & curMayUse)) {
            if (upVisited.insert(caller).second) {
              upQueue.push_back(caller);
            }
          }
        }
      }
    }

    const bool isAbiRootRegister =
        !Abi.IntegerOutputOrder.empty() &&
        Abi.IntegerOutputOrder.front() == unit.Name;
    const bool isAbiInputRegister =
        std::find(Abi.InputOrder.begin(), Abi.InputOrder.end(), unit.Name) !=
        Abi.InputOrder.end();
    const bool externalClobbersUnit =
        Abi.Unaffected.count(unit.Name) == 0 && !isSegmentBaseUnit(unit.Name);

    while (!worklist.empty()) {
      auto [function, needEntry] = worklist.front();
      worklist.pop_front();
      if (function->empty()) {
        continue;
      }

      const auto callersIt = Callers.find(function);
      const bool hasNoCallers =
          callersIt == Callers.end() || callersIt->second.empty();
      llvm::APInt rootMask;
      if (hasNoCallers && isAbiRootRegister) {
        rootMask = namedMaskOrFull(Abi.OutputMasks, unit);
      } else if (Options.InitializeAllWrittenLive &&
                 !function->hasExternalLinkage()) {
        auto effIt = Effects.find(function);
        if (effIt != Effects.end() && !effIt->second.NoReturn) {
          llvm::APInt mayBeDefined = cellIn(effIt->second, global).MayBeDefined;
          if (maskNonZero(mayBeDefined)) {
            rootMask = mayBeDefined;
          }
        }
      }

      std::map<llvm::BasicBlock *, SingleRegisterOriginState> in;
      std::map<llvm::BasicBlock *, SingleRegisterOriginState> out;
      std::map<LivenessOriginKey, llvm::APInt> contributors;

      auto runBlock = [&](llvm::BasicBlock &block,
                          SingleRegisterOriginState state,
                          bool recordContributors) {
        for (llvm::Instruction &inst : llvm::reverse(block)) {
          if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
            if (std::optional<NativeRegisterPartialReadInfo> partial =
                    parseNativeRegisterPartialRead(*call)) {
              if (partial->Global == global &&
                  !call->use_empty() &&
                  !isAbiBoundaryZeroRegister(unit.Name) &&
                  !partialReadFeedsOnlyDeadFrameSlots(*call)) {
                mergeOriginMask(
                    state,
                    {LivenessOriginKey::Kind::LocalRead, nullptr, call},
                    registerRangeMask(global, partial->BitOffset,
                                      partial->ReadWidth));
              }
              continue;
            }
            if (std::optional<NativeRegisterPartialWriteInfo> partial =
                    parseNativeRegisterPartialWrite(*call)) {
              if (partial->Global == global) {
                if (isX64Low32GprWrite(*partial, unit)) {
                  state.clear();
                } else {
                  eraseOriginBits(
                      state, registerRangeMask(global, partial->BitOffset,
                                               partial->WriteWidth));
                }
              }
              continue;
            }
            llvm::Function *calleeF = call->getCalledFunction();
            if (isNotDecRegisterHelperCall(*call) ||
                (calleeF != nullptr && calleeF->isIntrinsic())) {
              continue;
            }
            if (calleeF != nullptr && !calleeF->isDeclaration() &&
                Effects.count(calleeF) != 0) {
              const FunctionEffect &effect = Effects.at(calleeF);
              Cell calleeCell = cellIn(effect, global);
              if (effect.NoReturn) {
                state.clear();
              } else {
                if (recordContributors && maskNonZero(calleeCell.MayBeDefined)) {
                  for (const auto &[key, mask] : state) {
                    if (mask.getBitWidth() ==
                        calleeCell.MayBeDefined.getBitWidth()) {
                      llvm::APInt overlap = mask & calleeCell.MayBeDefined;
                      if (maskNonZero(overlap)) {
                        mergeOriginMask(contributors, key, overlap);
                      }
                    }
                  }
                }
                if (calleeCell.MayBeEntry.getBitWidth() != 0) {
                  eraseOriginBits(state, ~calleeCell.MayBeEntry);
                }
              }
              if (!isAbiBoundaryZeroRegister(unit.Name) &&
                  maskNonZero(calleeCell.MayUseEntry)) {
                mergeOriginMask(
                    state,
                    {LivenessOriginKey::Kind::CalleeMayUseEntry, calleeF,
                     nullptr},
                    calleeCell.MayUseEntry);
              }
              continue;
            }

            // 外部/间接调用
            if (const NativeExternalCallShape *shape =
                    externalCallShape(*call)) {
              if (shape->NoReturn || externalClobbersUnit) {
                state.clear();
              }
              for (const NativeRegisterCallInputSlot &input : shape->Inputs) {
                if (input.Kind == NativeRegisterCallInputSlotKind::Register &&
                    input.UnitName == unit.Name) {
                  mergeOriginMask(
                      state,
                      {LivenessOriginKey::Kind::ExternalArg, nullptr, call},
                      registerRangeMask(global, input.OffsetBits,
                                        input.SizeBits));
                }
              }
            } else {
              const bool isNoReturn =
                  calleeF != nullptr && calleeF->isDeclaration() &&
                  calleeF->hasFnAttribute(llvm::Attribute::NoReturn);
              if (isNoReturn || externalClobbersUnit) {
                state.clear();
              }
              if (Options.UnknownExternalInputPolicy ==
                      NativeRegisterUnknownExternalInputPolicy::AbiInputs &&
                  isAbiInputRegister) {
                mergeOriginMask(
                    state,
                    {LivenessOriginKey::Kind::ExternalArg, nullptr, call},
                    namedMaskOrFull(Abi.InputMasks, unit));
              }
            }
            continue;
          }
          if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
            RegisterAccess access = registerStore(*store, Units);
            if (access.Unit != nullptr && access.Unit->Global == global) {
              state.clear();
            }
            continue;
          }
          if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
            RegisterAccess access = registerLoad(*load, Units);
            if (access.Unit != nullptr && access.Unit->Global == global &&
                !load->use_empty() &&
                !isAbiBoundaryZeroRegister(unit.Name)) {
              mergeOriginMask(
                  state, {LivenessOriginKey::Kind::LocalRead, nullptr, load},
                  fullMask(unit));
            }
          }
        }
        return state;
      };

      bool changed = true;
      while (changed) {
        changed = false;
        for (llvm::BasicBlock &block : llvm::reverse(*function)) {
          SingleRegisterOriginState liveOut;
          for (llvm::BasicBlock *succ : llvm::successors(&block)) {
            mergeOriginState(liveOut, in[succ]);
          }
          if (llvm::isa<llvm::ReturnInst>(block.getTerminator()) &&
              maskNonZero(rootMask)) {
            mergeOriginMask(
                liveOut,
                {LivenessOriginKey::Kind::AbiRoot, nullptr,
                 block.getTerminator()},
                rootMask);
          }
          SingleRegisterOriginState liveIn =
              runBlock(block, liveOut, /*recordContributors=*/false);
          if (out[&block] != liveOut) {
            out[&block] = std::move(liveOut);
            changed = true;
          }
          if (in[&block] != liveIn) {
            in[&block] = std::move(liveIn);
            changed = true;
          }
        }
      }

      // 在稳定解上做一次归因收集
      for (llvm::BasicBlock &block : *function) {
        (void)runBlock(block, out[&block], /*recordContributors=*/true);
      }
      if (needEntry) {
        for (const auto &[key, mask] : in[&function->getEntryBlock()]) {
          if (maskNonZero(mask)) {
            mergeOriginMask(contributors, key, mask);
          }
        }
      }

      for (const auto &[key, mask] : contributors) {
        switch (key.OriginKind) {
        case LivenessOriginKey::Kind::AbiRoot:
          originFlags[function].AbiRoot = true;
          mergeOriginMask(originFlags[function].Sites, key, mask);
          if (originFlags[function].ContributedMask.getBitWidth() == 0) {
            originFlags[function].ContributedMask = mask;
          } else {
            originFlags[function].ContributedMask |= mask;
          }
          break;
        case LivenessOriginKey::Kind::LocalRead:
          originFlags[function].LocalRead = true;
          mergeOriginMask(originFlags[function].Sites, key, mask);
          if (originFlags[function].ContributedMask.getBitWidth() == 0) {
            originFlags[function].ContributedMask = mask;
          } else {
            originFlags[function].ContributedMask |= mask;
          }
          break;
        case LivenessOriginKey::Kind::ExternalArg:
          originFlags[function].ExternalArg = true;
          mergeOriginMask(originFlags[function].Sites, key, mask);
          if (originFlags[function].ContributedMask.getBitWidth() == 0) {
            originFlags[function].ContributedMask = mask;
          } else {
            originFlags[function].ContributedMask |= mask;
          }
          break;
        case LivenessOriginKey::Kind::CalleeMayUseEntry:
          if (key.Callee != nullptr) {
            if (key.Callee != function) {
              nodes.insert(key.Callee);
              graphEdges[key.Callee].insert(function);
            }
            schedule(key.Callee, /*needEntry=*/true);
          }
          break;
        }
      }
    }

    uint64_t edgeCount = 0;
    for (const auto &[src, dsts] : graphEdges) {
      (void)src;
      edgeCount += dsts.size();
    }

    // 计算每个真实源头在活跃性流向图上的可达范围（影响半径）
    auto countReachable = [&](llvm::Function *start) -> uint64_t {
      std::set<llvm::Function *> visited;
      std::deque<llvm::Function *> q;
      visited.insert(start);
      q.push_back(start);
      while (!q.empty()) {
        llvm::Function *cur = q.front();
        q.pop_front();
        auto it = graphEdges.find(cur);
        if (it == graphEdges.end()) {
          continue;
        }
        for (llvm::Function *next : it->second) {
          if (visited.insert(next).second) {
            q.push_back(next);
          }
        }
      }
      return visited.size();
    };

    // Tarjan SCC：检查是否存在"没有任何本地来源的源头 SCC"（完备性自检）
    std::map<llvm::Function *, unsigned> indexOf;
    std::map<llvm::Function *, unsigned> lowLink;
    std::set<llvm::Function *> onStack;
    std::vector<llvm::Function *> stack;
    std::vector<std::vector<llvm::Function *>> sccs;
    unsigned nextIndex = 0;
    std::function<void(llvm::Function *)> strongConnect =
        [&](llvm::Function *v) {
          indexOf[v] = nextIndex;
          lowLink[v] = nextIndex;
          ++nextIndex;
          stack.push_back(v);
          onStack.insert(v);
          if (auto it = graphEdges.find(v); it != graphEdges.end()) {
            for (llvm::Function *w : it->second) {
              if (indexOf.count(w) == 0) {
                strongConnect(w);
                lowLink[v] = std::min(lowLink[v], lowLink[w]);
              } else if (onStack.count(w) != 0) {
                lowLink[v] = std::min(lowLink[v], indexOf[w]);
              }
            }
          }
          if (lowLink[v] == indexOf[v]) {
            std::vector<llvm::Function *> comp;
            while (true) {
              llvm::Function *w = stack.back();
              stack.pop_back();
              onStack.erase(w);
              comp.push_back(w);
              if (w == v) {
                break;
              }
            }
            sccs.push_back(std::move(comp));
          }
        };
    for (llvm::Function *fn : nodes) {
      if (indexOf.count(fn) == 0) {
        strongConnect(fn);
      }
    }
    std::map<llvm::Function *, size_t> sccId;
    for (size_t i = 0; i < sccs.size(); ++i) {
      for (llvm::Function *fn : sccs[i]) {
        sccId[fn] = i;
      }
    }
    std::vector<unsigned> sccInDegree(sccs.size(), 0);
    for (const auto &[src, dsts] : graphEdges) {
      size_t srcScc = sccId[src];
      for (llvm::Function *dst : dsts) {
        size_t dstScc = sccId[dst];
        if (srcScc != dstScc) {
          ++sccInDegree[dstScc];
        }
      }
    }

    NativeRegisterLivenessOriginReport report;
    report.RegisterName = registerName;
    report.Nodes = nodes.size();
    report.Edges = edgeCount;
    report.EntryOnly = cand.EntryOnly;
    if (auto retEdgeIt = ReturnEntryLivenessEdges.find(registerName);
        retEdgeIt != ReturnEntryLivenessEdges.end()) {
      for (const auto &[calleeFn, callers] : retEdgeIt->second) {
        (void)calleeFn;
        report.ReturnEntryEdges += callers.size();
      }
    }

    for (llvm::Function *fn : nodes) {
      auto flagIt = originFlags.find(fn);
      const bool isOrigin = flagIt != originFlags.end() && flagIt->second.any();
      auto outIt = graphEdges.find(fn);
      const bool hasOutgoing = outIt != graphEdges.end() && !outIt->second.empty();
      if (isOrigin) {
        NativeRegisterLivenessOriginSource src;
        src.FunctionName = fn->getName().str();
        src.LocalRead = flagIt->second.LocalRead;
        src.ExternalArg = flagIt->second.ExternalArg;
        src.AbiRoot = flagIt->second.AbiRoot;
        src.ReachableNodes = countReachable(fn);
        if (flagIt->second.ContributedMask.getBitWidth() != 0) {
          src.ContributedMaskHex = maskToHex(flagIt->second.ContributedMask);
        }
        auto deadIt = DeadRegisterWrites.find(fn);
        const std::set<const llvm::Instruction *> *deadWrites =
            deadIt == DeadRegisterWrites.end() ? nullptr : &deadIt->second;
        for (const auto &[siteKey, siteMask] : flagIt->second.Sites) {
          src.Sites.push_back(buildOriginSite(siteKey, siteMask, deadWrites));
        }
        auto siteTuple = [](const NativeRegisterLivenessOriginSite &s) {
          return std::tie(s.BlockName, s.Kind, s.SubKind, s.BitRange, s.Detail,
                          s.BitMaskHex, s.FeedsDeadWriteOnly);
        };
        std::sort(src.Sites.begin(), src.Sites.end(),
                  [&](const NativeRegisterLivenessOriginSite &lhs,
                      const NativeRegisterLivenessOriginSite &rhs) {
                    return siteTuple(lhs) < siteTuple(rhs);
                  });
        src.Sites.erase(
            std::unique(src.Sites.begin(), src.Sites.end(),
                        [&](const NativeRegisterLivenessOriginSite &lhs,
                            const NativeRegisterLivenessOriginSite &rhs) {
                          return siteTuple(lhs) == siteTuple(rhs);
                        }),
            src.Sites.end());
        if (src.LocalRead && !src.ExternalArg && !src.AbiRoot &&
            !src.Sites.empty() &&
            std::all_of(src.Sites.begin(), src.Sites.end(),
                        [](const NativeRegisterLivenessOriginSite &s) {
                          return s.FeedsDeadWriteOnly;
                        })) {
          src.DeadWriteOnly = true;
        }
        report.Sources.push_back(std::move(src));
      } else if (hasOutgoing) {
        ++report.PassThrough;
        report.PassThroughExamples.push_back(fn->getName().str());
      }
      if (!hasOutgoing) {
        ++report.Sinks;
      }
    }

    for (size_t i = 0; i < sccs.size(); ++i) {
      if (sccInDegree[i] != 0) {
        continue;
      }
      bool hasOriginInScc = false;
      for (llvm::Function *fn : sccs[i]) {
        auto flagIt = originFlags.find(fn);
        if (flagIt != originFlags.end() && flagIt->second.any()) {
          hasOriginInScc = true;
          break;
        }
      }
      if (!hasOriginInScc && !sccs[i].empty()) {
        std::sort(sccs[i].begin(), sccs[i].end(),
                  [](llvm::Function *lhs, llvm::Function *rhs) {
                    return lhs->getName() < rhs->getName();
                  });
        report.UnexplainedSources.push_back(sccs[i].front()->getName().str());
      }
    }

    std::sort(report.Sources.begin(), report.Sources.end(),
              [](const NativeRegisterLivenessOriginSource &lhs,
                 const NativeRegisterLivenessOriginSource &rhs) {
                if (lhs.ReachableNodes != rhs.ReachableNodes) {
                  return lhs.ReachableNodes > rhs.ReachableNodes;
                }
                return lhs.FunctionName < rhs.FunctionName;
              });
    std::sort(report.PassThroughExamples.begin(),
              report.PassThroughExamples.end());
    std::sort(report.UnexplainedSources.begin(),
              report.UnexplainedSources.end());

    reports.push_back(std::move(report));
  }
  return reports;
}

void Analyzer::reportLivenessOrigins() const {
  auto printList = [](llvm::StringRef label,
                      const std::vector<std::string> &values) {
    if (values.empty()) {
      return;
    }
    llvm::errs() << "  " << label << ":";
    const size_t limit = std::min<size_t>(values.size(), 8);
    for (size_t index = 0; index < limit; ++index) {
      llvm::errs() << ' ' << values[index];
    }
    if (values.size() > limit) {
      llvm::errs() << " ...(+" << values.size() - limit << ')';
    }
    llvm::errs() << '\n';
  };

  for (const NativeRegisterLivenessOriginReport &report : LivenessOriginReports) {
    uint64_t deadWriteSources = 0;
    for (const NativeRegisterLivenessOriginSource &src : report.Sources) {
      if (src.DeadWriteOnly) {
        ++deadWriteSources;
      }
    }
    llvm::errs() << "Native register liveness: " << report.RegisterName
                 << (report.EntryOnly ? " [entry_only]" : "")
                 << " nodes=" << report.Nodes << " edges=" << report.Edges
                 << " sources=" << report.Sources.size()
                 << " sinks=" << report.Sinks
                 << " pass_through=" << report.PassThrough;
    if (report.ReturnEntryEdges != 0) {
      llvm::errs() << " return_entry_edges=" << report.ReturnEntryEdges;
    }
    if (deadWriteSources != 0) {
      llvm::errs() << " dead_write_sources=" << deadWriteSources;
    }
    llvm::errs() << '\n';
    if (report.PassThrough != 0 || !report.UnexplainedSources.empty() ||
        report.EntryOnly || deadWriteSources != 0) {
      if (report.PassThrough != 0) {
        llvm::errs()
            << "  warning: " << report.PassThrough << '/' << report.Nodes
            << " functions forward a " << report.RegisterName
            << " liveness without originating it; the liveness is pass-through,"
               " not a real value need. Fix the source(s) first instead of"
               " chasing the chain.\n";
      }
      if (deadWriteSources != 0) {
        llvm::errs()
            << "  note: " << deadWriteSources << '/' << report.Sources.size()
            << " source(s) only feed dead register writes (value-layer dead,"
               " not pruned before final liveness).\n";
      }
      std::vector<std::string> formattedSources;
      formattedSources.reserve(report.Sources.size());
      for (const NativeRegisterLivenessOriginSource &src : report.Sources) {
        formattedSources.push_back(formatOriginSource(src));
      }
      printList("sources", formattedSources);
      const size_t sourceDetailLimit =
          std::min<size_t>(report.Sources.size(), 5);
      bool printedHeader = false;
      for (size_t i = 0; i < sourceDetailLimit; ++i) {
        const NativeRegisterLivenessOriginSource &src = report.Sources[i];
        if (src.Sites.empty()) {
          continue;
        }
        if (!printedHeader) {
          llvm::errs() << "  source_sites:\n";
          printedHeader = true;
        }
        llvm::errs() << "    " << src.FunctionName
                     << "(reach=" << src.ReachableNodes << "):";
        const size_t siteLimit = std::min<size_t>(src.Sites.size(), 4);
        for (size_t j = 0; j < siteLimit; ++j) {
          llvm::errs() << ' ' << formatOriginSite(src.Sites[j]);
        }
        if (src.Sites.size() > siteLimit) {
          llvm::errs() << " ...(+" << (src.Sites.size() - siteLimit) << ')';
        }
        llvm::errs() << '\n';
      }
      printList("unexplained_sources", report.UnexplainedSources);
      printList("pass_through_examples", report.PassThroughExamples);
    }
  }
}

NativeRegisterSummary Analyzer::buildPublicSummary() const {
    NativeRegisterSummary summary;
    summary.FunctionsSeen = Functions.size();
    summary.ExternalCallsites = ExternalCallsites;
    for (llvm::Function *function : Functions) {
      NativeRegisterSummaryFunction fn;
      fn.FunctionName = function->getName().str();
      for (llvm::BasicBlock &block : *function) {
        for (llvm::Instruction &inst : block) {
          if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
            RegisterAccess access = registerLoad(*load, Units);
            if (access.Unit != nullptr && !isIgnored(*access.Unit, Options)) {
              ++fn.LoadsSeen;
            }
          } else if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
            RegisterAccess access = registerStore(*store, Units);
            if (access.Unit != nullptr && !isIgnored(*access.Unit, Options)) {
              ++fn.StoresSeen;
            }
          } else if (isAnalyzableCall(inst)) {
            ++fn.CallsSeen;
          }
        }
      }

      const FunctionEffect &effect = Effects.at(function);
      fn.NoReturn = effect.NoReturn;
      const FunctionLiveness &liveness =
          Liveness.count(function) == 0 ? EmptyLiveness : Liveness.at(function);
      for (const RegisterUnit *unitPtr : unitsInNameOrder(Units)) {
        llvm::GlobalVariable *global = unitPtr->Global;
        const RegisterUnit &unit = *unitPtr;
        if (isIgnored(unit, Options)) {
          continue;
        }
        Cell cell = cellIn(effect, global);
        bool liveOut = liveness.LiveOut.count(global) != 0;
        NativeRegisterSummaryRegister reg;
        reg.Name = unit.Name;
        // bool 字段保留为 mask 非零的投影，测试和计数器继续用它们；
        // 精确的按位信息在新增的 *MaskHex 字段里。
        reg.MayUseEntry = maskNonZero(cell.MayUseEntry);
        reg.MayBeEntry = maskNonZero(cell.MayBeEntry);
        reg.MayBeDefined = maskNonZero(cell.MayBeDefined);
        reg.LiveOut = liveOut;
        reg.MayUseEntryMaskHex = maskToHex(cell.MayUseEntry);
        reg.MayBeEntryMaskHex = maskToHex(cell.MayBeEntry);
        reg.MayBeDefinedMaskHex = maskToHex(cell.MayBeDefined);
        reg.LiveInMaskHex =
            maskToHex(liveBits(liveness.LiveIn, global));
        reg.LiveOutMaskHex = maskToHex(liveBits(liveness.LiveOut, global));
        reg.ReturnEntryMaskHex = maskToHex(intersectBitMasks(
            {liveBits(liveness.LiveOut, global), cell.MayBeEntry,
             cell.MayBeDefined}));
        fn.Registers.push_back(reg);
        if (reg.MayUseEntry) {
          ++fn.MayUseEntryRegisters;
        }
        if (reg.MayBeDefined) {
          ++fn.ModifiedRegisters;
        }
        if (reg.MayBeEntry && !reg.MayBeDefined) {
          ++fn.PreservedRegisters;
        }
        if (liveOut && reg.MayBeDefined && Abi.Outputs.count(unit.Name)) {
          ++fn.LiveReturns;
        }
      }
      summary.LoadsSeen += fn.LoadsSeen;
      summary.StoresSeen += fn.StoresSeen;
      summary.CallsSeen += fn.CallsSeen;
      if (fn.NoReturn) {
        ++summary.NoReturnFunctions;
      }
      summary.MayUseEntryRegisters += fn.MayUseEntryRegisters;
      summary.ModifiedRegisters += fn.ModifiedRegisters;
      summary.PreservedRegisters += fn.PreservedRegisters;
      summary.LiveReturns += fn.LiveReturns;
      summary.Functions.push_back(std::move(fn));
    }
    summary.LivenessOrigins = LivenessOriginReports;
    return summary;
  }

} // namespace notdec::bin2llvm
