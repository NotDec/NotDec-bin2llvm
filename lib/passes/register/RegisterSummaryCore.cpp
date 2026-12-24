#include "RegisterSummaryInternal.h"

namespace notdec::bin2llvm {

namespace {

bool samePtrSet(const llvm::SmallPtrSetImpl<llvm::GlobalVariable *> &lhs,
                const llvm::SmallPtrSetImpl<llvm::GlobalVariable *> &rhs) {
  if (lhs.size() != rhs.size()) {
    return false;
  }
  for (llvm::GlobalVariable *item : lhs) {
    if (!rhs.contains(item)) {
      return false;
    }
  }
  return true;
}

} // namespace

Analyzer::Analyzer(llvm::Module &module, NativeRegisterSummaryOptions options)
      : Module(module), Options(std::move(options)),
        Units(collectRegisterUnits(module)),
        UnitsByName(registersByName(Units)),
        Abi(collectSummaryAbiFacts(module, Units)) {
    for (llvm::Function &function : Module) {
      if (!function.isDeclaration()) {
        Functions.push_back(&function);
      }
    }
    buildCallGraph();
    collectCrossBlockValues();
  }

NativeRegisterSummary Analyzer::run() {
    runBottomUp();
    if (Options.CollectExternalCallsiteEvidence) {
      collectExternalCallsiteEvidence();
    }
    if (Options.RunTopDownLiveness) {
      // 可观察性分析：先算出"入口值有没有人真正观察"，再跑活跃性。
      // 目前只打印（阶段 1），还没有用它裁剪 MayUseEntry；诊断输出跟
      // Options.PrintSummary（--register-ssa-summary）走，普通运行保持安静。
      computeUsedInputs();
      if (Options.PrintSummary) {
        reportUnobservableInputs();
      }
      runTopDownLiveness();
      LivenessOriginReports = computeLivenessOrigins();
      if (Options.PrintSummary) {
        reportWriteObservations();
        reportLivenessOrigins();
      }
    }
    if (Options.AttachMetadata) {
      attachMetadata();
    }
    return buildPublicSummary();
  }

void Analyzer::buildCallGraph() {
    std::set<llvm::Function *> defined(Functions.begin(), Functions.end());
    for (llvm::Function *function : Functions) {
      for (llvm::BasicBlock &block : *function) {
        for (llvm::Instruction &inst : block) {
          auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
          if (call == nullptr || isNotDecRegisterHelperCall(*call)) {
            continue;
          }
          llvm::Function *callee = call->getCalledFunction();
          if (callee == nullptr || defined.count(callee) == 0) {
            continue;
          }
          Calls[function].insert(callee);
          Callers[callee].insert(function);
        }
      }
    }
  }

void Analyzer::collectCrossBlockValues() {
    for (llvm::Function *function : Functions) {
      for (llvm::Instruction &inst : llvm::instructions(function)) {
        llvm::BasicBlock *parent = inst.getParent();
        for (llvm::User *user : inst.users()) {
          auto *userInst = llvm::dyn_cast<llvm::Instruction>(user);
          if (userInst != nullptr && userInst->getParent() != parent) {
            CrossBlockValues.insert(&inst);
            break;
          }
        }
      }
    }
  }

std::vector<std::vector<llvm::Function *>> Analyzer::sccs() const {
    std::vector<std::vector<llvm::Function *>> result;
    std::map<llvm::Function *, unsigned> index;
    std::map<llvm::Function *, unsigned> lowlink;
    std::vector<llvm::Function *> stack;
    std::set<llvm::Function *> onStack;
    unsigned nextIndex = 0;

    std::function<void(llvm::Function *)> visit = [&](llvm::Function *fn) {
      index[fn] = nextIndex;
      lowlink[fn] = nextIndex;
      ++nextIndex;
      stack.push_back(fn);
      onStack.insert(fn);

      auto edgeIt = Calls.find(fn);
      if (edgeIt != Calls.end()) {
        for (llvm::Function *callee : edgeIt->second) {
          if (index.count(callee) == 0) {
            visit(callee);
            lowlink[fn] = std::min(lowlink[fn], lowlink[callee]);
          } else if (onStack.count(callee) != 0) {
            lowlink[fn] = std::min(lowlink[fn], index[callee]);
          }
        }
      }

      if (lowlink[fn] != index[fn]) {
        return;
      }
      std::vector<llvm::Function *> component;
      while (!stack.empty()) {
        llvm::Function *member = stack.back();
        stack.pop_back();
        onStack.erase(member);
        component.push_back(member);
        if (member == fn) {
          break;
        }
      }
      result.push_back(std::move(component));
    };

    for (llvm::Function *function : Functions) {
      if (index.count(function) == 0) {
        visit(function);
      }
    }
    return result;
  }

void Analyzer::runBottomUp() {
    // 效应定点的初始值必须是 identity（⊥），不能是"未知外部调用"的 clobber（⊤）。
    //
    // 自底向上按 SCC 求解时，SCC 内部的调用（自递归、互递归）在第一次
    // solveFunction 时还没有 Effects 条目。旧实现在 transferCall 里只判
    // `Effects.count(callee) != 0`，缺条目就落到 applyUnknownExternalCallEffect
    // （全 clobber）。这会把"有函数体、只是还没算到"和"没有函数体"混为一谈：
    // 从 ⊤ 出发的混沌迭代收敛到最大不动点，而且 clobber 是自洽的
    // （post.MayBeDefined = (callee.P & pre.D) | callee.D，自己代回去仍是全 1），
    // 一旦置顶就再也收不回来。hexx64 FUN_10b230 就是这样：汇编里一条都不写
    // R8/R9/R10/RCX，却因为自递归调用被记成 MayBeDefined=全 1，凭空长出返回槽
    // 和入口寄存器读（Arch2.md 的透传链）。
    //
    // 正确做法：有函数体的函数先按 identity 预置。Cell 的 identity 恰好就是
    // defaultCell（MayBeEntry=全 1、MayBeDefined=MayUseEntry=0），所以一个空的
    // FunctionEffect 就是 identity；applyFunctionEffect 对它是无操作。
    // 这样 SCC 内部调用第一轮按"什么都没做"起步，再由混沌迭代把真实的读写补上，
    // 收敛到最小不动点（may 分析的正确解）。declaration / 间接调用仍然没有条目，
    // 继续走 clobber 路径。
    //
    // 每次 runBottomUp 都要重来：如果复用旧 effect，过宽的读/写会被带进来，
    // 从大值出发是收不回去的。
    Effects.clear();
    CompletedFunctions.clear();
    StackAdjustmentSlots.clear();
    ExternalCallsitesByFunction.clear();
    for (llvm::Function *function : Functions) {
      Effects[function] = FunctionEffect{};
    }

    std::vector<std::vector<llvm::Function *>> components = sccs();
    std::map<llvm::Function *, unsigned> componentOf;
    for (unsigned id = 0; id < components.size(); ++id) {
      for (llvm::Function *function : components[id]) {
        componentOf[function] = id;
      }
    }

    std::set<unsigned> done;
    std::function<void(unsigned)> process = [&](unsigned id) {
      if (done.count(id) != 0) {
        return;
      }
      for (llvm::Function *function : components[id]) {
        auto it = Calls.find(function);
        if (it == Calls.end()) {
          continue;
        }
        for (llvm::Function *callee : it->second) {
          unsigned calleeId = componentOf[callee];
          if (calleeId != id) {
            process(calleeId);
          }
        }
      }

      std::map<llvm::Function *, FunctionFlow> sccFlows;
      bool changed = true;
      while (changed) {
        changed = false;
        for (llvm::Function *function : components[id]) {
          FunctionFlow flow = solveFunction(*function);
          FunctionEffect next = std::move(flow.Effect);
          if (!(Effects[function] == next)) {
            Effects[function] = std::move(next);
            changed = true;
          }
          if (Options.CollectExternalCallsiteEvidence) {
            sccFlows[function] = std::move(flow);
          }
        }
      }
      done.insert(id);
      for (llvm::Function *function : components[id]) {
        CompletedFunctions.insert(function);
      }
      if (Options.CollectExternalCallsiteEvidence) {
        for (llvm::Function *function : components[id]) {
          auto flowIt = sccFlows.find(function);
          if (flowIt == sccFlows.end()) {
            continue;
          }
          collectExternalCallsiteEvidenceForFunction(
              *function, flowIt->second,
              ExternalCallsitesByFunction[function]);
        }
        // 立即释放本 SCC 所有函数的 In/Out 状态，不再跨 SCC 驻留。
        sccFlows.clear();
      }
      if (!Options.RunTopDownLiveness) {
        // 后续不再做活跃性分析/重写时，栈地址分析结果也随 SCC 立即释放。
        for (llvm::Function *function : components[id]) {
          StackAddressAnalyses.erase(function);
        }
      }
    };

    for (unsigned id = 0; id < components.size(); ++id) {
      process(id);
    }
  }

FunctionFlow Analyzer::solveFunction(llvm::Function &function) {
    FunctionFlow flow;
    flow.In[&function.getEntryBlock()].Reachable = true;
    const State emptyState;

    // 工作队列：只重算"前驱出口变了"的块。原来是 while(changed){for each block}，
    // 每轮把所有块从头转移一遍，对长链/大 CFG 是 轮数 × 块数（实测 wolfssl sp_mul
    // 5 轮 × 98 块；每块拷贝一次 State，大函数 1.5ms/次，lighttpd 平均 0.14ms/次）。
    // 转移函数对各 Cell 位是单调的 gen/kill，工作队列在同一个格上做混沌迭代，收敛到
    // 同一个不动点；顺序用 FIFO，和原来的函数序更接近。
    std::deque<llvm::BasicBlock *> worklist;
    llvm::SmallPtrSet<llvm::BasicBlock *, 32> queued;
    auto enqueue = [&](llvm::BasicBlock *block) {
      if (queued.insert(block).second) {
        worklist.push_back(block);
      }
    };
    // 只从入口块开始传播：入口的 Out 第一次必然变化（Reachable=true），
    // 会沿 CFG 依次入队所有可达后继；不可达块从未被访问，不在 In/Out 中。
    // 下游对"不在表中"与"空 State(Reachable=false)"完全等价：joinState 忽略
    // 不可达源；出口收集跳过不在 Out 中的块，空 Out 的 joinState 也是无操作；
    // collectExternalCallsiteEvidenceForFunction 跳过不在 In 中或不可达的块。
    enqueue(&function.getEntryBlock());

    while (!worklist.empty()) {
      llvm::BasicBlock &block = *worklist.front();
      worklist.pop_front();
      queued.erase(&block);
      if (&block != &function.getEntryBlock()) {
        State joined;
        bool hasReachablePred = false;
        for (llvm::BasicBlock *pred : llvm::predecessors(&block)) {
          auto outIt = flow.Out.find(pred);
          if (outIt == flow.Out.end() || !outIt->second.Reachable) {
            continue;
          }
          if (!hasReachablePred) {
            // 第一个可达前驱：joinState 对未初始化 target 就是 target = source。
            joined = outIt->second;
            hasReachablePred = true;
          } else {
            joinState(joined, outIt->second);
          }
        }
        auto oldInIt = flow.In.find(&block);
        auto oldOutIt = flow.Out.find(&block);
        if (oldOutIt != flow.Out.end() && oldInIt != flow.In.end() &&
            oldInIt->second == joined &&
            samePtrSet(oldInIt->second.EntryCopies, joined.EntryCopies) &&
            samePtrSet(oldInIt->second.ConsumedLocals, joined.ConsumedLocals)) {
          // 汇合后的 In 与上次算出 Out 时完全相同：transferBlock 确定性且
          // Out 不会变化，跳过 In 覆盖拷贝与整块重算。判等必须用完整
          // State（含 Origins/StackSlots/ValueOrigins 等），不能改用
          // sameSummaryLattice，否则会漏掉非 summary 字段导致的输出变化。
          continue;
        }
        flow.In.insert_or_assign(&block, std::move(joined));
      }
      auto inIt = flow.In.find(&block);
      State next = transferBlock(block, inIt->second);
      auto outIt = flow.Out.find(&block);
      bool outputChanged =
          outIt == flow.Out.end()
              ? (Options.CollectExternalCallsiteEvidence
                     ? !(emptyState == next)
                     : !emptyState.sameSummaryLattice(next))
              : (Options.CollectExternalCallsiteEvidence
                     ? !(outIt->second == next)
                     : !outIt->second.sameSummaryLattice(next));
      if (outIt == flow.Out.end()) {
        flow.Out.insert_or_assign(&block, std::move(next));
      } else {
        outIt->second = std::move(next);
      }
      if (outputChanged) {
        for (llvm::BasicBlock *succ : llvm::successors(&block)) {
          enqueue(succ);
        }
      }
    }

    State exits;
    bool sawNoReturnExit = false;
    llvm::DenseMap<llvm::GlobalVariable *, Cell> noReturnReads;
    for (llvm::BasicBlock &block : function) {
      auto outIt = flow.Out.find(&block);
      if (outIt == flow.Out.end()) {
        continue;
      }
      const State &out = outIt->second;
      if (llvm::isa<llvm::ReturnInst>(block.getTerminator())) {
        joinState(exits, exitStateWithSavedRegisters(out));
      }
      // 被 error(const_nonzero)、callsite noreturn hint 或 ud2 截断成
      // unreachable 的可达块同样是 noreturn 出口：它后面的代码不会再执行，
      // 必须收集该出口的 MayUseEntry 并把 NoReturn 传播给调用者，否则这类
      // 内部函数会丢掉全部形参与 NoReturn 属性。
      if (out.EndsInNoReturn ||
          (out.Reachable &&
           llvm::isa<llvm::UnreachableInst>(block.getTerminator()))) {
        sawNoReturnExit = true;
        joinMayUseEntryOnly(noReturnReads, out);
      }
    }
    if (exits.Reachable) {
      flow.Effect.Registers = std::move(exits.Cells);
      for (const auto &[global, cell] : noReturnReads) {
        if (cell.MayUseEntry.getBitWidth() == 0 || cell.MayUseEntry.isZero()) {
          continue;
        }
        auto [it, inserted] = flow.Effect.Registers.try_emplace(global);
        if (inserted) {
          it->second = defaultCell(global);
          it->second.MayUseEntry = cell.MayUseEntry;
        } else {
          it->second.MayUseEntry |= cell.MayUseEntry;
        }
      }
    } else if (sawNoReturnExit) {
      flow.Effect.Registers = std::move(noReturnReads);
      flow.Effect.NoReturn = true;
    }
    // 出口收集只用 Out，已在此完成；collectExternalCallsiteEvidenceForFunction
    // 只读 In、从不读 Out；不需要调用点证据时 In 也不会再被读。
    flow.Out.clear();
    if (!Options.CollectExternalCallsiteEvidence) {
      flow.In.clear();
    }
    return flow;
  }

const NativeExternalCallShape *
  Analyzer::externalCallShape(const llvm::CallBase &call) const {
    auto callsiteIt = Options.ExternalCallsiteShapes.find(&call);
    if (callsiteIt != Options.ExternalCallsiteShapes.end()) {
      return &callsiteIt->second;
    }
    llvm::Function *callee = call.getCalledFunction();
    if (callee == nullptr) {
      return nullptr;
    }
    auto shapeIt = Options.ExternalCallShapes.find(callee->getName().str());
    return shapeIt == Options.ExternalCallShapes.end() ? nullptr
                                                       : &shapeIt->second;
  }

bool Analyzer::isUnknownExternalCall(const llvm::CallBase &call) const {
    llvm::Function *callee = call.getCalledFunction();
    if (callee != nullptr &&
        (!callee->isDeclaration() || callee->isIntrinsic())) {
      return false;
    }
    if (isNotDecRegisterHelperCall(call)) {
      return false;
    }
    return externalCallShape(call) == nullptr;
  }

const NativeExternalCallShape *
  Analyzer::knownVarArgExternalShape(const llvm::CallBase &call) const {
    llvm::Function *callee = call.getCalledFunction();
    if (callee == nullptr || callee->isIntrinsic()) {
      return nullptr;
    }
    auto shapeIt = Options.ExternalCallShapes.find(callee->getName().str());
    if (shapeIt == Options.ExternalCallShapes.end() ||
        !shapeIt->second.VarArg) {
      return nullptr;
    }
    return &shapeIt->second;
  }

bool Analyzer::loadValueIsMovedAway(const llvm::LoadInst &load) const {
    llvm::SmallVector<const llvm::Value *, 8> worklist{&load};
    llvm::SmallPtrSet<const llvm::Value *, 8> seen;
    unsigned budget = 16;
    while (!worklist.empty() && budget-- != 0) {
      const llvm::Value *value = worklist.pop_back_val();
      if (!seen.insert(value).second) {
        continue;
      }
      for (const llvm::User *user : value->users()) {
        if (llvm::isa<llvm::StoreInst>(user)) {
          return true;
        }
        if (auto *cast = llvm::dyn_cast<llvm::CastInst>(user)) {
          worklist.push_back(cast);
        }
      }
    }
    return false;
  }

bool Analyzer::registerValuePendingAtCall(const llvm::GlobalVariable &global,
                                  const llvm::CallBase &call) const {
    const llvm::BasicBlock *block = call.getParent();
    if (block == nullptr) {
      return true;
    }
    for (auto it = call.getIterator(); it != block->begin();) {
      --it;
      const llvm::Instruction &instruction = *it;
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&instruction)) {
        if (load->getPointerOperand()->stripPointerCasts() == &global) {
          if (!loadValueIsMovedAway(*load)) {
            continue;
          }
          return false;
        }
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&instruction)) {
        if (store->getPointerOperand()->stripPointerCasts() == &global) {
          return true;
        }
      }
    }
    return true;
  }

const FunctionLiveness Analyzer::EmptyLiveness = {};

} // namespace notdec::bin2llvm
