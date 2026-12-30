#include "RegisterDemandInternal.h"

#include "notdec-bin2llvm/passes/stack/NativeFrameUtils.h"

#include "llvm/IR/Intrinsics.h"

namespace notdec::bin2llvm {

using namespace demand_detail;

const SummaryRegisterFact *DemandAnalyzer::factFor(llvm::Function *function,
                                   llvm::GlobalVariable *global) const {
  auto fnIt = Facts.find(function);
  if (fnIt == Facts.end()) {
    return nullptr;
  }
  for (auto &[candidate, unit] : Units) {
    if (candidate == global) {
      auto regIt = fnIt->second.Registers.find(unit.Name);
      return regIt == fnIt->second.Registers.end() ? nullptr : &regIt->second;
    }
  }
  return nullptr;
}

// 已证保留的 callee-saved 入口：ABI 标记 Unaffected，且本函数的原始结构
// 效应事实表明从未定义过该寄存器（只保存/恢复，没当参数或临时寄存器用）。
bool DemandAnalyzer::isPreservedCalleeSavedEntry(
    const NativeRegisterBoundaryInfo &boundary, llvm::Function &owner,
    bool requireUpperBits) {
  if (boundary.Kind != NativeRegisterBoundaryKind::Entry ||
      boundary.Global == nullptr || boundary.BitWidth == 0) {
    return false;
  }
  if (requireUpperBits &&
      (boundary.BitOffset >= 32 ||
       boundary.BitOffset + boundary.BitWidth <= 8)) {
    return false;
  }
  auto unitIt = Units.find(boundary.Global);
  if (unitIt == Units.end() ||
      Abi.Unaffected.count(unitIt->second.Name) == 0) {
    return false;
  }
  auto widthIt = Widths.find(boundary.Global);
  if (widthIt == Widths.end()) {
    return false;
  }
  const SummaryRegisterFact *fact = factFor(&owner, boundary.Global);
  if (fact == nullptr) {
    return false;
  }
  return normalize(fact->MayBeDefinedMask, widthIt->second).isZero();
}

// 低 8 位是否可以证明恒为零（用于判断 Or/And 的另一个操作数是否可能
// 影响低字节）。只在能证明时返回 true，保守情形返回 false。
// visited 沿当前递归路径共享：插入失败即回边（循环 PHI / 自引用 select /
// or），按不可证明返回 false；返回前必须 erase，让兄弟分支各自独立判断，
// 避免同一个值在两条分支上出现时被误当成回边。depth 再给一条硬上限，
// 防止病态表达式图把栈打爆。
bool DemandAnalyzer::valueLowByteDefinitelyZero(llvm::Value *value,
                                std::set<const llvm::Value *> &visited,
                                unsigned depth) {
  if (value == nullptr || depth > 32) {
    return false;
  }
  if (!visited.insert(value).second) {
    // 环路回边：没有能证明成立的基础情形，保守返回 false。
    return false;
  }
  struct EraseOnReturn {
    std::set<const llvm::Value *> &Visited;
    const llvm::Value *Key;
    ~EraseOnReturn() { Visited.erase(Key); }
  } eraseOnReturn{visited, value};
  if (auto *constant = llvm::dyn_cast<llvm::ConstantInt>(value)) {
    const llvm::APInt &bits = constant->getValue();
    if (bits.getBitWidth() <= 8) {
      return bits.isZero();
    }
    return (bits & llvm::APInt::getLowBitsSet(bits.getBitWidth(), 8))
        .isZero();
  }
  if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
    if (phi->getNumIncomingValues() == 0) {
      return false;
    }
    for (llvm::Value *incoming : phi->incoming_values()) {
      if (!valueLowByteDefinitelyZero(incoming, visited, depth + 1)) {
        return false;
      }
    }
    return true;
  }
  if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
    return valueLowByteDefinitelyZero(select->getTrueValue(), visited,
                                      depth + 1) &&
           valueLowByteDefinitelyZero(select->getFalseValue(), visited,
                                      depth + 1);
  }
  if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
    switch (binary->getOpcode()) {
    case llvm::Instruction::Or: {
      return valueLowByteDefinitelyZero(binary->getOperand(0), visited,
                                        depth + 1) &&
             valueLowByteDefinitelyZero(binary->getOperand(1), visited,
                                        depth + 1);
    }
    case llvm::Instruction::And: {
      auto *constant =
          llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
      llvm::Value *other = binary->getOperand(0);
      if (constant == nullptr) {
        constant = llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(0));
        other = binary->getOperand(1);
      }
      if (constant == nullptr) {
        return false;
      }
      unsigned width = valueBitWidth(value);
      llvm::APInt mask = normalize(constant->getValue(), width);
      (void)other;
      return (mask & llvm::APInt::getLowBitsSet(width, std::min(width, 8u))).isZero();
    }
    case llvm::Instruction::Shl: {
      auto *shift = llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
      return shift != nullptr && shift->getLimitedValue() >= 8;
    }
    default:
      return false;
    }
  }
  return false;
}

bool DemandAnalyzer::exitFunctionUpperBitsReachPreservedCalleeSavedEntry(
    llvm::Function &function, llvm::GlobalVariable *global, unsigned depth,
    std::set<const llvm::Function *> &visitedFunctions) {
  if (depth > 6 || !visitedFunctions.insert(&function).second) {
    return false;
  }
  auto exitsIt = ExitNodes.find(&function);
  if (exitsIt == ExitNodes.end()) {
    return false;
  }
  for (llvm::CallInst *node : exitsIt->second) {
    std::optional<NativeRegisterBoundaryInfo> boundary =
        parseNativeRegisterBoundary(*node);
    if (!boundary || boundary->Global != global ||
        boundary->BitWidth == 0) {
      continue;
    }
    if (boundary->BitOffset >= 32 ||
        boundary->BitOffset + boundary->BitWidth <= 8) {
      continue;
    }
    std::set<const llvm::Value *> visitedValues;
    if (exitValueReachesPreservedCalleeSavedEntry(
            boundary->Value, function, global, depth, visitedValues,
            visitedFunctions)) {
      return true;
    }
  }
  return false;
}

// 出口 [8:32) 的来源是否沿 phi/select/cast/lshr/shl/and/or 直接到达
// 已证保留的 callee-saved 入口值。内部 callee 的 call_out 允许有界递归。
bool DemandAnalyzer::exitValueReachesPreservedCalleeSavedEntry(
    llvm::Value *value, llvm::Function &owner,
    llvm::GlobalVariable *global, unsigned depth,
    std::set<const llvm::Value *> &visitedValues,
    std::set<const llvm::Function *> &visitedFunctions) {
  if (value == nullptr || !visitedValues.insert(value).second) {
    return false;
  }
  if (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
    return exitValueReachesPreservedCalleeSavedEntry(
        cast->getOperand(0), owner, global, depth, visitedValues,
        visitedFunctions);
  }
  if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
    for (llvm::Value *incoming : phi->incoming_values()) {
      if (exitValueReachesPreservedCalleeSavedEntry(
              incoming, owner, global, depth, visitedValues,
              visitedFunctions)) {
        return true;
      }
    }
    return false;
  }
  if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
    return exitValueReachesPreservedCalleeSavedEntry(
               select->getTrueValue(), owner, global, depth, visitedValues,
               visitedFunctions) ||
           exitValueReachesPreservedCalleeSavedEntry(
               select->getFalseValue(), owner, global, depth, visitedValues,
               visitedFunctions);
  }
  if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
    switch (binary->getOpcode()) {
    case llvm::Instruction::And:
      if (auto *constant =
              llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1))) {
        unsigned width = valueBitWidth(value);
        llvm::APInt mask = normalize(constant->getValue(), width);
        if (!(mask & rangeMask(width, 8, 24)).isZero()) {
          return exitValueReachesPreservedCalleeSavedEntry(
              binary->getOperand(0), owner, global, depth, visitedValues,
              visitedFunctions);
        }
        return false;
      }
      if (auto *constant =
              llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(0))) {
        unsigned width = valueBitWidth(value);
        llvm::APInt mask = normalize(constant->getValue(), width);
        if (!(mask & rangeMask(width, 8, 24)).isZero()) {
          return exitValueReachesPreservedCalleeSavedEntry(
              binary->getOperand(1), owner, global, depth, visitedValues,
              visitedFunctions);
        }
        return false;
      }
      return exitValueReachesPreservedCalleeSavedEntry(
                 binary->getOperand(0), owner, global, depth, visitedValues,
                 visitedFunctions) ||
             exitValueReachesPreservedCalleeSavedEntry(
                 binary->getOperand(1), owner, global, depth, visitedValues,
                 visitedFunctions);
    case llvm::Instruction::Or:
      return exitValueReachesPreservedCalleeSavedEntry(
                 binary->getOperand(0), owner, global, depth, visitedValues,
                 visitedFunctions) ||
             exitValueReachesPreservedCalleeSavedEntry(
                 binary->getOperand(1), owner, global, depth, visitedValues,
                 visitedFunctions);
    case llvm::Instruction::LShr:
      return exitValueReachesPreservedCalleeSavedEntry(
          binary->getOperand(0), owner, global, depth, visitedValues,
          visitedFunctions);
    case llvm::Instruction::Shl: {
      auto *shift = llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
      if (shift != nullptr && shift->getLimitedValue() >= 32) {
        return false;
      }
      return exitValueReachesPreservedCalleeSavedEntry(
          binary->getOperand(0), owner, global, depth, visitedValues,
          visitedFunctions);
    }
    default:
      return false;
    }
  }
  auto *call = llvm::dyn_cast<llvm::CallInst>(value);
  if (call == nullptr) {
    return false;
  }
  std::optional<NativeRegisterBoundaryInfo> boundary =
      parseNativeRegisterBoundary(*call);
  if (!boundary) {
    return false;
  }
  if (boundary->Kind == NativeRegisterBoundaryKind::Entry) {
    return isPreservedCalleeSavedEntry(*boundary, owner,
                                       /*requireUpperBits=*/true);
  }
  if (boundary->Kind != NativeRegisterBoundaryKind::CallOut ||
      boundary->Global != global) {
    return false;
  }
  llvm::CallBase *callOwner = ownerOf(*call, *boundary);
  if (callOwner == nullptr) {
    return false;
  }
  llvm::Function *callee = callOwner->getCalledFunction();
  if (callee == nullptr || callee->isDeclaration() || depth >= 6) {
    return false;
  }
  if (exitFunctionUpperBitsReachPreservedCalleeSavedEntry(
          *callee, global, depth + 1, visitedFunctions)) {
    return true;
  }
  auto widthIt = Widths.find(boundary->Global);
  if (widthIt == Widths.end()) {
    return false;
  }
  const SummaryRegisterFact *calleeFact =
      factFor(callee, boundary->Global);
  if (calleeFact == nullptr) {
    return false;
  }
  llvm::APInt calleeUpper = normalize(calleeFact->MayBeDefinedMask,
                                      widthIt->second) &
                            rangeMask(widthIt->second, 8, 24);
  if (!calleeUpper.isZero()) {
    return false;
  }
  // callee 不改写 [8:32)：call_out 透传调用前的值。
  return exitValueReachesPreservedCalleeSavedEntry(
      boundary->Value, owner, global, depth + 1, visitedValues,
      visitedFunctions);
}

bool DemandAnalyzer::exitFunctionLowByteReachesPreservedCalleeSavedEntry(
    llvm::Function &function, llvm::GlobalVariable *global, unsigned depth,
    std::set<const llvm::Function *> &visitedFunctions) {
  if (depth > 6 || !visitedFunctions.insert(&function).second) {
    return false;
  }
  auto exitsIt = ExitNodes.find(&function);
  if (exitsIt == ExitNodes.end()) {
    return false;
  }
  for (llvm::CallInst *node : exitsIt->second) {
    std::optional<NativeRegisterBoundaryInfo> boundary =
        parseNativeRegisterBoundary(*node);
    if (!boundary || boundary->Global != global ||
        boundary->BitWidth == 0 || boundary->BitOffset >= 8) {
      continue;
    }
    std::set<const llvm::Value *> visitedValues;
    if (exitValueLowByteReachesPreservedCalleeSavedEntry(
            boundary->Value, function, global, depth, visitedValues,
            visitedFunctions)) {
      return true;
    }
  }
  return false;
}

// 低 8 位是否可能来自已证保留的 callee-saved 入口。判据 B 的安全边界：
// 低字节本身来自该入口时不能把高位收窄（否则会把低位的入口参数需求
// 一起丢掉）。
bool DemandAnalyzer::exitValueLowByteReachesPreservedCalleeSavedEntry(
    llvm::Value *value, llvm::Function &owner,
    llvm::GlobalVariable *global, unsigned depth,
    std::set<const llvm::Value *> &visitedValues,
    std::set<const llvm::Function *> &visitedFunctions) {
  if (value == nullptr || !visitedValues.insert(value).second) {
    return false;
  }
  if (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
    return exitValueLowByteReachesPreservedCalleeSavedEntry(
        cast->getOperand(0), owner, global, depth, visitedValues,
        visitedFunctions);
  }
  if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
    for (llvm::Value *incoming : phi->incoming_values()) {
      if (exitValueLowByteReachesPreservedCalleeSavedEntry(
              incoming, owner, global, depth, visitedValues,
              visitedFunctions)) {
        return true;
      }
    }
    return false;
  }
  if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
    return exitValueLowByteReachesPreservedCalleeSavedEntry(
               select->getTrueValue(), owner, global, depth, visitedValues,
               visitedFunctions) ||
           exitValueLowByteReachesPreservedCalleeSavedEntry(
               select->getFalseValue(), owner, global, depth, visitedValues,
               visitedFunctions);
  }
  if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
    switch (binary->getOpcode()) {
    case llvm::Instruction::Or: {
      std::set<const llvm::Value *> leftVisited;
      std::set<const llvm::Value *> rightVisited;
      bool leftZero =
          valueLowByteDefinitelyZero(binary->getOperand(0), leftVisited);
      bool rightZero =
          valueLowByteDefinitelyZero(binary->getOperand(1), rightVisited);
      if (leftZero && rightZero) {
        return false;
      }
      if (leftZero) {
        return exitValueLowByteReachesPreservedCalleeSavedEntry(
            binary->getOperand(1), owner, global, depth, visitedValues,
            visitedFunctions);
      }
      if (rightZero) {
        return exitValueLowByteReachesPreservedCalleeSavedEntry(
            binary->getOperand(0), owner, global, depth, visitedValues,
            visitedFunctions);
      }
      return exitValueLowByteReachesPreservedCalleeSavedEntry(
                 binary->getOperand(0), owner, global, depth, visitedValues,
                 visitedFunctions) ||
             exitValueLowByteReachesPreservedCalleeSavedEntry(
                 binary->getOperand(1), owner, global, depth, visitedValues,
                 visitedFunctions);
    }
    case llvm::Instruction::And:
      if (auto *constant =
              llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1))) {
        unsigned width = valueBitWidth(value);
        llvm::APInt mask = normalize(constant->getValue(), width);
        if ((mask & llvm::APInt::getLowBitsSet(width, std::min(width, 8u))).isZero()) {
          return false;
        }
        return exitValueLowByteReachesPreservedCalleeSavedEntry(
            binary->getOperand(0), owner, global, depth, visitedValues,
            visitedFunctions);
      }
      if (auto *constant =
              llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(0))) {
        unsigned width = valueBitWidth(value);
        llvm::APInt mask = normalize(constant->getValue(), width);
        if ((mask & llvm::APInt::getLowBitsSet(width, std::min(width, 8u))).isZero()) {
          return false;
        }
        return exitValueLowByteReachesPreservedCalleeSavedEntry(
            binary->getOperand(1), owner, global, depth, visitedValues,
            visitedFunctions);
      }
      return exitValueLowByteReachesPreservedCalleeSavedEntry(
                 binary->getOperand(0), owner, global, depth, visitedValues,
                 visitedFunctions) ||
             exitValueLowByteReachesPreservedCalleeSavedEntry(
                 binary->getOperand(1), owner, global, depth, visitedValues,
                 visitedFunctions);
    case llvm::Instruction::LShr:
      return exitValueLowByteReachesPreservedCalleeSavedEntry(
          binary->getOperand(0), owner, global, depth, visitedValues,
          visitedFunctions);
    case llvm::Instruction::Shl: {
      auto *shift = llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
      if (shift != nullptr && shift->getLimitedValue() >= 8) {
        return false;
      }
      return exitValueLowByteReachesPreservedCalleeSavedEntry(
          binary->getOperand(0), owner, global, depth, visitedValues,
          visitedFunctions);
    }
    default:
      return false;
    }
  }
  auto *call = llvm::dyn_cast<llvm::CallInst>(value);
  if (call == nullptr) {
    return false;
  }
  std::optional<NativeRegisterBoundaryInfo> boundary =
      parseNativeRegisterBoundary(*call);
  if (!boundary) {
    return false;
  }
  if (boundary->Kind == NativeRegisterBoundaryKind::Entry) {
    return isPreservedCalleeSavedEntry(*boundary, owner,
                                       /*requireUpperBits=*/false);
  }
  if (boundary->Kind != NativeRegisterBoundaryKind::CallOut ||
      boundary->Global != global) {
    return false;
  }
  llvm::CallBase *callOwner = ownerOf(*call, *boundary);
  if (callOwner == nullptr) {
    return false;
  }
  llvm::Function *callee = callOwner->getCalledFunction();
  if (callee == nullptr || callee->isDeclaration() || depth >= 6) {
    return false;
  }
  if (exitFunctionLowByteReachesPreservedCalleeSavedEntry(
          *callee, global, depth + 1, visitedFunctions)) {
    return true;
  }
  auto widthIt = Widths.find(boundary->Global);
  if (widthIt == Widths.end()) {
    return false;
  }
  const SummaryRegisterFact *calleeFact =
      factFor(callee, boundary->Global);
  if (calleeFact == nullptr) {
    return false;
  }
  llvm::APInt calleeLow =
      normalize(calleeFact->MayBeDefinedMask, widthIt->second) &
      llvm::APInt::getLowBitsSet(widthIt->second, std::min(widthIt->second, 8u));
  if (!calleeLow.isZero()) {
    return false;
  }
  return exitValueLowByteReachesPreservedCalleeSavedEntry(
      boundary->Value, owner, global, depth + 1, visitedValues,
      visitedFunctions);
}

// 判据 B：出口 [8:32) 的任意路径到达已证保留 callee-saved 入口，而低 8
// 位不是来自这类入口。只扫描真正覆盖 [8:32) 的 exit 节点。
bool DemandAnalyzer::exitUpperBitsReachPreservedCalleeSavedEntry(
    llvm::Function &function, llvm::GlobalVariable *global,
    std::set<const llvm::Function *> &visitedFunctions) {
  auto exitsIt = ExitNodes.find(&function);
  if (exitsIt == ExitNodes.end()) {
    return false;
  }
  bool foundUpperEntry = false;
  for (llvm::CallInst *node : exitsIt->second) {
    std::optional<NativeRegisterBoundaryInfo> boundary =
        parseNativeRegisterBoundary(*node);
    if (!boundary || boundary->Global != global ||
        boundary->BitWidth == 0) {
      continue;
    }
    if (boundary->BitOffset >= 32 ||
        boundary->BitOffset + boundary->BitWidth <= 8) {
      continue;
    }
    std::set<const llvm::Value *> visitedValues;
    if (exitValueReachesPreservedCalleeSavedEntry(
            boundary->Value, function, global, /*depth=*/0, visitedValues,
            visitedFunctions)) {
      foundUpperEntry = true;
      break;
    }
  }
  if (!foundUpperEntry) {
    return false;
  }
  std::set<const llvm::Function *> lowVisitedFunctions;
  for (llvm::CallInst *node : exitsIt->second) {
    std::optional<NativeRegisterBoundaryInfo> boundary =
        parseNativeRegisterBoundary(*node);
    if (!boundary || boundary->Global != global ||
        boundary->BitWidth == 0 || boundary->BitOffset >= 8) {
      continue;
    }
    std::set<const llvm::Value *> visitedValues;
    if (exitValueLowByteReachesPreservedCalleeSavedEntry(
            boundary->Value, function, global, /*depth=*/0, visitedValues,
            lowVisitedFunctions)) {
      return false;
    }
  }
  return true;
}

bool DemandAnalyzer::isNonPrimaryIntegerOutput(llvm::GlobalVariable *global,
                              llvm::GlobalVariable *primary) const {
  if (global == nullptr || global == primary) {
    return false;
  }
  std::string name = unitNameForGlobal(global);
  if (name.empty()) {
    return false;
  }
  for (const AbiFacts::RegisterSlot &slot : Abi.IntegerOutputsInOrder) {
    if (slot.UnitName == name) {
      return true;
    }
  }
  return false;
}

// 调用后的非主整型输出寄存器是否可能改写 [8:32)。内部 callee 看结构效应
// MayBeDefined；未知 / 间接 / 外部调用按 ABI 非 preserved 寄存器保守认定。
bool DemandAnalyzer::callMayClobberRegisterUpper(llvm::CallBase &call,
                                 llvm::GlobalVariable *global) {
  auto widthIt = Widths.find(global);
  if (widthIt == Widths.end()) {
    return false;
  }
  unsigned width = widthIt->second;
  llvm::Function *callee = call.getCalledFunction();
  if (callee != nullptr && !callee->isDeclaration() &&
      Facts.count(callee) != 0) {
    const SummaryRegisterFact *fact = factFor(callee, global);
    if (fact == nullptr) {
      return false;
    }
    return !(normalize(fact->MayBeDefinedMask, width) &
             rangeMask(width, 8, 24))
                .isZero();
  }
  std::string name = unitNameForGlobal(global);
  return !name.empty() && Abi.Unaffected.count(name) == 0;
}

// 出口 [8:32) 是否沿 phi/select/cast/and/or/shl/lshr 到达某次调用的
// 非主整型输出寄存器 call_out（如 RDX），且该调用可能改写它的高位。
bool DemandAnalyzer::exitValueReachesNonPrimaryIntegerCallOut(
    llvm::Value *value, llvm::Function &owner,
    llvm::GlobalVariable *primary, unsigned depth,
    std::set<const llvm::Value *> &visitedValues) {
  if (value == nullptr || depth > 6 ||
      !visitedValues.insert(value).second) {
    return false;
  }
  if (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
    return exitValueReachesNonPrimaryIntegerCallOut(
        cast->getOperand(0), owner, primary, depth, visitedValues);
  }
  if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
    for (llvm::Value *incoming : phi->incoming_values()) {
      if (exitValueReachesNonPrimaryIntegerCallOut(
              incoming, owner, primary, depth, visitedValues)) {
        return true;
      }
    }
    return false;
  }
  if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
    return exitValueReachesNonPrimaryIntegerCallOut(
               select->getTrueValue(), owner, primary, depth,
               visitedValues) ||
           exitValueReachesNonPrimaryIntegerCallOut(
               select->getFalseValue(), owner, primary, depth,
               visitedValues);
  }
  if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
    switch (binary->getOpcode()) {
    case llvm::Instruction::And:
      if (auto *constant =
              llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1))) {
        unsigned width = valueBitWidth(value);
        llvm::APInt mask = normalize(constant->getValue(), width);
        if ((mask & rangeMask(width, 8, 24)).isZero()) {
          return false;
        }
        return exitValueReachesNonPrimaryIntegerCallOut(
            binary->getOperand(0), owner, primary, depth, visitedValues);
      }
      if (auto *constant =
              llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(0))) {
        unsigned width = valueBitWidth(value);
        llvm::APInt mask = normalize(constant->getValue(), width);
        if ((mask & rangeMask(width, 8, 24)).isZero()) {
          return false;
        }
        return exitValueReachesNonPrimaryIntegerCallOut(
            binary->getOperand(1), owner, primary, depth, visitedValues);
      }
      return exitValueReachesNonPrimaryIntegerCallOut(
                 binary->getOperand(0), owner, primary, depth,
                 visitedValues) ||
             exitValueReachesNonPrimaryIntegerCallOut(
                 binary->getOperand(1), owner, primary, depth,
                 visitedValues);
    case llvm::Instruction::Or:
      return exitValueReachesNonPrimaryIntegerCallOut(
                 binary->getOperand(0), owner, primary, depth,
                 visitedValues) ||
             exitValueReachesNonPrimaryIntegerCallOut(
                 binary->getOperand(1), owner, primary, depth,
                 visitedValues);
    case llvm::Instruction::LShr:
      return exitValueReachesNonPrimaryIntegerCallOut(
          binary->getOperand(0), owner, primary, depth, visitedValues);
    case llvm::Instruction::Shl: {
      auto *shift = llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
      if (shift != nullptr && shift->getLimitedValue() >= 32) {
        return false;
      }
      return exitValueReachesNonPrimaryIntegerCallOut(
          binary->getOperand(0), owner, primary, depth, visitedValues);
    }
    default:
      return false;
    }
  }
  auto *call = llvm::dyn_cast<llvm::CallInst>(value);
  if (call == nullptr) {
    return false;
  }
  std::optional<NativeRegisterBoundaryInfo> boundary =
      parseNativeRegisterBoundary(*call);
  if (!boundary || boundary->Kind == NativeRegisterBoundaryKind::Entry) {
    return false;
  }
  if (boundary->Kind != NativeRegisterBoundaryKind::CallOut) {
    return false;
  }
  llvm::CallBase *callOwner = ownerOf(*call, *boundary);
  if (callOwner == nullptr || callOwner->getFunction() != &owner) {
    return false;
  }
  if (boundary->Global != primary) {
    return isNonPrimaryIntegerOutput(boundary->Global, primary) &&
           callMayClobberRegisterUpper(*callOwner, boundary->Global);
  }
  // 主返回寄存器的 call_out 只是透传时继续追调用前的值；它不是本次要
  // 找的非主输出寄存器 clobber。
  llvm::Function *callee = callOwner->getCalledFunction();
  if (callee == nullptr || callee->isDeclaration() || depth >= 6) {
    return false;
  }
  auto widthIt = Widths.find(boundary->Global);
  if (widthIt == Widths.end()) {
    return false;
  }
  const SummaryRegisterFact *calleeFact =
      factFor(callee, boundary->Global);
  if (calleeFact == nullptr ||
      !(normalize(calleeFact->MayBeDefinedMask, widthIt->second) &
        rangeMask(widthIt->second, 8, 24))
           .isZero()) {
    return false;
  }
  return exitValueReachesNonPrimaryIntegerCallOut(
      boundary->Value, owner, primary, depth + 1, visitedValues);
}

// 判据 B 扩展的安全边界：出口低 8 位不能依赖任何非主寄存器的 Entry /
// CallOut。低字节已经本地定值的 bool 返回才允许收窄高位。
bool DemandAnalyzer::exitValueLowByteReachesNonPrimaryBoundary(
    llvm::Value *value, llvm::Function &owner,
    llvm::GlobalVariable *primary, unsigned depth,
    std::set<const llvm::Value *> &visitedValues) {
  if (value == nullptr || depth > 6 ||
      !visitedValues.insert(value).second) {
    return false;
  }
  if (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
    return exitValueLowByteReachesNonPrimaryBoundary(
        cast->getOperand(0), owner, primary, depth, visitedValues);
  }
  if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
    for (llvm::Value *incoming : phi->incoming_values()) {
      if (exitValueLowByteReachesNonPrimaryBoundary(
              incoming, owner, primary, depth, visitedValues)) {
        return true;
      }
    }
    return false;
  }
  if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
    return exitValueLowByteReachesNonPrimaryBoundary(
               select->getTrueValue(), owner, primary, depth,
               visitedValues) ||
           exitValueLowByteReachesNonPrimaryBoundary(
               select->getFalseValue(), owner, primary, depth,
               visitedValues);
  }
  if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
    switch (binary->getOpcode()) {
    case llvm::Instruction::Or: {
      std::set<const llvm::Value *> leftVisited;
      std::set<const llvm::Value *> rightVisited;
      bool leftZero =
          valueLowByteDefinitelyZero(binary->getOperand(0), leftVisited);
      bool rightZero =
          valueLowByteDefinitelyZero(binary->getOperand(1), rightVisited);
      if (leftZero && rightZero) {
        return false;
      }
      if (leftZero) {
        return exitValueLowByteReachesNonPrimaryBoundary(
            binary->getOperand(1), owner, primary, depth, visitedValues);
      }
      if (rightZero) {
        return exitValueLowByteReachesNonPrimaryBoundary(
            binary->getOperand(0), owner, primary, depth, visitedValues);
      }
      return exitValueLowByteReachesNonPrimaryBoundary(
                 binary->getOperand(0), owner, primary, depth,
                 visitedValues) ||
             exitValueLowByteReachesNonPrimaryBoundary(
                 binary->getOperand(1), owner, primary, depth,
                 visitedValues);
    }
    case llvm::Instruction::And:
      if (auto *constant =
              llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1))) {
        unsigned width = valueBitWidth(value);
        llvm::APInt mask = normalize(constant->getValue(), width);
        if ((mask & llvm::APInt::getLowBitsSet(
                        width, std::min(width, 8u)))
                .isZero()) {
          return false;
        }
        return exitValueLowByteReachesNonPrimaryBoundary(
            binary->getOperand(0), owner, primary, depth, visitedValues);
      }
      if (auto *constant =
              llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(0))) {
        unsigned width = valueBitWidth(value);
        llvm::APInt mask = normalize(constant->getValue(), width);
        if ((mask & llvm::APInt::getLowBitsSet(
                        width, std::min(width, 8u)))
                .isZero()) {
          return false;
        }
        return exitValueLowByteReachesNonPrimaryBoundary(
            binary->getOperand(1), owner, primary, depth, visitedValues);
      }
      return exitValueLowByteReachesNonPrimaryBoundary(
                 binary->getOperand(0), owner, primary, depth,
                 visitedValues) ||
             exitValueLowByteReachesNonPrimaryBoundary(
                 binary->getOperand(1), owner, primary, depth,
                 visitedValues);
    case llvm::Instruction::LShr:
      return exitValueLowByteReachesNonPrimaryBoundary(
          binary->getOperand(0), owner, primary, depth, visitedValues);
    case llvm::Instruction::Shl: {
      auto *shift = llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
      if (shift != nullptr && shift->getLimitedValue() >= 8) {
        return false;
      }
      return exitValueLowByteReachesNonPrimaryBoundary(
          binary->getOperand(0), owner, primary, depth, visitedValues);
    }
    default:
      return false;
    }
  }
  auto *call = llvm::dyn_cast<llvm::CallInst>(value);
  if (call == nullptr) {
    return false;
  }
  std::optional<NativeRegisterBoundaryInfo> boundary =
      parseNativeRegisterBoundary(*call);
  if (!boundary) {
    return false;
  }
  if (boundary->Kind == NativeRegisterBoundaryKind::Entry) {
    return boundary->Global != primary;
  }
  if (boundary->Kind != NativeRegisterBoundaryKind::CallOut) {
    return false;
  }
  return boundary->Global != primary;
}

// 寄存器 reg 在 owner 中是否具有“低字节本地定值、高位仍是未初始化入口”
// 的形状：入口低字节从未被读、入口 [8:32) 确实被读且仍可能原样到达出口。
// 对 ABI 输入寄存器还要额外要求入口 [8:32) 仍可能到达出口，拒绝全 32 位
// 改写或全 64 位保留的真 ABI 参数形状。
bool DemandAnalyzer::isUninitializedUpperEntryRegister(llvm::Function &owner,
                                       llvm::GlobalVariable *reg,
                                       llvm::GlobalVariable *primary) const {
  if (reg == nullptr || primary == nullptr) {
    return false;
  }
  std::string unitName = unitNameForGlobal(reg);
  if (unitName.empty() || Ignored.count(unitName) != 0 ||
      isSegmentBaseUnit(unitName)) {
    return false;
  }
  auto widthIt = Widths.find(reg);
  if (widthIt == Widths.end() || widthIt->second < 32) {
    return false;
  }
  const SummaryRegisterFact *fact = factFor(&owner, reg);
  if (fact == nullptr) {
    return false;
  }
  unsigned width = widthIt->second;
  llvm::APInt rawUse = normalize(
      fact->RawMayUseEntryMask.getBitWidth() != 0
          ? fact->RawMayUseEntryMask
          : fact->MayUseEntryMask,
      width);
  llvm::APInt mayEntry = normalize(fact->MayBeEntryMask, width);
  llvm::APInt lowByte = rangeMask(width, 0, 8);
  llvm::APInt upperTo32 = rangeMask(width, 8, 24);
  if (!(rawUse & lowByte).isZero() || (rawUse & upperTo32).isZero() ||
      !(mayEntry & lowByte).isZero()) {
    return false;
  }
  if (reg != primary && Abi.Inputs.count(unitName) != 0 &&
      (mayEntry & upperTo32).isZero()) {
    return false;
  }
  return true;
}

namespace {

bool typedReturnIsFloatAbiChannel(NativeExternalPrototype::ValueType type) {
  return type == NativeExternalPrototype::ValueType::Float ||
         type == NativeExternalPrototype::ValueType::Double ||
         type == NativeExternalPrototype::ValueType::LongDouble ||
         type == NativeExternalPrototype::ValueType::Vector128;
}

// Whether a known external prototype proves `global` is not one of its ABI
// return registers. Beyond void/noreturn, a prototype returning only in a
// float/vector register (or an explicit ReturnSlots set that never resolves to
// this unit) does not return in an integer ABI output register like RAX/x0.
bool externalPrototypeDoesNotReturnInGlobal(
    const NativeExternalPrototype &prototype, llvm::GlobalVariable *global,
    const AbiFacts &abi,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units) {
  if (prototype.NoReturn) {
    return true;
  }
  auto unitIt = units.find(global);
  if (unitIt == units.end() || unitIt->second.Name.empty()) {
    return false;
  }
  const std::string &unitName = unitIt->second.Name;
  if (!prototype.ReturnSlots.empty()) {
    std::vector<std::string> integerOutputRegisters;
    integerOutputRegisters.reserve(abi.IntegerOutputsInOrder.size());
    for (const AbiFacts::RegisterSlot &output : abi.IntegerOutputsInOrder) {
      integerOutputRegisters.push_back(output.UnitName);
    }
    for (const NativeRegisterSlotSpec &spec : prototype.ReturnSlots) {
      std::string mapped = mapLegacyX86ReturnRegisterForAbi(
          spec.Register, integerOutputRegisters);
      const RegisterUnit *returnUnit =
          resolveRegisterUnitByName(units, mapped);
      // An unresolved register name must stay conservative: never silently
      // skip a spec and conclude the global is not returned in.
      if (returnUnit == nullptr) {
        return false;
      }
      if (returnUnit->Name == unitName) {
        return false;
      }
    }
    return true;
  }
  if (prototype.MaxReturnRegisters == 0) {
    return true;
  }
  if (!isIntegerAbiOutput(abi, unitName) ||
      isFloatAbiOutputUnit(abi, unitName) || abi.FloatOutputsInOrder.empty()) {
    return false;
  }
  if (!prototype.TypedReturn.has_value() ||
      prototype.MaxReturnRegisters > 1) {
    return false;
  }
  if (*prototype.TypedReturn ==
      NativeExternalPrototype::ValueType::LongDouble) {
    // Match typedReturnSlot: LongDouble only selects the x87 ST0 channel when
    // the active ABI exposes an ST0 float output slot (e.g. x86 SysV). Other
    // ABIs (Win64 / AAPCS64) have different long double alignment/channels, so
    // stay conservative and keep the ABI return slot live.
    bool hasSt0 = std::any_of(
        abi.FloatOutputsInOrder.begin(), abi.FloatOutputsInOrder.end(),
        [](const AbiFacts::RegisterSlot &slot) {
          return slot.UnitName == "ST0";
        });
    if (!hasSt0) {
      return false;
    }
  }
  return typedReturnIsFloatAbiChannel(*prototype.TypedReturn);
}

} // namespace

// callee 是否能证明没有真正的整型返回值：外部声明认已知 void/noreturn
// 原型及只在浮点/向量寄存器返回的原型；内部 callee 必须可能改写 [8:32)，
// 且有任一 void 证据（低字节入口原样保留、全部低字节出口只来自 void/入口、
// 或任一低字节出口来自已知 void clobber）。
bool DemandAnalyzer::isProvenVoidReturnCallee(llvm::Function *callee,
                              llvm::GlobalVariable *primary) {
  if (callee == nullptr || primary == nullptr) {
    return false;
  }
  if (callee->isDeclaration()) {
    if (Prototypes == nullptr) {
      return false;
    }
    const NativeExternalPrototype *prototype =
        lookupNativeExternalPrototype(*Prototypes, callee->getName());
    return prototype != nullptr &&
           externalPrototypeDoesNotReturnInGlobal(*prototype, primary, Abi,
                                                  Units);
  }
  auto widthIt = Widths.find(primary);
  if (widthIt == Widths.end() || widthIt->second < 32) {
    return false;
  }
  unsigned width = widthIt->second;
  const SummaryRegisterFact *fact = factFor(callee, primary);
  if (fact == nullptr) {
    return false;
  }
  llvm::APInt defined = normalize(fact->MayBeDefinedMask, width);
  if ((defined & rangeMask(width, 8, 24)).isZero()) {
    return false;
  }
  llvm::APInt lowByte = rangeMask(width, 0, 8);
  llvm::APInt rawUse = normalize(
      fact->RawMayUseEntryMask.getBitWidth() != 0
          ? fact->RawMayUseEntryMask
          : fact->MayUseEntryMask,
      width);
  llvm::APInt mayEntry = normalize(fact->MayBeEntryMask, width);
  if ((rawUse & lowByte).isZero() && (mayEntry & lowByte) == lowByte) {
    return true;
  }
  std::set<const llvm::Function *> onlyVoidVisited;
  if (exitRegisterHasOnlyVoidOrEntrySources(*callee, primary,
                                            onlyVoidVisited)) {
    return true;
  }
  std::set<const llvm::Function *> anyVoidVisited;
  if (exitRegisterHasAnyKnownVoidClobberPath(*callee, primary,
                                             anyVoidVisited)) {
    return true;
  }
  return false;
}

// 判据 C 泛化与 void callee clobber 判据共用的反向位传播引擎。严格方向
// 只沿位保留/重组指令精确传播并收集 witness（或命中 void clobber）；
// 保守方向对非位运算向所有整型操作数传播全掩码，预算耗尽、深度超限或
// 调用环一律保守返回 true。内部 call_out(@primary) 按 callee 的
// MayBeDefinedMask 把 placed 拆为透传位（回溯调用前的值）与定值位
// （递归进入 callee 出口），调用栈深度上限 6、单次 worklist 预算 1024。
bool DemandAnalyzer::traverseExitValueBits(
    ExitBitsTraversalMode mode, llvm::GlobalVariable *primary,
    llvm::Function *witnessFunction, llvm::GlobalVariable *witnessRegister,
    llvm::SmallVector<ExitBitsWorkItem, 32> &worklist,
    std::set<std::pair<llvm::Function *, llvm::GlobalVariable *>> &witnesses,
    bool &foundVoidCalleeClobber) {
  bool conservative =
      mode == ExitBitsTraversalMode::ConservativeReachWitnessEntry ||
      mode == ExitBitsTraversalMode::ConservativeReachVoidOrPrimaryEntry;
  auto primaryWidthIt = Widths.find(primary);
  if (primaryWidthIt == Widths.end() || primaryWidthIt->second == 0) {
    return conservative;
  }
  unsigned primaryWidth = primaryWidthIt->second;
  llvm::APInt primaryUpperTo32 = rangeMask(primaryWidth, 8, 24);
  llvm::DenseMap<llvm::Value *, llvm::APInt> visited;
  std::map<llvm::Function *, bool> voidCalleeCache;
  auto provenVoidCallee = [&](llvm::Function *callee) -> bool {
    auto cacheIt = voidCalleeCache.find(callee);
    if (cacheIt != voidCalleeCache.end()) {
      return cacheIt->second;
    }
    bool result = isProvenVoidReturnCallee(callee, primary);
    voidCalleeCache.emplace(callee, result);
    return result;
  };
  auto placedInRegister =
      [](const llvm::APInt &bits,
         const NativeRegisterBoundaryInfo &boundary, unsigned registerWidth) {
        llvm::APInt placed =
            bits.zextOrTrunc(boundary.BitWidth).zextOrTrunc(registerWidth);
        if (boundary.BitOffset >= registerWidth) {
          return llvm::APInt(registerWidth, 0);
        }
        return placed.shl(static_cast<unsigned>(boundary.BitOffset));
      };
  auto sliceRegisterMask =
      [](const llvm::APInt &registerMask,
         const NativeRegisterBoundaryInfo &boundary) {
        return registerMask
            .lshr(static_cast<unsigned>(boundary.BitOffset))
            .zextOrTrunc(boundary.BitWidth);
      };
  auto enqueue = [&](llvm::Value *value, const llvm::APInt &bits,
                     llvm::Function *owner, unsigned depth,
                     const std::vector<llvm::Function *> &callStack) {
    if (value == nullptr || owner == nullptr || bits.getBitWidth() == 0) {
      return;
    }
    unsigned width = valueBitWidth(value);
    if (width == 0) {
      return;
    }
    llvm::APInt converted = bits.zextOrTrunc(width);
    if (!converted.isZero()) {
      worklist.push_back(
          ExitBitsWorkItem{value, converted, owner, depth, callStack});
    }
  };
  unsigned budget = 1024;
  while (!worklist.empty()) {
    if (budget == 0) {
      return conservative;
    }
    --budget;
    ExitBitsWorkItem item = worklist.pop_back_val();
    llvm::Value *value = item.Value;
    llvm::Function *owner = item.Owner;
    if (value == nullptr || owner == nullptr) {
      continue;
    }
    unsigned width = valueBitWidth(value);
    if (width == 0) {
      continue;
    }
    llvm::APInt mask = normalize(item.Mask, width);
    if (mask.isZero()) {
      continue;
    }
    auto insertion = visited.try_emplace(value, mask);
    if (!insertion.second) {
      llvm::APInt merged = insertion.first->second | mask;
      if (merged == insertion.first->second) {
        continue;
      }
      insertion.first->second = merged;
      mask = merged;
    }
    if (auto *call = llvm::dyn_cast<llvm::CallInst>(value)) {
      std::optional<NativeRegisterBoundaryInfo> boundary =
          parseNativeRegisterBoundary(*call);
      if (boundary && boundary->Kind == NativeRegisterBoundaryKind::Entry) {
        if (mode == ExitBitsTraversalMode::StrictCollectUninitializedUpper) {
          unsigned registerWidth = 0;
          auto regWidthIt = Widths.find(boundary->Global);
          if (regWidthIt != Widths.end()) {
            registerWidth = regWidthIt->second;
          } else {
            registerWidth = static_cast<unsigned>(boundary->BitOffset +
                                                  boundary->BitWidth);
          }
          if (registerWidth != 0 && boundary->Global != nullptr) {
            llvm::APInt placed =
                placedInRegister(mask, *boundary, registerWidth);
            llvm::APInt upper = rangeMask(registerWidth, 8, 24);
            if (!(placed & upper).isZero() &&
                isUninitializedUpperEntryRegister(*owner, boundary->Global,
                                                  primary)) {
              witnesses.insert({owner, boundary->Global});
            }
          }
        } else if (mode ==
                   ExitBitsTraversalMode::ConservativeReachWitnessEntry) {
          if (owner == witnessFunction &&
              boundary->Global == witnessRegister) {
            return true;
          }
        } else if (mode == ExitBitsTraversalMode::
                               ConservativeReachVoidOrPrimaryEntry) {
          if (boundary->Global == primary) {
            return true;
          }
        }
        continue;
      }
      if (boundary &&
          boundary->Kind == NativeRegisterBoundaryKind::CallOut) {
        if (boundary->Global != primary) {
          if (conservative) {
            enqueue(boundary->Value, mask, owner, item.Depth,
                    item.CallStack);
          }
          continue;
        }
        llvm::CallBase *callOwner = ownerOf(*call, *boundary);
        bool ownerKnown = callOwner != nullptr &&
                          callOwner->getFunction() == owner;
        llvm::Function *callee =
            ownerKnown ? callOwner->getCalledFunction() : nullptr;
        if ((mode == ExitBitsTraversalMode::StrictReachVoidCalleeClobber ||
             mode ==
                 ExitBitsTraversalMode::ConservativeReachVoidOrPrimaryEntry) &&
            ownerKnown && provenVoidCallee(callee)) {
          if (mode ==
              ExitBitsTraversalMode::ConservativeReachVoidOrPrimaryEntry) {
            return true;
          }
          llvm::APInt placed =
              placedInRegister(mask, *boundary, primaryWidth);
          if (!(placed & primaryUpperTo32).isZero()) {
            foundVoidCalleeClobber = true;
          }
          continue;
        }
        if (!ownerKnown || callee == nullptr || callee->isDeclaration()) {
          if (conservative) {
            return true;
          }
          continue;
        }
        const SummaryRegisterFact *calleeFact = factFor(callee, primary);
        if (calleeFact == nullptr) {
          if (conservative) {
            return true;
          }
          continue;
        }
        llvm::APInt placed = placedInRegister(mask, *boundary, primaryWidth);
        llvm::APInt defined =
            normalize(calleeFact->MayBeDefinedMask, primaryWidth);
        llvm::APInt passthroughBits = placed & ~defined;
        llvm::APInt definedBits = placed & defined;
        if (!passthroughBits.isZero()) {
          enqueue(boundary->Value, sliceRegisterMask(passthroughBits, *boundary),
                  owner, item.Depth, item.CallStack);
        }
        if (!definedBits.isZero()) {
          bool cycle = std::find(item.CallStack.begin(),
                                 item.CallStack.end(), callee) !=
                       item.CallStack.end();
          if (item.Depth >= 6 || cycle) {
            if (conservative) {
              return true;
            }
          } else {
            auto exitsIt = ExitNodes.find(callee);
            if (exitsIt != ExitNodes.end()) {
              std::vector<llvm::Function *> newStack = item.CallStack;
              newStack.push_back(callee);
              for (llvm::CallInst *node : exitsIt->second) {
                std::optional<NativeRegisterBoundaryInfo> exitBoundary =
                    parseNativeRegisterBoundary(*node);
                if (!exitBoundary ||
                    exitBoundary->Global != primary ||
                    exitBoundary->BitWidth == 0) {
                  continue;
                }
                llvm::APInt nodeMask =
                    rangeMask(primaryWidth, exitBoundary->BitOffset,
                              exitBoundary->BitWidth) &
                    definedBits;
                if (nodeMask.isZero()) {
                  continue;
                }
                enqueue(exitBoundary->Value,
                        sliceRegisterMask(nodeMask, *exitBoundary), callee,
                        item.Depth + 1, newStack);
              }
            }
          }
        }
        continue;
      }
      if (!conservative) {
        continue;
      }
      // 保守方向：其他边界/非边界调用落到下面的通用操作数传播。
    }
    if (llvm::isa<llvm::Constant>(value)) {
      continue;
    }
    auto *inst = llvm::dyn_cast<llvm::Instruction>(value);
    if (inst == nullptr) {
      continue;
    }
    bool handled = false;
    if (auto *cast = llvm::dyn_cast<llvm::TruncInst>(inst)) {
      unsigned sourceWidth = valueBitWidth(cast->getOperand(0));
      if (sourceWidth != 0) {
        enqueue(cast->getOperand(0), mask.zext(sourceWidth), owner,
                item.Depth, item.CallStack);
      }
      handled = true;
    } else if (auto *cast = llvm::dyn_cast<llvm::ZExtInst>(inst)) {
      unsigned sourceWidth = valueBitWidth(cast->getOperand(0));
      if (sourceWidth != 0) {
        enqueue(cast->getOperand(0), mask.trunc(sourceWidth), owner,
                item.Depth, item.CallStack);
      }
      handled = true;
    } else if (auto *cast = llvm::dyn_cast<llvm::SExtInst>(inst)) {
      unsigned sourceWidth = valueBitWidth(cast->getOperand(0));
      if (sourceWidth != 0) {
        llvm::APInt propagated = mask.trunc(sourceWidth);
        if (!(mask & llvm::APInt::getHighBitsSet(width, width - sourceWidth))
                 .isZero()) {
          propagated.setBit(sourceWidth - 1);
        }
        enqueue(cast->getOperand(0), propagated, owner, item.Depth,
                item.CallStack);
      }
      handled = true;
    } else if (auto *phi = llvm::dyn_cast<llvm::PHINode>(inst)) {
      for (llvm::Value *incoming : phi->incoming_values()) {
        enqueue(incoming, mask, owner, item.Depth, item.CallStack);
      }
      handled = true;
    } else if (auto *select = llvm::dyn_cast<llvm::SelectInst>(inst)) {
      enqueue(select->getTrueValue(), mask, owner, item.Depth,
              item.CallStack);
      enqueue(select->getFalseValue(), mask, owner, item.Depth,
              item.CallStack);
      if (conservative) {
        enqueue(select->getCondition(), fullMaskFor(select->getCondition()),
                owner, item.Depth, item.CallStack);
      }
      handled = true;
    } else if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(inst)) {
      switch (binary->getOpcode()) {
      case llvm::Instruction::And:
      case llvm::Instruction::Or:
      case llvm::Instruction::Xor: {
        auto *lhsConstant =
            llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(0));
        auto *rhsConstant =
            llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
        llvm::ConstantInt *constant =
            lhsConstant != nullptr ? lhsConstant : rhsConstant;
        llvm::Value *other =
            lhsConstant != nullptr ? binary->getOperand(1)
                                   : binary->getOperand(0);
        if (constant != nullptr &&
            binary->getOpcode() != llvm::Instruction::Xor) {
          llvm::APInt constantMask = normalize(constant->getValue(), width);
          llvm::APInt propagated =
              binary->getOpcode() == llvm::Instruction::And
                  ? mask & constantMask
                  : mask & ~constantMask;
          enqueue(other, propagated, owner, item.Depth, item.CallStack);
        } else if (constant != nullptr) {
          enqueue(other, mask, owner, item.Depth, item.CallStack);
        } else {
          enqueue(binary->getOperand(0), mask, owner, item.Depth,
                  item.CallStack);
          enqueue(binary->getOperand(1), mask, owner, item.Depth,
                  item.CallStack);
        }
        handled = true;
        break;
      }
      case llvm::Instruction::Shl:
      case llvm::Instruction::LShr:
      case llvm::Instruction::AShr: {
        auto *shift =
            llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1));
        if (shift == nullptr) {
          break;
        }
        uint64_t amount = shift->getLimitedValue();
        llvm::APInt propagated;
        bool enqueuePropagated = true;
        if (binary->getOpcode() == llvm::Instruction::Shl) {
          if (amount >= width) {
            enqueuePropagated = false;
          } else {
            propagated = mask.lshr(static_cast<unsigned>(amount));
          }
        } else if (binary->getOpcode() == llvm::Instruction::LShr) {
          if (amount >= width) {
            enqueuePropagated = false;
          } else {
            propagated = mask.shl(static_cast<unsigned>(amount));
          }
        } else {
          if (amount >= width) {
            propagated = llvm::APInt(width, 0);
            propagated.setBit(width - 1);
          } else {
            propagated = mask.shl(static_cast<unsigned>(amount));
            if (amount != 0 &&
                !(mask &
                  llvm::APInt::getHighBitsSet(
                      width, static_cast<unsigned>(amount)))
                     .isZero()) {
              propagated.setBit(width - 1);
            }
          }
        }
        if (enqueuePropagated) {
          enqueue(binary->getOperand(0), propagated, owner, item.Depth,
                  item.CallStack);
        }
        handled = true;
        break;
      }
      default:
        break;
      }
    }
    if (handled) {
      continue;
    }
    if (!conservative) {
      continue;
    }
    for (llvm::Value *operand : inst->operand_values()) {
      if (operand->getType()->isIntegerTy()) {
        enqueue(operand, fullMaskFor(operand), owner, item.Depth,
                item.CallStack);
      }
    }
  }
  return false;
}

void DemandAnalyzer::appendExitBitsWorkItems(
    llvm::Function &function, llvm::GlobalVariable *primary,
    const llvm::APInt &registerMask,
    llvm::SmallVector<ExitBitsWorkItem, 32> &worklist) {
  auto exitsIt = ExitNodes.find(&function);
  if (exitsIt == ExitNodes.end()) {
    return;
  }
  auto widthIt = Widths.find(primary);
  if (widthIt == Widths.end() || widthIt->second == 0) {
    return;
  }
  unsigned width = widthIt->second;
  for (llvm::CallInst *node : exitsIt->second) {
    std::optional<NativeRegisterBoundaryInfo> boundary =
        parseNativeRegisterBoundary(*node);
    if (!boundary || boundary->Global != primary ||
        boundary->BitWidth == 0) {
      continue;
    }
    llvm::APInt nodeMask =
        rangeMask(width, boundary->BitOffset, boundary->BitWidth) &
        registerMask;
    if (nodeMask.isZero()) {
      continue;
    }
    unsigned valueWidth = valueBitWidth(boundary->Value);
    if (valueWidth == 0) {
      continue;
    }
    llvm::APInt slice = nodeMask
                            .lshr(static_cast<unsigned>(boundary->BitOffset))
                            .zextOrTrunc(boundary->BitWidth)
                            .zextOrTrunc(valueWidth);
    if (!slice.isZero()) {
      worklist.push_back(ExitBitsWorkItem{boundary->Value, slice, &function,
                                          0, {&function}});
    }
  }
}

// 保守方向：根函数出口低 8 位是否可能到达 witness 的入口位。预算耗尽、
// 深度超限或调用环一律返回 true；只有完整探索后没有到达才返回 false。
bool DemandAnalyzer::exitLowByteMayReachWitnessEntry(
    llvm::Function &function, llvm::GlobalVariable *primary,
    llvm::Function *witnessFunction, llvm::GlobalVariable *witnessRegister) {
  auto widthIt = Widths.find(primary);
  if (widthIt == Widths.end() || widthIt->second == 0) {
    return true;
  }
  unsigned width = widthIt->second;
  llvm::SmallVector<ExitBitsWorkItem, 32> worklist;
  appendExitBitsWorkItems(function, primary, rangeMask(width, 0, 8),
                          worklist);
  std::set<std::pair<llvm::Function *, llvm::GlobalVariable *>> witnesses;
  bool foundVoidCalleeClobber = false;
  return traverseExitValueBits(
      ExitBitsTraversalMode::ConservativeReachWitnessEntry, primary,
      witnessFunction, witnessRegister, worklist, witnesses,
      foundVoidCalleeClobber);
}

// 泛化判据 C：出口 [8:32) 严格到达某个未初始化高位入口（witness），且
// 对该 witness 保守验证出口低 8 位与 witness 入口无关时，高位只是垃圾。
bool DemandAnalyzer::exitUpperBitsReachUninitializedEntryWithoutLowByte(
    llvm::Function &function, llvm::GlobalVariable *primary) {
  auto widthIt = Widths.find(primary);
  if (widthIt == Widths.end() || widthIt->second < 32) {
    return false;
  }
  unsigned width = widthIt->second;
  llvm::SmallVector<ExitBitsWorkItem, 32> worklist;
  appendExitBitsWorkItems(function, primary, rangeMask(width, 8, 24),
                          worklist);
  std::set<std::pair<llvm::Function *, llvm::GlobalVariable *>> witnesses;
  bool foundVoidCalleeClobber = false;
  traverseExitValueBits(ExitBitsTraversalMode::StrictCollectUninitializedUpper,
                        primary, nullptr, nullptr, worklist, witnesses,
                        foundVoidCalleeClobber);
  if (witnesses.empty()) {
    return false;
  }
  llvm::APInt lowByte = rangeMask(width, 0, 8);
  for (auto &[witnessFunction, witnessRegister] : witnesses) {
    const SummaryRegisterFact *primaryFact =
        factFor(witnessFunction, primary);
    if (primaryFact == nullptr) {
      continue;
    }
    llvm::APInt mayEntryPrimary =
        normalize(primaryFact->MayBeEntryMask, width);
    if (!(mayEntryPrimary & lowByte).isZero()) {
      continue;
    }
    if (!exitLowByteMayReachWitnessEntry(function, primary,
                                         witnessFunction,
                                         witnessRegister)) {
      return true;
    }
  }
  return false;
}

// void callee clobber 判据：出口 [8:32) 严格到达已证 void 返回 callee 的
// call_out(@primary)，且出口低 8 位保守验证不依赖这类 clobber 也不依赖
// primary.entry 时，高位只是 void clobber 垃圾。
bool DemandAnalyzer::exitUpperBitsReachVoidCalleeClobberWithoutLowByte(
    llvm::Function &function, llvm::GlobalVariable *primary) {
  auto widthIt = Widths.find(primary);
  if (widthIt == Widths.end() || widthIt->second < 32) {
    return false;
  }
  unsigned width = widthIt->second;
  llvm::SmallVector<ExitBitsWorkItem, 32> worklist;
  appendExitBitsWorkItems(function, primary, rangeMask(width, 8, 24),
                          worklist);
  std::set<std::pair<llvm::Function *, llvm::GlobalVariable *>> witnesses;
  bool foundVoidCalleeClobber = false;
  traverseExitValueBits(ExitBitsTraversalMode::StrictReachVoidCalleeClobber,
                        primary, nullptr, nullptr, worklist, witnesses,
                        foundVoidCalleeClobber);
  if (!foundVoidCalleeClobber) {
    return false;
  }
  llvm::SmallVector<ExitBitsWorkItem, 32> lowWorklist;
  appendExitBitsWorkItems(function, primary, rangeMask(width, 0, 8),
                          lowWorklist);
  return !traverseExitValueBits(
      ExitBitsTraversalMode::ConservativeReachVoidOrPrimaryEntry, primary,
      nullptr, nullptr, lowWorklist, witnesses, foundVoidCalleeClobber);
}

// 判据 B 扩展：根函数出口 [8:32) 到达某次调用的非主整型输出寄存器
// （boundary->Global != global，例如 RDX）的 call_out，且该调用可能改写
// 其高位；同时低 8 位完全不依赖非主 Entry/CallOut，入口 MayBeEntry 的
// 低字节也为 0。此时高位只是调用后 clobber 垃圾，返回活跃性收窄到 i8。
bool DemandAnalyzer::exitUpperBitsReachNonPrimaryIntegerCallClobber(
    llvm::Function &function, llvm::GlobalVariable *global,
    std::set<const llvm::Function *> &visitedFunctions) {
  auto exitsIt = ExitNodes.find(&function);
  if (exitsIt == ExitNodes.end()) {
    return false;
  }
  bool foundUpperClobber = false;
  for (llvm::CallInst *node : exitsIt->second) {
    std::optional<NativeRegisterBoundaryInfo> boundary =
        parseNativeRegisterBoundary(*node);
    if (!boundary || boundary->Global != global ||
        boundary->BitWidth == 0) {
      continue;
    }
    if (boundary->BitOffset >= 32 ||
        boundary->BitOffset + boundary->BitWidth <= 8) {
      continue;
    }
    std::set<const llvm::Value *> visitedValues;
    if (exitValueReachesNonPrimaryIntegerCallOut(
            boundary->Value, function, global, /*depth=*/0,
            visitedValues)) {
      foundUpperClobber = true;
      break;
    }
  }
  if (!foundUpperClobber) {
    return false;
  }
  for (llvm::CallInst *node : exitsIt->second) {
    std::optional<NativeRegisterBoundaryInfo> boundary =
        parseNativeRegisterBoundary(*node);
    if (!boundary || boundary->Global != global ||
        boundary->BitWidth == 0 || boundary->BitOffset >= 8) {
      continue;
    }
    std::set<const llvm::Value *> visitedValues;
    if (exitValueLowByteReachesNonPrimaryBoundary(
            boundary->Value, function, global, /*depth=*/0,
            visitedValues)) {
      return false;
    }
  }
  (void)visitedFunctions;
  return true;
}

bool DemandAnalyzer::exitValueHasAnyKnownVoidClobber(
    llvm::Value *value, llvm::Function &function,
    llvm::GlobalVariable *global,
    std::set<const llvm::Value *> &visitedValues,
    std::set<const llvm::Function *> &visitedFunctions,
    unsigned depth) {
  if (value == nullptr || depth >= 6 ||
      !visitedValues.insert(value).second) {
    return false;
  }
  if (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
    return exitValueHasAnyKnownVoidClobber(
        cast->getOperand(0), function, global, visitedValues,
        visitedFunctions, depth);
  }
  if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
    for (llvm::Value *incoming : phi->incoming_values()) {
      if (exitValueHasAnyKnownVoidClobber(
              incoming, function, global, visitedValues, visitedFunctions,
              depth)) {
        return true;
      }
    }
    return false;
  }
  if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
    return exitValueHasAnyKnownVoidClobber(
               select->getTrueValue(), function, global, visitedValues,
               visitedFunctions, depth) ||
           exitValueHasAnyKnownVoidClobber(
               select->getFalseValue(), function, global, visitedValues,
               visitedFunctions, depth);
  }
  if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
    switch (binary->getOpcode()) {
    case llvm::Instruction::Or: {
      std::set<const llvm::Value *> leftVisited;
      std::set<const llvm::Value *> rightVisited;
      bool leftZero =
          valueLowByteDefinitelyZero(binary->getOperand(0), leftVisited);
      bool rightZero =
          valueLowByteDefinitelyZero(binary->getOperand(1), rightVisited);
      if (leftZero && rightZero) {
        return false;
      }
      if (leftZero) {
        return exitValueHasAnyKnownVoidClobber(
            binary->getOperand(1), function, global, visitedValues,
            visitedFunctions, depth);
      }
      if (rightZero) {
        return exitValueHasAnyKnownVoidClobber(
            binary->getOperand(0), function, global, visitedValues,
            visitedFunctions, depth);
      }
      return false;
    }
    case llvm::Instruction::And:
      if (auto *constant =
              llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(1))) {
        unsigned width = valueBitWidth(value);
        llvm::APInt mask = normalize(constant->getValue(), width);
        if ((mask & llvm::APInt::getLowBitsSet(width, std::min(width, 8u))) !=
            llvm::APInt::getLowBitsSet(width, std::min(width, 8u))) {
          return false;
        }
        return exitValueHasAnyKnownVoidClobber(
            binary->getOperand(0), function, global, visitedValues,
            visitedFunctions, depth);
      }
      if (auto *constant =
              llvm::dyn_cast<llvm::ConstantInt>(binary->getOperand(0))) {
        unsigned width = valueBitWidth(value);
        llvm::APInt mask = normalize(constant->getValue(), width);
        if ((mask & llvm::APInt::getLowBitsSet(width, std::min(width, 8u))) !=
            llvm::APInt::getLowBitsSet(width, std::min(width, 8u))) {
          return false;
        }
        return exitValueHasAnyKnownVoidClobber(
            binary->getOperand(1), function, global, visitedValues,
            visitedFunctions, depth);
      }
      return false;
    default:
      return false;
    }
  }
  auto *call = llvm::dyn_cast<llvm::CallInst>(value);
  if (call == nullptr) {
    return false;
  }
  std::optional<NativeRegisterBoundaryInfo> boundary =
      parseNativeRegisterBoundary(*call);
  if (!boundary) {
    return false;
  }
  if (boundary->Kind == NativeRegisterBoundaryKind::Entry) {
    return false;
  }
  if (boundary->Kind != NativeRegisterBoundaryKind::CallOut ||
      boundary->Global != global) {
    return false;
  }
  llvm::CallBase *callOwner = ownerOf(*call, *boundary);
  if (callOwner == nullptr || callOwner->getFunction() != &function) {
    return false;
  }
  llvm::Function *callee = callOwner->getCalledFunction();
  if (callee == nullptr) {
    // 间接调用点的显式 returns 未包含该寄存器低字节（含 returns: []）时，
    // 它对该寄存器只是已知 clobber，不是返回值。
    auto widthIt = Widths.find(global);
    if (widthIt == Widths.end()) {
      return false;
    }
    unsigned width = widthIt->second;
    if (std::optional<llvm::APInt> hintMask =
            indirectCallHintReturnMask(callOwner, global, width)) {
      llvm::APInt lowByte =
          llvm::APInt::getLowBitsSet(width, std::min(width, 8u));
      return (normalize(*hintMask, width) & lowByte).isZero();
    }
    // 未给提示的间接调用可能写返回值，不能当作已知 void clobber。
    return false;
  }
  if (callee->isDeclaration()) {
    if (Prototypes == nullptr) {
      return false;
    }
    const NativeExternalPrototype *prototype =
        lookupNativeExternalPrototype(*Prototypes, callee->getName());
    return prototype != nullptr &&
           externalPrototypeDoesNotReturnInGlobal(*prototype, global, Abi,
                                                  Units);
  }
  const SummaryRegisterFact *calleeFact =
      factFor(callee, global);
  if (calleeFact == nullptr) {
    return false;
  }
  unsigned width = Widths.at(global);
  llvm::APInt defined = normalize(calleeFact->MayBeDefinedMask, width);
  if ((defined & llvm::APInt::getLowBitsSet(width, std::min(width, 8u)))
          .isZero()) {
    // callee 不改写该寄存器的低字节：call_out 是透传，clobber 判断必须
    // 回到调用前的值，不能把“保留寄存器”误当成 known-void clobber。
    return exitValueHasAnyKnownVoidClobber(
        boundary->Value, function, global, visitedValues, visitedFunctions,
        depth + 1);
  }
  // callee 可能改写低字节：递归检查 callee 的任意正常出口是否只来自已知
  // void clobber。这里必须用 AnyKnownVoidClobberPath，而不是要求 callee
  // 的全部出口都只有 void/入口来源；后者会被同一 callee 里“早退返回
  // 常量”的路径错误否决。
  return exitRegisterHasAnyKnownVoidClobberPath(*callee, global,
                                                visitedFunctions,
                                                depth + 1);
}

bool DemandAnalyzer::exitRegisterHasAnyKnownVoidClobberPath(
    llvm::Function &function, llvm::GlobalVariable *global,
    std::set<const llvm::Function *> &visitedFunctions,
    unsigned depth) {
  if (depth >= 6 || !visitedFunctions.insert(&function).second) {
    return false;
  }
  struct EraseOnReturn {
    std::set<const llvm::Function *> &Visited;
    const llvm::Function *Key;
    ~EraseOnReturn() { Visited.erase(Key); }
  } eraseOnReturn{visitedFunctions, &function};
  auto exitsIt = ExitNodes.find(&function);
  if (exitsIt == ExitNodes.end()) {
    return false;
  }
  for (llvm::CallInst *node : exitsIt->second) {
    std::optional<NativeRegisterBoundaryInfo> boundary =
        parseNativeRegisterBoundary(*node);
    if (!boundary || boundary->Global != global ||
        boundary->BitWidth == 0 || boundary->BitOffset >= 8) {
      continue;
    }
    std::set<const llvm::Value *> visitedValues;
    if (exitValueHasAnyKnownVoidClobber(
            boundary->Value, function, global, visitedValues,
            visitedFunctions, depth)) {
      return true;
    }
  }
  return false;
}

// 判断一个出口值最终的来源是否只是“已知 void 外部调用造成的 clobber”或
// “从未写过的入口值”。用于识别析构 / 清除树这类根函数：它们的出口值不是
// 真正的返回值。visitedValues 用来截断循环 PHI / 递归调用形成环。
bool DemandAnalyzer::exitValueIsVoidOrEntrySource(
    llvm::Value *value, llvm::Function &function, llvm::GlobalVariable *global,
    std::set<const llvm::Value *> &visitedValues,
    std::set<const llvm::Function *> &visitedFunctions) {
  if (value == nullptr) {
    return false;
  }
  if (!visitedValues.insert(value).second) {
    // 环上回边：循环 PHI 或递归自调。外层至少要有一条非自环来源，否则
    // 单靠回边不能证明出口值来自 void/入口值。
    return true;
  }
  if (auto *cast = llvm::dyn_cast<llvm::CastInst>(value)) {
    return exitValueIsVoidOrEntrySource(cast->getOperand(0), function, global,
                                        visitedValues, visitedFunctions);
  }
  if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
    if (phi->getNumIncomingValues() == 0) {
      return false;
    }
    for (unsigned index = 0; index < phi->getNumIncomingValues(); ++index) {
      if (!exitValueIsVoidOrEntrySource(phi->getIncomingValue(index),
                                        function, global, visitedValues,
                                        visitedFunctions)) {
        return false;
      }
    }
    return true;
  }
  auto *call = llvm::dyn_cast<llvm::CallInst>(value);
  if (call == nullptr) {
    // ConstantInt / Add / Load 等真实计算值：不是 void/入口来源。
    return false;
  }
  std::optional<NativeRegisterBoundaryInfo> boundary =
      parseNativeRegisterBoundary(*call);
  if (!boundary) {
    return false;
  }
  if (boundary->Kind == NativeRegisterBoundaryKind::Entry) {
    return boundary->Global == global;
  }
  if (boundary->Kind != NativeRegisterBoundaryKind::CallOut ||
      boundary->Global != global) {
    return false;
  }
  llvm::CallBase *owner = ownerOf(*call, *boundary);
  if (owner == nullptr || owner->getFunction() != &function) {
    return false;
  }
  llvm::Function *callee = owner->getCalledFunction();
  if (callee == nullptr) {
    auto widthIt = Widths.find(global);
    if (widthIt == Widths.end()) {
      return false;
    }
    unsigned width = widthIt->second;
    if (std::optional<llvm::APInt> hintMask =
            indirectCallHintReturnMask(owner, global, width)) {
      llvm::APInt lowByte =
          llvm::APInt::getLowBitsSet(width, std::min(width, 8u));
      return (normalize(*hintMask, width) & lowByte).isZero();
    }
    // 未给提示的间接尾调用可能真的写返回值，保守地不认定。
    return false;
  }
  if (callee->isDeclaration()) {
    // 只有已知 void / noreturn / 只在浮点或向量寄存器返回的外部调用的
    // clobber 才算；未知外部调用可能返回一个真正被 caller 观察的值。
    if (Prototypes == nullptr) {
      return false;
    }
    const NativeExternalPrototype *prototype =
        lookupNativeExternalPrototype(*Prototypes, callee->getName());
    return prototype != nullptr &&
           externalPrototypeDoesNotReturnInGlobal(*prototype, global, Abi,
                                                  Units);
  }
  const SummaryRegisterFact *fact = factFor(callee, global);
  if (fact == nullptr) {
    return false;
  }
  unsigned width = Widths[global];
  if (normalize(fact->MayBeDefinedMask, width).isZero()) {
    // callee 不改写该寄存器，call_out 透传调用前的值。
    return exitValueIsVoidOrEntrySource(boundary->Value, function, global,
                                        visitedValues, visitedFunctions);
  }
  // callee 可能改写该寄存器：只有 callee 自己的全部低字节出口也只来自
  // void/入口值时才认定。
  return exitRegisterHasOnlyVoidOrEntrySources(*callee, global,
                                               visitedFunctions);
}

// 函数内与 global 的低 8 位 [0, 8) 重叠的全部 exit 节点是否都只来自
// void/入口值。要求至少一条低字节 exit，且至少一条不是纯自递归的证据，
// 避免只靠递归回边就得到真值。
bool DemandAnalyzer::exitRegisterHasOnlyVoidOrEntrySources(
    llvm::Function &function, llvm::GlobalVariable *global,
    std::set<const llvm::Function *> &visitedFunctions) {
  if (!visitedFunctions.insert(&function).second) {
    // 自递归（例如 erase_tree 调自身）：由非递归出口决定。
    return true;
  }
  auto exitsIt = ExitNodes.find(&function);
  if (exitsIt == ExitNodes.end()) {
    return false;
  }
  bool hasLowByteExit = false;
  bool hasRealEvidence = false;
  for (llvm::CallInst *node : exitsIt->second) {
    std::optional<NativeRegisterBoundaryInfo> boundary =
        parseNativeRegisterBoundary(*node);
    if (!boundary || boundary->Global != global || boundary->BitWidth == 0 ||
        boundary->BitOffset >= 8) {
      continue;
    }
    hasLowByteExit = true;
    // 直接以本函数为 callee 的尾调用只是自递归回边，不算真实证据。
    bool selfRecursive = false;
    llvm::Value *source = boundary->Value;
    while (auto *cast = llvm::dyn_cast_or_null<llvm::CastInst>(source)) {
      source = cast->getOperand(0);
    }
    if (auto *sourceCall = llvm::dyn_cast_or_null<llvm::CallInst>(source)) {
      if (std::optional<NativeRegisterBoundaryInfo> sourceBoundary =
              parseNativeRegisterBoundary(*sourceCall)) {
        if (sourceBoundary->Kind == NativeRegisterBoundaryKind::CallOut) {
          llvm::CallBase *owner = ownerOf(*sourceCall, *sourceBoundary);
          selfRecursive = owner != nullptr &&
                          owner->getCalledFunction() == &function;
        }
      }
    }
    std::set<const llvm::Value *> visitedValues;
    if (!exitValueIsVoidOrEntrySource(boundary->Value, function, global,
                                      visitedValues, visitedFunctions)) {
      return false;
    }
    if (!selfRecursive) {
      hasRealEvidence = true;
    }    }
  return hasLowByteExit && hasRealEvidence;
}

// 条件入口读（conditional entry read）containment：默认模式下，对接口可改
// 的内部函数，若非 ABI caller-saved 临时寄存器的入口边界值只沿某些控制流
// 路径到达真实观察点（典型：分支菱形后进入 PHI 的派生入臂，或只经 select
// 单臂被消费），则拒绝把它提升为 EntryDemanded（不建形参、不向 caller
// 传播 call_in），留给 Phase 3 在局部自然物化为 1 条寄存器读。
// 纯只读：不修改 IR，仅按 entryNode 缓存结果。
bool DemandAnalyzer::shouldContainConditionalNonAbiEntry(
    llvm::Function &function, llvm::CallInst &entryNode,
    const NativeRegisterBoundaryInfo &info) {
  auto cacheIt = ConditionalNonAbiEntryCache.find(&entryNode);
  if (cacheIt != ConditionalNonAbiEntryCache.end()) {
    return cacheIt->second;
  }
  auto cacheAndReturn = [&](bool result) {
    ConditionalNonAbiEntryCache[&entryNode] = result;
    return result;
  };

  if (Options.Sound) {
    return cacheAndReturn(false);
  }
  if (Options.PinnedSignatures.count(function.getName().str()) != 0) {
    return cacheAndReturn(false);
  }
  if (function.isDeclaration() ||
      abiConventionFor(function, /*abiForAllFunctions=*/false,
                       &Options.ForcedExternalAbiFunctions,
                       &Options.ForcedInternalAbiFunctions) !=
          AbiConvention::Internal ||
      isNativeVarArgFunction(function)) {
    return cacheAndReturn(false);
  }
  const std::string name = unitNameForGlobal(info.Global);
  if (name.empty() || Abi.Inputs.count(name) != 0 ||
      Abi.Unaffected.count(name) != 0 || Abi.Outputs.count(name) != 0 ||
      Abi.InternalReturnRegisters.count(name) != 0 ||
      Widths.find(info.Global) == Widths.end() ||
      !abiOutputMask(info.Global).isZero()) {
    return cacheAndReturn(false);
  }

  using Edge =
      std::pair<const llvm::BasicBlock *, const llvm::BasicBlock *>;
  struct DerivationState {
    bool Derived = false;
    // Direct：所有到达该值的路径上都依赖入口值（无 mixed PHI / select 分叉）。
    bool Direct = false;
    // ThroughSelect：经存在非派生值臂的 select 单臂到达，观察点不产生块/边障碍。
    bool ThroughSelect = false;
    // ThroughPhi：经存在非派生入臂的 PHI 派生入边到达；PendingPhiEdges 是
    // 该值最终到达真实观察点时要提交的候选条件边。
    bool ThroughPhi = false;
    llvm::SmallVector<Edge, 4> PendingPhiEdges;
    bool operator==(const DerivationState &other) const {
      return Derived == other.Derived && Direct == other.Direct &&
             ThroughSelect == other.ThroughSelect &&
             ThroughPhi == other.ThroughPhi &&
             PendingPhiEdges == other.PendingPhiEdges;
    }
  };
  auto directState = []() {
    DerivationState state;
    state.Derived = true;
    state.Direct = true;
    return state;
  };
  auto addEdge = [](llvm::SmallVectorImpl<Edge> &edges, const Edge &edge) {
    if (!llvm::is_contained(edges, edge)) {
      edges.push_back(edge);
      llvm::sort(edges);
    }
  };
  auto mergeEdges = [](llvm::SmallVectorImpl<Edge> &destination,
                       llvm::ArrayRef<Edge> source) {
    for (const Edge &edge : source) {
      if (!llvm::is_contained(destination, edge)) {
        destination.push_back(edge);
      }
    }
    llvm::sort(destination);
  };
  auto isPureValueInstruction = [](const llvm::Instruction &inst) {
    return llvm::isa<llvm::CastInst>(inst) ||
           llvm::isa<llvm::BinaryOperator>(inst) ||
           llvm::isa<llvm::ICmpInst>(inst) ||
           llvm::isa<llvm::FCmpInst>(inst) ||
           llvm::isa<llvm::UnaryOperator>(inst) ||
           llvm::isa<llvm::FreezeInst>(inst) ||
           llvm::isa<llvm::ExtractValueInst>(inst) ||
           llvm::isa<llvm::InsertValueInst>(inst) ||
           llvm::isa<llvm::ExtractElementInst>(inst) ||
           llvm::isa<llvm::InsertElementInst>(inst) ||
           llvm::isa<llvm::ShuffleVectorInst>(inst) ||
           llvm::isa<llvm::GetElementPtrInst>(inst);
  };

  llvm::DenseMap<const llvm::Value *, DerivationState> states;
  llvm::SmallVector<const llvm::Value *, 32> worklist;
  llvm::DenseSet<const llvm::Value *> inWorklist;
  llvm::DenseSet<const llvm::Value *> visited;
  llvm::SmallVector<
      std::pair<const llvm::Value *, const llvm::Instruction *>, 16>
      observations;

  auto stateOf = [&](const llvm::Value *value) -> DerivationState {
    auto it = states.find(value);
    return it == states.end() ? DerivationState{} : it->second;
  };
  auto setState = [&](const llvm::Value *value,
                      const DerivationState &next) -> bool {
    if (!next.Derived) {
      return false;
    }
    auto it = states.find(value);
    if (it == states.end()) {
      states.try_emplace(value, next);
    } else if (it->second == next) {
      return false;
    } else {
      it->second = next;
    }
    if (inWorklist.insert(value).second) {
      worklist.push_back(value);
    }
    return true;
  };
  auto recomputePure = [&](const llvm::Instruction &inst) {
    DerivationState result;
    bool anyDerived = false;
    for (const llvm::Use &operand : inst.operands()) {
      const llvm::Value *operandValue = operand.get();
      if (operandValue == nullptr ||
          llvm::isa<llvm::MetadataAsValue>(operandValue)) {
        continue;
      }
      DerivationState operandState = stateOf(operandValue);
      if (!operandState.Derived) {
        continue;
      }
      anyDerived = true;
      if (operandState.Direct) {
        return directState();
      }
      result.ThroughSelect |= operandState.ThroughSelect;
      result.ThroughPhi |= operandState.ThroughPhi;
      mergeEdges(result.PendingPhiEdges, operandState.PendingPhiEdges);
    }
    if (!anyDerived) {
      return DerivationState{};
    }
    result.Derived = true;
    result.Direct = false;
    return result;
  };
  auto recomputePhi = [&](const llvm::PHINode &phi) {
    const unsigned incomingCount = phi.getNumIncomingValues();
    unsigned derivedCount = 0;
    unsigned directCount = 0;
    DerivationState result;
    llvm::SmallVector<Edge, 8> derivedIncomingEdges;
    for (unsigned index = 0; index < incomingCount; ++index) {
      DerivationState incoming = stateOf(phi.getIncomingValue(index));
      if (!incoming.Derived) {
        continue;
      }
      ++derivedCount;
      if (incoming.Direct) {
        ++directCount;
      }
      result.ThroughSelect |= incoming.ThroughSelect;
      result.ThroughPhi |= incoming.ThroughPhi;
      mergeEdges(result.PendingPhiEdges, incoming.PendingPhiEdges);
      derivedIncomingEdges.emplace_back(phi.getIncomingBlock(index),
                                        phi.getParent());
    }
    if (derivedCount == 0) {
      return DerivationState{};
    }
    if (derivedCount == incomingCount && directCount == incomingCount) {
      return directState();
    }
    result.Derived = true;
    result.Direct = false;
    if (derivedCount < incomingCount) {
      result.ThroughPhi = true;
      for (const Edge &edge : derivedIncomingEdges) {
        addEdge(result.PendingPhiEdges, edge);
      }
    }
    return result;
  };
  auto recomputeSelect = [&](const llvm::SelectInst &select) {
    DerivationState trueState = stateOf(select.getTrueValue());
    DerivationState falseState = stateOf(select.getFalseValue());
    if (!trueState.Derived && !falseState.Derived) {
      return DerivationState{};
    }
    if (trueState.Derived && falseState.Derived) {
      if (trueState.Direct && falseState.Direct) {
        return directState();
      }
      DerivationState result;
      result.Derived = true;
      result.Direct = false;
      result.ThroughSelect =
          trueState.ThroughSelect || falseState.ThroughSelect;
      result.ThroughPhi = trueState.ThroughPhi || falseState.ThroughPhi;
      mergeEdges(result.PendingPhiEdges, trueState.PendingPhiEdges);
      mergeEdges(result.PendingPhiEdges, falseState.PendingPhiEdges);
      if (!result.ThroughSelect && !result.ThroughPhi) {
        result.ThroughSelect = true;
      }
      return result;
    }
    const DerivationState &derivedArm =
        trueState.Derived ? trueState : falseState;
    DerivationState result;
    result.Derived = true;
    result.Direct = false;
    result.ThroughSelect = true;
    result.ThroughPhi = derivedArm.ThroughPhi;
    result.PendingPhiEdges = derivedArm.PendingPhiEdges;
    return result;
  };

  setState(&entryNode, directState());
  visited.insert(&entryNode);
  constexpr size_t kMaxContainmentSteps = 8192;
  size_t containmentSteps = 0;
  while (!worklist.empty()) {
    if (++containmentSteps > kMaxContainmentSteps) {
      return cacheAndReturn(false);
    }
    const llvm::Value *value = worklist.pop_back_val();
    inWorklist.erase(value);
    for (const llvm::Use &use : value->uses()) {
      llvm::Instruction *user =
          llvm::dyn_cast<llvm::Instruction>(use.getUser());
      if (user == nullptr) {
        return cacheAndReturn(false);
      }
      if (visited.find(user) == visited.end()) {
        if (visited.size() >= 2048) {
          return cacheAndReturn(false);
        }
        visited.insert(user);
      }
      if (auto *phi = llvm::dyn_cast<llvm::PHINode>(user)) {
        DerivationState next = recomputePhi(*phi);
        if (next.Derived) {
          setState(phi, next);
        }
        continue;
      }
      if (auto *select = llvm::dyn_cast<llvm::SelectInst>(user)) {
        if (use.getOperandNo() == 0) {
          observations.emplace_back(value, select);
        }
        DerivationState next = recomputeSelect(*select);
        if (next.Derived) {
          setState(select, next);
        }
        continue;
      }
      if (llvm::isa<llvm::StoreInst>(user) ||
          llvm::isa<llvm::LoadInst>(user) ||
          llvm::isa<llvm::ReturnInst>(user) ||
          llvm::isa<llvm::BranchInst>(user) ||
          llvm::isa<llvm::SwitchInst>(user) ||
          llvm::isa<llvm::IndirectBrInst>(user)) {
        observations.emplace_back(value, user);
        continue;
      }
      if (isPureValueInstruction(*user)) {
        DerivationState next = recomputePure(*user);
        if (next.Derived) {
          setState(user, next);
        }
        continue;
      }
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(user)) {
        if (std::optional<NativeRegisterBoundaryInfo> boundary =
                parseNativeRegisterBoundary(*call)) {
          switch (boundary->Kind) {
          case NativeRegisterBoundaryKind::Entry:
          case NativeRegisterBoundaryKind::Exit:
            continue;
          case NativeRegisterBoundaryKind::CallIn:
            observations.emplace_back(value, user);
            continue;
          case NativeRegisterBoundaryKind::CallOut: {
            DerivationState next = recomputePure(*call);
            if (next.Derived) {
              setState(call, next);
            }
            continue;
          }
          }
        }
        llvm::Function *callee = call->getCalledFunction();
        if (callee != nullptr &&
            callee->getName() == "notdec.register.native_frame.keep") {
          continue;
        }
        if (callee != nullptr && callee->isIntrinsic()) {
          if (callee->doesNotAccessMemory()) {
            if (llvm::isInstructionTriviallyDead(call)) {
              // 死 pure intrinsic：不是观察点。
              continue;
            }
            if (call->getType()->isVoidTy()) {
              observations.emplace_back(value, user);
              continue;
            }
            DerivationState next = recomputePure(*call);
            if (next.Derived) {
              setState(call, next);
            }
            continue;
          }
          observations.emplace_back(value, user);
          continue;
        }
        if (callee != nullptr &&
            isNativeX87IntrinsicName(callee->getName())) {
          if (call->getType()->isVoidTy()) {
            observations.emplace_back(value, user);
          } else {
            DerivationState next = recomputePure(*call);
            if (next.Derived) {
              setState(call, next);
            }
          }
          continue;
        }
        if (isAnalyzableCall(*call)) {
          observations.emplace_back(value, user);
          continue;
        }
        // 无法分类的指令保守返回 false（不阻断）。
        return cacheAndReturn(false);
      }
      // 无法分类的指令保守返回 false（不阻断）。
      return cacheAndReturn(false);
    }
  }

  std::set<const llvm::BasicBlock *> barrierBlocks;
  std::set<Edge> barrierEdges;
  for (const auto &[value, user] : observations) {
    auto stateIt = states.find(value);
    if (stateIt == states.end() || !stateIt->second.Derived) {
      continue;
    }
    const DerivationState &state = stateIt->second;
    if (state.Direct) {
      if (user->getParent() != nullptr) {
        barrierBlocks.insert(user->getParent());
      }
    } else if (state.ThroughSelect) {
      // select 单臂条件选择：不产生块障碍，按条件入口读处理。
    } else if (state.ThroughPhi) {
      for (const Edge &edge : state.PendingPhiEdges) {
        barrierEdges.insert(edge);
      }
    }
  }
  if (barrierBlocks.empty() && barrierEdges.empty()) {
    return cacheAndReturn(true);
  }

  // 入口可达性检查：从函数入口做 BFS，只要存在一条绕过所有障碍到达
  // ReturnInst 的路径，就说明该入口值并非无条件必观察，允许阻断。
  llvm::BasicBlock *entryBlock = &function.getEntryBlock();
  llvm::SmallVector<llvm::BasicBlock *, 32> blockWorklist;
  llvm::SmallPtrSet<llvm::BasicBlock *, 32> seenBlocks;
  blockWorklist.push_back(entryBlock);
  seenBlocks.insert(entryBlock);
  while (!blockWorklist.empty()) {
    llvm::BasicBlock *block = blockWorklist.pop_back_val();
    if (barrierBlocks.count(block) != 0) {
      continue;
    }
    llvm::Instruction *terminator = block->getTerminator();
    if (llvm::isa<llvm::ReturnInst>(terminator)) {
      return cacheAndReturn(true);
    }
    if (terminator == nullptr) {
      continue;
    }
    for (llvm::BasicBlock *successor : llvm::successors(block)) {
      if (barrierEdges.count(Edge{block, successor}) != 0) {
        continue;
      }
      if (seenBlocks.insert(successor).second) {
        blockWorklist.push_back(successor);
      }
    }
  }
  return cacheAndReturn(false);
}

namespace {

// 仅当指针是本地 notdec_stack.native 帧内常量偏移时返回 true。用于把普通
// 栈帧 spill 与对非本地内存/RAM/参数指针的真实写区分开。
bool isLocalNativeFrameStorePointer(llvm::Value *pointer, unsigned depth = 0) {
  if (pointer == nullptr || depth > 32) {
    return false;
  }
  pointer = pointer->stripPointerCasts();
  if (auto *alloca = llvm::dyn_cast<llvm::AllocaInst>(pointer)) {
    return isNativeStackAlloca(*alloca, /*includeAligned=*/false,
                               /*includeShadow=*/false);
  }
  if (auto *gep = llvm::dyn_cast<llvm::GetElementPtrInst>(pointer)) {
    for (llvm::Value *index : gep->indices()) {
      if (!llvm::isa<llvm::ConstantInt>(index)) {
        return false;
      }
    }
    return isLocalNativeFrameStorePointer(gep->getPointerOperand(),
                                          depth + 1);
  }
  return false;
}

bool isScalarFloatMathIntrinsic(llvm::Intrinsic::ID id) {
  switch (id) {
  case llvm::Intrinsic::sqrt:
  case llvm::Intrinsic::fma:
  case llvm::Intrinsic::fmuladd:
  case llvm::Intrinsic::fabs:
  case llvm::Intrinsic::copysign:
  case llvm::Intrinsic::minnum:
  case llvm::Intrinsic::maxnum:
  case llvm::Intrinsic::minimum:
  case llvm::Intrinsic::maximum:
  case llvm::Intrinsic::floor:
  case llvm::Intrinsic::ceil:
  case llvm::Intrinsic::round:
  case llvm::Intrinsic::roundeven:
  case llvm::Intrinsic::trunc:
  case llvm::Intrinsic::rint:
  case llvm::Intrinsic::nearbyint:
  case llvm::Intrinsic::sin:
  case llvm::Intrinsic::cos:
  case llvm::Intrinsic::exp:
  case llvm::Intrinsic::exp2:
  case llvm::Intrinsic::log:
  case llvm::Intrinsic::log2:
  case llvm::Intrinsic::log10:
  case llvm::Intrinsic::pow:
  case llvm::Intrinsic::powi:
  case llvm::Intrinsic::ldexp:
    return true;
  default:
    return false;
  }
}

// 判断某个值是否为本函数入口处 @global、对应偏移的 notdec.reg.entry
// （未写入口透传）。分段出口的 [32:64) 段只有是入口透传或全 0 才允许按
// 32 位 float 落点。
bool isEntryPassthroughForSegment(llvm::Value *value,
                                  llvm::Function &function,
                                  llvm::GlobalVariable *global,
                                  uint64_t bitOffset) {
  auto *call = llvm::dyn_cast<llvm::CallInst>(value);
  if (call == nullptr || call->getFunction() != &function) {
    return false;
  }
  std::optional<NativeRegisterBoundaryInfo> boundary =
      parseNativeRegisterBoundary(*call);
  return boundary &&
         boundary->Kind == NativeRegisterBoundaryKind::Entry &&
         boundary->Global == global && boundary->BitOffset == bitOffset;
}

bool externalPrototypeReturnsScalarFloatInGlobal(
    const NativeExternalPrototype &prototype, llvm::GlobalVariable *global,
    const AbiFacts &abi,
    const std::map<llvm::GlobalVariable *, RegisterUnit> &units,
    unsigned &outWidth) {
  if (prototype.NoReturn || global == nullptr) {
    return false;
  }
  auto scalarWidthForType =
      [](NativeExternalPrototype::ValueType type) -> unsigned {
    if (type == NativeExternalPrototype::ValueType::Float) {
      return 32;
    }
    if (type == NativeExternalPrototype::ValueType::Double) {
      return 64;
    }
    return 0;
  };
  if (!prototype.ReturnSlots.empty()) {
    std::vector<std::string> integerOutputRegisters;
    integerOutputRegisters.reserve(abi.IntegerOutputsInOrder.size());
    for (const AbiFacts::RegisterSlot &output : abi.IntegerOutputsInOrder) {
      integerOutputRegisters.push_back(output.UnitName);
    }
    bool matchesGlobal = false;
    unsigned matchedSpecWidth = 0;
    for (const NativeRegisterSlotSpec &spec : prototype.ReturnSlots) {
      std::string mapped =
          mapLegacyX86ReturnRegisterForAbi(spec.Register, integerOutputRegisters);
      const RegisterUnit *unit = resolveRegisterUnitByName(units, mapped);
      if (unit == nullptr && mapped != spec.Register) {
        unit = resolveRegisterUnitByName(units, spec.Register);
      }
      if (unit == nullptr || unit->Global != global) {
        continue;
      }
      matchesGlobal = true;
      matchedSpecWidth = spec.Width;
      break;
    }
    if (!matchesGlobal) {
      return false;
    }
    // 显式 ReturnSlots 是返回值槽的权威声明，优先于 TypedReturn：槽宽只
    // 有 32/64 才按对应标量浮点落点；槽宽为 0 时才回退参考 TypedReturn。
    if (matchedSpecWidth == 32 || matchedSpecWidth == 64) {
      outWidth = matchedSpecWidth;
      return true;
    }
    if (matchedSpecWidth != 0) {
      return false;
    }
    if (prototype.TypedReturn.has_value() &&
        *prototype.TypedReturn !=
            NativeExternalPrototype::ValueType::LongDouble) {
      unsigned width = scalarWidthForType(*prototype.TypedReturn);
      if (width == 0) {
        return false;
      }
      outWidth = width;
      return true;
    }
    return false;
  }
  if (prototype.TypedReturn.has_value() &&
      *prototype.TypedReturn == NativeExternalPrototype::ValueType::LongDouble) {
    // long double 走 x87 ST0 / 独立 128 位通道，不算 ZMM0/v0 标量浮点。
    return false;
  }
  if (prototype.MaxReturnRegisters == 0 || prototype.MaxReturnRegisters > 1 ||
      !prototype.TypedReturn.has_value()) {
    return false;
  }
  unsigned width = scalarWidthForType(*prototype.TypedReturn);
  if (width == 0) {
    return false;
  }
  outWidth = width;
  return true;
}

bool scalarFloatValueHasConsumingUse(
    llvm::Value *value,
    llvm::SmallPtrSetImpl<const llvm::Value *> &visited) {
  if (value == nullptr || !visited.insert(value).second) {
    return false;
  }
  for (llvm::Use &use : value->uses()) {
    llvm::User *user = use.getUser();
    if (llvm::isa<llvm::PHINode>(user) ||
        llvm::isa<llvm::SelectInst>(user) ||
        llvm::isa<llvm::BitCastInst>(user) ||
        llvm::isa<llvm::FreezeInst>(user)) {
      if (scalarFloatValueHasConsumingUse(llvm::cast<llvm::Value>(user),
                                          visited)) {
        return true;
      }
      continue;
    }
    if (auto *store = llvm::dyn_cast<llvm::StoreInst>(user)) {
      if (store->getValueOperand() == value &&
          !isLocalNativeFrameStorePointer(store->getPointerOperand())) {
        return true;
      }
      continue;
    }
    if (auto *call = llvm::dyn_cast<llvm::CallBase>(user)) {
      if (std::optional<NativeRegisterBoundaryInfo> boundary =
              parseNativeRegisterBoundary(*call)) {
        if (boundary->Kind == NativeRegisterBoundaryKind::CallIn &&
            boundary->Value == value) {
          return true;
        }
        continue;
      }
      if (llvm::Function *callee = call->getCalledFunction()) {
        if (callee->isIntrinsic()) {
          llvm::StringRef name = callee->getName();
          if (name.starts_with("llvm.dbg.") ||
              name.starts_with("llvm.lifetime.")) {
            continue;
          }
        }
      }
      for (unsigned index = 0; index < call->arg_size(); ++index) {
        if (call->getArgOperand(index) == value) {
          return true;
        }
      }
      continue;
    }
    if (auto *inst = llvm::dyn_cast<llvm::Instruction>(user)) {
      switch (inst->getOpcode()) {
      case llvm::Instruction::FAdd:
      case llvm::Instruction::FSub:
      case llvm::Instruction::FMul:
      case llvm::Instruction::FDiv:
      case llvm::Instruction::FRem: {
        llvm::Type *type = inst->getType();
        if (type->isFloatTy() || type->isDoubleTy()) {
          return true;
        }
        break;
      }
      case llvm::Instruction::FPToSI:
      case llvm::Instruction::FPToUI:
      case llvm::Instruction::FPExt:
      case llvm::Instruction::FPTrunc:
        return true;
      default:
        break;
      }
    }
  }
  return false;
}

} // namespace

bool DemandAnalyzer::scalarFloatLeafIsConsumed(llvm::Value *leaf) {
  if (leaf == nullptr) {
    return false;
  }
  llvm::SmallVector<llvm::Value *, 4> roots;
  roots.push_back(leaf);
  // 同一调用点的 call_out 在局部 SSA 中可能重复发出多个等价 SSA 值（例如
  // FUN_1c876 中一份进 exit、另一份 store 到 RAM）。它们是同一物理调用返回
  // 值的不同表示，消费判定必须合并所有同调用点/同寄存器/同偏移的 call_out。
  if (auto *call = llvm::dyn_cast<llvm::CallInst>(leaf)) {
    if (std::optional<NativeRegisterBoundaryInfo> boundary =
            parseNativeRegisterBoundary(*call)) {
      if (boundary->Kind == NativeRegisterBoundaryKind::CallOut) {
        if (llvm::CallBase *owner = ownerOf(*call, *boundary)) {
          RegisterRangeKey key{boundary->Global, boundary->BitOffset,
                               boundary->BitWidth};
          auto ownerIt = CallOutsByKey.find(owner);
          if (ownerIt != CallOutsByKey.end()) {
            auto keyIt = ownerIt->second.find(key);
            if (keyIt != ownerIt->second.end()) {
              for (llvm::CallInst *other : keyIt->second) {
                if (other != nullptr && other != call) {
                  roots.push_back(other);
                }
              }
            }
          }
        }
      }
    }
  }
  llvm::SmallPtrSet<const llvm::Value *, 16> visited;
  for (llvm::Value *root : roots) {
    if (scalarFloatValueHasConsumingUse(root, visited)) {
      return true;
    }
  }
  return false;
}

bool DemandAnalyzer::valueHighBitsProvablyZero(
    llvm::Value *value, unsigned startBit, unsigned endBit,
    std::set<const llvm::Value *> &visited, unsigned depth) const {
  if (value == nullptr || depth > 16 || startBit >= endBit) {
    return false;
  }
  if (!visited.insert(value).second) {
    return false;
  }
  struct EraseOnReturn {
    std::set<const llvm::Value *> &Visited;
    const llvm::Value *Key;
    ~EraseOnReturn() { Visited.erase(Key); }
  } eraseOnReturn{visited, value};
  auto integerSliceZero = [&](const llvm::APInt &bits,
                              unsigned width) {
    if (width <= startBit) {
      return true;
    }
    unsigned sliceEnd = std::min(endBit, width);
    if (sliceEnd <= startBit) {
      return true;
    }
    return (bits & rangeMask(width, startBit, sliceEnd - startBit)).isZero();
  };
  if (auto *constant = llvm::dyn_cast<llvm::ConstantInt>(value)) {
    return integerSliceZero(constant->getValue(),
                            constant->getValue().getBitWidth());
  }
  if (auto *constant = llvm::dyn_cast<llvm::ConstantFP>(value)) {
    llvm::APInt bits = constant->getValueAPF().bitcastToAPInt();
    return integerSliceZero(bits, bits.getBitWidth());
  }
  if (auto *bitcast = llvm::dyn_cast<llvm::BitCastInst>(value)) {
    return valueHighBitsProvablyZero(bitcast->getOperand(0), startBit, endBit,
                                     visited, depth + 1);
  }
  if (llvm::isa<llvm::FreezeInst>(value)) {
    // freeze(undef/poison) 可被细化为任意值，高位不能证明为零。
    return false;
  }
  if (auto *zext = llvm::dyn_cast<llvm::ZExtInst>(value)) {
    unsigned sourceWidth = zext->getSrcTy()->getIntegerBitWidth();
    if (sourceWidth <= startBit) {
      return true;
    }
    return valueHighBitsProvablyZero(zext->getOperand(0), startBit,
                                     std::min(endBit, sourceWidth), visited,
                                     depth + 1);
  }
  if (auto *trunc = llvm::dyn_cast<llvm::TruncInst>(value)) {
    return valueHighBitsProvablyZero(trunc->getOperand(0), startBit, endBit,
                                     visited, depth + 1);
  }
  if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
    if (phi->getNumIncomingValues() == 0) {
      return false;
    }
    for (llvm::Value *incoming : phi->incoming_values()) {
      if (!valueHighBitsProvablyZero(incoming, startBit, endBit, visited,
                                     depth + 1)) {
        return false;
      }
    }
    return true;
  }
  if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
    return valueHighBitsProvablyZero(select->getTrueValue(), startBit, endBit,
                                     visited, depth + 1) &&
           valueHighBitsProvablyZero(select->getFalseValue(), startBit, endBit,
                                     visited, depth + 1);
  }
  if (auto *binary = llvm::dyn_cast<llvm::BinaryOperator>(value)) {
    switch (binary->getOpcode()) {
    case llvm::Instruction::And:
      for (llvm::Value *operand :
           {binary->getOperand(0), binary->getOperand(1)}) {
        if (auto *constant = llvm::dyn_cast<llvm::ConstantInt>(operand)) {
          llvm::APInt bits = constant->getValue();
          unsigned width = bits.getBitWidth();
          if (width <= startBit) {
            return true;
          }
          unsigned sliceEnd = std::min(endBit, width);
          if (sliceEnd <= startBit ||
              (bits & rangeMask(width, startBit, sliceEnd - startBit))
                  .isZero()) {
            return true;
          }
        }
      }
      return valueHighBitsProvablyZero(binary->getOperand(0), startBit, endBit,
                                       visited, depth + 1) &&
             valueHighBitsProvablyZero(binary->getOperand(1), startBit, endBit,
                                       visited, depth + 1);
    case llvm::Instruction::Or:
    case llvm::Instruction::Xor:
      return valueHighBitsProvablyZero(binary->getOperand(0), startBit, endBit,
                                       visited, depth + 1) &&
             valueHighBitsProvablyZero(binary->getOperand(1), startBit, endBit,
                                       visited, depth + 1);
    default:
      return false;
    }
  }
  return false;
}

void DemandAnalyzer::initializePrimaryFloatAbiReturnLive(
    llvm::Function &function) {
  if (Abi.FloatOutputsInOrder.empty()) {
    return;
  }
  const AbiFacts::RegisterSlot &slot = Abi.FloatOutputsInOrder.front();
  if (isX87StackRegisterName(slot.UnitName)) {
    return;
  }
  const RegisterUnit *unit = resolveRegisterUnitByName(Units, slot.UnitName);
  if (unit == nullptr || unit->Global == nullptr) {
    return;
  }
  llvm::GlobalVariable *global = unit->Global;
  auto widthIt = Widths.find(global);
  if (widthIt == Widths.end() || widthIt->second < 32) {
    return;
  }
  unsigned width = widthIt->second;
  const SummaryRegisterFact *fact = factFor(&function, global);
  if (fact == nullptr || fact->ExitOnlyNonFloatClobberOrEntry) {
    return;
  }
  llvm::APInt low32 = rangeMask(width, 0, 32);
  llvm::APInt mayDefined = normalize(fact->MayBeDefinedMask, width);
  llvm::APInt mayEntry = normalize(fact->MayBeEntryMask, width);
  if ((mayDefined & low32) != low32 || !(mayEntry & low32).isZero()) {
    return;
  }
  auto exitsIt = ExitNodes.find(&function);
  if (exitsIt == ExitNodes.end()) {
    return;
  }
  struct ExitRecord {
    llvm::CallInst *Node = nullptr;
    NativeRegisterBoundaryInfo Info;
  };
  llvm::SmallVector<ExitRecord, 8> bitZeroExits;
  llvm::SmallVector<ExitRecord, 8> high32Exits;
  for (llvm::CallInst *node : exitsIt->second) {
    std::optional<NativeRegisterBoundaryInfo> info =
        parseNativeRegisterBoundary(*node);
    if (!info || info->Kind != NativeRegisterBoundaryKind::Exit ||
        info->Global != global) {
      continue;
    }
    if (info->BitOffset == 0) {
      // 严格标量宽度：128 位 xorps/movups/movdqu 向量写不是标量浮点返回。
      if (info->BitWidth != 32 && info->BitWidth != 64) {
        return;
      }
      bitZeroExits.push_back(ExitRecord{node, *info});
      continue;
    }
    // 收集覆盖 [32,64) 的非 0 偏移分段出口；高 32 位若承载有效非零数据
    // （例如被切分的 double），不能按 32 位 float 落点。
    if (info->BitOffset < 64 &&
        info->BitOffset + info->BitWidth > 32) {
      high32Exits.push_back(ExitRecord{node, *info});
    }
  }
  if (bitZeroExits.empty()) {
    return;
  }
  ScalarFloatReturnTraceResult trace;
  std::set<const llvm::Function *> visitedFunctions;
  visitedFunctions.insert(&function);
  for (const ExitRecord &exit : bitZeroExits) {
    std::set<const llvm::Value *> visitedValues;
    if (!traceScalarFloatReturnValue(exit.Info.Value, function, global, 0,
                                     visitedValues, visitedFunctions, trace)) {
      return;
    }
  }
  if (!trace.SawPositive || !trace.SawUnconsumedPositive) {
    return;
  }
  bool allBitZeroExits32 = true;
  for (const ExitRecord &exit : bitZeroExits) {
    if (exit.Info.BitWidth != 32) {
      allBitZeroExits32 = false;
      break;
    }
  }
  bool hasNonZeroHigh32Exit = false;
  for (const ExitRecord &exit : high32Exits) {
    std::set<const llvm::Value *> visited;
    bool segmentZero = valueHighBitsProvablyZero(
        exit.Info.Value, 0, exit.Info.BitWidth, visited, 0);
    if (segmentZero ||
        isEntryPassthroughForSegment(exit.Info.Value, function, global,
                                     exit.Info.BitOffset)) {
      continue;
    }
    hasNonZeroHigh32Exit = true;
    break;
  }
  // 32 位 bit-0 出口却存在有效非零 [32:64) 分段：这是被切分的 64 位值，
  // 既不能截断成 float，也不能在未追高 32 位来源时整体落 64 位，保守放弃。
  if (allBitZeroExits32 && hasNonZeroHigh32Exit) {
    return;
  }
  llvm::APInt high32Mask =
      width >= 64 ? rangeMask(width, 32, 32) : llvm::APInt(width, 0);
  bool entryHighFullyUnwritten =
      width >= 64 && (mayEntry & high32Mask) == high32Mask;
  bool high32ClearForAll64 = true;
  for (const ExitRecord &exit : bitZeroExits) {
    if (exit.Info.BitWidth != 64) {
      continue;
    }
    std::set<const llvm::Value *> visited;
    bool zeroHigh = valueHighBitsProvablyZero(exit.Info.Value, 32, 64,
                                              visited, 0);
    if (!zeroHigh &&
        !(entryHighFullyUnwritten && !hasNonZeroHigh32Exit)) {
      high32ClearForAll64 = false;
      break;
    }
  }
  bool land32 = trace.AllPositive32 && !trace.HasPositive64 &&
                high32ClearForAll64 && !hasNonZeroHigh32Exit;
  if (land32) {
    addLiveOut(&function, global, rangeMask(width, 0, 32),
               /*incomingHard=*/true);
    return;
  }
  if (width < 64) {
    return;
  }
  llvm::APInt low64 = rangeMask(width, 0, 64);
  if ((mayDefined & low64) != low64 || !(mayEntry & low64).isZero()) {
    return;
  }
  addLiveOut(&function, global, low64, /*incomingHard=*/true);
}

bool DemandAnalyzer::traceScalarFloatReturnValue(
    llvm::Value *value, llvm::Function &owner, llvm::GlobalVariable *global,
    unsigned depth, std::set<const llvm::Value *> &visitedValues,
    std::set<const llvm::Function *> &visitedFunctions,
    ScalarFloatReturnTraceResult &result) {
  if (value == nullptr || depth > 16) {
    return false;
  }
  if (!visitedValues.insert(value).second) {
    // 环路回边 / 重复入臂：跳过不报错；纯环仍因没有正向叶而被拒绝。
    return true;
  }
  auto recordPositive = [&](bool consumed, unsigned width) {
    result.SawPositive = true;
    if (width != 32) {
      result.AllPositive32 = false;
      if (width == 64) {
        result.HasPositive64 = true;
      }
    }
    if (!consumed) {
      result.SawUnconsumedPositive = true;
    }
  };
  if (llvm::isa<llvm::ConstantInt>(value) ||
      llvm::isa<llvm::ConstantFP>(value)) {
    return true;
  }
  if (llvm::isa<llvm::Constant>(value)) {
    return false;
  }
  if (auto *load = llvm::dyn_cast<llvm::LoadInst>(value)) {
    llvm::Type *type = load->getType();
    if (type->isVectorTy()) {
      return false;
    }
    if (type->isSized() && type->getPrimitiveSizeInBits() > 64) {
      return false;
    }
    return true;
  }
  if (auto *phi = llvm::dyn_cast<llvm::PHINode>(value)) {
    if (phi->getNumIncomingValues() == 0) {
      return false;
    }
    for (llvm::Value *incoming : phi->incoming_values()) {
      if (!traceScalarFloatReturnValue(incoming, owner, global, depth + 1,
                                       visitedValues, visitedFunctions,
                                       result)) {
        return false;
      }
    }
    return true;
  }
  if (auto *select = llvm::dyn_cast<llvm::SelectInst>(value)) {
    return traceScalarFloatReturnValue(select->getTrueValue(), owner, global,
                                       depth + 1, visitedValues,
                                       visitedFunctions, result) &&
           traceScalarFloatReturnValue(select->getFalseValue(), owner, global,
                                       depth + 1, visitedValues,
                                       visitedFunctions, result);
  }
  if (auto *freeze = llvm::dyn_cast<llvm::FreezeInst>(value)) {
    return traceScalarFloatReturnValue(freeze->getOperand(0), owner, global,
                                       depth + 1, visitedValues,
                                       visitedFunctions, result);
  }
  if (auto *bitcast = llvm::dyn_cast<llvm::BitCastInst>(value)) {
    return traceScalarFloatReturnValue(bitcast->getOperand(0), owner, global,
                                       depth + 1, visitedValues,
                                       visitedFunctions, result);
  }
  if (auto *zext = llvm::dyn_cast<llvm::ZExtInst>(value)) {
    return traceScalarFloatReturnValue(zext->getOperand(0), owner, global,
                                       depth + 1, visitedValues,
                                       visitedFunctions, result);
  }
  if (auto *trunc = llvm::dyn_cast<llvm::TruncInst>(value)) {
    return traceScalarFloatReturnValue(trunc->getOperand(0), owner, global,
                                       depth + 1, visitedValues,
                                       visitedFunctions, result);
  }
  if (auto *inst = llvm::dyn_cast<llvm::Instruction>(value)) {
    switch (inst->getOpcode()) {
    case llvm::Instruction::FAdd:
    case llvm::Instruction::FSub:
    case llvm::Instruction::FMul:
    case llvm::Instruction::FDiv:
    case llvm::Instruction::FRem:
    case llvm::Instruction::FNeg: {
      llvm::Type *type = inst->getType();
      if (type->isFloatTy() || type->isDoubleTy()) {
        recordPositive(scalarFloatLeafIsConsumed(value),
                       type->isFloatTy() ? 32 : 64);
        return true;
      }
      return false;
    }
    case llvm::Instruction::UIToFP:
    case llvm::Instruction::SIToFP:
    case llvm::Instruction::FPExt:
    case llvm::Instruction::FPTrunc: {
      llvm::Type *type = inst->getType();
      if (type->isFloatTy() || type->isDoubleTy()) {
        recordPositive(scalarFloatLeafIsConsumed(value),
                       type->isFloatTy() ? 32 : 64);
        return true;
      }
      return false;
    }
    default:
      break;
    }
  }
  if (auto *call = llvm::dyn_cast<llvm::CallInst>(value)) {
    if (std::optional<NativeRegisterBoundaryInfo> boundary =
            parseNativeRegisterBoundary(*call)) {
      switch (boundary->Kind) {
      case NativeRegisterBoundaryKind::Entry:
      case NativeRegisterBoundaryKind::CallIn:
      case NativeRegisterBoundaryKind::Exit:
        return false;
      case NativeRegisterBoundaryKind::CallOut: {
        if (boundary->Global != global) {
          return false;
        }
        if (boundary->BitOffset != 0 ||
            (boundary->BitWidth != 32 && boundary->BitWidth != 64)) {
          return false;
        }
        llvm::CallBase *ownerCall = ownerOf(*call, *boundary);
        if (ownerCall == nullptr || ownerCall->getFunction() != &owner) {
          return false;
        }
        llvm::Function *callee = ownerCall->getCalledFunction();
        if (callee == nullptr) {
          // 间接调用不能确证返回当前浮点通道。
          return false;
        }
        if (callee->isDeclaration()) {
          if (Prototypes == nullptr) {
            return false;
          }
          const NativeExternalPrototype *prototype =
              lookupNativeExternalPrototype(*Prototypes, callee->getName());
          if (prototype == nullptr) {
            return false;
          }
          unsigned leafWidth = 0;
          if (!externalPrototypeReturnsScalarFloatInGlobal(
                  *prototype, global, Abi, Units, leafWidth)) {
            return false;
          }
          recordPositive(scalarFloatLeafIsConsumed(value), leafWidth);
          return true;
        }
        const SummaryRegisterFact *calleeFact = factFor(callee, global);
        if (calleeFact == nullptr) {
          return false;
        }
        unsigned width = Widths.at(global);
        if (normalize(calleeFact->MayBeDefinedMask, width).isZero()) {
          // callee 不改写该寄存器：call_out 是调用前值的透传。
          return traceScalarFloatReturnValue(
              boundary->Value, owner, global, depth + 1, visitedValues,
              visitedFunctions, result);
        }
        if (calleeFact->ExitOnlyNonFloatClobberOrEntry) {
          return false;
        }
        if (visitedFunctions.count(callee) != 0) {
          // 递归环内无法确证标量浮点返回，保守拒绝。
          return false;
        }
        ScalarFloatReturnTraceResult calleeResult;
        if (!functionExitsSatisfyScalarFloatReturn(
                *callee, global, depth + 1, visitedFunctions, calleeResult)) {
          return false;
        }
        bool consumed = scalarFloatLeafIsConsumed(value);
        result.SawPositive = true;
        if (!calleeResult.AllPositive32) {
          result.AllPositive32 = false;
        }
        if (calleeResult.HasPositive64) {
          result.HasPositive64 = true;
        }
        if (!consumed) {
          result.SawUnconsumedPositive = true;
        }
        return true;
      }
      }
      return false;
    }
    if (llvm::Function *callee = call->getCalledFunction()) {
      if (callee->isIntrinsic()) {
        llvm::Type *type = call->getType();
        if ((type->isFloatTy() || type->isDoubleTy()) &&
            isScalarFloatMathIntrinsic(callee->getIntrinsicID())) {
          recordPositive(scalarFloatLeafIsConsumed(value),
                         type->isFloatTy() ? 32 : 64);
          return true;
        }
        return false;
      }
    }
    return false;
  }
  return false;
}

bool DemandAnalyzer::functionExitsSatisfyScalarFloatReturn(
    llvm::Function &function, llvm::GlobalVariable *global, unsigned depth,
    std::set<const llvm::Function *> &visitedFunctions,
    ScalarFloatReturnTraceResult &result) {
  if (depth > 16 || global == nullptr) {
    return false;
  }
  if (!visitedFunctions.insert(&function).second) {
    return false;
  }
  struct EraseOnReturn {
    std::set<const llvm::Function *> &Visited;
    const llvm::Function *Key;
    ~EraseOnReturn() { Visited.erase(Key); }
  } eraseOnReturn{visitedFunctions, &function};
  const SummaryRegisterFact *fact = factFor(&function, global);
  if (fact == nullptr || fact->ExitOnlyNonFloatClobberOrEntry) {
    return false;
  }
  auto widthIt = Widths.find(global);
  if (widthIt == Widths.end() || widthIt->second < 32) {
    return false;
  }
  unsigned width = widthIt->second;
  llvm::APInt low32 = rangeMask(width, 0, 32);
  llvm::APInt mayDefined = normalize(fact->MayBeDefinedMask, width);
  llvm::APInt mayEntry = normalize(fact->MayBeEntryMask, width);
  if ((mayDefined & low32) != low32 || !(mayEntry & low32).isZero()) {
    return false;
  }
  auto exitsIt = ExitNodes.find(&function);
  if (exitsIt == ExitNodes.end()) {
    return false;
  }
  struct ExitRecord {
    llvm::CallInst *Node = nullptr;
    NativeRegisterBoundaryInfo Info;
  };
  llvm::SmallVector<ExitRecord, 8> bitZeroExits;
  llvm::SmallVector<ExitRecord, 8> high32Exits;
  for (llvm::CallInst *node : exitsIt->second) {
    std::optional<NativeRegisterBoundaryInfo> boundary =
        parseNativeRegisterBoundary(*node);
    if (!boundary || boundary->Kind != NativeRegisterBoundaryKind::Exit ||
        boundary->Global != global) {
      continue;
    }
    if (boundary->BitOffset == 0) {
      if (boundary->BitWidth != 32 && boundary->BitWidth != 64) {
        return false;
      }
      bitZeroExits.push_back(ExitRecord{node, *boundary});
      continue;
    }
    if (boundary->BitOffset < 64 &&
        boundary->BitOffset + boundary->BitWidth > 32) {
      high32Exits.push_back(ExitRecord{node, *boundary});
    }
  }
  if (bitZeroExits.empty()) {
    return false;
  }
  for (const ExitRecord &exit : bitZeroExits) {
    std::set<const llvm::Value *> visitedValues;
    if (!traceScalarFloatReturnValue(exit.Info.Value, function, global,
                                     depth + 1, visitedValues,
                                     visitedFunctions, result)) {
      return false;
    }
  }
  if (!result.SawPositive || !result.SawUnconsumedPositive) {
    return false;
  }
  bool allBitZeroExits32 = true;
  for (const ExitRecord &exit : bitZeroExits) {
    if (exit.Info.BitWidth != 32) {
      allBitZeroExits32 = false;
      break;
    }
  }
  bool hasNonZeroHigh32Exit = false;
  for (const ExitRecord &exit : high32Exits) {
    std::set<const llvm::Value *> visited;
    bool segmentZero = valueHighBitsProvablyZero(
        exit.Info.Value, 0, exit.Info.BitWidth, visited, 0);
    if (segmentZero ||
        isEntryPassthroughForSegment(exit.Info.Value, function, global,
                                     exit.Info.BitOffset)) {
      continue;
    }
    hasNonZeroHigh32Exit = true;
    break;
  }
  if (allBitZeroExits32 && hasNonZeroHigh32Exit) {
    return false;
  }
  llvm::APInt high32Mask =
      width >= 64 ? rangeMask(width, 32, 32) : llvm::APInt(width, 0);
  bool entryHighFullyUnwritten =
      width >= 64 && (mayEntry & high32Mask) == high32Mask;
  bool high32ClearForAll64 = true;
  for (const ExitRecord &exit : bitZeroExits) {
    if (exit.Info.BitWidth != 64) {
      continue;
    }
    std::set<const llvm::Value *> visited;
    bool zeroHigh = valueHighBitsProvablyZero(exit.Info.Value, 32, 64,
                                              visited, 0);
    if (!zeroHigh &&
        !(entryHighFullyUnwritten && !hasNonZeroHigh32Exit)) {
      high32ClearForAll64 = false;
      break;
    }
  }
  if (!high32ClearForAll64 || hasNonZeroHigh32Exit) {
    result.AllPositive32 = false;
  }
  return result.SawPositive && result.SawUnconsumedPositive;
}

} // namespace notdec::bin2llvm
