#include "RegisterEliminationInternal.h"

namespace notdec::bin2llvm {

namespace {

// Mirrors Analyzer::loadValueIsMovedAway: the loaded value flows through
// optional casts into a store (spill / argument home), so it is not waiting in
// the register for the call.
bool registerLoadValueIsMovedAway(const llvm::LoadInst &load) {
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

} // namespace

FunctionBuilder::FunctionBuilder( llvm::Function &function, const std::map<llvm::GlobalVariable *, RegisterUnit> &units, const std::map<llvm::Function *, FunctionSummaryFacts> &summaryFacts, const AbiFacts &abiFacts, const NativeRegisterEliminationOptions &options, NativeRegisterEliminationFunctionSummary &summary, SignatureRewriteState &signatureState, bool localBoundary) : Function(function), Units(units), SummaryFacts(summaryFacts), Abi(abiFacts), Options(options), Summary(summary), SignatureState(signatureState), LocalBoundary(localBoundary) {
  unsigned rank = 0;
  for (llvm::BasicBlock &block : Function) {
    BlockRanks.try_emplace(&block, rank++);
  }
  if (llvm::Module *module = Function.getParent()) {
    rank = 0;
    for (const RegisterUnit *unit : unitsInCreationOrder(*module, Units)) {
      UnitCreationRanks.try_emplace(unit->Global, rank++);
    }
  }
}

void FunctionBuilder::run() {
    Summary.FunctionName = Function.getName().str();
    if (LocalBoundary) {
      // 函数内局部 Range SSA：不消费函数签名，只把寄存器读写换成 SSA 值，
      // 调用点的寄存器后状态用 notdec.reg.call_out 占位。签名相关的收集
      // （实参槽、返回绑定、demanded-bits 下毒）都不做。
      UseStandardBitOps = true;
      collectAccesses();
      planRegisterRanges();
      computeFloatWrittenBlockEntries();
      computeExplicitWrittenBlockEntries();
      preScanConsumedBeforeCall();
      rewritePartialReads();
      foldDuplicatePartialReadXors();
      rewriteLoads();
      // 读是 demand-driven 的：块尾的调用（最后一次读之后）必须显式扫到，
      // 否则它的证据锚点/调用后状态链不会生成，寄存器实参的值会丢。
      sweepLocalCallBoundaries();
      finalizePendingPhis();
      pruneClobberDerivedCallEvidence();
      // 出口锚点必须在所有读解析完之后生成：它要把"最后一个写"的 SSA 值
      // 钉在 ret 上，之后原来的寄存器 store/partial_write 才可以全部删除。
      emitLocalExitAnchors();
      if (Options.EnableResidueRemoval) {
        removeDeadStoresByLiveness();
        removeDeadPartialReads();
        removeDeadFoldedZeroXors();
        removeDeadReplacedLoads();
        removeDeadEntryReads();
      }
      eraseDeadPhis();
      if (Options.AttachMetadata) {
        attachMetadata();
      }
      return;
    }
    collectAccesses();
    planRegisterRanges();
    rewritePartialReads();
    foldDuplicatePartialReadXors();
    rewriteLoads();
    addIndirectCallsiteShapes(SignatureState, Units, Abi);
    collectSignatureCallArgs(/*stackSlotsOnly=*/false);
    // 第一遍只读退出点前 ABI 输出槽位生成"调用后被读"证据
    // （RangeReturnHelpers），供 addLiveExternalReturns 给未知外部
    // 补返回槽（sqrtl 的 ST0 就靠它）；不记录返回绑定、不改 ret。
    // 但返回槽值本身仍是 partial-bits 的 observer，会记录到
    // ReturnObservationValues，不能被延迟绑定一起丢掉。
    // 真正的返回绑定在重写后的清理遍收集：第一遍时 callee 返回槽可能
    // 还没补全，且链上占位跨函数重写存活不了。
    collectFunctionReturnValues(/*recordBinding=*/false);
    rewritePartialWrites();
    finalizePendingPhis();
    // Stack addresses can depend on loop-carried RSP/RBP range phis.  Bind
    // stack arguments only after those phis have reached their final value.
    collectSignatureCallArgs(/*stackSlotsOnly=*/true);
    if (Options.EnableResidueRemoval) {
      removeDeadStoresByLiveness();
      // Keep replaced reads/xors/loads physically alive until every range
      // read and call binding is done.  They stay as Replacement keys while
      // the builder is active; deleting them earlier can leave stale keys if
      // LLVM later reuses the same address for a new helper.
      removeDeadPartialReads();
      removeDeadFoldedZeroXors();
      removeDeadReplacedLoads();
      removeDeadEntryReads();
    }
    eraseDeadPhis();
    if (Options.AttachMetadata) {
      attachMetadata();
    }
  }

void FunctionBuilder::preScanConsumedBeforeCall() {
  ConsumedBeforeCall.clear();
  if (!LocalBoundary || !SignatureState.DeferCallsiteEvidenceInference) {
    return;
  }
  // 0 = no decisive event in the current call window, 1 = written (store /
  // partial_write), 2 = loaded and moved away.
  for (llvm::BasicBlock &block : Function) {
    llvm::DenseMap<llvm::GlobalVariable *, unsigned> state;
    for (llvm::Instruction &inst : block) {
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        RegisterAccess access = registerStore(*store, Units);
        if (access.Unit != nullptr && access.Unit->Global != nullptr) {
          state[access.Unit->Global] = 1;
        }
        continue;
      }
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        llvm::GlobalVariable *global = llvm::dyn_cast<llvm::GlobalVariable>(
            load->getPointerOperand()->stripPointerCasts());
        if (global == nullptr || Units.count(global) == 0) {
          continue;
        }
        if (registerLoadValueIsMovedAway(*load)) {
          state[global] = 2;
        }
        continue;
      }
      auto *call = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (call == nullptr) {
        continue;
      }
      if (std::optional<NativeRegisterPartialWriteInfo> partial =
              parseNativeRegisterPartialWrite(*call)) {
        if (partial->Global != nullptr) {
          state[partial->Global] = 1;
        }
        continue;
      }
      if (!isAnalyzableCall(*call)) {
        continue;
      }
      llvm::Function *callee = call->getCalledFunction();
      const bool isCandidate =
          callee == nullptr || callee->isDeclaration() ||
          isNativeVarArgFunction(*callee);
      if (isCandidate) {
        std::set<llvm::GlobalVariable *> consumed;
        for (const auto &[global, event] : state) {
          if (event == 2) {
            consumed.insert(global);
          }
        }
        if (!consumed.empty()) {
          ConsumedBeforeCall.emplace(call, std::move(consumed));
        }
      }
      // A new call starts a fresh same-block window.
      state.clear();
    }
  }
}

void FunctionBuilder::removeDeadStoresAfterSignatureRewrite(bool collectReturns ) {
    Summary.FunctionName = Function.getName().str();
    PostSignatureCleanup = true;
    collectAccesses();
    planRegisterRanges();
    rewritePartialReads();
    foldDuplicatePartialReadXors();
    rewriteLoads();
    if (collectReturns) {
      collectFunctionReturnValues();
    }
    rewritePartialWrites();
    // This cleanup run still creates new range helper calls while rewriting
    // loads/writes, so physical deletion stays after liveness cleanup.
    removeDeadStoresByLiveness();
    removeDeadPartialReads();
    removeDeadFoldedZeroXors();
    removeDeadReplacedLoads();
    removeDeadEntryReads();
  }

unsigned FunctionBuilder::valueBitWidth(llvm::Value *value) {
    if (value == nullptr) {
      return 0;
    }
    llvm::Type *type = value->getType();
    if (type == nullptr || !type->isSized()) {
      return 0;
    }
    if (auto *integerType = llvm::dyn_cast<llvm::IntegerType>(type)) {
      return integerType->getBitWidth();
    }
    return type->getScalarSizeInBits();
  }

llvm::APInt FunctionBuilder::fullMaskFor(llvm::Value *value) {
    unsigned bitWidth = valueBitWidth(value);
    if (bitWidth == 0) {
      return llvm::APInt();
    }
    return llvm::APInt::getAllOnes(bitWidth);
  }

bool FunctionBuilder::callPreservesRegisterByAbi(const RegisterUnit &unit) const {
    return isSegmentBaseUnit(unit.Name) || Abi.Unaffected.count(unit.Name) != 0;
  }

llvm::APInt FunctionBuilder::maskForLowBits(unsigned bitWidth, unsigned lowBits) {
    if (bitWidth == 0 || lowBits == 0) {
      return llvm::APInt(bitWidth, 0);
    }
    unsigned count = std::min(bitWidth, lowBits);
    return llvm::APInt::getLowBitsSet(bitWidth, count);
  }

llvm::APInt FunctionBuilder::shiftedMask(const llvm::APInt &mask, unsigned shift,
                                 unsigned width) {
    if (width == 0) {
      return llvm::APInt();
    }
    llvm::APInt wide = DemandedBitsState::trimmedMask(mask, width);
    if (wide.isZero()) {
      return wide;
    }
    if (shift >= width) {
      return llvm::APInt(width, 0);
    }
    wide <<= shift;
    return DemandedBitsState::trimmedMask(wide, width);
  }

llvm::APInt FunctionBuilder::lshrSourceBits(const llvm::APInt &resultBits,
                                      unsigned shift, unsigned sourceWidth) {
    if (sourceWidth == 0 || shift >= sourceWidth) {
      return llvm::APInt(sourceWidth, 0);
    }
    return shiftedMask(resultBits, shift, sourceWidth);
  }

llvm::APInt FunctionBuilder::shlSourceBits(const llvm::APInt &resultBits,
                                     unsigned shift, unsigned sourceWidth) {
    if (sourceWidth == 0 || shift >= sourceWidth) {
      return llvm::APInt(sourceWidth, 0);
    }
    return DemandedBitsState::trimmedMask(resultBits.lshr(shift),
                                           sourceWidth);
  }

llvm::APInt FunctionBuilder::partialWriteMask(unsigned fullWidth, unsigned writeWidth,
                                      uint64_t bitOffset) {
    if (fullWidth == 0 || writeWidth == 0 || bitOffset >= fullWidth ||
        bitOffset + writeWidth > fullWidth) {
      return llvm::APInt(fullWidth, 0);
    }
    return llvm::APInt::getLowBitsSet(fullWidth, writeWidth).shl(bitOffset);
  }

bool FunctionBuilder::isDisjointOr(const llvm::Instruction &inst) {
    auto *possiblyDisjoint = llvm::dyn_cast<llvm::PossiblyDisjointInst>(&inst);
    return possiblyDisjoint != nullptr && possiblyDisjoint->isDisjoint();
  }

llvm::APInt
  FunctionBuilder::demandedBits(llvm::Value *value,
               const std::map<llvm::Value *, llvm::APInt> &demandedBitMap) const {
    unsigned width = valueBitWidth(value);
    if (width == 0) {
      return llvm::APInt();
    }
    auto it = demandedBitMap.find(value);
    if (it == demandedBitMap.end()) {
      return llvm::APInt(width, 0);
    }
    return DemandedBitsState::trimmedMask(it->second, width);
  }

llvm::Value *FunctionBuilder::zeroDemandedStorePoison(llvm::Type *type) const {
    if (type == nullptr || !type->isIntegerTy()) {
      return nullptr;
    }
    return llvm::PoisonValue::get(type);
  }

llvm::Value *
  FunctionBuilder::replacePartialRegisterValue(const RegisterUnit &unit, llvm::Value *oldValue,
                              llvm::Value *partialValue, unsigned writeWidth,
                              uint64_t bitOffset, llvm::Instruction *before) {
    if (oldValue == nullptr || partialValue == nullptr || before == nullptr) {
      return nullptr;
    }
    auto *baseType =
        llvm::dyn_cast<llvm::IntegerType>(unit.Global->getValueType());
    if (baseType == nullptr || oldValue->getType() != baseType) {
      return nullptr;
    }
    unsigned fullWidth = baseType->getBitWidth();
    llvm::APInt writeMask = partialWriteMask(fullWidth, writeWidth, bitOffset);
    if (writeMask.isZero()) {
      return nullptr;
    }

    (void)writeMask;
    return insertBitsIntoInteger(oldValue, partialValue, writeWidth, bitOffset,
                                 before, unit.Name + ".partial_write");
  }

llvm::Value *FunctionBuilder::insertBitsIntoInteger(llvm::Value *base, llvm::Value *value,
                                     unsigned writeWidth, uint64_t bitOffset,
                                     llvm::Instruction *before,
                                     llvm::Twine name) {
    if (base == nullptr || value == nullptr || before == nullptr ||
        writeWidth == 0) {
      return nullptr;
    }
    auto *baseType = llvm::dyn_cast<llvm::IntegerType>(base->getType());
    if (baseType == nullptr || value->getType() == nullptr ||
        !value->getType()->isIntegerTy() ||
        value->getType()->getIntegerBitWidth() != writeWidth ||
        bitOffset + writeWidth > baseType->getBitWidth()) {
      return nullptr;
    }
    if (bitOffset == 0 && writeWidth == baseType->getBitWidth() &&
        value->getType() == baseType) {
      return value;
    }

    llvm::IRBuilder<> builder(before);
    if (UseStandardBitOps) {
      // 用标准位运算展开区间拼装，让 InstCombine/BDCE 能按位优化（而不是面对
      // 不透明的 notdec.reg.insert）。
      llvm::APInt writeMask = llvm::APInt::getLowBitsSet(
          baseType->getBitWidth(), writeWidth);
      llvm::Value *wide = value;
      if (writeWidth < baseType->getBitWidth()) {
        wide = builder.CreateZExt(value, baseType, name + ".wide");
      }
      llvm::Value *shifted = builder.CreateShl(
          wide, llvm::ConstantInt::get(baseType, bitOffset), name + ".shl");
      llvm::APInt keepMask =
          ~(writeMask.shl(bitOffset)).zextOrTrunc(baseType->getBitWidth());
      llvm::Value *kept =
          builder.CreateAnd(base, llvm::ConstantInt::get(baseType, keepMask),
                            name + ".keep");
      return builder.CreateOr(kept, shifted, name);
    }
    llvm::Function *callee = getOrInsertNativeRegisterValueInsert(
        *Function.getParent(), baseType, value->getType(),
        baseType->getBitWidth(), writeWidth);
    llvm::Value *offset = llvm::ConstantInt::get(
        llvm::Type::getInt64Ty(Function.getContext()), bitOffset);
    return builder.CreateCall(callee, {base, value, offset}, name);
  }

llvm::Value *FunctionBuilder::extractBitsFromIntegerValue(llvm::Value *value,
                                           unsigned readWidth,
                                           uint64_t bitOffset,
                                           llvm::Instruction *before,
                                           llvm::Twine name) {
    if (value == nullptr || before == nullptr) {
      return nullptr;
    }
    auto *sourceType = llvm::dyn_cast<llvm::IntegerType>(value->getType());
    if (sourceType == nullptr || readWidth == 0 ||
        bitOffset + readWidth > sourceType->getBitWidth()) {
      return nullptr;
    }
    auto *resultType = llvm::IntegerType::get(Function.getContext(), readWidth);
    if (bitOffset == 0 && resultType == sourceType) {
      return value;
    }

    llvm::IRBuilder<> builder(before);
    if (UseStandardBitOps) {
      llvm::Value *shifted = value;
      if (bitOffset != 0) {
        shifted = builder.CreateLShr(
            value, llvm::ConstantInt::get(sourceType, bitOffset),
            name + ".shr");
      }
      if (readWidth == sourceType->getBitWidth()) {
        return shifted;
      }
      return builder.CreateTrunc(shifted, resultType, name);
    }
    llvm::Function *callee = getOrInsertNativeRegisterValueExtract(
        *Function.getParent(), sourceType, resultType,
        sourceType->getBitWidth(), readWidth);
    llvm::Value *offset = llvm::ConstantInt::get(
        llvm::Type::getInt64Ty(Function.getContext()), bitOffset);
    return builder.CreateCall(callee, {value, offset}, name);
  }

llvm::Value *FunctionBuilder::extractPartialRegisterValue(const RegisterUnit &unit,
                                           llvm::Value *fullValue,
                                           unsigned readWidth,
                                           uint64_t bitOffset,
                                           llvm::Instruction *before) {
    if (fullValue == nullptr || before == nullptr) {
      return nullptr;
    }
    auto *baseType =
        llvm::dyn_cast<llvm::IntegerType>(unit.Global->getValueType());
    if (baseType == nullptr || fullValue->getType() != baseType ||
        readWidth == 0 || bitOffset + readWidth > baseType->getBitWidth()) {
      return nullptr;
    }
    return extractBitsFromIntegerValue(fullValue, readWidth, bitOffset, before,
                                       unit.Name + ".partial_read");
  }

llvm::Value *FunctionBuilder::extractBitsFromInteger(llvm::Value *value, unsigned readWidth,
                                      uint64_t bitOffset,
                                      llvm::Instruction *before,
                                      llvm::Twine name) {
    if (value == nullptr || before == nullptr) {
      return nullptr;
    }
    auto *sourceType = llvm::dyn_cast<llvm::IntegerType>(value->getType());
    if (sourceType == nullptr || readWidth == 0 ||
        bitOffset + readWidth > sourceType->getBitWidth()) {
      return nullptr;
    }
    return extractBitsFromIntegerValue(value, readWidth, bitOffset, before,
                                       name);
  }

void FunctionBuilder::eraseTriviallyDeadNonPhiTree(llvm::Instruction *root) {
    std::vector<llvm::Instruction *> worklist;
    worklist.push_back(root);
    while (!worklist.empty()) {
      llvm::Instruction *inst = worklist.back();
      worklist.pop_back();
      if (inst == nullptr || inst->getParent() == nullptr ||
          llvm::isa<llvm::PHINode>(inst) ||
          isRecordedFunctionReturnValue(inst) ||
          !llvm::isInstructionTriviallyDead(inst)) {
        continue;
      }

      std::vector<llvm::Instruction *> operands;
      for (llvm::Value *operand : inst->operand_values()) {
        if (auto *operandInst = llvm::dyn_cast<llvm::Instruction>(operand)) {
          operands.push_back(operandInst);
        }
      }
      inst->eraseFromParent();
      for (llvm::Instruction *operand : operands) {
        if (operand->use_empty() && !isRecordedFunctionReturnValue(operand)) {
          worklist.push_back(operand);
        }
      }
    }
  }

namespace {
// 值是否被某个 PHINode 当作入边使用。
bool isPhiIncomingValue(const llvm::Value *value) {
  for (const llvm::User *user : value->users()) {
    if (llvm::isa<llvm::PHINode>(user)) {
      return true;
    }
  }
  return false;
}
} // namespace

namespace {
// 值是否被 notdec.reg.extract/insert 这类位段胶水 helper 当作源使用。这类链上
// 的 poison 会被 InstCombine 折成 poison 常量，再顺着 extract 流到 select/phi/
// ret（hexx64 里 151 个函数、749 个 extract）。所以胶水源上的操作数保留原值。
bool isRangeHelperSource(const llvm::Value *value) {
  for (const llvm::User *user : value->users()) {
    auto *call = llvm::dyn_cast<llvm::CallBase>(user);
    if (call == nullptr) {
      continue;
    }
    if (parseNativeRegisterValueExtract(*call) ||
        parseNativeRegisterValueInsert(*call)) {
      return true;
    }
  }
  return false;
}
} // namespace

bool FunctionBuilder::rewriteZeroDemandedStoreOperands(
      llvm::Value *value, const std::map<llvm::Value *, llvm::APInt> &demandedBitMap,
      llvm::SmallPtrSetImpl<llvm::Value *> &visiting) {
    auto *inst = llvm::dyn_cast_or_null<llvm::Instruction>(value);
    if (inst == nullptr || !visiting.insert(inst).second) {
      return false;
    }
    // 这棵子树在本次 rewritePartialWrites 里已经处理完：demandedBitMap 不变、poison 替换
    // 幂等，重走一遍不会再有任何改动（见 ZeroDemandedWalkClean 的注释）。
    if (ZeroDemandedWalkClean.count(inst) != 0) {
      return false;
    }
    if (llvm::isa<llvm::CallBase>(inst) || inst->mayHaveSideEffects()) {
      ZeroDemandedWalkClean.insert(inst);
      return false;
    }

    bool changed = false;
    unsigned operandIndex = 0;
    for (llvm::Use &operandUse : inst->operands()) {
      unsigned currentOperandIndex = operandIndex++;
      llvm::Value *operand = operandUse.get();
      if (llvm::isa<llvm::Constant>(operand)) {
        continue;
      }

      llvm::APInt bits = demandedBits(operand, demandedBitMap);
      if (!bits.isZero()) {
        changed |=
            rewriteZeroDemandedStoreOperands(operand, demandedBitMap, visiting);
        continue;
      }

      // This only rewrites register-store dataflow.  Replacing a zero-demanded
      // integer operand with poison keeps a missed observer visible instead of
      // silently manufacturing a valid-looking zero; normal DCE can still
      // remove stale register loads when the bits result is correct.
      // select 的 condition 决定选哪个值，可能是地址/控制流的一部分；按零
      // bits 把它换成 poison 会让整条地址链变成 UB（hexx64 FUN_153800：
      // condition 的 icmp 被毒化，load 地址成 poison，整个函数体被 InstCombine
      // 折成 unreachable 删掉）。condition 子树保留原样，最坏退化成寄存器读。
      if (llvm::isa<llvm::SelectInst>(inst) && currentOperandIndex == 0) {
        continue;
      }
      // 值还要作为 phi 的入边使用时不能下毒：phi 会把 poison 带到 ret/br/
      // store（hexx64 里 94 个 phi、146 条入边）。保留原值，最坏退化成裸
      // 寄存器读。
      if (isPhiIncomingValue(operand)) {
        continue;
      }
      // 当前指令的值还要作为位段 helper 的源时也不能下毒：helper 链会把
      // poison 折成常量并流到观察点（见 isRangeHelperSource 注释）。
      if (isRangeHelperSource(inst)) {
        continue;
      }
      // 当前指令位于"喂给调用实参"的依赖闭包里时不能下毒：实参是最高优先级
      // 的接口值，链上任何一段变成 poison 都会让整个实参退化成 unknown
      // （hexx64 里 memmove/memset 的长度参数，见 collectCallArgDependencies）。
      if (CallArgDependencyValues.count(inst) != 0) {
        continue;
      }
      llvm::Value *poison =
          zeroDemandedStorePoison(operand->getType());
      if (poison == nullptr) {
        changed |=
            rewriteZeroDemandedStoreOperands(operand, demandedBitMap, visiting);
        continue;
      }

      attachZeroDemandedBitsMetadata(*inst, currentOperandIndex, *operand);
      operandUse.set(poison);
      if (auto *operandInst = llvm::dyn_cast<llvm::Instruction>(operand)) {
        eraseTriviallyDeadNonPhiTree(operandInst);
      }
      changed = true;
    }
    ZeroDemandedWalkClean.insert(inst);
    return changed;
  }

std::map<llvm::Value *, llvm::APInt> FunctionBuilder::computeDemandedBitMap() {
    std::map<llvm::Value *, llvm::APInt> demandedBitMap;
    std::map<llvm::Value *, llvm::APInt> knownMasks;
    std::vector<llvm::Value *> worklist;
    std::function<llvm::APInt(llvm::Value *)> knownValueMask =
        [&](llvm::Value *value) -> llvm::APInt {
      if (value == nullptr) {
        return llvm::APInt();
      }
      auto cached = knownMasks.find(value);
      if (cached != knownMasks.end()) {
        return cached->second;
      }
      unsigned width = valueBitWidth(value);
      if (width == 0) {
        return llvm::APInt();
      }
      llvm::APInt result(width, 0);
      if (auto *constant = llvm::dyn_cast<llvm::ConstantInt>(value)) {
        result = DemandedBitsState::trimmedMask(constant->getValue(), width);
        knownMasks.emplace(value, result);
        return result;
      }
      auto *inst = llvm::dyn_cast<llvm::Instruction>(value);
      if (inst == nullptr) {
        result = fullMaskFor(value);
        knownMasks.emplace(value, result);
        return result;
      }
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(inst)) {
        if (std::optional<NativeRegisterValueExtractInfo> extract =
                parseNativeRegisterValueExtract(*call)) {
          result = fullMaskFor(value);
          knownMasks.emplace(value, result);
          return result;
        }
        if (std::optional<NativeRegisterValueInsertInfo> insert =
                parseNativeRegisterValueInsert(*call)) {
          llvm::APInt baseMask = knownValueMask(insert->Base);
          llvm::APInt valueMask = knownValueMask(insert->Value);
          llvm::APInt writeMask = partialWriteMask(
              insert->FullWidth, insert->WriteWidth, insert->BitOffset);
          result = (baseMask & ~writeMask) |
                   shiftedMask(valueMask, insert->BitOffset, insert->FullWidth);
          knownMasks.emplace(value, result);
          return result;
        }
      }
      auto computeUnaryMask = [&](unsigned operandIndex) -> llvm::APInt {
        return knownValueMask(inst->getOperand(operandIndex));
      };
      switch (inst->getOpcode()) {
      case llvm::Instruction::And:
        if (auto *lhs =
                llvm::dyn_cast<llvm::ConstantInt>(inst->getOperand(0))) {
          result = DemandedBitsState::trimmedMask(lhs->getValue(), width);
          break;
        }
        if (auto *rhs =
                llvm::dyn_cast<llvm::ConstantInt>(inst->getOperand(1))) {
          result = DemandedBitsState::trimmedMask(rhs->getValue(), width);
          break;
        }
        result = computeUnaryMask(0) & computeUnaryMask(1);
        break;
      case llvm::Instruction::Or:
      case llvm::Instruction::Xor:
        if (inst->getOpcode() == llvm::Instruction::Xor &&
            inst->getOperand(0) == inst->getOperand(1)) {
          result = llvm::APInt(width, 0);
        } else {
          result = computeUnaryMask(0) | computeUnaryMask(1);
        }
        break;
      case llvm::Instruction::Trunc:
        result = llvm::APInt::getAllOnes(width);
        break;
      case llvm::Instruction::ZExt: {
        unsigned srcWidth = valueBitWidth(inst->getOperand(0));
        result = maskForLowBits(width, srcWidth);
        break;
      }
      case llvm::Instruction::SExt: {
        unsigned srcWidth = valueBitWidth(inst->getOperand(0));
        result = maskForLowBits(width, srcWidth);
        break;
      }
      case llvm::Instruction::Shl:
        if (auto *shift =
                llvm::dyn_cast<llvm::ConstantInt>(inst->getOperand(1))) {
          unsigned amount = shift->getLimitedValue();
          if (amount < width) {
            result = shiftedMask(computeUnaryMask(0), amount, width);
          }
          break;
        }
        result = fullMaskFor(value);
        break;
      case llvm::Instruction::LShr:
        if (auto *shift =
                llvm::dyn_cast<llvm::ConstantInt>(inst->getOperand(1))) {
          unsigned amount = shift->getLimitedValue();
          if (amount < width) {
            result = computeUnaryMask(0).lshr(amount).zextOrTrunc(width);
          }
          break;
        }
        result = fullMaskFor(value);
        break;
      case llvm::Instruction::Select:
        result = computeUnaryMask(1) | computeUnaryMask(2);
        break;
      case llvm::Instruction::ExtractValue:
      case llvm::Instruction::InsertValue:
        // Partial bits tracks scalar register bits, not aggregate layout.
        // Conservatively keep the scalar result instead of merging masks from
        // aggregate operands with unrelated or zero bit widths.
        result = fullMaskFor(value);
        break;
      default:
        result = fullMaskFor(value);
        break;
      }
      knownMasks.emplace(value, result);
      return result;
    };
    auto enqueue = [&](llvm::Value *value, llvm::APInt bits) {
      if (value == nullptr || bits.isZero()) {
        return;
      }
      unsigned bitWidth = valueBitWidth(value);
      if (bitWidth == 0) {
        return;
      }
      bits = DemandedBitsState::trimmedMask(bits, bitWidth);
      if (bits.isZero()) {
        return;
      }
      auto it = demandedBitMap.find(value);
      if (it == demandedBitMap.end()) {
        demandedBitMap.emplace(value, bits);
        worklist.push_back(value);
        return;
      }
      llvm::APInt merged = it->second | bits;
      if (merged != it->second) {
        it->second = merged;
        worklist.push_back(value);
      }
    };
    auto initializeObservationRoot = [&](llvm::Value *value) {
      enqueue(value, fullMaskFor(value));
    };
    auto initializeMemoryPointerObservation = [&](llvm::Value *pointer) {
      initializeObservationRoot(pointer);
      auto *op = llvm::dyn_cast_or_null<llvm::Operator>(pointer);
      if (op != nullptr && op->getOpcode() == llvm::Instruction::IntToPtr &&
          op->getNumOperands() != 0) {
        initializeObservationRoot(op->getOperand(0));
      }
    };

    for (llvm::WeakVH &handle : ReturnObservationValues) {
      if (llvm::Value *value =
              llvm::dyn_cast_or_null<llvm::Value>(handle)) {
        initializeObservationRoot(resolve(value));
      }
    }

    if (auto returnsIt = SignatureState.FunctionReturns.find(&Function);
        returnsIt != SignatureState.FunctionReturns.end()) {
      for (const auto &[ret, values] : returnsIt->second) {
        (void)ret;
        for (llvm::Value *value : values) {
          if (isRecordedFunctionReturnValue(value)) {
            initializeObservationRoot(resolve(value));
          }
        }
      }
    }

    for (llvm::Instruction &inst : llvm::instructions(Function)) {
      if (auto *ret = llvm::dyn_cast<llvm::ReturnInst>(&inst)) {
        if (llvm::Value *value = ret->getReturnValue()) {
          initializeObservationRoot(value);
        }
        continue;
      }
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
        if (parseNativeRegisterValueExtract(*call) ||
            parseNativeRegisterValueInsert(*call)) {
          continue;
        }
        for (llvm::Use &operand : call->args()) {
          initializeObservationRoot(operand.get());
        }
        continue;
      }
      if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
        RegisterAccess access = registerLoad(*load, Units);
        if (access.Unit == nullptr) {
          initializeMemoryPointerObservation(load->getPointerOperand());
        }
        continue;
      }
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        RegisterAccess access = registerStore(*store, Units);
        if (access.Unit == nullptr) {
          initializeMemoryPointerObservation(store->getPointerOperand());
          initializeObservationRoot(store->getValueOperand());
          continue;
        }
        // 寄存器写的值：它的消费者是"之后读这个寄存器的地方"，不是值图上的
        // 后继。只靠纯值链回传Demand会把"只喂寄存器写"的值判成零Demand并毒化
        // （零扩展链消冗余之后，store 的值就没有值图后继了）。这里按满宽
        // 作为初始观察值，下毒只保留给"值图上真的没人用"的子树。
        initializeObservationRoot(store->getValueOperand());
        continue;
      }
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
        std::optional<NativeRegisterPartialWriteInfo> partial =
            parseNativeRegisterPartialWrite(*call);
        if (partial && partial->Value != nullptr) {
          // 同上：partial_write 的写入值也要按满宽作为初始观察值。
          initializeObservationRoot(partial->Value);
        }
        continue;
      }
      if (auto *br = llvm::dyn_cast<llvm::BranchInst>(&inst)) {
        if (!br->isUnconditional()) {
          initializeObservationRoot(br->getCondition());
        }
        continue;
      }
      if (auto *sw = llvm::dyn_cast<llvm::SwitchInst>(&inst)) {
        initializeObservationRoot(sw->getCondition());
        continue;
      }
      if (auto *icmp = llvm::dyn_cast<llvm::ICmpInst>(&inst)) {
        initializeObservationRoot(icmp->getOperand(0));
        initializeObservationRoot(icmp->getOperand(1));
        continue;
      }
      if (auto *fcmp = llvm::dyn_cast<llvm::FCmpInst>(&inst)) {
        initializeObservationRoot(fcmp->getOperand(0));
        initializeObservationRoot(fcmp->getOperand(1));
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
      llvm::APInt inputBits = bits;
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(inst)) {
        if (std::optional<NativeRegisterValueExtractInfo> extract =
                parseNativeRegisterValueExtract(*call)) {
          enqueue(
              extract->FullValue,
              shiftedMask(inputBits, extract->BitOffset, extract->FullWidth));
          continue;
        }
        if (std::optional<NativeRegisterValueInsertInfo> insert =
                parseNativeRegisterValueInsert(*call)) {
          llvm::APInt writeMask = partialWriteMask(
              insert->FullWidth, insert->WriteWidth, insert->BitOffset);
          enqueue(insert->Base, inputBits & ~writeMask);
          enqueue(insert->Value,
                  shlSourceBits(inputBits & writeMask, insert->BitOffset,
                                  insert->WriteWidth));
          continue;
        }
      }
      switch (inst->getOpcode()) {
      case llvm::Instruction::Trunc:
        enqueue(inst->getOperand(0), inputBits);
        break;
      case llvm::Instruction::ZExt:
        enqueue(inst->getOperand(0),
                DemandedBitsState::trimmedMask(
                    inputBits, valueBitWidth(inst->getOperand(0))));
        break;
      case llvm::Instruction::SExt:
        if (auto *srcType = llvm::dyn_cast<llvm::IntegerType>(
                inst->getOperand(0)->getType())) {
          unsigned srcWidth = srcType->getBitWidth();
          llvm::APInt sourceBits =
              DemandedBitsState::trimmedMask(inputBits, srcWidth);
          llvm::APInt highMask =
              inputBits & ~maskForLowBits(valueBitWidth(inst), srcWidth);
          if (!highMask.isZero() && srcWidth > 0) {
            sourceBits |= llvm::APInt::getSignMask(srcWidth);
          }
          enqueue(inst->getOperand(0), sourceBits);
        } else {
          enqueue(inst->getOperand(0), inputBits);
        }
        break;
      case llvm::Instruction::BitCast:
      case llvm::Instruction::Freeze:
        enqueue(inst->getOperand(0), inputBits);
        break;
      case llvm::Instruction::PHI:
        for (llvm::Value *incoming : inst->operand_values()) {
          enqueue(incoming, inputBits);
        }
        break;
      case llvm::Instruction::Select:
        // condition 决定选哪个分支：结果一旦被使用，condition 就必须完整，否则
        // 按 bits 走的时候 condition 是零 bits，会被 partial bits 当成死值
        // 换成 poison。hexx64 FUN_153800：select 的 condition 参与内存地址计算，
        // 被毒化后 load 变成 UB，InstCombine/SimplifyCFG 把整个函数体（128 个块）
        // 折成 unreachable 删掉。
        enqueue(inst->getOperand(0), fullMaskFor(inst->getOperand(0)));
        enqueue(inst->getOperand(1), inputBits);
        enqueue(inst->getOperand(2), inputBits);
        break;
      case llvm::Instruction::And: {
        llvm::ConstantInt *constOp = nullptr;
        if (auto *lhs =
                llvm::dyn_cast<llvm::ConstantInt>(inst->getOperand(0))) {
          constOp = lhs;
          enqueue(inst->getOperand(1), inputBits & lhs->getValue());
        } else if (auto *rhs =
                       llvm::dyn_cast<llvm::ConstantInt>(inst->getOperand(1))) {
          constOp = rhs;
          enqueue(inst->getOperand(0), inputBits & rhs->getValue());
        } else {
          enqueue(inst->getOperand(0), inputBits);
          enqueue(inst->getOperand(1), inputBits);
        }
        (void)constOp;
        break;
      }
      case llvm::Instruction::Or:
      case llvm::Instruction::Xor: {
        if (inst->getOpcode() == llvm::Instruction::Xor &&
            inst->getOperand(0) == inst->getOperand(1)) {
          break;
        }
        llvm::APInt lhsMask = knownValueMask(inst->getOperand(0));
        llvm::APInt rhsMask = knownValueMask(inst->getOperand(1));
        bool canSplit = inst->getOpcode() == llvm::Instruction::Or &&
                        isDisjointOr(*inst) &&
                        lhsMask.getBitWidth() == rhsMask.getBitWidth() &&
                        !lhsMask.isZero() && !rhsMask.isZero();
        if (canSplit) {
          enqueue(inst->getOperand(0), inputBits & lhsMask);
          enqueue(inst->getOperand(1), inputBits & rhsMask);
        } else {
          enqueue(inst->getOperand(0), inputBits);
          enqueue(inst->getOperand(1), inputBits);
        }
        break;
      }
      case llvm::Instruction::Add:
      case llvm::Instruction::Sub:
      case llvm::Instruction::Mul: {
        unsigned srcWidth = valueBitWidth(inst->getOperand(0));
        unsigned resultWidth = valueBitWidth(inst);
        // 乘积位 [0,W) 只依赖两个操作数的 [0,W)（模 2^W 可交换），位 [W,R) 依赖
        // 操作数的全部位。操作数与结果同宽时（W == R，lift 出来的 mulq 就是
        // `mul nuw i128 (zext),(zext)`）`~maskForLowBits(R, W)` 恒为空，旧代码
        // 会把高位段按 lane 只 bits 操作数的同一段；两个 zext 操作数一裁剪就
        // 得到零 bits，被 partial-bits 当成无用值替换成 poison，进而毒化整条
        // 乘法链（连分支条件一起）。同宽乘法没有"低位段"可依赖，任何一位Demand都
        // 必须 bits 全部操作数。Add/Sub 不在此列：它们的 lane bits 只是保守
        // 度问题，改动会放大全程序的Demand 面。
        bool sameWidthMul = inst->getOpcode() == llvm::Instruction::Mul &&
                            srcWidth >= resultWidth;
        llvm::APInt lowBits =
            DemandedBitsState::trimmedMask(inputBits, srcWidth);
        llvm::APInt highBits =
            sameWidthMul
                ? inputBits
                : inputBits & ~maskForLowBits(resultWidth, srcWidth);
        if (!highBits.isZero()) {
          enqueue(inst->getOperand(0), fullMaskFor(inst->getOperand(0)));
          enqueue(inst->getOperand(1), fullMaskFor(inst->getOperand(1)));
        } else {
          enqueue(inst->getOperand(0), lowBits);
          enqueue(inst->getOperand(1), lowBits);
        }
        break;
      }
      case llvm::Instruction::SDiv:
      case llvm::Instruction::UDiv:
      case llvm::Instruction::SRem:
      case llvm::Instruction::URem: {
        // 除法/取余没有逐位映射：结果任意一位都可能依赖操作数全部位（`sdiv
        // 71/8` 的低位同样受被除数高位影响，余数也是）。default 的"按结果
        // bits 裁操作数"会把高半段裁成零 bits，partial bits 随即把
        // 共享的被除数高位换成 poison，毒化整条链（hexx64 FUN_1bad80 的
        // 128 位 idiv：被除数 or disjoint 的高、低半段分别来自 RDX/RAX）。
        enqueue(inst->getOperand(0), fullMaskFor(inst->getOperand(0)));
        enqueue(inst->getOperand(1), fullMaskFor(inst->getOperand(1)));
        break;
      }
      case llvm::Instruction::Shl:
      case llvm::Instruction::LShr:
      case llvm::Instruction::AShr: {
        auto *shift = llvm::dyn_cast<llvm::ConstantInt>(inst->getOperand(1));
        if (shift == nullptr) {
          // 动态移位量没有逐位映射关系：任何源位都可能被移到被观察的位置，
          // 移位量本身也完全参与结果。两者都必须保持全量 bits，否则
          // partial bits 会把移位量整块替换成 poison，结果随之变成 poison，
          // InstCombine/SimplifyCFG 再把依赖它的分支折叠成常量，删掉另一条
          // 分支上的真实调用和基本块。
          enqueue(inst->getOperand(0), fullMaskFor(inst->getOperand(0)));
          enqueue(inst->getOperand(1), fullMaskFor(inst->getOperand(1)));
          break;
        }
        unsigned amount = shift->getLimitedValue();
        switch (inst->getOpcode()) {
        case llvm::Instruction::Shl:
          enqueue(inst->getOperand(0),
                  shlSourceBits(inputBits, amount,
                                  valueBitWidth(inst->getOperand(0))));
          break;
        case llvm::Instruction::LShr:
          enqueue(inst->getOperand(0),
                  lshrSourceBits(inputBits, amount,
                                   valueBitWidth(inst->getOperand(0))));
          break;
        default:
          // AShr 符号位扩散没有逐位逆映射，保持原有 bits 行为。
          enqueue(inst->getOperand(0), inputBits);
          break;
        }
        break;
      }
      case llvm::Instruction::PtrToInt:
      case llvm::Instruction::IntToPtr:
      case llvm::Instruction::AddrSpaceCast:
        enqueue(inst->getOperand(0), inputBits);
        break;
      case llvm::Instruction::Load:
        initializeMemoryPointerObservation(inst->getOperand(0));
        break;
      case llvm::Instruction::InsertValue:
      case llvm::Instruction::ExtractValue:
        for (llvm::Value *operand : inst->operand_values()) {
          enqueue(operand, inputBits);
        }
        break;
      default:
        for (llvm::Value *operand : inst->operand_values()) {
          enqueue(operand, inputBits);
        }
        break;
      }
    }
    return demandedBitMap;
  }

void FunctionBuilder::collectCallArgDependencies() {
    if (CallArgDependenciesCollected) {
      return;
    }
    CallArgDependenciesCollected = true;
    std::vector<llvm::Value *> worklist;
    for (llvm::Instruction &inst : llvm::instructions(Function)) {
      // isRecordedCallArgValue 只做指针比较（resolve 不解引用），跨迭代残留的
      // 记录值即使已经被删也不会踩空。
      if (isRecordedCallArgValue(&inst)) {
        worklist.push_back(&inst);
      }
    }
    while (!worklist.empty()) {
      llvm::Value *value = worklist.back();
      worklist.pop_back();
      auto *inst = llvm::dyn_cast_or_null<llvm::Instruction>(value);
      if (inst == nullptr || inst->getFunction() != &Function ||
          !CallArgDependencyValues.insert(inst).second) {
        continue;
      }
      for (llvm::Value *operand : inst->operands()) {
        if (operand != nullptr) {
          worklist.push_back(resolve(operand));
        }
      }
    }
  }

void FunctionBuilder::rewritePartialWrites() {
    ZeroDemandedWalkClean.clear();
    collectCallArgDependencies();
    std::map<llvm::Value *, llvm::APInt> demandedBitMap = computeDemandedBitMap();
    // rewritePartialReads()/rewriteLoads() 已经跑过；它们这遍没能替换掉的读都在
    // UnresolvedReadGlobals 里。这些读的 bits 在 SSA 上接不到写侧，此时若按
    // "零 bits"把写侧 operand 换成 poison，第二遍才能解析到的值就被提前毒化
    // 了（hexx64 FUN_1456d0 的 sdiv 链 / FUN_1bad80 的 ZF 链）。对这些寄存器
    // 先跳过下毒，等读解析完的下一遍再处理；最坏保留原值/寄存器读，不产生 UB。
    std::vector<llvm::StoreInst *> stores;
    std::vector<llvm::CallBase *> partialWrites;
    for (llvm::Instruction &inst : llvm::instructions(Function)) {
      if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        stores.push_back(store);
        continue;
      }
      if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
        if (parseNativeRegisterPartialWrite(*call)) {
          partialWrites.push_back(call);
        }
      }
    }
    for (llvm::StoreInst *store : stores) {
      if (store->getParent() == nullptr) {
        continue;
      }
      RegisterAccess access = registerStore(*store, Units);
      if (access.Unit == nullptr || !access.IsStorageValue) {
        continue;
      }
      ++Summary.ZeroDemandedCandidates;
      if (access.Unit->Global != nullptr &&
          UnresolvedReadGlobals.count(access.Unit->Global) != 0) {
        ++Summary.ZeroDemandedRejected;
        continue;
      }
      if (!PostSignatureCleanup &&
          (isRecordedCallArgStore(store) ||
           isRecordedCallArgValue(store->getValueOperand()))) {
        ++Summary.ZeroDemandedRejected;
        continue;
      }
      llvm::SmallPtrSet<llvm::Value *, 16> visiting;
      if (rewriteZeroDemandedStoreOperands(store->getValueOperand(),
                                                 demandedBitMap, visiting)) {
        ++Summary.ZeroDemandedMatched;
      } else {
        ++Summary.ZeroDemandedRejected;
      }
    }
    for (llvm::CallBase *call : partialWrites) {
      if (call->getParent() == nullptr) {
        continue;
      }
      std::optional<NativeRegisterPartialWriteInfo> partial =
          parseNativeRegisterPartialWrite(*call);
      if (!partial || Units.count(partial->Global) == 0) {
        continue;
      }
      ++Summary.ZeroDemandedCandidates;
      if (partial->Global != nullptr &&
          UnresolvedReadGlobals.count(partial->Global) != 0) {
        ++Summary.ZeroDemandedRejected;
        continue;
      }
      llvm::SmallPtrSet<llvm::Value *, 16> visiting;
      if (rewriteZeroDemandedStoreOperands(partial->Value, demandedBitMap,
                                                 visiting)) {
        ++Summary.ZeroDemandedMatched;
      } else {
        ++Summary.ZeroDemandedRejected;
      }
    }
  }

void FunctionBuilder::eraseDeadPartialWriteCall(llvm::CallBase *call) {
    eraseInstructionFromParent(*call);
    ++Summary.DeadStoresRemoved;
  }

void FunctionBuilder::collectAccesses() {
    for (llvm::BasicBlock &block : Function) {
      for (llvm::Instruction &inst : block) {
        if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
          RegisterAccess access =
              registerLoad(*load, Units,
                             RegisterReadOptions{/*IncludeX87WindowShift=*/true});
          if (access.Unit != nullptr) {
            ++Summary.LoadsSeen;
            if (access.IsStorageValue &&
                load->getMetadata("notdec.register.summary_ssa.entry") ==
                    nullptr &&
                load->getMetadata(
                    "notdec.register.summary_ssa.vararg_read") == nullptr &&
                load->getMetadata(
                    "notdec.register.summary_ssa.call_effect_read") == nullptr) {
              // vararg_read 是变参槽"未被证明"实参的**既定表示**（寄存器读），
              // 不是待解析的缺口；别让清理遍把它解析成上一个调用点的占位。
              Loads.push_back(load);
            }
          }
          continue;
        }
        if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
          RegisterAccess access = registerStore(*store, Units);
          if (access.Unit != nullptr) {
            ++Summary.StoresSeen;
          }
          continue;
        }
        if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
          std::optional<NativeRegisterPartialReadInfo> partialRead =
              parseNativeRegisterPartialRead(*call);
          if (partialRead && Units.count(partialRead->Global) != 0) {
            ++Summary.LoadsSeen;
            if (call->getMetadata("notdec.register.summary_ssa.range_entry") !=
                    nullptr ||
                call->getMetadata(
                    "notdec.register.summary_ssa.vararg_read") != nullptr ||
                call->getMetadata(
                    "notdec.register.summary_ssa.call_effect_read") != nullptr) {
              continue;
            }
            PartialReads.push_back(call);
            continue;
          }
          std::optional<NativeRegisterPartialWriteInfo> partial =
              parseNativeRegisterPartialWrite(*call);
          if (partial && Units.count(partial->Global) != 0) {
            ++Summary.StoresSeen;
          }
        }
      }
    }
  }

llvm::MDNode *FunctionBuilder::markerNode(llvm::StringRef value) const {
    llvm::Metadata *fields[] = {
        llvm::MDString::get(Function.getContext(), value),
    };
    return llvm::MDNode::get(Function.getContext(), fields);
  }

void FunctionBuilder::attachMetadata() {
    uint64_t phisRemaining = 0;
    for (const auto &blockEntry : PendingRangePhi) {
      for (const auto &rangeEntry : blockEntry.second) {
        llvm::PHINode *phi = rangeEntry.second;
        if (DeadPhis.count(phi) == 0 && phi->getParent() != nullptr) {
          ++phisRemaining;
        }
      }
    }
    llvm::Metadata *fields[] = {
        llvm::MDString::get(Function.getContext(),
                            "loads_replaced=" +
                                std::to_string(Summary.LoadsReplaced)),
        llvm::MDString::get(Function.getContext(),
                            "phis_remaining=" + std::to_string(phisRemaining)),
        llvm::MDString::get(Function.getContext(),
                            "range_registers_planned=" +
                                std::to_string(Summary.RangeRegistersPlanned)),
        llvm::MDString::get(Function.getContext(),
                            "range_segments_planned=" +
                                std::to_string(Summary.RangeSegmentsPlanned)),
        llvm::MDString::get(Function.getContext(),
                            "range_read_events=" +
                                std::to_string(Summary.RangeReadEvents)),
        llvm::MDString::get(Function.getContext(),
                            "range_write_events=" +
                                std::to_string(Summary.RangeWriteEvents)),
        llvm::MDString::get(Function.getContext(),
                            "range_clobber_events=" +
                                std::to_string(Summary.RangeClobberEvents)),
    };
    Function.setMetadata("notdec.register.summary_ssa",
                         llvm::MDNode::get(Function.getContext(), fields));
  }

} // namespace notdec::bin2llvm
