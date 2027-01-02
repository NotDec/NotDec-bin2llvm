#include "notdec-bin2llvm/passes/register/NativeLocalRegisterSSA.h"

#include "RegisterEliminationInternal.h"

#include "notdec-bin2llvm/core/NativePipelineSpec.h"
#include "notdec-bin2llvm/intrinsics/NativeSysRegIntrinsic.h"
#include "notdec-bin2llvm/passes/stack/NativeSpillReloadForward.h"
#include "notdec-bin2llvm/passes/stack/NativeStackCanaryCleanup.h"
#include "notdec-bin2llvm/passes/vararg/NativeVarArgRewrite.h"

#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/CGSCCPassManager.h"
#include "llvm/Analysis/LoopAnalysisManager.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/ConstantRange.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PassManager.h"
#include "llvm/IR/Verifier.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/TypeSize.h"
#include "llvm/Support/raw_ostream.h"

#include <chrono>
#include <cstdlib>
#include <algorithm>
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/InstCombine/InstCombine.h"
#include "llvm/Transforms/Scalar/BDCE.h"
#include "llvm/Transforms/Scalar/SimplifyCFG.h"
#include "llvm/Transforms/Utils/Local.h"

#include <map>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace notdec::bin2llvm {

namespace {

bool localTimingEnabled() { return std::getenv("NOTDEC_TIMING") != nullptr; }

double localSecondsSince(std::chrono::steady_clock::time_point start) {
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - start)
      .count();
}

void printLocalTiming(llvm::StringRef what, double seconds) {
  if (localTimingEnabled()) {
    llvm::errs() << "[timing] local-register-ssa " << what << ": "
                 << llvm::format("%.2f", seconds) << " s\n";
  }
}

std::optional<NativeRegisterCallInputSlot>
callInputSlotForHintParam(const NativeRegisterSlotSpec &spec,
                          const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
                          llvm::Module &module) {
  std::optional<NativeSignatureSlot> slot =
      explicitRegisterSlot(spec, units, module);
  if (!slot) {
    return std::nullopt;
  }
  return callInputSlot(*slot);
}

// 用户标注的 noreturn 调用点：和已知外部原型一样截断其后继。
bool truncateCallsiteHintNoReturnCalls(
    llvm::Module &module, llvm::ArrayRef<NativeCallsiteHint> hints) {
  std::vector<std::pair<llvm::Instruction *, llvm::Function *>> work;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::BasicBlock &block : function) {
      for (llvm::Instruction &inst : block) {
        auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
        if (call == nullptr || call->getNextNode() == nullptr) {
          continue;
        }
        const NativeCallsiteHint *hint =
            findNativeCallsiteHint(*call, hints);
        if (hint == nullptr || !hint->NoReturn.has_value() ||
            !*hint->NoReturn) {
          continue;
        }
        work.push_back({call->getNextNode(), &function});
        break;
      }
    }
  }
  std::set<llvm::Function *> changedFunctions;
  for (auto [truncatePoint, function] : work) {
    llvm::changeToUnreachable(truncatePoint);
    changedFunctions.insert(function);
  }
  for (llvm::Function *function : changedFunctions) {
    llvm::removeUnreachableBlocks(*function);
  }
  return !work.empty();
}

// 把逐调用点的变参个数固化成临时 metadata，供只读 Phase 2 与 Phase 3 消费。
// 缺省的一侧用 -1 表示不限制。
void attachCallsiteVarArgHintMetadata(
    llvm::Module &module, llvm::ArrayRef<NativeCallsiteHint> hints) {
  llvm::LLVMContext &context = module.getContext();
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr) {
        continue;
      }
      const NativeCallsiteHint *hint = findNativeCallsiteHint(*call, hints);
      if (hint == nullptr ||
          (!hint->VarArgIntArgs.has_value() &&
           !hint->VarArgFloatArgs.has_value())) {
        continue;
      }
      int64_t intCount =
          hint->VarArgIntArgs ? static_cast<int64_t>(*hint->VarArgIntArgs) : -1;
      int64_t floatCount = hint->VarArgFloatArgs
                               ? static_cast<int64_t>(*hint->VarArgFloatArgs)
                               : -1;
      llvm::Type *i64 = llvm::Type::getInt64Ty(context);
      llvm::Metadata *fields[] = {
          llvm::ConstantAsMetadata::get(
              llvm::ConstantInt::get(i64, intCount, /*isSigned=*/true)),
          llvm::ConstantAsMetadata::get(
              llvm::ConstantInt::get(i64, floatCount, /*isSigned=*/true)),
      };
      call->setMetadata("notdec.callsite_vararg_hint",
                        llvm::MDNode::get(context, fields));
    }
  }
}

// 在局部 range SSA 清理 @RSP 读写之前，把每个可分析调用点的当前 SP
// 相对 notdec_stack.native 的字节偏移固化成临时 metadata。Phase 2/3 只
// 看到清理后的 IR，无法再重建该偏移；没有它时 ABI 栈实参槽会被错误地
// 映射到 native frame+0。
void captureCallsiteStackPointerOffsets(llvm::Module &module,
                                        llvm::StringRef stackPointerName,
                                        llvm::DenseSet<llvm::CallBase *>
                                            &dynamicSpCallsites) {
  if (stackPointerName.empty()) {
    return;
  }
  llvm::GlobalVariable *stackPointer =
      findNativeStackPointerGlobal(module, stackPointerName);
  if (stackPointer == nullptr) {
    return;
  }
  llvm::Type *i64 = llvm::Type::getInt64Ty(module.getContext());
  for (llvm::Function &function : module) {
    if (function.isDeclaration() || function.empty()) {
      continue;
    }
    // 叶函数没有可分析的调用点，没必要为它建整函数的栈地址定点；函数内
    // 没有写过 SP（直接 store 或 partial_write）时动态 SP 不存在，也不登记。
    bool hasCall = false;
    bool hasStackPointerStore = false;
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
        if (isAnalyzableCall(*call)) {
          hasCall = true;
        }
        if (std::optional<NativeRegisterPartialWriteInfo> partial =
                parseNativeRegisterPartialWrite(*call);
            partial && partial->Global == stackPointer) {
          hasStackPointerStore = true;
        }
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        if (store->getPointerOperand()->stripPointerCasts() ==
            stackPointer) {
          hasStackPointerStore = true;
        }
      }
    }
    if (!hasCall) {
      continue;
    }
    std::optional<std::pair<llvm::AllocaInst *, int64_t>> frame =
        nativeFrameOrigin(function);
    // nativeFrameOrigin 把 alloca 起点定位在 EntrySP - frameSize。
    int64_t frameSize = frame ? -frame->second : 0;
    if (!frame || frameSize <= 0) {
      // 没有静态栈帧时，SP 被写过即意味着当前 SP 是动态值：所有可分析
      // 调用点都登记为动态，由 builder 发 callsite_sp 锚点固化 SP SSA 值。
      if (hasStackPointerStore) {
        for (llvm::Instruction &inst : llvm::instructions(function)) {
          auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
          if (call == nullptr || !isAnalyzableCall(*call)) {
            continue;
          }
          // NativeStackFrame 已为 DRAP 对齐帧调用点固化精确的 aligned
          // 偏移；保留该 metadata，绝不能当作动态 SP 调用点覆盖。
          if (std::optional<NativeCallsiteSpInfo> spInfo =
                  readNativeCallsiteSpInfo(*call);
              spInfo && spInfo->Aligned) {
            continue;
          }
          dynamicSpCallsites.insert(call);
        }
      }
      continue;
    }
    NativeStackAddressAnalysis analysis(function, stackPointer,
                                        stackPointerName);
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr || !isAnalyzableCall(*call)) {
        continue;
      }
      // 对齐帧调用点由 NativeStackFrame 固化的 `!notdec.callsite_sp_offset`
      // 二元 metadata 表达；保留原样且不登记为动态 SP 调用点。
      if (std::optional<NativeCallsiteSpInfo> spInfo =
              readNativeCallsiteSpInfo(*call);
          spInfo && spInfo->Aligned) {
        continue;
      }
      std::optional<NativeStackAddress> address =
          analysis.stackPointerBefore(*call);
      bool resolved = false;
      int64_t frameOffset = 0;
      if (address) {
        if (address->Kind == NativeStackAddressKind::NativeFrame) {
          // 其它 alloca 的偏移不能套到本函数的 notdec_stack.native 上。
          if (address->Base == frame->first) {
            frameOffset = address->Offset;
            resolved = true;
          }
        } else if (address->Kind ==
                   NativeStackAddressKind::EntryStackPointer) {
          // frame 覆盖 [EntrySP - frameSize, EntrySP)，入口偏移 entryOff
          // 对应的帧内偏移是 entryOff + frameSize。
          frameOffset = address->Offset - frame->second;
          resolved = true;
        }
      }
      if (resolved && frameOffset >= 0 && frameOffset < frameSize) {
        llvm::Metadata *fields[] = {llvm::ConstantAsMetadata::get(
            llvm::ConstantInt::get(i64, frameOffset))};
        call->setMetadata("notdec.callsite_sp_offset",
                          llvm::MDNode::get(module.getContext(), fields));
        continue;
      }
      // 解析不到合法静态帧偏移（动态 SP / 越界）且 SP 被写过：登记为动态
      // 调用点，后续由 builder 固化调用瞬间的 SP SSA 值。
      if (hasStackPointerStore) {
        dynamicSpCallsites.insert(call);
      }
    }
  }
}

// ---- 相关分支边线程化（correlated branch edge threading）----
// 针对 notdec.reg.entry.* 派生 PHI 入边的不可行路径：若 PredBB -> MergeBB
// 这条边上运行时必然走向守卫分支的 TakenBB，且该 entry 派生值只流向
// UntakenBB（在克隆路径上变死），则克隆直链 B_0..B_k 为 C_0..C_k、把
// C_k 直接接到 TakenBB，并让 PredBB 改走克隆链，从而让后续 BDCE 删掉
// 无人使用的 entry 值。所有护栏见 logs/20261211-14 §4.1；证明路径只允许
// 有界回溯（深度 <= 2、前驱 1..8、无环），不满足即放弃，保守 sound。

struct CorrelatedCmp {
  llvm::Value *Subject = nullptr;
  llvm::ICmpInst::Predicate Pred = llvm::ICmpInst::ICMP_EQ;
  llvm::ConstantInt *Constant = nullptr;
  bool Valid = false;
};

llvm::ICmpInst::Predicate correlatedSwapCmpPred(
    llvm::ICmpInst::Predicate pred) {
  switch (pred) {
  case llvm::ICmpInst::ICMP_EQ: return llvm::ICmpInst::ICMP_EQ;
  case llvm::ICmpInst::ICMP_NE: return llvm::ICmpInst::ICMP_NE;
  case llvm::ICmpInst::ICMP_UGT: return llvm::ICmpInst::ICMP_ULT;
  case llvm::ICmpInst::ICMP_UGE: return llvm::ICmpInst::ICMP_ULE;
  case llvm::ICmpInst::ICMP_ULT: return llvm::ICmpInst::ICMP_UGT;
  case llvm::ICmpInst::ICMP_ULE: return llvm::ICmpInst::ICMP_UGE;
  case llvm::ICmpInst::ICMP_SGT: return llvm::ICmpInst::ICMP_SLT;
  case llvm::ICmpInst::ICMP_SGE: return llvm::ICmpInst::ICMP_SLE;
  case llvm::ICmpInst::ICMP_SLT: return llvm::ICmpInst::ICMP_SGT;
  case llvm::ICmpInst::ICMP_SLE: return llvm::ICmpInst::ICMP_SGE;
  default: return pred;
  }
}

// 把条件规整成 Subject <Pred> Constant（常量可交换到右侧）；
// 直接 i1 条件等价于 Subject == true。规整不出则 Valid=false。
CorrelatedCmp correlatedNormalizeCondition(llvm::Value *condition) {
  CorrelatedCmp result;
  if (condition == nullptr) {
    return result;
  }
  if (auto *icmp = llvm::dyn_cast<llvm::ICmpInst>(condition)) {
    llvm::Value *lhs = icmp->getOperand(0);
    llvm::Value *rhs = icmp->getOperand(1);
    auto *lhsConst = llvm::dyn_cast<llvm::ConstantInt>(lhs);
    auto *rhsConst = llvm::dyn_cast<llvm::ConstantInt>(rhs);
    if (rhsConst != nullptr) {
      result.Subject = lhs;
      result.Pred = icmp->getPredicate();
      result.Constant = rhsConst;
      result.Valid = true;
    } else if (lhsConst != nullptr) {
      result.Subject = rhs;
      result.Pred = correlatedSwapCmpPred(icmp->getPredicate());
      result.Constant = lhsConst;
      result.Valid = true;
    }
    return result;
  }
  if (condition->getType()->isIntegerTy(1)) {
    result.Subject = condition;
    result.Pred = llvm::ICmpInst::ICMP_EQ;
    result.Constant = llvm::ConstantInt::getTrue(condition->getContext());
    result.Valid = true;
  }
  return result;
}

// 已知 Subject 落在 KnownRegion 内时，目标谓词是否恒真/恒假。
std::optional<bool> correlatedImplication(
    const llvm::ConstantRange &knownRegion,
    llvm::ICmpInst::Predicate targetPred, const llvm::APInt &targetConst) {
  if (knownRegion.getBitWidth() != targetConst.getBitWidth()) {
    return std::nullopt;
  }
  if (knownRegion.isEmptySet()) {
    return true; // 该路径不可行，任意结论都 sound；取真避免无谓放弃。
  }
  llvm::ConstantRange targetRegion =
      llvm::ConstantRange::makeExactICmpRegion(targetPred, targetConst);
  if (targetRegion.contains(knownRegion)) {
    return true;
  }
  if (knownRegion.intersectWith(targetRegion).isEmptySet()) {
    return false;
  }
  return std::nullopt;
}

bool correlatedEvalCmpOnConstant(llvm::ICmpInst::Predicate pred,
                                 const llvm::APInt &constant,
                                 const llvm::APInt &subjectValue) {
  llvm::ConstantRange region =
      llvm::ConstantRange::makeExactICmpRegion(pred, constant);
  return region.contains(subjectValue);
}

bool correlatedIsEntryBoundaryValue(llvm::Value *value) {
  auto *call = llvm::dyn_cast_or_null<llvm::CallBase>(value);
  if (call == nullptr) {
    return false;
  }
  std::optional<NativeRegisterBoundaryInfo> info =
      parseNativeRegisterBoundary(*call);
  return info.has_value() &&
         info->Kind == NativeRegisterBoundaryKind::Entry;
}

// 支配条件驱动位扫描零源守卫化简：若 select(icmp eq src, 0, old, new) 所在块
// 的支配路径已经蕴含 src != 0（或 src == 0），则 select 条件在该点恒为常量，
// 可直接用选定臂替换 select。只替换 select 本身，绝不改写条件 icmp 的其它
// 使用。路径事实仅来自 domTree 祖先块上"唯一前驱 + 条件分支"的边条件，
// 深度受限，任何冲突或不满足形态都保守放弃。
bool simplifyDominatedBitscanZeroGuards(llvm::Function &function) {
  llvm::SmallVector<llvm::SelectInst *, 16> candidates;
  for (llvm::BasicBlock &block : function) {
    for (llvm::Instruction &inst : block) {
      auto *select = llvm::dyn_cast<llvm::SelectInst>(&inst);
      if (select == nullptr) {
        continue;
      }
      auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(select->getCondition());
      if (cmp == nullptr || !cmp->isEquality()) {
        continue;
      }
      llvm::Value *lhs = cmp->getOperand(0);
      llvm::Value *rhs = cmp->getOperand(1);
      llvm::Value *subject = nullptr;
      if (auto *constant = llvm::dyn_cast<llvm::ConstantInt>(lhs);
          constant != nullptr && constant->isZero()) {
        subject = rhs;
      } else if (auto *constant = llvm::dyn_cast<llvm::ConstantInt>(rhs);
                 constant != nullptr && constant->isZero()) {
        subject = lhs;
      } else {
        continue;
      }
      if (subject == nullptr || !subject->getType()->isIntegerTy()) {
        continue;
      }
      candidates.push_back(select);
    }
  }
  if (candidates.empty()) {
    return false;
  }
  llvm::DominatorTree domTree(function);
  bool changed = false;
  for (llvm::SelectInst *select : candidates) {
    // 前序候选可能已擦除某个 select 并 RAUW 更新了这里的 cmp 操作数，
    // 因此每次从当前 select 条件重新读取 cmp 与 subject，避免缓存悬垂。
    auto *cmp = llvm::dyn_cast<llvm::ICmpInst>(select->getCondition());
    if (cmp == nullptr || !cmp->isEquality()) {
      continue;
    }
    llvm::Value *lhs = cmp->getOperand(0);
    llvm::Value *rhs = cmp->getOperand(1);
    llvm::Value *subject = nullptr;
    if (auto *constant = llvm::dyn_cast<llvm::ConstantInt>(lhs);
        constant != nullptr && constant->isZero()) {
      subject = rhs;
    } else if (auto *constant = llvm::dyn_cast<llvm::ConstantInt>(rhs);
               constant != nullptr && constant->isZero()) {
      subject = lhs;
    } else {
      continue;
    }
    if (subject == nullptr || !subject->getType()->isIntegerTy()) {
      continue;
    }
    llvm::BasicBlock *selectBlock = select->getParent();
    if (!domTree.isReachableFromEntry(selectBlock)) {
      continue;
    }

    llvm::DenseMap<llvm::Value *, llvm::APInt> knownEq;
    llvm::DenseMap<llvm::Value *, llvm::SmallVector<llvm::APInt, 2>> knownNe;
    bool consistent = true;

    auto insertNe = [&](llvm::Value *value, const llvm::APInt &constant) {
      if (!consistent) {
        return false;
      }
      if (value == nullptr || !value->getType()->isIntegerTy()) {
        return true;
      }
      if (!llvm::isa<llvm::Instruction>(value) &&
          !llvm::isa<llvm::Argument>(value)) {
        return true;
      }
      unsigned width = value->getType()->getIntegerBitWidth();
      if (constant.getBitWidth() != width) {
        return true;
      }
      auto eqIt = knownEq.find(value);
      if (eqIt != knownEq.end() && eqIt->second == constant) {
        consistent = false;
        return false;
      }
      auto &list = knownNe[value];
      for (const llvm::APInt &existing : list) {
        if (existing == constant) {
          return true;
        }
      }
      list.push_back(constant);
      return true;
    };
    auto insertEq = [&](llvm::Value *value, const llvm::APInt &constant) {
      if (!consistent) {
        return false;
      }
      if (value == nullptr || !value->getType()->isIntegerTy()) {
        return true;
      }
      if (!llvm::isa<llvm::Instruction>(value) &&
          !llvm::isa<llvm::Argument>(value)) {
        return true;
      }
      unsigned width = value->getType()->getIntegerBitWidth();
      if (constant.getBitWidth() != width) {
        return true;
      }
      auto eqIt = knownEq.find(value);
      if (eqIt != knownEq.end()) {
        if (eqIt->second != constant) {
          consistent = false;
          return false;
        }
      } else {
        auto neIt = knownNe.find(value);
        if (neIt != knownNe.end()) {
          for (const llvm::APInt &existing : neIt->second) {
            if (existing == constant) {
              consistent = false;
              return false;
            }
          }
        }
        knownEq[value] = constant;
      }
      if (!constant.isZero()) {
        return insertNe(value, llvm::APInt::getZero(constant.getBitWidth()));
      }
      return true;
    };
    auto recordEqOrNe = [&](llvm::Value *value, bool isEq,
                            const llvm::APInt &constant) {
      auto record = [&](llvm::Value *target, const llvm::APInt &c) {
        return isEq ? insertEq(target, c) : insertNe(target, c);
      };
      if (!record(value, constant)) {
        return false;
      }
      auto *bin = llvm::dyn_cast<llvm::BinaryOperator>(value);
      if (bin == nullptr) {
        return true;
      }
      llvm::Instruction::BinaryOps opcode = bin->getOpcode();
      if (opcode != llvm::Instruction::Add &&
          opcode != llvm::Instruction::Sub) {
        return true;
      }
      llvm::Value *opLhs = bin->getOperand(0);
      llvm::Value *opRhs = bin->getOperand(1);
      unsigned width = constant.getBitWidth();
      if (!opLhs->getType()->isIntegerTy() ||
          static_cast<unsigned>(opLhs->getType()->getIntegerBitWidth()) !=
              width) {
        return true;
      }
      llvm::Value *subjectValue = nullptr;
      llvm::APInt transformed = constant;
      if (opcode == llvm::Instruction::Add) {
        if (auto *k = llvm::dyn_cast<llvm::ConstantInt>(opRhs);
            k != nullptr && k->getBitWidth() == width) {
          subjectValue = opLhs;
          transformed = constant - k->getValue();
        } else if (auto *k = llvm::dyn_cast<llvm::ConstantInt>(opLhs);
                   k != nullptr && k->getBitWidth() == width) {
          subjectValue = opRhs;
          transformed = constant - k->getValue();
        } else {
          return true;
        }
      } else {
        if (auto *k = llvm::dyn_cast<llvm::ConstantInt>(opRhs);
            k != nullptr && k->getBitWidth() == width) {
          subjectValue = opLhs;
          transformed = constant + k->getValue();
        } else if (auto *k = llvm::dyn_cast<llvm::ConstantInt>(opLhs);
                   k != nullptr && k->getBitWidth() == width) {
          subjectValue = opRhs;
          transformed = k->getValue() - constant;
        } else {
          return true;
        }
      }
      if (subjectValue == nullptr) {
        return true;
      }
      return record(subjectValue, transformed);
    };
    auto recordEdgeCondition = [&](llvm::Value *condition, bool edgeTrue) {
      auto *edgeCmp = llvm::dyn_cast<llvm::ICmpInst>(condition);
      if (edgeCmp == nullptr ||
          !edgeCmp->getOperand(0)->getType()->isIntegerTy()) {
        return true;
      }
      llvm::ICmpInst::Predicate pred = edgeCmp->getPredicate();
      if (!edgeTrue) {
        pred = llvm::ICmpInst::getInversePredicate(pred);
      }
      llvm::Value *edgeLhs = edgeCmp->getOperand(0);
      llvm::Value *edgeRhs = edgeCmp->getOperand(1);
      auto *lhsConst = llvm::dyn_cast<llvm::ConstantInt>(edgeLhs);
      auto *rhsConst = llvm::dyn_cast<llvm::ConstantInt>(edgeRhs);
      if (rhsConst == nullptr && lhsConst != nullptr) {
        std::swap(edgeLhs, edgeRhs);
        std::swap(lhsConst, rhsConst);
        pred = llvm::ICmpInst::getSwappedPredicate(pred);
      }
      if (rhsConst == nullptr || lhsConst != nullptr) {
        return true;
      }
      const llvm::APInt &constant = rhsConst->getValue();
      switch (pred) {
      case llvm::ICmpInst::ICMP_EQ:
        return recordEqOrNe(edgeLhs, /*isEq=*/true, constant);
      case llvm::ICmpInst::ICMP_NE:
        return recordEqOrNe(edgeLhs, /*isEq=*/false, constant);
      case llvm::ICmpInst::ICMP_UGT:
      case llvm::ICmpInst::ICMP_SGT:
      case llvm::ICmpInst::ICMP_SLT:
        if (constant.isZero()) {
          return insertNe(edgeLhs, llvm::APInt::getZero(constant.getBitWidth()));
        }
        return true;
      default:
        return true;
      }
    };

    llvm::BasicBlock *block = selectBlock;
    unsigned domDepth = 0;
    constexpr unsigned kMaxDomWalkDepth = 64;
    while (consistent && block != nullptr &&
           block != &function.getEntryBlock() &&
           domDepth < kMaxDomWalkDepth) {
      if (llvm::BasicBlock *pred = block->getSinglePredecessor()) {
        if (pred != block) {
          if (auto *branch =
                  llvm::dyn_cast<llvm::BranchInst>(pred->getTerminator());
              branch != nullptr && branch->isConditional() &&
              branch->getSuccessor(0) != branch->getSuccessor(1)) {
            bool edgeTrue = branch->getSuccessor(0) == block;
            if (!recordEdgeCondition(branch->getCondition(), edgeTrue)) {
              break;
            }
          }
        }
      }
      auto *node = domTree.getNode(block);
      auto *idom = node == nullptr ? nullptr : node->getIDom();
      llvm::BasicBlock *parentBlock =
          idom == nullptr ? nullptr : idom->getBlock();
      if (parentBlock == nullptr || parentBlock == block) {
        break;
      }
      block = parentBlock;
      ++domDepth;
    }
    if (!consistent) {
      continue;
    }

    auto knownNeContains = [&](llvm::Value *value,
                               const llvm::APInt &constant) {
      if (value == nullptr) {
        return false;
      }
      auto it = knownNe.find(value);
      if (it == knownNe.end()) {
        return false;
      }
      for (const llvm::APInt &existing : it->second) {
        if (existing == constant) {
          return true;
        }
      }
      return false;
    };
    auto evalKnownConst = [&](auto &&self, llvm::Value *value, unsigned depth)
        -> std::optional<llvm::APInt> {
      if (value == nullptr || depth > 8 ||
          !value->getType()->isIntegerTy()) {
        return std::nullopt;
      }
      if (auto *constant = llvm::dyn_cast<llvm::ConstantInt>(value)) {
        return constant->getValue();
      }
      auto eqIt = knownEq.find(value);
      if (eqIt != knownEq.end()) {
        return eqIt->second;
      }
      if (depth == 8) {
        return std::nullopt;
      }
      if (auto *icmp = llvm::dyn_cast<llvm::ICmpInst>(value)) {
        auto lhsConst = self(self, icmp->getOperand(0), depth + 1);
        auto rhsConst = self(self, icmp->getOperand(1), depth + 1);
        if (lhsConst && rhsConst) {
          if (lhsConst->getBitWidth() != rhsConst->getBitWidth()) {
            return std::nullopt;
          }
          bool result = llvm::ICmpInst::compare(*lhsConst, *rhsConst,
                                                icmp->getPredicate());
          return llvm::APInt(1, result ? 1 : 0);
        }
        if (llvm::ICmpInst::isEquality(icmp->getPredicate())) {
          bool isNe = icmp->getPredicate() == llvm::ICmpInst::ICMP_NE;
          if (lhsConst &&
              knownNeContains(icmp->getOperand(1), *lhsConst)) {
            return llvm::APInt(1, isNe ? 1 : 0);
          }
          if (rhsConst &&
              knownNeContains(icmp->getOperand(0), *rhsConst)) {
            return llvm::APInt(1, isNe ? 1 : 0);
          }
        }
        return std::nullopt;
      }
      if (auto *sext = llvm::dyn_cast<llvm::SExtInst>(value)) {
        auto operand = self(self, sext->getOperand(0), depth + 1);
        if (!operand) {
          return std::nullopt;
        }
        unsigned dstWidth = sext->getType()->getIntegerBitWidth();
        if (operand->getBitWidth() > dstWidth) {
          return std::nullopt;
        }
        return operand->sext(dstWidth);
      }
      if (auto *zext = llvm::dyn_cast<llvm::ZExtInst>(value)) {
        auto operand = self(self, zext->getOperand(0), depth + 1);
        if (!operand) {
          return std::nullopt;
        }
        unsigned dstWidth = zext->getType()->getIntegerBitWidth();
        if (operand->getBitWidth() > dstWidth) {
          return std::nullopt;
        }
        return operand->zext(dstWidth);
      }
      if (auto *trunc = llvm::dyn_cast<llvm::TruncInst>(value)) {
        auto operand = self(self, trunc->getOperand(0), depth + 1);
        if (!operand) {
          return std::nullopt;
        }
        unsigned dstWidth = trunc->getType()->getIntegerBitWidth();
        if (operand->getBitWidth() < dstWidth) {
          return std::nullopt;
        }
        return operand->trunc(dstWidth);
      }
      if (auto *bin = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
        auto lhsConst = self(self, bin->getOperand(0), depth + 1);
        auto rhsConst = self(self, bin->getOperand(1), depth + 1);
        if (!lhsConst || !rhsConst ||
            lhsConst->getBitWidth() != rhsConst->getBitWidth() ||
            static_cast<unsigned>(bin->getType()->getIntegerBitWidth()) !=
                lhsConst->getBitWidth()) {
          return std::nullopt;
        }
        switch (bin->getOpcode()) {
        case llvm::Instruction::Add:
          return *lhsConst + *rhsConst;
        case llvm::Instruction::Sub:
          return *lhsConst - *rhsConst;
        case llvm::Instruction::And:
          return *lhsConst & *rhsConst;
        case llvm::Instruction::Or:
          return *lhsConst | *rhsConst;
        case llvm::Instruction::Xor:
          return *lhsConst ^ *rhsConst;
        default:
          return std::nullopt;
        }
      }
      if (auto *innerSelect = llvm::dyn_cast<llvm::SelectInst>(value)) {
        auto condition =
            self(self, innerSelect->getCondition(), depth + 1);
        if (!condition) {
          return std::nullopt;
        }
        return condition->getBoolValue()
                   ? self(self, innerSelect->getTrueValue(), depth + 1)
                   : self(self, innerSelect->getFalseValue(), depth + 1);
      }
      return std::nullopt;
    };
    auto proveNonZero = [&](auto &&self, llvm::Value *value,
                            unsigned depth) -> bool {
      if (value == nullptr || depth > 8 ||
          !value->getType()->isIntegerTy()) {
        return false;
      }
      if (auto constant = evalKnownConst(evalKnownConst, value, depth)) {
        return !constant->isZero();
      }
      unsigned width = value->getType()->getIntegerBitWidth();
      if (knownNeContains(value, llvm::APInt::getZero(width))) {
        return true;
      }
      if (depth == 8) {
        return false;
      }
      if (auto *bin = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
        switch (bin->getOpcode()) {
        case llvm::Instruction::Add:
        case llvm::Instruction::Or:
        case llvm::Instruction::Xor: {
          if (auto constant = evalKnownConst(
                  evalKnownConst, bin->getOperand(0), depth + 1);
              constant && constant->isZero()) {
            return self(self, bin->getOperand(1), depth + 1);
          }
          if (auto constant = evalKnownConst(
                  evalKnownConst, bin->getOperand(1), depth + 1);
              constant && constant->isZero()) {
            return self(self, bin->getOperand(0), depth + 1);
          }
          return false;
        }
        case llvm::Instruction::Sub: {
          if (auto constant = evalKnownConst(
                  evalKnownConst, bin->getOperand(1), depth + 1);
              constant && constant->isZero()) {
            return self(self, bin->getOperand(0), depth + 1);
          }
          return false;
        }
        default:
          return false;
        }
      }
      if (auto *zext = llvm::dyn_cast<llvm::ZExtInst>(value)) {
        return self(self, zext->getOperand(0), depth + 1);
      }
      if (auto *sext = llvm::dyn_cast<llvm::SExtInst>(value)) {
        return self(self, sext->getOperand(0), depth + 1);
      }
      if (auto *innerSelect = llvm::dyn_cast<llvm::SelectInst>(value)) {
        auto condition =
            evalKnownConst(evalKnownConst, innerSelect->getCondition(),
                           depth + 1);
        if (!condition) {
          return false;
        }
        return self(self,
                    condition->getBoolValue()
                        ? innerSelect->getTrueValue()
                        : innerSelect->getFalseValue(),
                    depth + 1);
      }
      return false;
    };

    std::optional<bool> cmpValue;
    if (auto subjectConst = evalKnownConst(evalKnownConst, subject, 0)) {
      bool isEq = cmp->getPredicate() == llvm::ICmpInst::ICMP_EQ;
      cmpValue = isEq ? subjectConst->isZero() : !subjectConst->isZero();
    } else if (proveNonZero(proveNonZero, subject, 0)) {
      cmpValue = cmp->getPredicate() == llvm::ICmpInst::ICMP_NE;
    }
    if (!cmpValue.has_value()) {
      continue;
    }
    llvm::Value *liveArm =
        *cmpValue ? select->getTrueValue() : select->getFalseValue();
    if (liveArm == nullptr) {
      continue;
    }
    select->replaceAllUsesWith(liveArm);
    select->eraseFromParent();
    changed = true;
  }
  return changed;
}

// entry 派生判定：穿透 Cast / 含常量操作数的 BinaryOperator /
// ExtractValue / ExtractElement / Select，深度上限 8。
bool correlatedIsEntryDerived(llvm::Value *value, unsigned depth) {
  if (value == nullptr || depth == 0) {
    return false;
  }
  if (correlatedIsEntryBoundaryValue(value)) {
    return true;
  }
  if (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
    return correlatedIsEntryDerived(cast->getOperand(0), depth - 1);
  }
  if (auto *bin = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
    bool hasConstantOperand =
        llvm::isa<llvm::Constant>(bin->getOperand(0)) ||
        llvm::isa<llvm::Constant>(bin->getOperand(1));
    if (!hasConstantOperand) {
      return false;
    }
    return correlatedIsEntryDerived(bin->getOperand(0), depth - 1) ||
           correlatedIsEntryDerived(bin->getOperand(1), depth - 1);
  }
  if (auto *extract = llvm::dyn_cast<llvm::ExtractValueInst>(value)) {
    return correlatedIsEntryDerived(extract->getAggregateOperand(),
                                      depth - 1);
  }
  if (auto *extract = llvm::dyn_cast<llvm::ExtractElementInst>(value)) {
    return correlatedIsEntryDerived(extract->getVectorOperand(), depth - 1);
  }
  if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
    return correlatedIsEntryDerived(select->getTrueValue(), depth - 1) ||
           correlatedIsEntryDerived(select->getFalseValue(), depth - 1);
  }
  return false;
}

std::vector<llvm::BasicBlock *> correlatedDistinctPreds(
    llvm::BasicBlock *block) {
  std::vector<llvm::BasicBlock *> result;
  llvm::SmallPtrSet<llvm::BasicBlock *, 16> seen;
  for (llvm::BasicBlock *pred : llvm::predecessors(block)) {
    if (pred != nullptr && seen.insert(pred).second) {
      result.push_back(pred);
    }
  }
  return result;
}

unsigned correlatedEdgeCount(llvm::BasicBlock *from, llvm::BasicBlock *to) {
  llvm::Instruction *term = from->getTerminator();
  if (term == nullptr) {
    return 0;
  }
  unsigned count = 0;
  for (unsigned i = 0, e = term->getNumSuccessors(); i != e; ++i) {
    if (term->getSuccessor(i) == to) {
      ++count;
    }
  }
  return count;
}

bool correlatedBlockHasMayWrite(llvm::BasicBlock *block) {
  for (llvm::Instruction &inst : *block) {
    if (inst.mayWriteToMemory()) {
      return true;
    }
  }
  return false;
}

bool correlatedHasMayWriteAfter(llvm::Instruction *inst) {
  for (llvm::Instruction *next = inst->getNextNode(); next != nullptr;
       next = next->getNextNode()) {
    if (next->mayWriteToMemory()) {
      return true;
    }
  }
  return false;
}

bool correlatedIsEntryBlock(llvm::BasicBlock *block) {
  return block == &block->getParent()->getEntryBlock();
}

// 情况 A 的有界回溯：证明在 BB 末尾（TargetSucc 边尚未走）对同一
// 栈槽 Load(PtrK, TyK) 的目标谓词恒真/恒假。Visited 按值传递做路径级环检。
std::optional<bool> correlatedProveLoadAtBlockEnd(
    llvm::BasicBlock *block, llvm::Value *ptrK, llvm::Type *tyK,
    llvm::ICmpInst::Predicate targetPred, const llvm::APInt &targetConst,
    llvm::BasicBlock *targetSucc, unsigned depth,
    llvm::SmallPtrSet<llvm::BasicBlock *, 16> visited) {
  if (depth > 2 || !visited.insert(block).second) {
    return std::nullopt;
  }
  // 终结指令模式：BB 的条件分支走 TargetSucc 时条件真值已知，
  // 且条件是对同一 PtrK/TyK 的 load 比较、load 之后无内存写。
  if (auto *br = llvm::dyn_cast<llvm::BranchInst>(block->getTerminator());
      br != nullptr && br->isConditional() &&
      br->getSuccessor(0) != br->getSuccessor(1) &&
      (br->getSuccessor(0) == targetSucc ||
       br->getSuccessor(1) == targetSucc)) {
    bool edgeIsTrue = br->getSuccessor(0) == targetSucc;
    CorrelatedCmp known = correlatedNormalizeCondition(br->getCondition());
    if (known.Valid) {
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(known.Subject);
          load != nullptr && !load->isVolatile() && !load->isAtomic() &&
          load->getParent() == block &&
          load->getPointerOperand()->stripPointerCasts() == ptrK &&
          load->getType() == tyK && !correlatedHasMayWriteAfter(load)) {
        llvm::ConstantRange trueRegion =
            llvm::ConstantRange::makeExactICmpRegion(
                known.Pred, known.Constant->getValue());
        llvm::ConstantRange knownRegion =
            edgeIsTrue ? trueRegion : trueRegion.inverse();
        if (std::optional<bool> implied = correlatedImplication(
                knownRegion, targetPred, targetConst);
            implied.has_value()) {
          return implied;
        }
      }
    }
  }
  // 全前驱回溯：本块无内存写且非入口时，栈槽值在 Pred 末尾与本块末尾相同。
  if (correlatedIsEntryBlock(block) || correlatedBlockHasMayWrite(block)) {
    return std::nullopt;
  }
  std::vector<llvm::BasicBlock *> preds = correlatedDistinctPreds(block);
  if (preds.empty() || preds.size() > 8) {
    return std::nullopt;
  }
  std::optional<bool> result;
  for (llvm::BasicBlock *pred : preds) {
    std::optional<bool> predResult = correlatedProveLoadAtBlockEnd(
        pred, ptrK, tyK, targetPred, targetConst, block, depth + 1, visited);
    if (!predResult.has_value()) {
      return std::nullopt;
    }
    if (!result.has_value()) {
      result = predResult;
    } else if (*result != *predResult) {
      return std::nullopt;
    }
  }
  return result;
}

// 情况 B 的有界回溯：证明 SubjectAtEnd 在 BB 末尾满足目标谓词。
// SubjectAtEnd 随回溯穿透 BB 的 PHI；常量直接求值。
std::optional<bool> correlatedProveSSAAtBlockEnd(
    llvm::BasicBlock *block, llvm::Value *subjectAtEnd,
    llvm::ICmpInst::Predicate targetPred, const llvm::APInt &targetConst,
    llvm::BasicBlock *targetSucc, unsigned depth,
    llvm::SmallPtrSet<llvm::BasicBlock *, 16> visited) {
  if (depth > 2 || !visited.insert(block).second) {
    return std::nullopt;
  }
  if (auto *constant = llvm::dyn_cast<llvm::ConstantInt>(subjectAtEnd)) {
    return correlatedEvalCmpOnConstant(targetPred, targetConst,
                                       constant->getValue());
  }
  if (auto *br = llvm::dyn_cast<llvm::BranchInst>(block->getTerminator());
      br != nullptr && br->isConditional() &&
      br->getSuccessor(0) != br->getSuccessor(1) &&
      (br->getSuccessor(0) == targetSucc ||
       br->getSuccessor(1) == targetSucc)) {
    bool edgeIsTrue = br->getSuccessor(0) == targetSucc;
    CorrelatedCmp known = correlatedNormalizeCondition(br->getCondition());
    if (known.Valid && known.Subject == subjectAtEnd) {
      llvm::ConstantRange trueRegion =
          llvm::ConstantRange::makeExactICmpRegion(
              known.Pred, known.Constant->getValue());
      llvm::ConstantRange knownRegion =
          edgeIsTrue ? trueRegion : trueRegion.inverse();
      if (std::optional<bool> implied = correlatedImplication(
              knownRegion, targetPred, targetConst);
          implied.has_value()) {
        return implied;
      }
    }
  }
  if (correlatedIsEntryBlock(block)) {
    return std::nullopt;
  }
  // 非 PHI 指令在本块内定义时无法穿透到前驱末尾（其值在本块入口时尚不存在）。
  if (auto *inst = llvm::dyn_cast<llvm::Instruction>(subjectAtEnd);
      inst != nullptr && inst->getParent() == block &&
      !llvm::isa<llvm::PHINode>(inst)) {
    return std::nullopt;
  }
  std::vector<llvm::BasicBlock *> preds = correlatedDistinctPreds(block);
  if (preds.empty() || preds.size() > 8) {
    return std::nullopt;
  }
  std::optional<bool> result;
  for (llvm::BasicBlock *pred : preds) {
    llvm::Value *subjectAtPred = subjectAtEnd;
    if (auto *phi = llvm::dyn_cast<llvm::PHINode>(subjectAtEnd);
        phi != nullptr && phi->getParent() == block) {
      subjectAtPred = phi->getIncomingValueForBlock(pred);
      if (subjectAtPred == nullptr) {
        return std::nullopt;
      }
    }
    std::optional<bool> predResult = correlatedProveSSAAtBlockEnd(
        pred, subjectAtPred, targetPred, targetConst, block, depth + 1,
        visited);
    if (!predResult.has_value()) {
      return std::nullopt;
    }
    if (!result.has_value()) {
      result = predResult;
    } else if (*result != *predResult) {
      return std::nullopt;
    }
  }
  return result;
}

// 证明守卫条件沿 PredBB -> B_0..B_k 恒定，返回必然走向的后继块。
std::optional<llvm::BasicBlock *> correlatedProvenTakenBlock(
    const std::vector<llvm::BasicBlock *> &chain, llvm::BasicBlock *predBB,
    llvm::BasicBlock *trueBB, llvm::BasicBlock *falseBB,
    const llvm::SmallPtrSet<llvm::BasicBlock *, 8> &chainSet) {
  llvm::BasicBlock *guardBB = chain.back();
  auto *br = llvm::dyn_cast<llvm::BranchInst>(guardBB->getTerminator());
  if (br == nullptr || !br->isConditional()) {
    return std::nullopt;
  }
  CorrelatedCmp guard = correlatedNormalizeCondition(br->getCondition());
  if (!guard.Valid) {
    return std::nullopt;
  }
  auto finish = [&](bool predicateHolds) -> llvm::BasicBlock * {
    return predicateHolds ? trueBB : falseBB;
  };
  if (auto *constant = llvm::dyn_cast<llvm::ConstantInt>(guard.Subject)) {
    return finish(correlatedEvalCmpOnConstant(
        guard.Pred, guard.Constant->getValue(), constant->getValue()));
  }
  // 情况 A：Subject 是链内 LoadInst，指针定义在链外。
  if (auto *load = llvm::dyn_cast<llvm::LoadInst>(guard.Subject);
      load != nullptr && chainSet.count(load->getParent()) != 0) {
    llvm::Value *ptrK = load->getPointerOperand()->stripPointerCasts();
    if (auto *ptrInst = llvm::dyn_cast<llvm::Instruction>(ptrK);
        ptrInst != nullptr && chainSet.count(ptrInst->getParent()) != 0) {
      return std::nullopt;
    }
    unsigned loadBlockIndex = 0;
    while (loadBlockIndex < chain.size() &&
           chain[loadBlockIndex] != load->getParent()) {
      ++loadBlockIndex;
    }
    if (loadBlockIndex >= chain.size()) {
      return std::nullopt;
    }
    for (unsigned i = 0; i < loadBlockIndex; ++i) {
      if (correlatedBlockHasMayWrite(chain[i])) {
        return std::nullopt;
      }
    }
    for (llvm::Instruction &inst : *chain[loadBlockIndex]) {
      if (&inst == load) {
        break;
      }
      if (inst.mayWriteToMemory()) {
        return std::nullopt;
      }
    }
    std::optional<bool> proven = correlatedProveLoadAtBlockEnd(
        predBB, ptrK, load->getType(), guard.Pred,
        guard.Constant->getValue(), chain[0], /*depth=*/0,
        llvm::SmallPtrSet<llvm::BasicBlock *, 16>());
    if (!proven.has_value()) {
      return std::nullopt;
    }
    return finish(*proven);
  }
  // 情况 B：SSA 值沿链反向穿透 PHI 还原到 PredBB 末尾。
  llvm::Value *value = guard.Subject;
  for (unsigned iter = 0; iter <= chain.size(); ++iter) {
    if (auto *constant = llvm::dyn_cast<llvm::ConstantInt>(value)) {
      return finish(correlatedEvalCmpOnConstant(
          guard.Pred, guard.Constant->getValue(), constant->getValue()));
    }
    auto *phi = llvm::dyn_cast<llvm::PHINode>(value);
    if (phi == nullptr) {
      break;
    }
    unsigned phiBlockIndex = chain.size();
    for (unsigned i = 0; i < chain.size(); ++i) {
      if (chain[i] == phi->getParent()) {
        phiBlockIndex = i;
        break;
      }
    }
    if (phiBlockIndex >= chain.size()) {
      break;
    }
    llvm::BasicBlock *prev =
        phiBlockIndex == 0 ? predBB : chain[phiBlockIndex - 1];
    value = phi->getIncomingValueForBlock(prev);
    if (value == nullptr) {
      return std::nullopt;
    }
  }
  if (auto *inst = llvm::dyn_cast<llvm::Instruction>(value);
      inst != nullptr && chainSet.count(inst->getParent()) != 0) {
    return std::nullopt; // 仍定义在链内，放弃。
  }
  std::optional<bool> proven = correlatedProveSSAAtBlockEnd(
      predBB, value, guard.Pred, guard.Constant->getValue(), chain[0],
      /*depth=*/0, llvm::SmallPtrSet<llvm::BasicBlock *, 16>());
  if (!proven.has_value()) {
    return std::nullopt;
  }
  return finish(*proven);
}

// 收益护栏：至少一条 entry 派生 PHI 沿链传递后在链内非 PHI 指令与
// TakenBB 的 PHI 中均未被使用（只流向 UntakenBB，克隆路径上变死）。
bool correlatedHasBeneficialEntryPhi(
    const std::vector<llvm::PHINode *> &entryPhis,
    const std::vector<llvm::BasicBlock *> &chain, llvm::BasicBlock *takenBB,
    const llvm::SmallPtrSet<llvm::BasicBlock *, 8> &chainSet) {
  for (llvm::PHINode *mergePhi : entryPhis) {
    std::vector<llvm::Value *> carried{mergePhi};
    llvm::Value *current = mergePhi;
    for (unsigned i = 0; i + 1 < chain.size(); ++i) {
      llvm::Value *next = nullptr;
      for (llvm::PHINode &phi : chain[i + 1]->phis()) {
        if (phi.getIncomingValueForBlock(chain[i]) == current) {
          next = &phi;
          break;
        }
      }
      if (next == nullptr) {
        break;
      }
      carried.push_back(next);
      current = next;
    }
    bool deadOnTaken = true;
    for (llvm::Value *carriedValue : carried) {
      for (const llvm::Use &use : carriedValue->uses()) {
        auto *user = llvm::dyn_cast<llvm::Instruction>(use.getUser());
        if (user == nullptr) {
          deadOnTaken = false;
          break;
        }
        if (llvm::isa<llvm::PHINode>(user)) {
          continue;
        }
        if (chainSet.count(user->getParent()) != 0) {
          deadOnTaken = false;
          break;
        }
      }
      if (!deadOnTaken) {
        break;
      }
    }
    if (!deadOnTaken) {
      continue;
    }
    if (carried.size() == chain.size()) {
      llvm::Value *finalValue = carried.back();
      for (llvm::PHINode &phi : takenBB->phis()) {
        int index = phi.getBasicBlockIndex(chain.back());
        if (index >= 0 && phi.getIncomingValue(index) == finalValue) {
          deadOnTaken = false;
          break;
        }
      }
    }
    if (deadOnTaken) {
      return true;
    }
  }
  return false;
}

// 克隆链并折叠 PHI：C_k 直接跳 TakenBB；TakenBB 的 PHI 补 C_k 入边；
// PredBB 指向 B_0 的边改指 C_0 后摘掉 B_0 的该条前驱（保留单入边 PHI）。
bool correlatedApplyThreading(
    const std::vector<llvm::BasicBlock *> &chain, llvm::BasicBlock *predBB,
    llvm::BasicBlock *takenBB) {
  llvm::BasicBlock *guardBB = chain.back();
  for (llvm::PHINode &phi : takenBB->phis()) {
    if (phi.getBasicBlockIndex(guardBB) < 0) {
      return false;
    }
  }
  // 循环回边支配守卫：若 TakenBB 自身或其任意 CFG 可达后继落入 chain，
  // 说明 TakenBB 位于 chain 的回边路径上。此时把 PredBB 的入边改接到
  // 克隆链并让克隆链直接进入 TakenBB，会给 TakenBB/回边打开一条绕过
  // chain[0] 的入口，形成多入口不可约环，破坏 chain 内定义（含自引用
  // 环路 PHI）对循环体与回边 PHI 的支配关系。
  llvm::SmallPtrSet<const llvm::BasicBlock *, 32> chainSet;
  for (llvm::BasicBlock *block : chain) {
    chainSet.insert(block);
  }
  llvm::SmallPtrSet<const llvm::BasicBlock *, 32> visited;
  llvm::SmallVector<const llvm::BasicBlock *, 32> worklist;
  visited.insert(takenBB);
  worklist.push_back(takenBB);
  while (!worklist.empty()) {
    const llvm::BasicBlock *block = worklist.pop_back_val();
    if (chainSet.count(block) != 0) {
      return false;
    }
    for (const llvm::BasicBlock *successor : llvm::successors(block)) {
      if (visited.insert(successor).second) {
        worklist.push_back(successor);
      }
    }
  }
  llvm::Function *function = predBB->getParent();
  llvm::LLVMContext &context = function->getContext();
  std::vector<llvm::BasicBlock *> clones;
  for (llvm::BasicBlock *block : chain) {
    std::string cloneName =
        block->hasName() ? (block->getName() + ".thread").str() : "thread";
    clones.push_back(llvm::BasicBlock::Create(context, cloneName, function));
  }
  std::map<llvm::Value *, llvm::Value *> valueMap;
  for (unsigned i = 0; i < chain.size(); ++i) {
    valueMap[chain[i]] = clones[i];
  }
  auto mapValue = [&](llvm::Value *value) -> llvm::Value * {
    auto it = valueMap.find(value);
    return it != valueMap.end() ? it->second : value;
  };
  for (unsigned i = 0; i < chain.size(); ++i) {
    llvm::BasicBlock *block = chain[i];
    llvm::BasicBlock *cloneBlock = clones[i];
    llvm::BasicBlock *prevOriginal =
        i == 0 ? predBB : chain[i - 1];
    // 同块 PHI 必须并行折叠：先收集本块全部 PHI 的新映射，再统一写入
    // valueMap，避免回边循环头中同块 PHI 互相串值。i == 0 时入边来自链外
    // predBB，直接使用原值；i > 0 时入边来自链内前块，须经 mapValue。
    std::vector<std::pair<llvm::Value *, llvm::Value *>> phiUpdates;
    for (llvm::PHINode &phi : block->phis()) {
      llvm::Value *incoming = phi.getIncomingValueForBlock(prevOriginal);
      llvm::Value *newValue = incoming;
      if (i > 0) {
        newValue = mapValue(incoming);
      }
      phiUpdates.emplace_back(&phi, newValue);
    }
    for (auto &phiUpdate : phiUpdates) {
      valueMap[phiUpdate.first] = phiUpdate.second;
    }
    for (llvm::Instruction &inst : *block) {
      if (llvm::isa<llvm::PHINode>(inst) || inst.isTerminator()) {
        continue;
      }
      llvm::Instruction *clone = inst.clone();
      clone->insertInto(cloneBlock, cloneBlock->end());
      for (unsigned operand = 0, e = clone->getNumOperands(); operand != e;
           ++operand) {
        clone->setOperand(operand, mapValue(clone->getOperand(operand)));
      }
      valueMap[&inst] = clone;
    }
    if (i + 1 < chain.size()) {
      llvm::BranchInst::Create(clones[i + 1], cloneBlock);
    } else {
      llvm::BranchInst::Create(takenBB, cloneBlock);
    }
  }
  for (llvm::PHINode &phi : takenBB->phis()) {
    int index = phi.getBasicBlockIndex(guardBB);
    phi.addIncoming(mapValue(phi.getIncomingValue(index)), clones.back());
  }
  llvm::Instruction *predTerm = predBB->getTerminator();
  for (unsigned i = 0, e = predTerm->getNumSuccessors(); i != e; ++i) {
    if (predTerm->getSuccessor(i) == chain[0]) {
      predTerm->setSuccessor(i, clones[0]);
    }
  }
  chain[0]->removePredecessor(predBB, /*KeepOneInputPHIs=*/true);
  return true;
}

bool threadCorrelatedEntryPhiEdges(llvm::Function &function) {
  bool changed = false;
  for (unsigned attempt = 0; attempt < 32; ++attempt) {
    bool progressed = false;
    std::vector<llvm::BasicBlock *> blocks;
    for (llvm::BasicBlock &block : function) {
      blocks.push_back(&block);
    }
    for (llvm::BasicBlock *mergeBB : blocks) {
      if (correlatedIsEntryBlock(mergeBB)) {
        continue;
      }
      std::vector<llvm::BasicBlock *> preds =
          correlatedDistinctPreds(mergeBB);
      if (preds.size() < 2) {
        continue;
      }
      for (llvm::BasicBlock *predBB : preds) {
        if (correlatedEdgeCount(predBB, mergeBB) != 1) {
          continue;
        }
        std::vector<llvm::PHINode *> entryPhis;
        for (llvm::PHINode &phi : mergeBB->phis()) {
          int index = phi.getBasicBlockIndex(predBB);
          if (index >= 0 &&
              correlatedIsEntryDerived(phi.getIncomingValue(index),
                                       /*depth=*/8)) {
            entryPhis.push_back(&phi);
          }
        }
        if (entryPhis.empty()) {
          continue;
        }
        // 直链收集：B_0 -> ... -> B_k（k <= 3，互异），B_k 以条件分支结尾。
        std::vector<llvm::BasicBlock *> chain;
        llvm::SmallPtrSet<llvm::BasicBlock *, 8> chainSet;
        llvm::BasicBlock *cursor = mergeBB;
        llvm::BasicBlock *trueBB = nullptr;
        llvm::BasicBlock *falseBB = nullptr;
        bool chainOk = true;
        while (true) {
          if (!chainSet.insert(cursor).second || cursor == predBB ||
              cursor->hasAddressTaken()) {
            chainOk = false;
            break;
          }
          chain.push_back(cursor);
          auto *br =
              llvm::dyn_cast<llvm::BranchInst>(cursor->getTerminator());
          if (br == nullptr) {
            chainOk = false;
            break;
          }
          if (br->isUnconditional()) {
            if (chain.size() >= 4) {
              chainOk = false;
              break;
            }
            cursor = br->getSuccessor(0);
            continue;
          }
          trueBB = br->getSuccessor(0);
          falseBB = br->getSuccessor(1);
          if (trueBB == falseBB) {
            chainOk = false;
          }
          break;
        }
        if (!chainOk || trueBB == nullptr || falseBB == nullptr ||
            chainSet.count(predBB) != 0 || chainSet.count(trueBB) != 0 ||
            chainSet.count(falseBB) != 0) {
          continue;
        }
        // 副作用与克隆规模护栏；同时收集 SSA 逃逸检查所需的链集合。
        bool guardsOk = true;
        unsigned nonPhiCount = 0;
        for (llvm::BasicBlock *block : chain) {
          for (llvm::Instruction &inst : *block) {
            if (llvm::isa<llvm::AllocaInst>(inst)) {
              guardsOk = false;
              break;
            }
            if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst);
                load != nullptr && (load->isVolatile() || load->isAtomic())) {
              guardsOk = false;
              break;
            }
            if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
                store != nullptr &&
                (store->isVolatile() || store->isAtomic())) {
              guardsOk = false;
              break;
            }
            if (llvm::isa<llvm::AtomicRMWInst>(inst) ||
                llvm::isa<llvm::AtomicCmpXchgInst>(inst)) {
              guardsOk = false;
              break;
            }
            if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
              auto *intrinsic = llvm::dyn_cast<llvm::IntrinsicInst>(call);
              if (intrinsic == nullptr ||
                  !intrinsic->doesNotAccessMemory()) {
                guardsOk = false;
                break;
              }
            }
            if (!llvm::isa<llvm::PHINode>(inst)) {
              ++nonPhiCount;
            }
          }
          if (!guardsOk || nonPhiCount > 32) {
            guardsOk = false;
            break;
          }
        }
        if (!guardsOk) {
          continue;
        }
        // SSA 逃逸护栏：链内值的所有 use 必须在链内，或是 TrueBB/FalseBB
        // 中来自 B_k 的 PHI 入边。
        for (llvm::BasicBlock *block : chain) {
          if (!guardsOk) {
            break;
          }
          for (llvm::Instruction &inst : *block) {
            for (const llvm::Use &use : inst.uses()) {
              auto *userInst =
                  llvm::dyn_cast<llvm::Instruction>(use.getUser());
              if (userInst == nullptr) {
                guardsOk = false;
                break;
              }
              if (chainSet.count(userInst->getParent()) != 0) {
                continue;
              }
              auto *phi = llvm::dyn_cast<llvm::PHINode>(userInst);
              if (phi != nullptr &&
                  (phi->getParent() == trueBB ||
                   phi->getParent() == falseBB)) {
                unsigned operandNo = use.getOperandNo();
                // LLVM 22 PHINode 操作数布局：值在前 operandNo 即入边下标，
                // 基本块保存在 extra values 中（见 PHINode::block_begin）。
                if (operandNo < phi->getNumOperands() &&
                    phi->getIncomingBlock(operandNo) == chain.back()) {
                  continue;
                }
              }
              guardsOk = false;
              break;
            }
            if (!guardsOk) {
              break;
            }
          }
        }
        if (!guardsOk) {
          continue;
        }
        std::optional<llvm::BasicBlock *> takenBB =
            correlatedProvenTakenBlock(chain, predBB, trueBB, falseBB,
                                       chainSet);
        if (!takenBB.has_value()) {
          continue;
        }
        if (!correlatedHasBeneficialEntryPhi(entryPhis, chain, *takenBB,
                                             chainSet)) {
          continue;
        }
        if (!correlatedApplyThreading(chain, predBB, *takenBB)) {
          continue;
        }
        changed = true;
        progressed = true;
        break;
      }
      if (progressed) {
        break;
      }
    }
    if (!progressed) {
      break;
    }
  }
  return changed;
}

void runLocalSimplification(llvm::Module &module) {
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

  llvm::FunctionPassManager functionPasses;
  functionPasses.addPass(llvm::InstCombinePass());
  functionPasses.addPass(llvm::BDCEPass());
  // BDCE 切掉死位生产者后会留下可折叠的 zext/trunc/and/or 残余，再折一次。
  functionPasses.addPass(llvm::InstCombinePass());
  functionPasses.addPass(llvm::SimplifyCFGPass());
  for (llvm::Function &function : module) {
    if (!function.isDeclaration()) {
      functionPasses.run(function, functionAnalysis);
    }
  }
  // 支配条件驱动的位扫描零源守卫化简：消去已被路径条件证明恒假的
  // select(isZero, oldDestination, newDestination)，再补跑一遍化简清理
  // 死 icmp 与不再使用的 oldDestination（如入口边界节点）。
  for (llvm::Function &function : module) {
    if (!function.isDeclaration() &&
        simplifyDominatedBitscanZeroGuards(function)) {
      functionAnalysis.invalidate(function,
                                  llvm::PreservedAnalyses::none());
      functionPasses.run(function, functionAnalysis);
    }
  }
  // 相关分支边线程化：先在既有化简结果上找不可行 entry PHI 边；
  // 某函数被线程化后，失效其缓存分析并补跑一遍化简清理死 entry 值。
  for (llvm::Function &function : module) {
    if (!function.isDeclaration() &&
        threadCorrelatedEntryPhiEdges(function)) {
      functionAnalysis.invalidate(function,
                                  llvm::PreservedAnalyses::none());
      functionPasses.run(function, functionAnalysis);
    }
  }
}

} // namespace

// 把间接调用点的显式 returns 提示固化成临时 metadata，供只读 Phase 2 与
// Phase 3 消费。空列表必须保留（表示显式 void），因此 metadata 存在本身
// 就代表用户写了 returns。
void attachCallsiteIndirectReturnHintMetadata(
    llvm::Module &module, llvm::ArrayRef<NativeCallsiteHint> hints) {
  if (hints.empty()) {
    return;
  }
  llvm::LLVMContext &context = module.getContext();
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr || call->getCalledFunction() != nullptr) {
        continue;
      }
      const NativeCallsiteHint *hint = findNativeCallsiteHint(*call, hints);
      if (hint == nullptr || !hint->Indirect || !hint->Returns.has_value()) {
        continue;
      }
      std::string encoded = "returns=";
      for (const NativeRegisterSlotSpec &spec : *hint->Returns) {
        if (!encoded.empty() && encoded.back() != '=') {
          encoded += ';';
        }
        encoded += spec.Register;
        if (spec.Width != 0) {
          encoded += ':';
          encoded += std::to_string(spec.Width);
        }
      }
      llvm::Metadata *fields[] = {
          llvm::MDString::get(context, encoded),
      };
      call->setMetadata("notdec.callsite_indirect_returns_hint",
                        llvm::MDNode::get(context, fields));
    }
  }
}

std::optional<std::vector<NativeRegisterSlotSpec>>
readCallsiteIndirectReturnHintMetadata(const llvm::CallBase &call) {
  llvm::MDNode *node =
      call.getMetadata("notdec.callsite_indirect_returns_hint");
  if (node == nullptr || node->getNumOperands() != 1) {
    return std::nullopt;
  }
  auto *text = llvm::dyn_cast_or_null<llvm::MDString>(node->getOperand(0));
  if (text == nullptr) {
    return std::nullopt;
  }
  llvm::StringRef value = text->getString();
  if (!value.consume_front("returns=")) {
    return std::nullopt;
  }
  std::vector<NativeRegisterSlotSpec> specs;
  if (value.empty()) {
    return specs;
  }
  llvm::SmallVector<llvm::StringRef, 8> entries;
  value.split(entries, ';');
  for (llvm::StringRef entry : entries) {
    llvm::SmallVector<llvm::StringRef, 2> fields;
    entry.split(fields, ':');
    if (fields.empty() || fields[0].empty()) {
      return std::nullopt;
    }
    NativeRegisterSlotSpec spec;
    spec.Register = fields[0].str();
    if (fields.size() > 1) {
      unsigned width = 0;
      if (fields[1].getAsInteger(10, width)) {
        return std::nullopt;
      }
      spec.Width = width;
    }
    specs.push_back(std::move(spec));
  }
  return specs;
}

namespace {

bool isOpaquePreservesCall(const llvm::CallBase &call) {
  llvm::Function *callee = call.getCalledFunction();
  if (callee != nullptr) {
    return callee->isDeclaration();
  }
  return !call.isInlineAsm();
}

bool isDefinedInternalPreservesCallee(const llvm::CallBase &call) {
  llvm::Function *callee = call.getCalledFunction();
  return callee != nullptr && !callee->isDeclaration();
}

llvm::APInt preservedSlotRangeMask(unsigned regWidth, uint64_t offset,
                                   unsigned sizeBits) {
  if (regWidth == 0) {
    return llvm::APInt();
  }
  if (sizeBits == 0 || offset >= regWidth) {
    return llvm::APInt(regWidth, 0);
  }
  unsigned usable =
      std::min<unsigned>(sizeBits, regWidth - static_cast<unsigned>(offset));
  if (usable == 0) {
    return llvm::APInt(regWidth, 0);
  }
  return llvm::APInt::getLowBitsSet(regWidth, usable)
      .shl(static_cast<unsigned>(offset))
      .zextOrTrunc(regWidth);
}

llvm::APInt masksForRegisterSlots(
    llvm::ArrayRef<NativeRegisterSlotSpec> specs,
    llvm::GlobalVariable *global, unsigned regWidth,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    llvm::Module &module, bool skipForbidden) {
  llvm::APInt mask =
      regWidth == 0 ? llvm::APInt() : llvm::APInt(regWidth, 0);
  if (regWidth == 0 || global == nullptr) {
    return mask;
  }
  for (const NativeRegisterSlotSpec &spec : specs) {
    if (skipForbidden && isForbiddenPreservesRegisterName(spec.Register)) {
      continue;
    }
    std::optional<NativeSignatureSlot> slot =
        explicitRegisterSlot(spec, units, module);
    if (!slot || slot->Unit == nullptr || slot->Unit->Global != global) {
      continue;
    }
    if (skipForbidden &&
        isForbiddenPreservesRegisterName(slot->Unit->Name)) {
      continue;
    }
    mask |= preservedSlotRangeMask(regWidth, slot->OffsetBits,
                                   slot->SizeBits);
  }
  return mask;
}

struct PreservesHintEntry {
  std::string Register;
  unsigned Width = 0;
  unsigned Offset = 0;
};

std::optional<std::vector<PreservesHintEntry>>
readCallsitePreservesHintEntries(const llvm::CallBase &call) {
  llvm::MDNode *node = call.getMetadata("notdec.callsite_preserves_hint");
  if (node == nullptr) {
    return std::nullopt;
  }
  std::vector<PreservesHintEntry> entries;
  entries.reserve(node->getNumOperands());
  for (const llvm::MDOperand &operand : node->operands()) {
    auto *nodeEntry = llvm::dyn_cast_or_null<llvm::MDNode>(operand.get());
    if (nodeEntry == nullptr ||
        (nodeEntry->getNumOperands() != 2 &&
         nodeEntry->getNumOperands() != 3)) {
      return std::nullopt;
    }
    auto *name = llvm::dyn_cast_or_null<llvm::MDString>(
        nodeEntry->getOperand(0).get());
    auto *widthValue = llvm::dyn_cast_or_null<llvm::ConstantAsMetadata>(
        nodeEntry->getOperand(1).get());
    if (name == nullptr || name->getString().empty() ||
        widthValue == nullptr) {
      return std::nullopt;
    }
    auto *widthConstant =
        llvm::dyn_cast_or_null<llvm::ConstantInt>(widthValue->getValue());
    if (widthConstant == nullptr ||
        widthConstant->getValue().getActiveBits() > 32) {
      return std::nullopt;
    }
    PreservesHintEntry entry;
    entry.Register = name->getString().str();
    entry.Width = static_cast<unsigned>(widthConstant->getZExtValue());
    if (nodeEntry->getNumOperands() == 3) {
      auto *offsetValue = llvm::dyn_cast_or_null<llvm::ConstantAsMetadata>(
          nodeEntry->getOperand(2).get());
      if (offsetValue == nullptr) {
        return std::nullopt;
      }
      auto *offsetConstant =
          llvm::dyn_cast_or_null<llvm::ConstantInt>(offsetValue->getValue());
      if (offsetConstant == nullptr ||
          offsetConstant->getValue().getActiveBits() > 32) {
        return std::nullopt;
      }
      entry.Offset = static_cast<unsigned>(offsetConstant->getZExtValue());
    }
    entries.push_back(std::move(entry));
  }
  return entries;
}

llvm::APInt masksForPreservesHintEntries(
    llvm::ArrayRef<PreservesHintEntry> entries,
    llvm::GlobalVariable *global, unsigned regWidth,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    llvm::Module &module) {
  llvm::APInt mask(regWidth, 0);
  if (regWidth == 0 || global == nullptr) {
    return mask;
  }
  for (const PreservesHintEntry &entry : entries) {
    if (isForbiddenPreservesRegisterName(entry.Register)) {
      continue;
    }
    NativeRegisterSlotSpec spec;
    spec.Register = entry.Register;
    spec.Width = entry.Width;
    std::optional<NativeSignatureSlot> slot =
        explicitRegisterSlot(spec, units, module);
    if (!slot || slot->Unit == nullptr || slot->Unit->Global != global) {
      continue;
    }
    if (isForbiddenPreservesRegisterName(slot->Unit->Name)) {
      continue;
    }
    unsigned width = entry.Width != 0 ? entry.Width : slot->SizeBits;
    mask |= preservedSlotRangeMask(regWidth, entry.Offset, width);
  }
  return mask;
}

} // namespace

void attachCallsitePreservesHintMetadata(
    llvm::Module &module, llvm::ArrayRef<NativeCallsiteHint> hints,
    const std::map<std::string, std::vector<NativeRegisterSlotSpec>>
        &functionPreserves,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi,
    const std::map<std::string, NativeSignaturePin> *pinnedSignatures,
    const NativeExternalPrototypeMap *prototypes) {
  llvm::LLVMContext &context = module.getContext();
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr) {
        continue;
      }
      // Clear stale snapshot metadata unconditionally before recomputing from
      // the current configuration (including when there are no hints at all).
      call->setMetadata("notdec.callsite_preserves_hint", nullptr);
      const NativeCallsiteHint *hint =
          hints.empty() ? nullptr : findNativeCallsiteHint(*call, hints);
      bool wantsMetadata = false;
      if (hint != nullptr && hint->Preserves.has_value()) {
        if (isDefinedInternalPreservesCallee(*call)) {
          llvm::errs()
              << "warning: ignoring callsite preserves hint on defined "
                 "internal callee '"
              << call->getCalledFunction()->getName() << "' in '"
              << function.getName() << "'\n";
        } else if (isOpaquePreservesCall(*call)) {
          wantsMetadata = true;
        }
      }
      llvm::Function *callee = call->getCalledFunction();
      if (callee != nullptr && callee->isDeclaration()) {
        auto it = functionPreserves.find(callee->getName().str());
        if (it != functionPreserves.end()) {
          wantsMetadata = true;
        }
      }
      if (!wantsMetadata || !isOpaquePreservesCall(*call)) {
        continue;
      }
      std::vector<llvm::Metadata *> entries;
      for (const RegisterUnit *unitPtr : unitsInNameOrder(units)) {
        llvm::GlobalVariable *global = unitPtr->Global;
        unsigned regWidth = registerBitWidth(*unitPtr);
        if (regWidth == 0 || global == nullptr) {
          continue;
        }
        llvm::APInt effective = resolveCallsitePreservedMask(
            call, global, regWidth, units, abi, hints, functionPreserves,
            module, prototypes, pinnedSignatures);
        if (effective.isZero()) {
          continue;
        }
        unsigned bit = 0;
        while (bit < regWidth) {
          if (!effective[bit]) {
            ++bit;
            continue;
          }
          unsigned start = bit;
          while (bit < regWidth && effective[bit]) {
            ++bit;
          }
          unsigned runWidth = bit - start;
          llvm::SmallVector<llvm::Metadata *, 3> fields;
          fields.push_back(llvm::MDString::get(context, unitPtr->Name));
          fields.push_back(llvm::ConstantAsMetadata::get(
              llvm::ConstantInt::get(llvm::Type::getInt32Ty(context),
                                     runWidth)));
          if (start != 0) {
            fields.push_back(llvm::ConstantAsMetadata::get(
                llvm::ConstantInt::get(llvm::Type::getInt32Ty(context),
                                       start)));
          }
          entries.push_back(llvm::MDNode::get(context, fields));
        }
      }
      if (!entries.empty()) {
        call->setMetadata("notdec.callsite_preserves_hint",
                          llvm::MDNode::get(context, entries));
      }
    }
  }
}

std::optional<std::vector<NativeRegisterSlotSpec>>
readCallsitePreservesHintMetadata(const llvm::CallBase &call) {
  std::optional<std::vector<PreservesHintEntry>> entries =
      readCallsitePreservesHintEntries(call);
  if (!entries) {
    return std::nullopt;
  }
  std::vector<NativeRegisterSlotSpec> specs;
  specs.reserve(entries->size());
  for (const PreservesHintEntry &entry : *entries) {
    if (entry.Offset != 0) {
      return std::nullopt;
    }
    NativeRegisterSlotSpec spec;
    spec.Register = entry.Register;
    spec.Width = entry.Width;
    specs.push_back(std::move(spec));
  }
  return specs;
}

llvm::APInt resolveCallsitePreservedMask(
    const llvm::CallBase *owner, llvm::GlobalVariable *global,
    unsigned regWidth,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const AbiFacts &abi, llvm::ArrayRef<NativeCallsiteHint> callsiteHints,
    const std::map<std::string, std::vector<NativeRegisterSlotSpec>>
        &functionPreserves,
    llvm::Module &module,
    const NativeExternalPrototypeMap *prototypes,
    const std::map<std::string, NativeSignaturePin> *pinnedSignatures) {
  if (regWidth == 0) {
    return llvm::APInt();
  }
  llvm::APInt zero(regWidth, 0);
  if (owner == nullptr || global == nullptr ||
      !isOpaquePreservesCall(*owner)) {
    return zero;
  }
  auto unitIt = units.find(global);
  const std::string unitName =
      unitIt != units.end() ? unitIt->second.Name : global->getName().str();
  if (!abi.StackPointer.empty() && unitName == abi.StackPointer) {
    return zero;
  }
  if (isForbiddenPreservesRegisterName(unitName) ||
      isForbiddenPreservesRegisterName(global->getName())) {
    return zero;
  }
  llvm::Function *callee = owner->getCalledFunction();
  const NativeCallsiteHint *matchedHint =
      callsiteHints.empty() ? nullptr
                            : findNativeCallsiteHint(*owner, callsiteHints);
  llvm::APInt preserved(regWidth, 0);
  if (matchedHint != nullptr && matchedHint->Preserves.has_value()) {
    preserved |=
        masksForRegisterSlots(*matchedHint->Preserves, global, regWidth,
                              units, module, /*skipForbidden=*/true);
  }
  if (callee != nullptr) {
    auto functionIt = functionPreserves.find(callee->getName().str());
    if (functionIt != functionPreserves.end()) {
      preserved |=
          masksForRegisterSlots(functionIt->second, global, regWidth,
                                units, module, /*skipForbidden=*/true);
    }
  }
  if (std::optional<std::vector<PreservesHintEntry>> metadataEntries =
          readCallsitePreservesHintEntries(*owner)) {
    preserved |= masksForPreservesHintEntries(
        *metadataEntries, global, regWidth, units, module);
  }
  if (preserved.isZero()) {
    return preserved;
  }
  llvm::APInt explicitReturnMask(regWidth, 0);
  if (matchedHint != nullptr && matchedHint->Returns.has_value()) {
    explicitReturnMask |=
        masksForRegisterSlots(*matchedHint->Returns, global, regWidth,
                              units, module, /*skipForbidden=*/false);
  }
  if (std::optional<std::vector<NativeRegisterSlotSpec>> metadataReturns =
          readCallsiteIndirectReturnHintMetadata(*owner)) {
    explicitReturnMask |=
        masksForRegisterSlots(*metadataReturns, global, regWidth, units,
                              module, /*skipForbidden=*/false);
  }
  if (callee != nullptr && pinnedSignatures != nullptr) {
    auto pinIt = pinnedSignatures->find(callee->getName().str());
    if (pinIt != pinnedSignatures->end() &&
        pinIt->second.Returns.has_value()) {
      explicitReturnMask |=
          masksForRegisterSlots(*pinIt->second.Returns, global, regWidth,
                                units, module, /*skipForbidden=*/false);
    }
  }
  if (callee != nullptr && prototypes != nullptr) {
    if (const NativeExternalPrototype *prototype =
            lookupNativeExternalPrototype(*prototypes,
                                          callee->getName())) {
      explicitReturnMask |=
          explicitPrototypeReturnMask(*prototype, global, regWidth, units,
                                      abi, module);
    }
  }
  preserved &= ~explicitReturnMask;
  return preserved;
}


namespace {

std::set<std::string> readPreservedFunctionNames(const llvm::Module &module) {
  std::set<std::string> names;
  const llvm::NamedMDNode *named =
      module.getNamedMetadata("notdec.preserved.functions");
  if (named == nullptr) {
    return names;
  }
  for (const llvm::MDNode *node : named->operands()) {
    if (node == nullptr || node->getNumOperands() != 1) {
      continue;
    }
    if (auto *text =
            llvm::dyn_cast<llvm::MDString>(node->getOperand(0).get())) {
      names.insert(text->getString().str());
    }
  }
  return names;
}

// 纯外部转发 thunk：无参数、void 返回、单基本块、块内只有一条无参 void
// 直接调用和一条无返回值终止指令。目标可以是外部声明，也可以沿有限深度的
// 纯 thunk 链最终落到外部声明；visited 防止环。
llvm::Function *pureExternalThunkTarget(llvm::Function &function) {
  llvm::SmallPtrSet<llvm::Function *, 8> visited;
  llvm::Function *current = &function;
  while (true) {
    if (!visited.insert(current).second) {
      return nullptr;
    }
    if (current->isDeclaration() || current->isIntrinsic() ||
        current->getName().starts_with("notdec.") || !current->arg_empty() ||
        !current->getReturnType()->isVoidTy() || current->size() != 1) {
      return nullptr;
    }
    llvm::CallInst *forwardCall = nullptr;
    bool sawTerminator = false;
    for (llvm::Instruction &inst : current->getEntryBlock()) {
      if (inst.isDebugOrPseudoInst()) {
        continue;
      }
      if (auto *call = llvm::dyn_cast<llvm::CallInst>(&inst)) {
        if (forwardCall != nullptr) {
          return nullptr;
        }
        forwardCall = call;
        continue;
      }
      if (inst.isTerminator()) {
        if (sawTerminator) {
          return nullptr;
        }
        sawTerminator = true;
        if (auto *ret = llvm::dyn_cast<llvm::ReturnInst>(&inst)) {
          if (ret->getReturnValue() != nullptr) {
            return nullptr;
          }
        } else if (!llvm::isa<llvm::UnreachableInst>(&inst)) {
          return nullptr;
        }
        continue;
      }
      return nullptr;
    }
    if (forwardCall == nullptr || !sawTerminator) {
      return nullptr;
    }
    llvm::Function *target = forwardCall->getCalledFunction();
    if (target == nullptr || target == current || target->isIntrinsic() ||
        target->getName().starts_with("notdec.") || !forwardCall->arg_empty() ||
        !target->arg_empty() || !target->getReturnType()->isVoidTy() ||
        forwardCall->getFunctionType() != target->getFunctionType()) {
      return nullptr;
    }
    if (target->isDeclaration()) {
      return target;
    }
    current = target;
  }
}

// 把所有纯外部 thunk 的直接调用点改写成对最终外部声明的调用。死 thunk
// 只有在内部链接、无剩余使用、未被 preserved、未被 pin 时才删除；被取地址
// 或被显式保留的定义必须留下。
unsigned forwardPureExternalThunks(llvm::Module &module) {
  std::vector<std::pair<llvm::Function *, llvm::Function *>> thunks;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    if (llvm::Function *target = pureExternalThunkTarget(function)) {
      thunks.emplace_back(&function, target);
    }
  }

  unsigned forwardedCalls = 0;
  std::set<llvm::Function *> forwardedThunks;
  for (const auto &[thunk, target] : thunks) {
    std::vector<llvm::CallBase *> calls;
    for (llvm::Use &use : thunk->uses()) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(use.getUser());
      if (call == nullptr || !call->isCallee(&use) || !call->arg_empty() ||
          call->getFunctionType() != target->getFunctionType()) {
        continue;
      }
      calls.push_back(call);
    }
    if (calls.empty()) {
      continue;
    }
    forwardedThunks.insert(thunk);
    for (llvm::CallBase *call : calls) {
      call->setCalledFunction(target);
      ++forwardedCalls;
    }
  }

  std::set<std::string> preserved = readPreservedFunctionNames(module);
  for (const auto &[thunk, target] : thunks) {
    (void)target;
    // 只删除因本次转发而变死的 thunk。转发前就没有任何调用点的函数即使形状
    // 相同也不动：它可能是用户显式构造、仍在后续阶段/工具中使用的定义。
    if (forwardedThunks.count(thunk) == 0) {
      continue;
    }
    if (thunk->hasLocalLinkage() && thunk->use_empty() &&
        preserved.count(thunk->getName().str()) == 0 &&
        !thunk->hasMetadata("notdec.register.pinned")) {
      thunk->eraseFromParent();
    }
  }
  return forwardedCalls;
}

// NativeVarArgRewrite 只挂 !notdec.vararg / 插 va_start，改签名留给接口重建。
// 但 va_start 要求所在函数本身是变参的：在局部阶段先把带 metadata 的函数
// 换成"同样的参数 + ..."的新函数对象，调用点同步改，模块才能过 verify。
void retypeVarArgFunctions(llvm::Module &module) {
  std::vector<llvm::Function *> varargFunctions;
  for (llvm::Function &function : module) {
    if (!function.isDeclaration() && isNativeVarArgFunction(function) &&
        !function.isVarArg()) {
      varargFunctions.push_back(&function);
    }
  }
  for (llvm::Function *old : varargFunctions) {
    std::vector<llvm::Type *> params;
    for (llvm::Argument &arg : old->args()) {
      params.push_back(arg.getType());
    }
    llvm::FunctionType *newType = llvm::FunctionType::get(
        old->getReturnType(), params, /*isVarArg=*/true);
    llvm::Function *newFunction = createReplacementFunction(*old, *newType);
    newFunction->splice(newFunction->end(), old);
    // 直接调用点：换 callee 并同步 call 的 FunctionType。
    std::vector<llvm::CallBase *> calleeCalls;
    for (llvm::User *user : old->users()) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(user);
      if (call != nullptr && call->getCalledOperand() == old) {
        calleeCalls.push_back(call);
      }
    }
    for (llvm::CallBase *call : calleeCalls) {
      call->setCalledFunction(newFunction);
    }
    // 其余使用点（函数指针全局初始化器、ConstantExpr、llvm.used 等）必须走
    // Value::replaceAllUsesWith：它会分派到 Constant::handleOperandChange，
    // 重新构建 uniqued 常量。手写 User::replaceUsesOfWith 会直接改常量操作数、
    // 破坏常量的 uniquing map（在超大模块上表现为退出阶段堆损坏）。
    old->replaceAllUsesWith(newFunction);
    if (old->use_empty()) {
      old->eraseFromParent();
    }
  }
}

bool canSysRegBitcast(llvm::Type *sourceType, llvm::Type *targetType) {
  return sourceType->isSized() && targetType->isSized() &&
         !sourceType->isPointerTy() && !targetType->isPointerTy() &&
         !sourceType->getPrimitiveSizeInBits().isZero() &&
         sourceType->getPrimitiveSizeInBits() ==
             targetType->getPrimitiveSizeInBits();
}

llvm::Value *coerceSysRegAccessValue(llvm::IRBuilder<> &builder,
                                     llvm::Value *value,
                                     llvm::Type *targetType,
                                     const llvm::Twine &name) {
  if (value->getType() == targetType) {
    return value;
  }
  // 整宽访问只允许同宽度、非指针类型的 bitcast；不同宽度之间的 zext/trunc
  // 会改变寄存器语义，必须由调用方在明确的小端窄访问路径上处理。
  if (canSysRegBitcast(value->getType(), targetType)) {
    return builder.CreateBitCast(value, targetType, name);
  }
  return nullptr;
}

// 把硬件浮点控制/状态寄存器（AArch64 fpcr/fpsr、x86/x86_64 MXCSR）的寄存器
// 全局读写规整为线程级浮点环境 intrinsic。它们不是 ABI 数据寄存器，规整后
// 从 units 中移除，下游寄存器分析与接口重建不再把它们当形参/返回槽传播。
uint64_t canonicalizeFloatingPointControlRegisters(
    llvm::Module &module,
    std::map<llvm::GlobalVariable *, RegisterUnit> &units) {
  struct TargetRegister {
    llvm::GlobalVariable *Global = nullptr;
    std::string Name;
  };
  std::vector<TargetRegister> targets;
  for (const auto &[global, unit] : units) {
    if (global == nullptr || !global->getValueType()->isIntegerTy()) {
      continue;
    }
    if (!isNativeFloatingPointControlRegisterName(unit.Name)) {
      continue;
    }
    targets.push_back(TargetRegister{global, unit.Name});
  }

  uint64_t rewritten = 0;
  for (const TargetRegister &target : targets) {
    llvm::GlobalVariable *global = target.Global;
    llvm::Type *valueType = global->getValueType();
    unsigned fullWidth = valueType->getIntegerBitWidth();
    const bool littleEndian = module.getDataLayout().isLittleEndian();
    std::vector<llvm::Instruction *> accesses;
    llvm::SmallPtrSet<llvm::Instruction *, 8> seenAccesses;
    bool supported = true;
    // 先对 global 的全部使用做完整预校验：只要有一个不支持的 Use（逃逸到
    // opaque 调用、ConstantExpr、全局初始化器等），整个 global 原样跳过，
    // 不做任何半截改写。
    for (llvm::Use &use : global->uses()) {
      auto *user = llvm::dyn_cast<llvm::Instruction>(use.getUser());
      if (user == nullptr || user->getParent() == nullptr) {
        supported = false;
        break;
      }
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(user)) {
        if (load->isVolatile() || load->isAtomic() ||
            load->getPointerOperand() != global) {
          supported = false;
          break;
        }
        llvm::Type *loadType = load->getType();
        bool fullWidthAccess =
            loadType == valueType || canSysRegBitcast(valueType, loadType);
        bool narrowInteger =
            littleEndian && loadType->isIntegerTy() &&
            loadType->getIntegerBitWidth() < fullWidth;
        if (!fullWidthAccess && !narrowInteger) {
          supported = false;
          break;
        }
      } else if (auto *store = llvm::dyn_cast<llvm::StoreInst>(user)) {
        if (store->isVolatile() || store->isAtomic() ||
            store->getPointerOperand() != global ||
            store->getValueOperand() == global) {
          supported = false;
          break;
        }
        llvm::Type *storeType = store->getValueOperand()->getType();
        bool fullWidthAccess =
            storeType == valueType || canSysRegBitcast(storeType, valueType);
        bool narrowInteger =
            littleEndian && storeType->isIntegerTy() &&
            storeType->getIntegerBitWidth() < fullWidth;
        if (!fullWidthAccess && !narrowInteger) {
          supported = false;
          break;
        }
      } else if (auto *call = llvm::dyn_cast<llvm::CallBase>(user)) {
        if (std::optional<NativeRegisterPartialReadInfo> partial =
                parseNativeRegisterPartialRead(*call)) {
          if (partial->Global != global ||
              partial->FullWidth != fullWidth || partial->ReadWidth == 0 ||
              partial->ReadWidth > fullWidth ||
              partial->BitOffset > fullWidth - partial->ReadWidth ||
              !call->getType()->isIntegerTy(partial->ReadWidth)) {
            supported = false;
            break;
          }
        } else if (std::optional<NativeRegisterPartialWriteInfo> partial =
                       parseNativeRegisterPartialWrite(*call)) {
          if (partial->Global != global ||
              partial->FullWidth != fullWidth || partial->WriteWidth == 0 ||
              partial->WriteWidth > fullWidth ||
              partial->BitOffset > fullWidth - partial->WriteWidth ||
              partial->Value == nullptr || partial->Value == global ||
              !partial->Value->getType()->isIntegerTy(
                  partial->WriteWidth)) {
            supported = false;
            break;
          }
        } else {
          supported = false;
          break;
        }
      } else {
        supported = false;
        break;
      }
      if (seenAccesses.insert(user).second) {
        accesses.push_back(user);
      }
    }
    if (!supported) {
      continue;
    }

    for (llvm::Instruction *inst : accesses) {
      if (inst->getParent() == nullptr) {
        continue;
      }
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(inst)) {
        llvm::IRBuilder<> builder(load);
        llvm::Function *readFunction =
            getOrInsertNativeSysRegReadIntrinsic(module, target.Name,
                                                 valueType);
        llvm::CallInst *readCall = builder.CreateCall(readFunction, {});
        readCall->setDebugLoc(load->getDebugLoc());
        llvm::Type *loadType = load->getType();
        llvm::Value *value = nullptr;
        if (loadType == valueType || canSysRegBitcast(valueType, loadType)) {
          value = coerceSysRegAccessValue(builder, readCall, loadType,
                                          "sysreg.read");
        } else {
          value = builder.CreateTrunc(readCall, loadType,
                                      "sysreg.read.trunc");
        }
        load->replaceAllUsesWith(value);
        load->eraseFromParent();
        ++rewritten;
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(inst)) {
        llvm::IRBuilder<> builder(store);
        llvm::Value *stored = store->getValueOperand();
        llvm::Type *storeType = stored->getType();
        llvm::Value *value = nullptr;
        if (storeType == valueType ||
            canSysRegBitcast(storeType, valueType)) {
          value = coerceSysRegAccessValue(builder, stored, valueType,
                                          "sysreg.write");
        } else {
          // 小端窄写：保留旧值高位，低 storeWidth 位替换成写入值。
          llvm::Function *readFunction =
              getOrInsertNativeSysRegReadIntrinsic(module, target.Name,
                                                   valueType);
          llvm::CallInst *readCall = builder.CreateCall(readFunction, {});
          readCall->setDebugLoc(store->getDebugLoc());
          unsigned storeWidth = storeType->getIntegerBitWidth();
          llvm::APInt keepMask =
              ~llvm::APInt::getLowBitsSet(fullWidth, storeWidth);
          llvm::Value *cleared = builder.CreateAnd(
              readCall, llvm::ConstantInt::get(valueType, keepMask),
              "sysreg.store.clear");
          llvm::Value *insert =
              builder.CreateZExt(stored, valueType, "sysreg.store.zext");
          value = builder.CreateOr(cleared, insert, "sysreg.store.merged");
        }
        llvm::Function *writeFunction =
            getOrInsertNativeSysRegWriteIntrinsic(module, target.Name,
                                                  valueType);
        llvm::CallInst *writeCall =
            builder.CreateCall(writeFunction, {value});
        writeCall->setDebugLoc(store->getDebugLoc());
        store->eraseFromParent();
        ++rewritten;
        continue;
      }
      auto *call = llvm::dyn_cast<llvm::CallBase>(inst);
      if (call == nullptr) {
        continue;
      }
      if (std::optional<NativeRegisterPartialReadInfo> partial =
              parseNativeRegisterPartialRead(*call)) {
        if (partial->Global != global || !valueType->isIntegerTy() ||
            !call->getType()->isIntegerTy()) {
          continue;
        }
        unsigned fullWidth = valueType->getIntegerBitWidth();
        if (partial->ReadWidth == 0 || partial->ReadWidth > fullWidth ||
            partial->BitOffset > fullWidth - partial->ReadWidth ||
            !call->getType()->isIntegerTy(partial->ReadWidth)) {
          continue;
        }
        llvm::IRBuilder<> builder(call);
        llvm::Function *readFunction =
            getOrInsertNativeSysRegReadIntrinsic(module, target.Name,
                                                 valueType);
        llvm::CallInst *readCall = builder.CreateCall(readFunction, {});
        readCall->setDebugLoc(call->getDebugLoc());
        llvm::Value *value = readCall;
        if (partial->BitOffset != 0) {
          value = builder.CreateLShr(
              value, llvm::ConstantInt::get(valueType, partial->BitOffset),
              "sysreg.partial.shift");
        }
        if (value->getType() != call->getType()) {
          value = builder.CreateTrunc(value, call->getType(),
                                      "sysreg.partial.read");
        }
        call->replaceAllUsesWith(value);
        call->eraseFromParent();
        ++rewritten;
        continue;
      }
      if (std::optional<NativeRegisterPartialWriteInfo> partial =
              parseNativeRegisterPartialWrite(*call)) {
        if (partial->Global != global || partial->Value == nullptr ||
            !valueType->isIntegerTy() ||
            !partial->Value->getType()->isIntegerTy()) {
          continue;
        }
        unsigned fullWidth = valueType->getIntegerBitWidth();
        if (partial->WriteWidth == 0 || partial->WriteWidth > fullWidth ||
            partial->BitOffset > fullWidth - partial->WriteWidth ||
            !partial->Value->getType()->isIntegerTy(partial->WriteWidth)) {
          continue;
        }
        llvm::IRBuilder<> builder(call);
        llvm::Function *readFunction =
            getOrInsertNativeSysRegReadIntrinsic(module, target.Name,
                                                 valueType);
        llvm::CallInst *readCall = builder.CreateCall(readFunction, {});
        readCall->setDebugLoc(call->getDebugLoc());
        llvm::APInt fieldMask =
            llvm::APInt::getLowBitsSet(fullWidth, partial->WriteWidth)
                .shl(partial->BitOffset)
                .zextOrTrunc(fullWidth);
        llvm::APInt keepMask = ~fieldMask;
        llvm::Value *cleared = builder.CreateAnd(
            readCall, llvm::ConstantInt::get(valueType, keepMask),
            "sysreg.partial.clear");
        llvm::Value *insert = partial->Value;
        if (insert->getType() != valueType) {
          insert = builder.CreateZExt(insert, valueType,
                                      "sysreg.partial.zext");
        }
        if (partial->BitOffset != 0) {
          insert = builder.CreateShl(
              insert, llvm::ConstantInt::get(valueType, partial->BitOffset),
              "sysreg.partial.insert");
        }
        insert = builder.CreateAnd(
            insert, llvm::ConstantInt::get(valueType, fieldMask),
            "sysreg.partial.mask");
        llvm::Value *merged =
            builder.CreateOr(cleared, insert, "sysreg.partial.merged");
        llvm::Function *writeFunction =
            getOrInsertNativeSysRegWriteIntrinsic(module, target.Name,
                                                  valueType);
        llvm::CallInst *writeCall =
            builder.CreateCall(writeFunction, {merged});
        writeCall->setDebugLoc(call->getDebugLoc());
        call->eraseFromParent();
        ++rewritten;
        continue;
      }
    }

    if (!global->use_empty()) {
      continue;
    }
    units.erase(global);
    global->eraseFromParent();
  }
  return rewritten;
}

// 收集指针表达式树（PHI/select）中直接引用的寄存器全局；visited 防止自环。
// 返回 false 表示树中存在非寄存器叶子（RAM 指针、参数、GEP、非寄存器全局、
// 空指针、调用结果等），调用方必须放弃整条指针表达式的规整。
bool collectRegisterGlobalsFromPointerValue(
    llvm::Value *value,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    llvm::SmallVectorImpl<llvm::GlobalVariable *> &globals,
    llvm::SmallPtrSetImpl<llvm::Value *> &visited) {
  if (value == nullptr) {
    return false;
  }
  if (!visited.insert(value).second) {
    return true;
  }
  value = value->stripPointerCasts();
  if (llvm::GlobalVariable *global = registerGlobalFromValue(value, units)) {
    globals.push_back(global);
    return true;
  }
  if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
    bool trueOk = collectRegisterGlobalsFromPointerValue(
        select->getTrueValue(), units, globals, visited);
    bool falseOk = collectRegisterGlobalsFromPointerValue(
        select->getFalseValue(), units, globals, visited);
    return trueOk && falseOk;
  }
  if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
    if (phi->getNumIncomingValues() == 0) {
      return false;
    }
    for (llvm::Value *incoming : phi->incoming_values()) {
      if (!collectRegisterGlobalsFromPointerValue(incoming, units, globals,
                                                  visited)) {
        return false;
      }
    }
    return true;
  }
  return false;
}

// 指针 PHI/select 向量 load 的存储整数类型：所有被引用寄存器全局必须一致。
llvm::IntegerType *vectorPointerLoadStorageIntType(
    llvm::Value *pointer,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units) {
  if (!llvm::isa<llvm::PHINode>(pointer) &&
      !llvm::isa<llvm::SelectInst>(pointer)) {
    return nullptr;
  }
  llvm::SmallVector<llvm::GlobalVariable *, 4> globals;
  llvm::SmallPtrSet<llvm::Value *, 8> visited;
  if (!collectRegisterGlobalsFromPointerValue(pointer, units, globals,
                                              visited) ||
      globals.empty()) {
    return nullptr;
  }
  llvm::IntegerType *storageIntTy = nullptr;
  for (llvm::GlobalVariable *global : globals) {
    auto *intTy = llvm::dyn_cast<llvm::IntegerType>(global->getValueType());
    if (intTy == nullptr ||
        (storageIntTy != nullptr && storageIntTy != intTy)) {
      return nullptr;
    }
    storageIntTy = intTy;
  }
  return storageIntTy;
}

// 复制寄存器访问 metadata 时显式清除类型相关 attachment（!range/!fpmath 等），
// 避免向量值的 metadata 落到等宽整数 load/store 上触发 LLVM verifier 报错。
void copySafeRegisterAccessMetadata(llvm::Instruction &dst,
                                    const llvm::Instruction &src) {
  dst.copyMetadata(src);
  dst.setMetadata(llvm::LLVMContext::MD_range, nullptr);
  dst.setMetadata(llvm::LLVMContext::MD_fpmath, nullptr);
  dst.setMetadata(llvm::LLVMContext::MD_nonnull, nullptr);
  dst.setMetadata(llvm::LLVMContext::MD_align, nullptr);
  dst.setMetadata(llvm::LLVMContext::MD_dereferenceable, nullptr);
  dst.setMetadata(llvm::LLVMContext::MD_dereferenceable_or_null, nullptr);
  dst.setMetadata(llvm::LLVMContext::MD_noundef, nullptr);
}

bool isCanonicalizableVectorRegisterType(llvm::Type *type,
                                         llvm::IntegerType *storageIntTy,
                                         const llvm::DataLayout &dl) {
  auto *vecTy = llvm::dyn_cast<llvm::FixedVectorType>(type);
  if (vecTy == nullptr || !vecTy->isSized() ||
      vecTy->getElementType()->isPointerTy()) {
    return false;
  }
  llvm::TypeSize primSize = vecTy->getPrimitiveSizeInBits();
  llvm::TypeSize dlSize = dl.getTypeSizeInBits(vecTy);
  return !primSize.isScalable() && !dlSize.isScalable() &&
         primSize.getFixedValue() == storageIntTy->getBitWidth() &&
         dlSize.getFixedValue() == storageIntTy->getBitWidth();
}

} // namespace

// 把寄存器全局上的定宽向量 load/store 规整为等宽整数 load/store + bitcast，
// 使局部 SSA 的寄存器读写模型可以按整宽整数处理向量寄存器（如 MMX XMM）。
uint64_t canonicalizeVectorRegisterAccesses(
    llvm::Module &module,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units) {
  const llvm::DataLayout &dl = module.getDataLayout();
  struct LoadCandidate {
    llvm::LoadInst *Load = nullptr;
    llvm::IntegerType *StorageIntTy = nullptr;
    bool FromPointerPhiOrSelect = false;
  };
  struct StoreCandidate {
    llvm::StoreInst *Store = nullptr;
    llvm::IntegerType *StorageIntTy = nullptr;
  };
  std::vector<LoadCandidate> loads;
  std::vector<StoreCandidate> stores;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        if (load->isVolatile() || load->isAtomic()) {
          continue;
        }
        llvm::IntegerType *storageIntTy = nullptr;
        bool fromPointerPhiOrSelect = false;
        auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
            load->getPointerOperand()->stripPointerCasts());
        if (global != nullptr) {
          if (units.find(global) == units.end()) {
            continue;
          }
          storageIntTy =
              llvm::dyn_cast<llvm::IntegerType>(global->getValueType());
          if (storageIntTy == nullptr) {
            continue;
          }
        } else {
          storageIntTy = vectorPointerLoadStorageIntType(
              load->getPointerOperand(), units);
          if (storageIntTy == nullptr) {
            continue;
          }
          fromPointerPhiOrSelect = true;
        }
        if (!isCanonicalizableVectorRegisterType(load->getType(),
                                                 storageIntTy, dl)) {
          continue;
        }
        loads.push_back(
            LoadCandidate{load, storageIntTy, fromPointerPhiOrSelect});
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        if (store->isVolatile() || store->isAtomic()) {
          continue;
        }
        auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
            store->getPointerOperand()->stripPointerCasts());
        if (global == nullptr || units.find(global) == units.end()) {
          continue;
        }
        auto *storageIntTy =
            llvm::dyn_cast<llvm::IntegerType>(global->getValueType());
        if (storageIntTy == nullptr ||
            !isCanonicalizableVectorRegisterType(
                store->getValueOperand()->getType(), storageIntTy, dl)) {
          continue;
        }
        stores.push_back(StoreCandidate{store, storageIntTy});
      }
    }
  }

  uint64_t rewritten = 0;
  bool retypedPointerPhiOrSelectLoad = false;
  for (const LoadCandidate &candidate : loads) {
    llvm::LoadInst *load = candidate.Load;
    llvm::IRBuilder<> builder(load);
    auto *rawLoad = builder.CreateAlignedLoad(
        candidate.StorageIntTy, load->getPointerOperand(), load->getAlign(),
        load->getName() + ".vec_reg");
    copySafeRegisterAccessMetadata(*rawLoad, *load);
    rawLoad->setDebugLoc(load->getDebugLoc());
    llvm::Value *cast =
        builder.CreateBitCast(rawLoad, load->getType(), load->getName());
    load->replaceAllUsesWith(cast);
    load->eraseFromParent();
    retypedPointerPhiOrSelectLoad |= candidate.FromPointerPhiOrSelect;
    ++rewritten;
  }
  for (const StoreCandidate &candidate : stores) {
    llvm::StoreInst *store = candidate.Store;
    llvm::IRBuilder<> builder(store);
    llvm::Value *rawVal = builder.CreateBitCast(
        store->getValueOperand(), candidate.StorageIntTy, "vec_reg.store");
    auto *rawStore = builder.CreateAlignedStore(
        rawVal, store->getPointerOperand(), store->getAlign());
    copySafeRegisterAccessMetadata(*rawStore, *store);
    rawStore->setDebugLoc(store->getDebugLoc());
    store->eraseFromParent();
    ++rewritten;
  }
  if (retypedPointerPhiOrSelectLoad) {
    // 指针 PHI/select 的向量 load 已先规整为等宽整数 load，再交给通用展开逻辑
    // 拆成逐寄存器 load；这样后续局部 SSA 才能看到直接寄存器读。
    (void)canonicalizeRegisterPointerPhiLoads(module, units);
  }
  return rewritten;
}

namespace {

bool isForwardedVarArgTailSlot(const NativeRegisterCallsiteSlotEvidence &slot) {
  return slot.Origin == NativeRegisterCallsiteValueOrigin::ForwardedEntry ||
         slot.ForwardedEntryLike;
}

struct VarArgCallInIndex {
  std::map<uint64_t, std::vector<llvm::CallInst *>> ByCallsite;
  std::vector<llvm::CallInst *> All;
};

const VarArgCallInIndex &varArgCallInIndexFor(
    std::map<llvm::Function *, VarArgCallInIndex> &cache,
    llvm::Function &function) {
  auto found = cache.find(&function);
  if (found != cache.end()) {
    return found->second;
  }
  VarArgCallInIndex index;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *node = llvm::dyn_cast<llvm::CallInst>(&inst);
    if (node == nullptr) {
      continue;
    }
    std::optional<NativeRegisterBoundaryInfo> info =
        parseNativeRegisterBoundary(*node);
    if (!info || info->Kind != NativeRegisterBoundaryKind::CallIn) {
      continue;
    }
    index.All.push_back(node);
    if (info->CallsiteId != 0) {
      index.ByCallsite[info->CallsiteId].push_back(node);
    }
  }
  return cache.emplace(&function, std::move(index)).first->second;
}

void markForwardedVarArgTailCallIns(
    llvm::CallBase &call,
    llvm::ArrayRef<NativeRegisterCallInputSlot> slots,
    std::map<llvm::Function *, VarArgCallInIndex> &indexCache) {
  if (slots.empty()) {
    return;
  }
  llvm::Function *function = call.getFunction();
  if (function == nullptr) {
    return;
  }
  const uint64_t callsiteId = getNativeRegisterCallsiteId(call);
  const VarArgCallInIndex &index = varArgCallInIndexFor(indexCache, *function);
  std::vector<llvm::CallInst *> fallbackCandidates;
  const std::vector<llvm::CallInst *> *candidates = nullptr;
  if (callsiteId != 0) {
    auto it = index.ByCallsite.find(callsiteId);
    if (it == index.ByCallsite.end()) {
      return;
    }
    candidates = &it->second;
  } else {
    for (llvm::CallInst *node : index.All) {
      if (node->comesBefore(&call)) {
        fallbackCandidates.push_back(node);
      }
    }
    candidates = &fallbackCandidates;
  }
  for (llvm::CallInst *node : *candidates) {
    std::optional<NativeRegisterBoundaryInfo> info =
        parseNativeRegisterBoundary(*node);
    if (!info || info->Kind != NativeRegisterBoundaryKind::CallIn) {
      continue;
    }
    if (info->Global == nullptr) {
      continue;
    }
    const uint64_t nodeStart = info->BitOffset;
    const uint64_t nodeEnd = nodeStart + info->BitWidth;
    for (const NativeRegisterCallInputSlot &slot : slots) {
      if (slot.Kind != NativeRegisterCallInputSlotKind::Register ||
          info->Global->getName() != slot.UnitName) {
        continue;
      }
      const uint64_t slotStart = slot.OffsetBits;
      const uint64_t slotEnd =
          slotStart + (slot.SizeBits != 0 ? slot.SizeBits : info->BitWidth);
      if (slotStart < nodeEnd && nodeStart < slotEnd) {
        node->setMetadata("notdec.vararg_forwarded_entry",
                          llvm::MDNode::get(call.getContext(), {}));
        break;
      }
    }
  }
}

std::vector<NativeRegisterCallInputSlot>
parseVarArgTailInputsMetadata(const llvm::CallBase &call) {
  std::vector<NativeRegisterCallInputSlot> slots;
  llvm::MDNode *node = call.getMetadata("notdec.vararg_tail_inputs");
  if (node == nullptr) {
    return slots;
  }
  for (const llvm::MDOperand &operand : node->operands()) {
    auto *text = llvm::dyn_cast_or_null<llvm::MDString>(operand.get());
    if (text == nullptr) {
      continue;
    }
    llvm::SmallVector<llvm::StringRef, 4> fields;
    text->getString().split(fields, ',');
    if (fields.size() != 4) {
      continue;
    }
    uint64_t offsetBits = 0;
    uint64_t sizeBits = 0;
    if (fields[1].getAsInteger(10, offsetBits) ||
        fields[2].getAsInteger(10, sizeBits)) {
      continue;
    }
    NativeRegisterCallInputSlot slot;
    slot.Kind = NativeRegisterCallInputSlotKind::Register;
    slot.UnitName = fields[0].str();
    slot.OffsetBits = static_cast<unsigned>(offsetBits);
    slot.SizeBits = static_cast<unsigned>(sizeBits);
    slot.Float = fields[3] == "1";
    slots.push_back(std::move(slot));
  }
  return slots;
}

// 汇总外部声明形状与间接调用输入槽，并把结果挂到模块 metadata 上。
void finalizeExternalAndIndirectCallShapes(
    llvm::Module &module,
    const AbiFacts &abi,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    const std::vector<NativeRegisterExternalCallsite> &externalCallsites,
    const std::set<std::string> &inferredExternalCallees,
    const NativeExternalCallShapeMap &externalShapes,
    const NativeExternalCallsiteShapeMap &externalCallsiteShapes,
    llvm::ArrayRef<NativeCallsiteHint> callsiteHints,
    std::map<std::string, NativeExternalCallShape, std::less<>>
        &inferredDeclarationShapes,
    std::map<const llvm::CallBase *,
             std::vector<NativeRegisterCallInputSlot>> &indirectInputs) {
  // 未命中逐点 shape 的未知外部 callee 用声明的统一固定前缀；变参声明
  // 的固定前缀取“元数恰好等于 FixedArgs”的调用点证据，保留整数/浮点槽的
  // 真实寄存器顺序（不能只按 untyped integer 槽猜）。
  // 按模块顺序单次扫描调用点，建立 (callee, fixed arity) -> 首个 callsite
  // shape 的索引，避免每个变参声明都重扫整个模块指令流（O(V·I)）。
  std::unordered_map<
      std::string,
      std::unordered_map<size_t, const NativeExternalCallShape *>>
      firstCallsiteShapeByCalleeAndArity;
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr) {
        continue;
      }
      llvm::Function *called = call->getCalledFunction();
      if (called == nullptr) {
        continue;
      }
      auto callsiteIt = externalCallsiteShapes.find(call);
      if (callsiteIt == externalCallsiteShapes.end()) {
        continue;
      }
      auto &byArity =
          firstCallsiteShapeByCalleeAndArity[called->getName().str()];
      byArity.emplace(callsiteIt->second.Inputs.size(),
                      &callsiteIt->second);
    }
  }
  for (const std::string &callee : inferredExternalCallees) {
    NativeExternalCallShape shape;
    auto declarationIt = externalShapes.find(callee);
    if (declarationIt != externalShapes.end()) {
      shape = declarationIt->second;
    }
    if (shape.VarArg) {
      auto calleeIt = firstCallsiteShapeByCalleeAndArity.find(callee);
      if (calleeIt != firstCallsiteShapeByCalleeAndArity.end()) {
        auto callsiteIt =
            calleeIt->second.find(static_cast<size_t>(shape.FixedArgs));
        if (callsiteIt != calleeIt->second.end()) {
          shape.Inputs = callsiteIt->second->Inputs;
        }
      }
    }
    inferredDeclarationShapes.emplace(callee, std::move(shape));
  }
  if (!inferredDeclarationShapes.empty()) {
    attachNativeExternalInputMetadata(module, inferredDeclarationShapes);
  }

  // 间接调用没有 callee Function 对象。复用旧路径已经验证过的逐调用点证据
  // 推断（LocalDefinition / ForwardedEntry / CallClobber 分类），把结果同时交给
  // builder（只对本调用点推断出的槽生成 call_in）和接口重建（按同一份槽列表
  // 构造类型化函数指针调用）。空列表也要记录：它表示这个调用点推断为 0 参，
  // 不能退回“所有 ABI 证据槽”的盲采集。
  inferIndirectCallInputs(externalCallsites, indirectInputs);
  for (const NativeRegisterExternalCallsite &callsite : externalCallsites) {
    if (callsite.Call == nullptr || !callsite.Indirect ||
        callsite.Kind != NativeRegisterExternalCallsiteKind::UnknownExternal) {
      continue;
    }
    indirectInputs.emplace(callsite.Call,
                           std::vector<NativeRegisterCallInputSlot>{});
  }
  // 用户显式给出的间接调用输入槽覆盖静态推断：空列表同样合法（0 参）。
  // 未给 Params 但给了 StackArgBytes 时，按 ABI 栈实参窗口
  // [baseOffset, baseOffset + stack_arg_bytes) 裁剪推断出的栈输入槽：
  // baseOffset 取 StackInputsInOrder 中同栈空间条目的最小 Offset，统一
  // 覆盖 SysV（8）、Win64（40）和尾调用；窗口外的补位/对齐槽不属于实参。
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr) {
        continue;
      }
      const NativeCallsiteHint *hint =
          findNativeCallsiteHint(*call, callsiteHints);
      if (hint == nullptr || !hint->Indirect) {
        continue;
      }
      if (hint->Params.has_value()) {
        std::vector<NativeRegisterCallInputSlot> slots;
        for (const NativeRegisterSlotSpec &spec : *hint->Params) {
          std::optional<NativeRegisterCallInputSlot> slot =
              callInputSlotForHintParam(spec, units, module);
          if (slot) {
            slots.push_back(std::move(*slot));
          }
        }
        indirectInputs[call] = std::move(slots);
        continue;
      }
      if (!hint->StackArgBytes.has_value()) {
        continue;
      }
      auto inputsIt = indirectInputs.find(call);
      if (inputsIt == indirectInputs.end()) {
        continue;
      }
      filterIndirectStackSlotsByStackArgBytes(inputsIt->second,
                                              *hint->StackArgBytes, abi);
    }
  }
  warnUnmatchedNativeCallsiteHints(
      module, callsiteHints, [](const NativeCallsiteHint &hint) {
        return hint.Params.has_value() || hint.Returns.has_value() ||
               hint.Preserves.has_value() || hint.NoReturn.has_value();
      });
  attachNativeIndirectInputMetadata(module, indirectInputs);
}

} // namespace

void filterIndirectStackSlotsByStackArgBytes(
    std::vector<NativeRegisterCallInputSlot> &slots, uint64_t stackArgBytes,
    const AbiFacts &abi) {
  // 非 8 字节倍数说明调用点栈实参区契约不完整：保守不裁。
  if (stackArgBytes % 8 != 0) {
    return;
  }
  slots.erase(
      std::remove_if(
          slots.begin(), slots.end(),
          [&](const NativeRegisterCallInputSlot &slot) {
            if (slot.Kind != NativeRegisterCallInputSlotKind::Stack) {
              return false;
            }
            // 每个栈空间的实参区起点以 ABI 栈 pentry 的最小偏移为准
            // （SysV 8、Win64 40），不能用 StackShift 代替；找不到匹配空间
            // 时保守保留该槽。
            std::optional<uint64_t> baseOffset;
            for (const AbiFacts::StackSlot &entry : abi.StackInputsInOrder) {
              if (entry.Space != slot.StackSpace) {
                continue;
              }
              if (!baseOffset || entry.Offset < *baseOffset) {
                baseOffset = entry.Offset;
              }
            }
            if (!baseOffset) {
              return false;
            }
            if (slot.StackOffset < *baseOffset) {
              return true;
            }
            const uint64_t relative = slot.StackOffset - *baseOffset;
            const uint64_t slotBytes =
                slot.StackSize != 0
                    ? static_cast<uint64_t>(slot.StackSize)
                    : (static_cast<uint64_t>(slot.SizeBits) + 7) / 8;
            return slotBytes == 0 || relative > stackArgBytes ||
                   slotBytes > stackArgBytes - relative;
          }),
      slots.end());
}

NativeLocalRegisterSSASummary
runNativeLocalRegisterSSA(llvm::Module &module,
                          const NativeLocalRegisterSSAOptions &options) {
  NativeLocalRegisterSSASummary summary;
  NativeExternalPrototypeMap externalPrototypes =
      defaultNativeExternalPrototypes();
  if (!options.ExternalPrototypesJsonPath.empty()) {
    std::string errorMessage;
    std::optional<NativeExternalPrototypeMap> loaded =
        loadNativeExternalPrototypesJson(options.ExternalPrototypesJsonPath,
                                         errorMessage);
    if (loaded) {
      for (auto &[name, prototype] : *loaded) {
        externalPrototypes[name] = std::move(prototype);
      }
    } else {
      llvm::errs() << "warning: failed to load external prototypes: "
                   << errorMessage << '\n';
    }
  }
  // 内联原型优先级最高，覆盖 JSON 与内置表。
  for (const auto &[name, prototype] : options.ExternalPrototypes) {
    externalPrototypes[name] = prototype;
  }
  auto tStart = std::chrono::steady_clock::now();
  auto tPhase = tStart;
  // 已知 noreturn 调用的后继截断：结构规范化，且必须在局部 SSA 之前完成，
  // 否则边界值会建立在不可达代码上。用户通过 functions[].attributes 声明的
  // doesNotReturn 与外部原型同等对待。
  std::set<llvm::Function *> declaredNoReturnFunctions;
  for (llvm::Function &function : module) {
    if (function.doesNotReturn()) {
      declaredNoReturnFunctions.insert(&function);
    }
  }
  truncateKnownNoReturnCalls(module, externalPrototypes, nullptr,
                             &declaredNoReturnFunctions);
  truncateCallsiteHintNoReturnCalls(module, options.CallsiteHints);
  // 调用点 hint 截断后，可能让新的内部函数失去全部 ReturnInst；在局部 SSA
  // 之前把内部 noreturn 沿调用图传播到不动点。
  truncateKnownAndDerivedNoReturnCalls(
      module, externalPrototypes, nullptr, &declaredNoReturnFunctions);
  // 变参提示在结构规整之前挂到真实调用指令上：此时还没有 call_in/call_out
  // 边界 helper 干扰 occurrence，block 名也还是用户配置里看到的名字。
  attachCallsiteVarArgHintMetadata(module, options.CallsiteHints);
  // 间接调用点的显式 returns（含空列表 = void）同样在边界 helper 插入前
  // 固化到真实调用指令上，供只读 Phase 2/3 消费。
  attachCallsiteIndirectReturnHintMetadata(module, options.CallsiteHints);
  // 纯外部转发 thunk 必须在外部调用形状推断之前消掉：否则 thunk 的 0 参调用
  // 会把外部 callee 的元数拖成 0，调用者写入的寄存器证据也传不进真实调用点。
  // 转发后若目标已知 noreturn，调用者自身也要按同样的规则截断。
  if (options.RunPreNormalization && forwardPureExternalThunks(module) > 0) {
    truncateKnownAndDerivedNoReturnCalls(
        module, externalPrototypes, nullptr, &declaredNoReturnFunctions);
  }
  printLocalTiming("noreturn-truncation", localSecondsSince(tPhase));
  tPhase = std::chrono::steady_clock::now();

  LocalRangeBuilderOptions builderOptions;
  builderOptions.IgnoredRegisters = options.IgnoredRegisters;
  builderOptions.AttachMetadata = options.AttachMetadata;
  if (std::optional<NativeAbiSpec> abiSpec = readNativeAbiMetadata(module);
      abiSpec && !abiSpec->StackPointerRegister.empty()) {
    builderOptions.IgnoredRegisters.insert(abiSpec->StackPointerRegister);
  }

  if (options.RunPreNormalization) {
    // 栈 canary 检查会制造"读 canary -> 比较 -> 分支"的死依赖，先把整段
    // 识别掉；否则局部 SSA 会给 canary 寄存器造入口读。
    NativeStackCanaryCleanupSummary canary =
        runNativeStackCanaryCleanup(module);
    if (options.PrintSummary) {
      printNativeStackCanaryCleanupSummary(canary, llvm::errs());
    }
  }

  printLocalTiming("canary-cleanup", localSecondsSince(tPhase));
  tPhase = std::chrono::steady_clock::now();
  std::map<llvm::GlobalVariable *, RegisterUnit> units =
      collectRegisterUnits(module);
  if (units.empty()) {
    return summary;
  }
  if (options.RunPreNormalization) {
    // 寄存器指针 PHI load（InstCombine 折叠出来的 `%p = phi ptr [...]` 形式）
    // 和 x87 窗口访问必须先规整成局部 SSA 认得的形态。
    (void)canonicalizeRegisterPointerPhiLoads(module, units);
    (void)canonicalizeX87WindowAccesses(module, units);
  }
  // 硬件浮点控制/状态寄存器是无条件前置规整：无论是否跑其它前置步骤，
  // 任何进入本阶段的模块都把 fpcr/fpsr/MXCSR 全局访问改写为环境 intrinsic。
  (void)canonicalizeFloatingPointControlRegisters(module, units);
  printLocalTiming("canonicalize", localSecondsSince(tPhase));
  tPhase = std::chrono::steady_clock::now();
  AbiFacts abi = collectAbiFacts(module, units);
  // 必须在 vararg 改写 / spill-reload 前向等前置规整之前采集：这些步骤可能
  // 删除或改写 @RSP 的 store。也必须在 builder 删除 @RSP 读写之前。
  llvm::DenseSet<llvm::CallBase *> dynamicSpCallsites;
  captureCallsiteStackPointerOffsets(module, abi.StackPointer,
                                     dynamicSpCallsites);

  if (options.RunPreNormalization && options.EnableVarArgRecovery) {
    // 变参序言恢复：否则保存区会把 6 个 GPR + 8 个 XMM 全变成假形参。
    NativeVarArgRewriteOptions varArgOptions;
    varArgOptions.RewriteVarArgs = true;
    varArgOptions.AttachMetadata = true;
    NativeVarArgRewriteSummary varArgSummary =
        runNativeVarArgRewrite(module, varArgOptions);
    if (options.PrintSummary) {
      printNativeVarArgRewriteSummary(varArgSummary, llvm::errs());
    }
    retypeVarArgFunctions(module);
    printLocalTiming("vararg-rewrite", localSecondsSince(tPhase));
    tPhase = std::chrono::steady_clock::now();
  }

  // 前置规整：把"寄存器 spill 到固定栈槽、调用后 reload 回来再写回寄存器"的
  // 模式前向成普通 SSA 值。否则局部 SSA 会把 callee-saved 的保存/恢复当成
  // 真正的入口读，接口里凭空多出 RBX/RBP/R12-R15 形参。
  {
    std::vector<llvm::GlobalVariable *> registerGlobals;
    registerGlobals.reserve(units.size());
    for (const RegisterUnit *unit : unitsInCreationOrder(module, units)) {
      registerGlobals.push_back(unit->Global);
    }
    NativeSpillReloadForwardSummary spillForward =
        forwardNativeSpillReloads(module, abi.StackPointer, registerGlobals,
                                  /*forwardCrossBlockSaves=*/true);
    if (options.PrintSummary) {
      printNativeSpillReloadForwardSummary(spillForward, llvm::errs());
    }
  }
  // 位于 spill/reload 前向之后、pre-scan/FunctionBuilder 之前：前向与局部 SSA 只按整宽整数建模寄存器访存。
  (void)canonicalizeVectorRegisterAccesses(module, units);

  printLocalTiming("spill-forward", localSecondsSince(tPhase));
  tPhase = std::chrono::steady_clock::now();
  NativeExternalCallShapeMap externalShapes =
      buildExternalCallShapes(module, units, abi, externalPrototypes);
  // 记录推断前没有内置/JSON 原型的外部声明。inferExternalCallShapes 会把
  // 推断出的未知外部原型写回 externalPrototypes；接口重建阶段拿不到这份
  // 可变 map，所以只对这些声明落一份临时 metadata 交接固定前缀。
  std::set<std::string> inferredExternalCallees;
  for (llvm::Function &function : module) {
    if (!function.isDeclaration() || function.isIntrinsic() ||
        function.getName().starts_with("notdec.")) {
      continue;
    }
    if (lookupNativeExternalPrototype(externalPrototypes,
                                      function.getName()) == nullptr) {
      inferredExternalCallees.insert(function.getName().str());
    }
  }
  std::vector<NativeRegisterCallInputSlot> evidenceSlots =
      unknownExternalEvidenceSlots(abi, module);

  // 快速粗粒度 pre-scan 后由 builder 先发出候选 call_in，再做逐调用点证据
  // 推断并精确裁剪。
  {
    std::map<llvm::Function *, FunctionSummaryFacts> facts =
        computeQuickRegisterPreScan(module, units, abi,
                                    builderOptions.IgnoredRegisters,
                                    externalShapes);
    printLocalTiming("prescan", localSecondsSince(tPhase));
    tPhase = std::chrono::steady_clock::now();

    LocalSsaBuilderState builderState;
    builderState.DynamicSpCallsites = dynamicSpCallsites;
    builderState.LocalEvidenceSlots = evidenceSlots;
    builderState.LocalExternalShapes = &externalShapes;

    // SysV x86-64 vararg calls pass the SSE register count in %al right before
    // CALL. FunctionBuilder erases dead raw @RAX stores during local SSA
    // construction, so capture any constant low byte of @RAX before builder.
    std::map<const llvm::CallBase *, unsigned> preSsaAlCounts;
    if (isLikelyX86_64SysVAbi(abi)) {
      for (llvm::Function &function : module) {
        if (function.isDeclaration()) {
          continue;
        }
        for (llvm::Instruction &inst : llvm::instructions(function)) {
          auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
          if (call == nullptr || !isAnalyzableCall(*call)) {
            continue;
          }
          NativeRegisterExternalCallsite probe;
          probe.Call = call;
          if (std::optional<unsigned> al =
                  constantLowByteBeforeCall(probe, units, "RAX")) {
            preSsaAlCounts.emplace(call, *al);
          }
        }
      }
    }

    for (llvm::Function &function : module) {
      if (function.isDeclaration()) {
        continue;
      }
      ++summary.FunctionsSeen;
      LocalRangeBuilderStats functionSummary;
      FunctionBuilder builder(function, units, facts, abi, builderOptions,
                              functionSummary, builderState);
      builder.run();
      summary.LoadsSeen += functionSummary.LoadsSeen;
      summary.LoadsReplaced += functionSummary.LoadsReplaced;
      summary.PhisCreated += functionSummary.PhisCreated;
      summary.DeadStoresRemoved += functionSummary.DeadStoresRemoved;
    }
    printLocalTiming("builder", localSecondsSince(tPhase));
    tPhase = std::chrono::steady_clock::now();

    LocalSsaCallsiteEvidenceOptions evidenceOpts;
    evidenceOpts.IgnoredRegisters = builderOptions.IgnoredRegisters;
    evidenceOpts.ExternalShapes = &externalShapes;
    evidenceOpts.EvidenceSlots = &evidenceSlots;
    evidenceOpts.FloatWrittenValues = &builderState.FloatWrittenValues;
    evidenceOpts.Sound = options.Sound;
    std::vector<NativeRegisterExternalCallsite> callsites =
        collectLocalSsaExternalCallsiteEvidence(module, units, abi,
                                                evidenceOpts);
    for (NativeRegisterExternalCallsite &callsite : callsites) {
      auto alIt = preSsaAlCounts.find(callsite.Call);
      if (alIt != preSsaAlCounts.end()) {
        callsite.ConstantLowByteRax = alIt->second;
      }
    }
    printLocalTiming("evidence-collect", localSecondsSince(tPhase));
    tPhase = std::chrono::steady_clock::now();
    NativeExternalCallsiteShapeMap externalCallsiteShapes =
        inferExternalCallShapes(externalPrototypes, callsites, units,
                                /*annotateVarArgTailInputs=*/true);
    externalShapes =
        buildExternalCallShapes(module, units, abi, externalPrototypes);
    for (const NativeRegisterExternalCallsite &callsite : callsites) {
      if (callsite.Call == nullptr ||
          callsite.Kind !=
              NativeRegisterExternalCallsiteKind::UnknownExternal ||
          callsite.Indirect ||
          externalCallsiteShapes.count(callsite.Call) != 0) {
        continue;
      }
      auto declarationIt = externalShapes.find(callsite.CalleeName);
      if (declarationIt != externalShapes.end()) {
        externalCallsiteShapes.emplace(callsite.Call, declarationIt->second);
        continue;
      }
      if (lookupNativeExternalPrototype(externalPrototypes,
                                        callsite.CalleeName) == nullptr) {
        externalCallsiteShapes.emplace(callsite.Call,
                                       NativeExternalCallShape{});
      }
    }

    std::map<std::string, NativeExternalCallShape, std::less<>>
        inferredDeclarationShapes;
    std::map<const llvm::CallBase *,
             std::vector<NativeRegisterCallInputSlot>>
        indirectInputs;
    finalizeExternalAndIndirectCallShapes(
        module, abi, units, callsites, inferredExternalCallees,
        externalShapes, externalCallsiteShapes, options.CallsiteHints,
        inferredDeclarationShapes, indirectInputs);

    // FIRST: external/indirect callsites 的 call_in 候选先按精确槽集合裁剪。
    // 之后内部 vararg 的固定前缀效应摘要才能看到已经裁剪干净的外部/间接
    // call_in，不会被它们误标记。
    std::map<const llvm::CallBase *,
             std::vector<NativeRegisterCallInputSlot>>
        selectedSlots;
    for (const auto &[call, shape] : externalCallsiteShapes) {
      if (call == nullptr) {
        continue;
      }
      std::vector<NativeRegisterCallInputSlot> &selected =
          selectedSlots[call];
      selected.insert(selected.end(), shape.Inputs.begin(),
                      shape.Inputs.end());
    }
    for (const auto &[call, slots] : indirectInputs) {
      if (call == nullptr) {
        continue;
      }
      selectedSlots[call] = slots;
    }
    (void)pruneUnselectedLocalCallIns(module, selectedSlots, units);
    printLocalTiming("evidence-shapes", localSecondsSince(tPhase));
    tPhase = std::chrono::steady_clock::now();

    // builder 在调用点形状推断之前运行，外部 vararg 尾巴是在这里才被接受的。
    // 消费推断阶段挂在真实调用上的 !notdec.vararg_tail_inputs，给对应 call_in
    // 补上 !notdec.vararg_forwarded_entry，随后清掉临时交接 metadata。
    std::map<llvm::Function *, VarArgCallInIndex> varArgCallInIndices;
    for (llvm::Function &function : module) {
      if (function.isDeclaration()) {
        continue;
      }
      for (llvm::Instruction &inst : llvm::instructions(function)) {
        auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
        if (call == nullptr ||
            call->getMetadata("notdec.vararg_tail_inputs") == nullptr) {
          continue;
        }
        std::vector<NativeRegisterCallInputSlot> tailSlots =
            parseVarArgTailInputsMetadata(*call);
        markForwardedVarArgTailCallIns(*call, tailSlots,
                                       varArgCallInIndices);
        call->setMetadata("notdec.vararg_tail_inputs", nullptr);
      }
    }
    // 不透明调用点的 preserves 提示在符号边界构建完成后固化成临时
    // metadata，供只读 Phase 2/3（含仅凭快照起跑）按同一掩码语义消费。
    attachCallsitePreservesHintMetadata(module, options.CallsiteHints,
                                        options.FunctionPreserves, units, abi,
                                        &options.PinnedSignatures,
                                        &externalPrototypes);

    // 内部 vararg 的固定参数前缀必须来自 callee 精确的入口读事实。
    // quick pre-scan 对外部未知调用保守标记了全部 ABI 输入寄存器，
    // 会让带未知外部调用的 callee 看起来读了 RDI..ZMM0 全部槽；这里在
    // builder 之后、裁剪 call_in 之前用同一套局部 SSA 效应摘要重算一份，
    // 只用于固定前缀判定（最终 metadata 仍由简化后的摘要生成）。
    // SECOND: 只求解 vararg callee 及其传递直接内部 callee，并忽略尚未裁剪
    // 的内部 vararg call_in。
    std::map<llvm::Function *, FunctionSummaryFacts> varArgFixedFacts;
    std::set<llvm::Function *> varArgTargets;
    std::vector<llvm::Function *> varArgWorklist;
    for (const NativeRegisterExternalCallsite &callsite : callsites) {
      if (callsite.Kind !=
              NativeRegisterExternalCallsiteKind::InternalVarArg ||
          callsite.Call == nullptr) {
        continue;
      }
      llvm::Function *callee = callsite.Call->getCalledFunction();
      if (callee != nullptr && varArgTargets.insert(callee).second) {
        varArgWorklist.push_back(callee);
      }
    }
    for (size_t head = 0; head < varArgWorklist.size(); ++head) {
      llvm::Function *function = varArgWorklist[head];
      for (llvm::Instruction &inst : llvm::instructions(*function)) {
        auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
        if (call == nullptr ||
            parseNativeRegisterBoundary(*call).has_value()) {
          continue;
        }
        llvm::Function *target = call->getCalledFunction();
        if (target == nullptr || target->isDeclaration() ||
            target->isIntrinsic() ||
            target->getName().starts_with("notdec.")) {
          continue;
        }
        if (varArgTargets.insert(target).second) {
          varArgWorklist.push_back(target);
        }
      }
    }
    if (!varArgTargets.empty()) {
      LocalSsaEffectSummaryOptions effectOptions;
      effectOptions.IgnoredRegisters = builderOptions.IgnoredRegisters;
      effectOptions.Prototypes = &externalPrototypes;
      effectOptions.CallsiteHints = options.CallsiteHints;
      effectOptions.FunctionPreserves = options.FunctionPreserves;
      effectOptions.PinnedSignatures = options.PinnedSignatures;
      effectOptions.TargetFunctions = &varArgTargets;
      effectOptions.IgnoreInternalVarArgCallIns = true;
      effectOptions.AbiInputsOnly = true;
      varArgFixedFacts =
          computeLocalSsaEffectSummary(module, units, abi, effectOptions);
    }
    if (localTimingEnabled()) {
      llvm::errs() << "[timing] local-register-ssa vararg-targets: "
                   << varArgTargets.size() << "\n";
    }
    printLocalTiming("vararg-facts", localSecondsSince(tPhase));
    tPhase = std::chrono::steady_clock::now();

    // THIRD: 内部 vararg 调用点的固定前缀 + 尾巴槽选择与裁剪。
    std::map<const llvm::CallBase *,
             std::vector<NativeRegisterCallInputSlot>>
        internalVarArgSelectedSlots;
    for (const NativeRegisterExternalCallsite &callsite : callsites) {
      if (callsite.Kind !=
              NativeRegisterExternalCallsiteKind::InternalVarArg ||
          callsite.Call == nullptr) {
        continue;
      }
      const llvm::CallBase &call = *callsite.Call;
      std::vector<NativeRegisterCallInputSlot> selected;
      std::set<llvm::GlobalVariable *> fixedUnits;
      llvm::Function *callee = call.getCalledFunction();
      auto fnIt = callee != nullptr ? varArgFixedFacts.find(callee)
                                    : varArgFixedFacts.end();
      if (callee != nullptr && fnIt != varArgFixedFacts.end()) {
        auto addFixedPrefix = [&](const auto &abiSlots) {
          for (const AbiFacts::RegisterSlot &regSlot : abiSlots) {
            const RegisterUnit *unit =
                unitByName(units, regSlot.UnitName);
            if (unit == nullptr ||
                builderOptions.IgnoredRegisters.count(unit->Name) != 0 ||
                isSegmentBaseUnit(unit->Name) ||
                isX87StackRegisterName(unit->Name)) {
              break;
            }
            auto regIt = fnIt->second.Registers.find(unit->Name);
            if (regIt == fnIt->second.Registers.end() ||
                regIt->second.MayUseEntryMask.isZero()) {
              break;
            }
            fixedUnits.insert(unit->Global);
            selected.push_back(callInputSlot(regSlot));
          }
        };
        addFixedPrefix(abi.IntegerInputsInOrder);
        addFixedPrefix(abi.FloatInputsInOrder);
      }

      std::vector<NativeRegisterCallsiteSlotEvidence> integerSlots;
      std::vector<NativeRegisterCallsiteSlotEvidence> floatSlots;
      for (NativeRegisterCallsiteSlotEvidence slot : callsite.Slots) {
        if (slot.Kind != NativeRegisterCallInputSlotKind::Register) {
          continue;
        }
        const RegisterUnit *unit = unitByName(units, slot.UnitName);
        if (unit == nullptr || fixedUnits.count(unit->Global) != 0) {
          continue;
        }
        if (slot.Float) {
          slot.Index = floatSlots.size();
          floatSlots.push_back(std::move(slot));
        } else {
          slot.Index = integerSlots.size();
          integerSlots.push_back(std::move(slot));
        }
      }
      std::vector<NativeRegisterCallInputSlot> forwardedTailSlots;
      auto addTail = [&](const NativeRegisterCallsiteSlotEvidence &slot) {
        selected.push_back(callInputSlot(slot));
        if (isForwardedVarArgTailSlot(slot)) {
          forwardedTailSlots.push_back(selected.back());
        }
      };
      const NativeCallsiteHint *hint =
          findNativeCallsiteHint(call, options.CallsiteHints);
      unsigned integerCount = localDefinitionPrefix(integerSlots);
      if (hint != nullptr && hint->VarArgIntArgs.has_value()) {
        const unsigned hinted =
            std::min<unsigned>(*hint->VarArgIntArgs, integerSlots.size());
        integerCount = std::max(integerCount, hinted);
      }
      for (unsigned index = 0; index < integerCount; ++index) {
        addTail(integerSlots[index]);
      }
      const std::optional<unsigned> sseVarArgs =
          isLikelyX86_64SysVAbi(abi)
              ? constantLowByteBeforeCall(callsite, units, "RAX")
              : std::nullopt;
      if (hint != nullptr && hint->VarArgFloatArgs.has_value()) {
        const unsigned wanted =
            std::min<unsigned>(*hint->VarArgFloatArgs, floatSlots.size());
        for (unsigned index = 0; index < wanted; ++index) {
          addTail(floatSlots[index]);
        }
      } else if (sseVarArgs.has_value()) {
        const unsigned wanted =
            std::min<unsigned>(*sseVarArgs, floatSlots.size());
        unsigned added = 0;
        for (const NativeRegisterCallsiteSlotEvidence &slot : floatSlots) {
          if (added >= wanted ||
              slot.Origin !=
                  NativeRegisterCallsiteValueOrigin::LocalDefinition) {
            break;
          }
          addTail(slot);
          ++added;
        }
      } else {
        const unsigned floatCount = localDefinitionPrefix(floatSlots);
        for (unsigned index = 0; index < floatCount; ++index) {
          addTail(floatSlots[index]);
        }
      }
      internalVarArgSelectedSlots[callsite.Call] = std::move(selected);
      if (!forwardedTailSlots.empty()) {
        markForwardedVarArgTailCallIns(
            const_cast<llvm::CallBase &>(call), forwardedTailSlots,
            varArgCallInIndices);
      }
    }
    if (!internalVarArgSelectedSlots.empty()) {
      (void)pruneUnselectedLocalCallIns(module, internalVarArgSelectedSlots,
                                        units);
    }
    printLocalTiming("vararg-prune", localSecondsSince(tPhase));
    tPhase = std::chrono::steady_clock::now();
    printLocalTiming("evidence-infer", localSecondsSince(tPhase));
    tPhase = std::chrono::steady_clock::now();

    if (options.RunStandardSimplification) {
      runLocalSimplification(module);
      printLocalTiming("simplification", localSecondsSince(tPhase));
      tPhase = std::chrono::steady_clock::now();
    }
    if (options.RunPreNormalization && options.EnableVarArgRecovery) {
      if (foldManualVaArgSequences(module) > 0 &&
          options.RunStandardSimplification) {
        runLocalSimplification(module);
      }
    }
    LocalSsaEffectSummaryOptions effectOptions;
    effectOptions.IgnoredRegisters = builderOptions.IgnoredRegisters;
    effectOptions.Prototypes = &externalPrototypes;
    effectOptions.CallsiteHints = options.CallsiteHints;
    effectOptions.FunctionPreserves = options.FunctionPreserves;
    effectOptions.PinnedSignatures = options.PinnedSignatures;
    std::map<llvm::Function *, FunctionSummaryFacts> ssaFacts =
        computeLocalSsaEffectSummary(module, units, abi, effectOptions);
    attachLocalSsaEffectSummaryMetadata(
        module, ssaFacts, units, abi,
        builderOptions.IgnoredRegisters);
    printLocalTiming("ssa-effects", localSecondsSince(tPhase));
    tPhase = std::chrono::steady_clock::now();
  }

  printLocalTiming("residual-stats", localSecondsSince(tPhase));
  tPhase = std::chrono::steady_clock::now();
  // 统计残余：入口锚点（entry/live-in 寄存器读）、未解析读、被忽略寄存器。
  for (llvm::Function &function : module) {
    if (function.isDeclaration()) {
      continue;
    }
    for (llvm::Instruction &inst : llvm::instructions(function)) {
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
            load->getPointerOperand()->stripPointerCasts());
        if (global == nullptr || units.count(global) == 0) {
          continue;
        }
        ++summary.RemainingRegisterLoads;
        if (load->getMetadata("notdec.register.summary_ssa.entry") != nullptr) {
          ++summary.EntryReads;
        }
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        auto *global = llvm::dyn_cast<llvm::GlobalVariable>(
            store->getPointerOperand()->stripPointerCasts());
        if (global != nullptr && units.count(global) != 0) {
          ++summary.RemainingRegisterStores;
        }
        continue;
      }
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr) {
        continue;
      }
      if (std::optional<NativeRegisterPartialReadInfo> partial =
              parseNativeRegisterPartialRead(*call)) {
        if (units.count(partial->Global) != 0) {
          ++summary.RemainingPartialReads;
          if (call->getMetadata("notdec.register.summary_ssa.range_entry") !=
              nullptr) {
            ++summary.EntryReads;
          }
        }
        continue;
      }
      if (std::optional<NativeRegisterPartialWriteInfo> partial =
              parseNativeRegisterPartialWrite(*call)) {
        if (units.count(partial->Global) != 0) {
          ++summary.RemainingPartialWrites;
        }
        continue;
      }
      if (std::optional<NativeRegisterBoundaryInfo> boundary =
              parseNativeRegisterBoundary(*call)) {
        switch (boundary->Kind) {
        case NativeRegisterBoundaryKind::CallOut:
          ++summary.CallOutNodes;
          break;
        case NativeRegisterBoundaryKind::CallIn:
          ++summary.CallInNodes;
          break;
        case NativeRegisterBoundaryKind::Exit:
          ++summary.ExitAnchors;
          break;
        case NativeRegisterBoundaryKind::Entry:
          ++summary.EntryReads;
          break;
        }
      }
    }
  }

  if (options.PrintSummary) {
    printNativeLocalRegisterSSASummary(summary, llvm::errs());
  }
  printLocalTiming("total", localSecondsSince(tStart));
  return summary;
}

void printNativeLocalRegisterSSASummary(
    const NativeLocalRegisterSSASummary &summary, llvm::raw_ostream &os) {
  os << "Native local register SSA: functions=" << summary.FunctionsSeen
     << " loads_seen=" << summary.LoadsSeen
     << " loads_replaced=" << summary.LoadsReplaced
     << " phis_created=" << summary.PhisCreated
     << " dead_stores_removed=" << summary.DeadStoresRemoved
     << " call_out_nodes=" << summary.CallOutNodes
     << " call_in_nodes=" << summary.CallInNodes
     << " exit_anchors=" << summary.ExitAnchors
     << " entry_reads=" << summary.EntryReads
     << " remaining_loads=" << summary.RemainingRegisterLoads
     << " remaining_stores=" << summary.RemainingRegisterStores
     << " remaining_partial_reads=" << summary.RemainingPartialReads
     << " remaining_partial_writes=" << summary.RemainingPartialWrites
     << "\n";
}

} // namespace notdec::bin2llvm
