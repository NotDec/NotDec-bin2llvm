#include "RegisterInterfaceRewriteInternal.h"

namespace notdec::bin2llvm {

using namespace interface_rewrite_detail;

bool InterfaceRewriter::isSkipped(llvm::Function &function) const {
  if (function.isDeclaration() || function.isIntrinsic() ||
      function.getName().starts_with("notdec.")) {
    return true;
  }
  // 变参函数也照常重建：shapeForInternalFunction 会给出 VarArg=true 和
  // 固定参数，调用点按 VarArg 把剩余的 call_in 证据作为 ... 实参传下去。
  // （不重建的话 NativeVarArgRewrite 插入的 llvm.va_start 会落在非变参
  // 函数里，模块直接 verify 失败。）
  return false;
}

// 只有"非直接调用"的地址使用（ptrtoint/store ptr/函数指针表）才需要把
// 旧 Function 对象的所有使用者切到新对象；直接调用点在下面单独换 callee。
bool InterfaceRewriter::hasAddressTakenUses(const llvm::Function &function) const {
  for (const llvm::User *user : function.users()) {
    const auto *call = llvm::dyn_cast<llvm::CallBase>(user);
    if (call != nullptr && call->getCalledFunction() == &function) {
      continue;
    }
    const auto *constant = llvm::dyn_cast<llvm::Constant>(user);
    if (constant != nullptr && llvm::isa<llvm::BlockAddress>(constant)) {
      continue;
    }
    return true;
  }
  return false;
}

void InterfaceRewriter::createReplacementFunctions() {
  // Shapes is keyed by Function*; iterate functions in module order so
  // replacement function creation and argument naming do not depend on
  // heap layout.
  std::vector<llvm::Function *> orderedFunctions;
  orderedFunctions.reserve(Module.size());
  for (llvm::Function &function : Module) {
    orderedFunctions.push_back(&function);
  }
  for (llvm::Function *function : orderedFunctions) {
    auto shapeIt = Shapes.find(function);
    if (shapeIt == Shapes.end()) {
      continue;
    }
    SignatureShape &shape = shapeIt->second;
    ++Summary.FunctionsSeen;
    if (isSkipped(*function)) {
      if (isNativeVarArgFunction(*function)) {
        ++Summary.SkippedVarArgFunctions;
      }
      continue;
    }
    llvm::FunctionType *newType =
        functionTypeForShape(Module.getContext(), shape);
    if (newType == function->getFunctionType()) {
      ActiveShapes[function] = &shape;
      continue;
    }
    llvm::Function *newFunction =
        createReplacementFunction(*function, *newType);
    newFunction->splice(newFunction->end(), function);
    unsigned index = 0;
    for (llvm::Argument &arg : newFunction->args()) {
      if (index < shape.Params.size()) {
        arg.setName(slotRegisterName(shape.Params[index]) + ".arg");
      } else {
        arg.setName("arg" + llvm::Twine(index).str());
      }
      ++index;
    }
    attachRegisterInterfaceMetadata(*newFunction, shape);
    NewFunctions[function] = newFunction;
    ActiveShapes[newFunction] = &shape;
    ++Summary.FunctionsRewritten;
    // 地址被取走的函数必须和间接调用使用同一套类型化 ABI 约定，不能再留
    // 寄存器接口 thunk（否则 `call i64 %fp(i64 %a)` 会跳到读 @RDI 的旧接口）。
    // 直接调用点先换 callee（同步 call 的 FunctionType），其余使用点
    // （ptrtoint / 函数指针全局 / llvm.used）统一走 Value::replaceAllUsesWith：
    // 它会分派到 Constant::handleOperandChange，正确重建 uniqued 常量。
    if (hasAddressTakenUses(*function)) {
      std::vector<llvm::CallBase *> directCalls;
      for (llvm::User *user : function->users()) {
        auto *call = llvm::dyn_cast<llvm::CallBase>(user);
        if (call != nullptr && call->getCalledOperand() == function) {
          directCalls.push_back(call);
        }
      }
      for (llvm::CallBase *call : directCalls) {
        call->setCalledFunction(newFunction);
      }
      function->replaceAllUsesWith(newFunction);
      // 直接调用点已经指向新对象；让 rewriteInternalCalls 也认得这个 callee。
      NewFunctions[newFunction] = newFunction;
    }
  }
  // 已知原型的外部函数：换一个带类型的声明，调用点按原型传参/取返回值。
  for (llvm::Function *declaration : orderedFunctions) {
    auto shapeIt = ExternalShapes.find(declaration);
    if (shapeIt == ExternalShapes.end()) {
      continue;
    }
    SignatureShape &shape = shapeIt->second;
    llvm::FunctionType *newType =
        functionTypeForShape(Module.getContext(), shape);
    if (newType == declaration->getFunctionType()) {
      continue;
    }
    llvm::Function *newDeclaration =
        createReplacementFunction(*declaration, *newType);
    attachRegisterInterfaceMetadata(*newDeclaration, shape);
    NewFunctions[declaration] = newDeclaration;
    ActiveShapes[newDeclaration] = &shape;
    ++Summary.ExternalCallsMaterialized;
  }
}

llvm::Value *InterfaceRewriter::bitsOf(llvm::IRBuilder<> &builder, llvm::Value *value,
                    unsigned width) {
  if (value == nullptr) {
    return nullptr;
  }
  llvm::Type *bitsType = llvm::IntegerType::get(Module.getContext(), width);
  if (value->getType() == bitsType) {
    return value;
  }
  if (value->getType()->isFloatingPointTy()) {
    return builder.CreateBitCast(value, bitsType);
  }
  if (value->getType()->isIntegerTy()) {
    return builder.CreateZExtOrTrunc(value, bitsType);
  }
  return nullptr;
}

llvm::Value *InterfaceRewriter::bitsToSlot(llvm::IRBuilder<> &builder, llvm::Value *bits,
                        const NativeSignatureSlot &slot) {
  if (bits == nullptr) {
    return nullptr;
  }
  llvm::Type *target = slotType(slot);
  if (bits->getType() == target) {
    return bits;
  }
  if (target->isFloatingPointTy()) {
    return builder.CreateBitCast(bits, target);
  }
  if (target->isIntegerTy()) {
    return builder.CreateZExtOrTrunc(bits, target);
  }
  return nullptr;
}

llvm::Value *InterfaceRewriter::extractBits(llvm::IRBuilder<> &builder, llvm::Value *value,
                         uint64_t bitOffset, unsigned width,
                         llvm::Twine name) {
  if (value == nullptr) {
    return nullptr;
  }
  unsigned valueWidth = value->getType()->isIntegerTy()
                            ? value->getType()->getIntegerBitWidth()
                            : 0;
  if (valueWidth == 0 || bitOffset + width > valueWidth) {
    return nullptr;
  }
  llvm::Value *shifted = value;
  if (bitOffset != 0) {
    shifted = builder.CreateLShr(
        value, llvm::ConstantInt::get(value->getType(), bitOffset),
        name + ".shr");
  }
  if (width == valueWidth) {
    return shifted;
  }
  return builder.CreateTrunc(shifted,
                             llvm::IntegerType::get(Module.getContext(), width),
                             name);
}

llvm::Value *InterfaceRewriter::assembleBits(llvm::IRBuilder<> &builder,
                          llvm::ArrayRef<std::tuple<llvm::Value *, unsigned, unsigned>> parts,
                          unsigned width, llvm::Value *fallback,
                          llvm::Twine name, std::set<unsigned> *coveredOut) {
  llvm::Type *bitsType = llvm::IntegerType::get(Module.getContext(), width);
  llvm::Value *result = llvm::ConstantInt::get(bitsType, 0);
  std::set<unsigned> covered;
  for (const auto &[value, offset, partWidth] : parts) {
    llvm::Value *bits = bitsOf(builder, value, partWidth);
    if (bits == nullptr) {
      continue;
    }
    llvm::APInt mask =
        llvm::APInt::getLowBitsSet(width, partWidth).shl(offset);
    llvm::Value *wide = builder.CreateZExt(bits, bitsType, name + ".wide");
    llvm::Value *shifted = builder.CreateShl(
        wide, llvm::ConstantInt::get(bitsType, offset), name + ".shl");
    llvm::Value *masked = builder.CreateAnd(
        shifted, llvm::ConstantInt::get(bitsType, mask), name + ".mask");
    result = builder.CreateOr(result, masked, name + ".or");
    for (unsigned bit = offset; bit < offset + partWidth; ++bit) {
      covered.insert(bit);
    }
  }
  if (fallback != nullptr && covered.size() < width) {
    llvm::Value *bits = bitsOf(builder, fallback, width);
    if (bits != nullptr) {
      llvm::APInt gapMask(width, 0);
      for (unsigned bit = 0; bit < width; ++bit) {
        if (covered.count(bit) == 0) {
          gapMask.setBit(bit);
        }
      }
      if (!gapMask.isZero()) {
        llvm::Value *masked = builder.CreateAnd(
            bits, llvm::ConstantInt::get(bitsType, gapMask),
            name + ".fallback");
        result = builder.CreateOr(result, masked, name + ".or_fallback");
      }
    }
  }
  if (coveredOut != nullptr) {
    *coveredOut = covered;
  }
  return result;
}

// 在寄存器坐标 [begin, begin+width) 上按优先级拼一个值：每个 source 覆盖
// 自己的位段（已被前面 source 覆盖的位跳过），剩下的位段按需落寄存器读。
// 这样窄形参/窄返回槽、跨段的 call_in/exit、非零偏移子段都能正确取位。
llvm::Value *InterfaceRewriter::assembleRange(
    llvm::IRBuilder<> &builder, llvm::GlobalVariable *global, uint64_t begin,
    unsigned width, llvm::ArrayRef<InterfaceRewriter::BitSource> sources, bool readGaps,
    llvm::Twine name, const llvm::APInt *gapMask) {
  llvm::APInt remaining = llvm::APInt::getAllOnes(width);
  std::vector<std::tuple<llvm::Value *, unsigned, unsigned>> parts;
  for (const BitSource &source : sources) {
    if (source.Bits == nullptr || remaining.isZero()) {
      continue;
    }
    uint64_t sourceEnd = source.Begin + source.Width;
    uint64_t low = std::max(begin, source.Begin);
    uint64_t high = std::min(begin + width, sourceEnd);
    if (low >= high) {
      continue;
    }
    llvm::APInt overlap =
        llvm::APInt::getLowBitsSet(width, high - low).shl(low - begin);
    llvm::APInt take = overlap & remaining;
    if (take.isZero()) {
      continue;
    }
    llvm::Value *bits = bitsOf(builder, source.Bits, source.Width);
    if (bits == nullptr) {
      continue;
    }
    unsigned cursor = 0;
    while (cursor < width) {
      if (!take[cursor]) {
        ++cursor;
        continue;
      }
      unsigned end = cursor;
      while (end < width && take[end]) {
        ++end;
      }
      llvm::Value *piece = extractBits(
          builder, bits, (begin + cursor) - source.Begin, end - cursor,
          name + ".piece");
      if (piece != nullptr) {
        parts.emplace_back(piece, cursor, end - cursor);
        remaining.clearBits(cursor, end);
      }
      cursor = end;
    }
  }
  if (readGaps && !remaining.isZero()) {
    if (gapMask != nullptr) {
      remaining &= *gapMask;
    }
    unsigned cursor = 0;
    while (cursor < width) {
      if (!remaining[cursor]) {
        ++cursor;
        continue;
      }
      unsigned end = cursor;
      while (end < width && remaining[end]) {
        ++end;
      }
      llvm::Value *read =
          registerRead(builder, global, begin + cursor, end - cursor,
                       (name + ".gap_read").str());
      if (read != nullptr) {
        parts.emplace_back(read, cursor, end - cursor);
      }
      remaining.clearBits(cursor, end);
      cursor = end;
    }
  }
  return assembleBits(builder, parts, width, nullptr, name, nullptr);
}

// 形参槽 -> 位来源（bit 0 对应 slot.OffsetBits）。
std::vector<InterfaceRewriter::BitSource> InterfaceRewriter::paramSources(llvm::Function &function,
                                    const SignatureShape &shape,
                                    llvm::GlobalVariable *global,
                                    llvm::IRBuilder<> &builder) {
  std::vector<BitSource> sources;
  for (unsigned index = 0; index < shape.Params.size(); ++index) {
    const NativeSignatureSlot &slot = shape.Params[index];
    if (slot.Unit == nullptr || slot.Unit->Global != global ||
        index >= function.arg_size()) {
      continue;
    }
    auto argIt = function.arg_begin();
    std::advance(argIt, index);
    llvm::Value *bits = bitsOf(builder, &*argIt, slot.SizeBits);
    if (bits == nullptr) {
      continue;
    }
    sources.push_back(BitSource{bits, slot.OffsetBits, slot.SizeBits});
  }
  return sources;
}

// entry 节点可能比形参槽宽（入口节点对 GPR 常常是整宽 64 位，而形参被
// 观察位收窄成 i32/i16/i8）：按区间求交取形参覆盖的位，其余位落寄存器读。
llvm::Value *InterfaceRewriter::buildEntryValue(llvm::Function &function,
                             const SignatureShape &shape,
                             const NativeRegisterBoundaryInfo &info,
                             llvm::IRBuilder<> &builder) {
  std::vector<BitSource> sources =
      paramSources(function, shape, info.Global, builder);
  // 只给"数据流真的从入口值请求过的位"落 gap read。请求位之外的位没有任何
  // 观察点（partial write 的保留位、窗口垃圾位），填 0 即可；否则整宽
  // read-modify-write 会把 448/512 位的死读带进产物（hexx64 的 ZMM 大头）。
  unsigned fullWidth = Widths[info.Global];
  llvm::APInt observed;
  // createReplacementFunctions() 会把函数体 splice 到新的 llvm::Function
  // 对象，旧的 Function* 键全部失配；必须和 rewriteCallOuts 一样按函数名
  // 回退，否则 Phase 2 算好的 EntryObserved 在重建后的函数里完全失效，
  // 死位会被当成 gap 生成 partial_read。
  const std::map<std::string, const NativeRegisterDemandRegisterFacts *>
      *facts = nullptr;
  auto fnIt = FactIndex.find(&function);
  if (fnIt != FactIndex.end()) {
    facts = &fnIt->second;
  } else {
    auto byNameIt = FactIndexByName.find(function.getName().str());
    if (byNameIt != FactIndexByName.end()) {
      facts = &byNameIt->second;
    }
  }
  if (facts != nullptr) {
    auto regIt = facts->find(unitName(info.Global));
    if (regIt != facts->end() && regIt->second != nullptr &&
        regIt->second->EntryObserved.getBitWidth() == fullWidth) {
      observed = regIt->second->EntryObserved;
    }
  }
  llvm::APInt gapMask;
  if (observed.getBitWidth() == fullWidth) {
    gapMask = observed.lshr(info.BitOffset)
                  .zextOrTrunc(info.BitWidth);
  }
  return assembleRange(builder, info.Global, info.BitOffset, info.BitWidth,
                       sources, /*readGaps=*/true,
                       unitName(info.Global) + ".entry",
                       gapMask.getBitWidth() == info.BitWidth ? &gapMask
                                                              : nullptr);
}

llvm::Value *InterfaceRewriter::registerRead(llvm::IRBuilder<> &builder,
                          llvm::GlobalVariable *global, uint64_t bitOffset,
                          unsigned width, llvm::StringRef name) {
  unsigned fullWidth = Widths[global];
  llvm::Type *rangeType =
      llvm::IntegerType::get(Module.getContext(), width);
  llvm::Value *read = nullptr;
  if (bitOffset == 0 && width == fullWidth) {
    read = builder.CreateLoad(global->getValueType(), global, name);
  } else {
    auto *type = llvm::dyn_cast<llvm::IntegerType>(global->getValueType());
    if (type == nullptr) {
      return nullptr;
    }
    llvm::Function *callee = getOrInsertNativeRegisterPartialRead(
        *global->getParent(), global->getType(), rangeType,
        type->getBitWidth(), width);
    read = builder.CreateCall(
        callee, {global, builder.getInt64(bitOffset)}, name);
  }
  if (auto *inst = llvm::dyn_cast<llvm::Instruction>(read)) {
    for (auto &[candidate, unit] : Units) {
      if (candidate == global) {
        inst->setMetadata("notdec.register.access",
                          registerAccessNode(Module.getContext(), unit));
        break;
      }
    }
  }
  ++Summary.FallbackRegisterReads;
  return read;
}

void InterfaceRewriter::registerWrite(llvm::IRBuilder<> &builder, llvm::GlobalVariable *global,
                   uint64_t bitOffset, unsigned width, llvm::Value *value,
                   llvm::StringRef name) {
  unsigned fullWidth = Widths[global];
  llvm::Type *rangeType =
      llvm::IntegerType::get(Module.getContext(), width);
  llvm::Instruction *write = nullptr;
  if (bitOffset == 0 && width == fullWidth &&
      value->getType() == global->getValueType()) {
    write = builder.CreateStore(value, global);
  } else {
    auto *type = llvm::dyn_cast<llvm::IntegerType>(global->getValueType());
    if (type == nullptr) {
      return;
    }
    llvm::Value *bits = bitsOf(builder, value, width);
    if (bits == nullptr) {
      return;
    }
    llvm::Function *callee = getOrInsertNativeRegisterPartialWrite(
        *global->getParent(), global->getType(), rangeType,
        type->getBitWidth(), width);
    // partial_write 返回 void，不能带名字。
    (void)name;
    write = builder.CreateCall(
        callee, {global, bits, builder.getInt64(bitOffset)});
  }
  for (auto &[candidate, unit] : Units) {
    if (candidate == global) {
      write->setMetadata("notdec.register.access",
                         registerAccessNode(Module.getContext(), unit));
      break;
    }
  }
}

NativeStackAddressAnalysis *InterfaceRewriter::stackAnalysis(llvm::Function &function) {
  auto it = StackAnalyses.find(&function);
  if (it != StackAnalyses.end()) {
    return it->second.get();
  }
  llvm::GlobalVariable *stackPointer =
      findNativeStackPointerGlobal(Module, Abi.StackPointer);
  if (stackPointer == nullptr) {
    StackAnalyses.emplace(&function, nullptr);
    return nullptr;
  }
  return StackAnalyses
      .emplace(&function,
               std::make_unique<NativeStackAddressAnalysis>(
                   function, stackPointer, Abi.StackPointer))
      .first->second.get();
}

// 有界反向 CFG 到达写搜索。旧实现只接受支配调用点的 store，分支内写入
// 实参槽时会漏找；这里沿前驱块收集所有到达写：
//   - 唯一到达写；
//   - 或多条到达写但 value 操作数相同，且该值在调用点可用；
// 才返回该 store。不同值的多条分支写入保守返回 nullptr（由调用方按缺参
// 处理，避免把某条分支的值错误地用到所有路径上）。
llvm::StoreInst *InterfaceRewriter::findStackStoreBefore(
    llvm::CallBase &call, int64_t frameOffset, uint64_t size,
    uint64_t *outRelativeBytes, llvm::AllocaInst *expectedFrame) {
  if (outRelativeBytes != nullptr) {
    *outRelativeBytes = 0;
  }
  llvm::Function *function = call.getFunction();
  if (function == nullptr || size == 0 || frameOffset < 0 ||
      size > static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
    return nullptr;
  }
  NativeStackAddressAnalysis *analysis = stackAnalysis(*function);
  if (analysis == nullptr) {
    return nullptr;
  }
  const llvm::DataLayout &layout = Module.getDataLayout();
  int64_t wantedEnd = 0;
  if (__builtin_add_overflow(frameOffset, static_cast<int64_t>(size),
                             &wantedEnd)) {
    return nullptr;
  }
  auto storeRange = [&](llvm::StoreInst &store, int64_t &begin,
                        int64_t &end) {
    std::optional<NativeStackAddress> address =
        analysis->addressForPointer(store.getPointerOperand());
    if (!address || address->Kind != NativeStackAddressKind::NativeFrame ||
        (expectedFrame != nullptr && address->Base != expectedFrame)) {
      return false;
    }
    llvm::Type *valueType = store.getValueOperand()->getType();
    if (valueType == nullptr || !valueType->isSized()) {
      return false;
    }
    llvm::TypeSize storeTypeSize = layout.getTypeStoreSize(valueType);
    if (storeTypeSize.isScalable()) {
      return false;
    }
    uint64_t storeSize = storeTypeSize.getFixedValue();
    if (storeSize == 0 ||
        storeSize >
            static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
      return false;
    }
    begin = address->Offset;
    if (__builtin_add_overflow(begin, static_cast<int64_t>(storeSize), &end)) {
      return false;
    }
    return begin < wantedEnd && frameOffset < end;
  };

  // (store, [begin, end))：强查找必须同时看每条到达写的区间，光看
  // ValueOperand 指针相同不够——两条 `store i64 0` 分别写 +0/+8 拼
  // i128 时返回任一条做 zext 都会把高半部读成 0 语义外的值。
  llvm::SmallVector<std::pair<llvm::StoreInst *, std::pair<int64_t, int64_t>>,
                    8>
      reaching;
  llvm::SmallPtrSet<llvm::StoreInst *, 8> emitted;
  bool conflict = false;
  auto emit = [&](llvm::StoreInst *store, int64_t begin, int64_t end) {
    if (store == nullptr || !emitted.insert(store).second) {
      return;
    }
    if (!reaching.empty() &&
        reaching.front().first->getValueOperand() !=
            store->getValueOperand()) {
      conflict = true;
    }
    reaching.push_back({store, {begin, end}});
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
    for (auto it = block->rbegin(); it != block->rend(); ++it) {
      if (onlyBefore && !it->comesBefore(&call)) {
        continue;
      }
      auto *store = llvm::dyn_cast<llvm::StoreInst>(&*it);
      if (store == nullptr) {
        continue;
      }
      int64_t begin = 0;
      int64_t end = 0;
      if (!storeRange(*store, begin, end)) {
        continue;
      }
      emit(store, begin, end);
      if (begin <= frameOffset && end >= wantedEnd) {
        killed = true;
        break;
      }
    }
    return killed;
  };

  llvm::BasicBlock *initialBlock = call.getParent();
  if (initialBlock == nullptr) {
    return nullptr;
  }
  // 先只看调用点之前：本块内更早的完全覆盖写被更近的写杀死。initialBlock
  // 不放进 visitedBlocks，回边携带的块尾写仍会在前驱扫描时看到。
  bool killed = scanBlock(initialBlock, /*onlyBefore=*/true);
  llvm::SmallVector<llvm::BasicBlock *, 32> worklist;
  llvm::SmallPtrSet<llvm::BasicBlock *, 32> visitedBlocks;
  if (!budgetExhausted && !killed) {
    for (llvm::BasicBlock *predecessor : llvm::predecessors(initialBlock)) {
      worklist.push_back(predecessor);
    }
  }
  while (!worklist.empty() && !budgetExhausted) {
    llvm::BasicBlock *block = worklist.pop_back_val();
    if (block == nullptr || !visitedBlocks.insert(block).second) {
      continue;
    }
    if (scanBlock(block, /*onlyBefore=*/false) || budgetExhausted) {
      continue;
    }
    for (llvm::BasicBlock *predecessor : llvm::predecessors(block)) {
      worklist.push_back(predecessor);
    }
  }
  if (budgetExhausted || conflict || reaching.empty()) {
    return nullptr;
  }
  // 强查找加固：单条到达写恰好起始于 frameOffset 时保留原兼容行为
  // （窄 store 的 zext 语义由上层 coerce 处理）；起始于 frameOffset 之
  // 前的更宽写必须完全覆盖目标槽，或是 SysV x86-64 80 位 long double
  // 的 10 字节写进入 16 字节对齐槽（[begin+10, begin+16) 为 ABI 填充
  // 尾），此时按相对字节偏移 frameOffset-begin 切片提取。起始于
  // frameOffset 之后的写绝不能冒充整槽值。写高半部的窄 store 在这套
  // 规则下仍被拒，绝不把低位误当目标槽值。多条到达写必须同起点且每
  // 条都完全覆盖整槽；其余一律冲突退回整槽 load。唯一的窄写例外：
  // 多条到达写同值（emit 的 conflict 已保证）、同起点 == frameOffset、
  // 且都是 1/2/4 字节整数窄写（x86-64 SysV 调用者把 int/short/char
  // 实参以窄 store 写进 8B 标量栈槽）——任一条到达路径上都没有覆盖
  // 整槽的写（否则它会先被 reverse scan 杀死、窄写不会出现在 reaching
  // 里），此时与单条窄写一样按 zext 交给上层 coerce。
  uint64_t relativeBytes = 0;
  if (reaching.size() == 1) {
    const int64_t begin = reaching.front().second.first;
    const int64_t end = reaching.front().second.second;
    const uint64_t storeSize = static_cast<uint64_t>(end - begin);
    if (begin == frameOffset) {
      relativeBytes = 0;
    } else if (begin < frameOffset && frameOffset < end) {
      llvm::Type *valueType =
          reaching.front().first->getValueOperand()->getType();
      const bool scalarIntOrFloat =
          valueType != nullptr && valueType->isSized() &&
          !valueType->isAggregateType() && !valueType->isVectorTy() &&
          (valueType->isIntegerTy() || valueType->isFloatingPointTy());
      const bool coversSlot = end >= wantedEnd;
      const bool paddedFp80Slot =
          storeSize == 10 && wantedEnd - begin <= 16;
      if (!scalarIntOrFloat || (!coversSlot && !paddedFp80Slot)) {
        return nullptr;
      }
      relativeBytes = static_cast<uint64_t>(frameOffset - begin);
    } else {
      return nullptr;
    }
  } else {
    const int64_t begin = reaching.front().second.first;
    bool coversSlot = true;
    bool sameOffsetNarrow = begin == frameOffset;
    for (const auto &entry : reaching) {
      if (entry.second.first != begin) {
        coversSlot = false;
        sameOffsetNarrow = false;
      }
      if (!(entry.second.first <= frameOffset &&
            entry.second.second >= wantedEnd)) {
        coversSlot = false;
      }
      if (!(entry.second.first == frameOffset &&
            entry.second.second > entry.second.first &&
            entry.second.second < wantedEnd)) {
        sameOffsetNarrow = false;
      }
    }
    // 窄写例外还要求值是 1/2/4 字节整数（emit 的 conflict 已保证多条
    // 到达写 value 操作数相同；同操作数必同宽度，只需查第一条）。
    llvm::Type *valueType =
        reaching.front().first->getValueOperand()->getType();
    const uint64_t frontStoreSize = static_cast<uint64_t>(
        reaching.front().second.second - reaching.front().second.first);
    const bool narrowInteger =
        valueType != nullptr && valueType->isIntegerTy() &&
        (frontStoreSize == 1 || frontStoreSize == 2 ||
         frontStoreSize == 4);
    if (!coversSlot && !(sameOffsetNarrow && narrowInteger)) {
      return nullptr;
    }
    relativeBytes = static_cast<uint64_t>(frameOffset - begin);
  }
  llvm::Value *value = reaching.front().first->getValueOperand();
  if (auto *definition = llvm::dyn_cast<llvm::Instruction>(value)) {
    // 到达写的值必须真的支配调用点，否则把它作为调用实参是非法 IR。
    if (definition->getParent() == nullptr ||
        !dominatorTree(*function).dominates(definition, &call)) {
      return nullptr;
    }
  }
  if (outRelativeBytes != nullptr) {
    *outRelativeBytes = relativeBytes;
  }
  return reaching.front().first;
}

// 把指针解析为相对动态 SP（spRoot + spConst）的字节偏移：穿透 pointer
// casts、GEP 常量字节偏移与 inttoptr，整数基底经仿射分解后必须与
// spRoot 是同一 SSA 值。
std::optional<int64_t> InterfaceRewriter::resolveDynamicSpAddress(
    llvm::Value *pointer, llvm::Value *spRoot, int64_t spConst,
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
      if ((delta > 0 &&
           gepOffset > std::numeric_limits<int64_t>::max() - delta) ||
          (delta < 0 &&
           gepOffset < std::numeric_limits<int64_t>::min() - delta)) {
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
  auto [root, constOffset] = nativeDecomposeAffineInt(current);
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

// 动态 SP 的到达写查找：有界反向 CFG（budget=256）。遇到任何中间
// 可分析调用立即停止该路径并整体失败（保守视为 clobber，绝不跨调用
// 窃取旧 push）；解析不到 SP 仿射基底、也非 NativeFrame 的未知 RAM
// store 同样整体失败。命中区间/同值/支配检查与 findStackStoreBefore
// 一致（含强查找加固）。
llvm::StoreInst *InterfaceRewriter::findDynamicStackStoreBefore(llvm::CallBase &call,
                                             llvm::Value *spValue,
                                             int64_t delta,
                                             uint64_t size) {
  llvm::Function *function = call.getFunction();
  if (function == nullptr || size == 0 || spValue == nullptr ||
      call.getParent() == nullptr) {
    return nullptr;
  }
  const llvm::DataLayout &layout = Module.getDataLayout();
  auto [spRoot, spConst] = nativeDecomposeAffineInt(spValue);
  const int64_t wantedEnd = delta + static_cast<int64_t>(size);
  NativeStackAddressAnalysis *analysis = stackAnalysis(*function);
  llvm::GlobalVariable *stackPointer =
      findNativeStackPointerGlobal(Module, Abi.StackPointer);
  llvm::SmallVector<std::pair<llvm::StoreInst *, std::pair<int64_t, int64_t>>,
                    8>
      reaching;
  llvm::SmallPtrSet<llvm::StoreInst *, 8> emitted;
  bool conflict = false;
  bool blocked = false;
  auto emit = [&](llvm::StoreInst *store, int64_t begin, int64_t end) {
    if (store == nullptr || !emitted.insert(store).second) {
      return;
    }
    if (!reaching.empty() &&
        reaching.front().first->getValueOperand() !=
            store->getValueOperand()) {
      conflict = true;
    }
    reaching.push_back({store, {begin, end}});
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
          emit(store, begin, end);
          if (begin <= delta && end >= wantedEnd) {
            return Path::Killed;
          }
        }
        continue;
      }
      if (stackPointer != nullptr &&
          store->getPointerOperand()->stripPointerCasts() ==
              stackPointer) {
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
      return Path::Blocked;
    }
    return Path::Open;
  };
  llvm::BasicBlock *initialBlock = call.getParent();
  Path initial = scanBlock(initialBlock, /*onlyBefore=*/true);
  if (initial == Path::Blocked) {
    blocked = true;
  }
  llvm::SmallVector<llvm::BasicBlock *, 32> worklist;
  llvm::SmallPtrSet<llvm::BasicBlock *, 32> visitedBlocks;
  if (!budgetExhausted && initial == Path::Open) {
    for (llvm::BasicBlock *predecessor : llvm::predecessors(initialBlock)) {
      worklist.push_back(predecessor);
    }
  }
  while (!worklist.empty() && !budgetExhausted) {
    llvm::BasicBlock *block = worklist.pop_back_val();
    if (block == nullptr || !visitedBlocks.insert(block).second) {
      continue;
    }
    Path path = scanBlock(block, /*onlyBefore=*/false);
    if (path == Path::Blocked) {
      blocked = true;
      continue;
    }
    if (path != Path::Open || budgetExhausted) {
      continue;
    }
    for (llvm::BasicBlock *predecessor : llvm::predecessors(block)) {
      worklist.push_back(predecessor);
    }
  }
  if (budgetExhausted || blocked || conflict || reaching.empty()) {
    return nullptr;
  }
  for (const auto &entry : reaching) {
    if (entry.second.first != delta) {
      return nullptr;
    }
  }
  if (reaching.size() > 1) {
    bool coversSlot = true;
    bool sameOffsetNarrow = true;
    for (const auto &entry : reaching) {
      if (!(entry.second.first <= delta &&
            entry.second.second >= wantedEnd)) {
        coversSlot = false;
      }
      // 同起点窄写例外（与静态 findStackStoreBefore 一致）：上
      // 面的 begin != delta 检查已保证同起点，这里要求每条都窄于
      // 整槽且非空；同值（conflict）与 1/2/4 字节整数由下面查。
      if (!(entry.second.second > entry.second.first &&
            entry.second.second < wantedEnd)) {
        sameOffsetNarrow = false;
      }
    }
    llvm::Type *valueType =
        reaching.front().first->getValueOperand()->getType();
    const uint64_t frontStoreSize = static_cast<uint64_t>(
        reaching.front().second.second - reaching.front().second.first);
    const bool narrowInteger =
        valueType != nullptr && valueType->isIntegerTy() &&
        (frontStoreSize == 1 || frontStoreSize == 2 ||
         frontStoreSize == 4);
    if (!coversSlot && !(sameOffsetNarrow && narrowInteger)) {
      return nullptr;
    }
  }
  llvm::Value *value = reaching.front().first->getValueOperand();
  if (auto *definition = llvm::dyn_cast<llvm::Instruction>(value)) {
    if (definition->getParent() == nullptr ||
        !dominatorTree(*function).dominates(definition, &call)) {
      return nullptr;
    }
  }
  return reaching.front().first;
}

// 动态 SP 的多写字节覆盖检查：有界反向 CFG 按字节掩码追踪
// [delta, delta+size) 的覆盖；中间可分析调用或未知非-NativeFrame
// store 处停止并失败。
bool InterfaceRewriter::canLoadDynamicStackSlotBefore(llvm::CallBase &call,
                                   llvm::Value *spValue, int64_t delta,
                                   uint64_t size) {
  llvm::Function *function = call.getFunction();
  if (function == nullptr || spValue == nullptr || size == 0 ||
      size > 64 || call.getParent() == nullptr) {
    return false;
  }
  const llvm::DataLayout &layout = Module.getDataLayout();
  auto [spRoot, spConst] = nativeDecomposeAffineInt(spValue);
  const int64_t wantedEnd = delta + static_cast<int64_t>(size);
  NativeStackAddressAnalysis *analysis = stackAnalysis(*function);
  llvm::GlobalVariable *stackPointer =
      findNativeStackPointerGlobal(Module, Abi.StackPointer);
  enum class Path { Open, Killed, Blocked };
  auto scanBlock = [&](llvm::BasicBlock *block, llvm::Instruction *before,
                       uint64_t &mask) -> Path {
    if (block == nullptr) {
      return Path::Blocked;
    }
    for (auto it = block->rbegin(); it != block->rend(); ++it) {
      llvm::Instruction &inst = *it;
      if (before != nullptr && !inst.comesBefore(before)) {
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
        int64_t overlapBegin = std::max(begin, delta);
        int64_t overlapEnd = std::min(end, wantedEnd);
        for (int64_t byte = overlapBegin; byte < overlapEnd; ++byte) {
          mask &= ~(1ULL << (byte - delta));
        }
        if (mask == 0) {
          return Path::Killed;
        }
        continue;
      }
      if (stackPointer != nullptr &&
          store->getPointerOperand()->stripPointerCasts() ==
              stackPointer) {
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
      return Path::Blocked;
    }
    return Path::Open;
  };
  const uint64_t initialMask =
      size == 64 ? ~0ULL : ((1ULL << size) - 1ULL);
  llvm::BasicBlock *initialBlock = call.getParent();
  uint64_t mask = initialMask;
  Path initial = scanBlock(initialBlock, &call, mask);
  if (initial == Path::Killed) {
    return true;
  }
  if (initial != Path::Open ||
      llvm::pred_begin(initialBlock) == llvm::pred_end(initialBlock)) {
    return false;
  }
  llvm::SmallVector<std::pair<llvm::BasicBlock *, uint64_t>, 32> worklist;
  std::set<std::pair<llvm::BasicBlock *, uint64_t>> visited;
  for (llvm::BasicBlock *predecessor : llvm::predecessors(initialBlock)) {
    worklist.push_back({predecessor, mask});
  }
  uint64_t budget = 256;
  while (!worklist.empty()) {
    if (budget == 0) {
      return false;
    }
    --budget;
    auto [block, stateMask] = worklist.pop_back_val();
    if (block == nullptr || !visited.insert({block, stateMask}).second) {
      continue;
    }
    uint64_t currentMask = stateMask;
    Path path = scanBlock(block, nullptr, currentMask);
    if (path == Path::Blocked) {
      return false;
    }
    if (path == Path::Killed) {
      continue;
    }
    if (llvm::pred_begin(block) == llvm::pred_end(block)) {
      return false;
    }
    for (llvm::BasicBlock *predecessor : llvm::predecessors(block)) {
      worklist.push_back({predecessor, currentMask});
    }
  }
  return true;
}

// 多前驱分支写 / 多条相邻 store 拼装的栈实参：沿调用点之前的反向 CFG
// 按字节掩码追踪 [frameOffset, frameOffset + size) 的覆盖情况。每条反向
// 路径上的重叠 store 清掉自己覆盖的字节；到达无前驱的入口块时仍有未覆盖
// 字节即失败。这样"左分支写 0x11 / 右分支写 0x22"或"两个 i64 store 拼
// i128"都能按实际内存内容安全回退成帧 load。
bool InterfaceRewriter::canLoadStackSlotFromFrameBefore(
    llvm::CallBase &call, int64_t frameOffset, uint64_t size,
    llvm::AllocaInst *&outFrame, llvm::AllocaInst *expectedFrame) {
  outFrame = nullptr;
  llvm::Function *function = call.getFunction();
  if (function == nullptr || size == 0 || size > 64 || frameOffset < 0) {
    return false;
  }
  std::optional<NativeCallsiteSpInfo> spInfo = readNativeCallsiteSpInfo(call);
  std::optional<std::pair<llvm::AllocaInst *, int64_t>> origin =
      spInfo && spInfo->Aligned ? alignedFrameOrigin(*function)
                                : nativeFrameOrigin(*function);
  if (!origin) {
    return false;
  }
  llvm::AllocaInst *frame = origin->first;
  if (frame == nullptr || origin->second > 0) {
    return false;
  }
  if (expectedFrame != nullptr && expectedFrame != frame) {
    return false;
  }
  int64_t frameSize = -origin->second;
  if (frameOffset > frameSize - static_cast<int64_t>(size)) {
    return false;
  }
  NativeStackAddressAnalysis *analysis = stackAnalysis(*function);
  if (analysis == nullptr || call.getParent() == nullptr) {
    return false;
  }
  const llvm::DataLayout &layout = Module.getDataLayout();
  const int64_t wantedEnd = frameOffset + static_cast<int64_t>(size);
  bool sawStore = false;
  auto scanBlock = [&](llvm::BasicBlock *block, llvm::Instruction *before,
                       uint64_t &mask) -> bool {
    if (block == nullptr) {
      return false;
    }
    for (auto it = block->rbegin(); it != block->rend(); ++it) {
      llvm::Instruction &inst = *it;
      if (before != nullptr && !inst.comesBefore(before)) {
        continue;
      }
      auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst);
      if (store == nullptr) {
        continue;
      }
      std::optional<NativeStackAddress> address =
          analysis->addressForPointer(store->getPointerOperand());
      if (!address || address->Kind != NativeStackAddressKind::NativeFrame ||
          address->Base != frame) {
        continue;
      }
      llvm::Type *valueType = store->getValueOperand()->getType();
      if (valueType == nullptr || !valueType->isSized()) {
        continue;
      }
      llvm::TypeSize storeTypeSize = layout.getTypeStoreSize(valueType);
      if (storeTypeSize.isScalable()) {
        continue;
      }
      uint64_t storeSize = storeTypeSize.getFixedValue();
      if (storeSize == 0 ||
          storeSize >
              static_cast<uint64_t>(std::numeric_limits<int64_t>::max())) {
        continue;
      }
      int64_t begin = address->Offset;
      int64_t end = 0;
      if (__builtin_add_overflow(begin, static_cast<int64_t>(storeSize),
                                 &end)) {
        continue;
      }
      if (begin >= wantedEnd || frameOffset >= end) {
        continue;
      }
      sawStore = true;
      int64_t overlapBegin = std::max(begin, frameOffset);
      int64_t overlapEnd = std::min(end, wantedEnd);
      for (int64_t byte = overlapBegin; byte < overlapEnd; ++byte) {
        mask &= ~(1ULL << (byte - frameOffset));
      }
      if (mask == 0) {
        return true;
      }
    }
    return false;
  };

  const uint64_t initialMask =
      size == 64 ? ~0ULL : ((1ULL << size) - 1ULL);
  llvm::BasicBlock *initialBlock = call.getParent();
  uint64_t mask = initialMask;
  if (scanBlock(initialBlock, &call, mask)) {
    outFrame = frame;
    return sawStore;
  }
  if (predecessors(initialBlock).empty()) {
    return false;
  }
  llvm::SmallVector<std::pair<llvm::BasicBlock *, uint64_t>, 32> worklist;
  std::set<std::pair<llvm::BasicBlock *, uint64_t>> visited;
  for (llvm::BasicBlock *predecessor : predecessors(initialBlock)) {
    worklist.push_back({predecessor, mask});
  }
  unsigned budget = 512;
  while (!worklist.empty()) {
    if (budget == 0) {
      return false;
    }
    --budget;
    auto [block, stateMask] = worklist.pop_back_val();
    if (block == nullptr || !visited.insert({block, stateMask}).second) {
      continue;
    }
    uint64_t currentMask = stateMask;
    if (scanBlock(block, nullptr, currentMask)) {
      continue;
    }
    if (predecessors(block).empty()) {
      return false;
    }
    for (llvm::BasicBlock *predecessor : predecessors(block)) {
      worklist.push_back({predecessor, currentMask});
    }
  }
  if (!sawStore) {
    return false;
  }
  outFrame = frame;
  return true;
}

bool InterfaceRewriter::stackValueFitsSlot(llvm::Value *value,
                        const NativeSignatureSlot &slot) {
  llvm::Type *target = slotType(slot);
  if (value == nullptr || target == nullptr || !value->getType()->isSized() ||
      !target->isSized()) {
    return false;
  }
  if (value->getType() == target) {
    return true;
  }
  unsigned valueBits = value->getType()->getScalarSizeInBits();
  unsigned targetBits = target->getScalarSizeInBits();
  bool valueInteger = value->getType()->isIntegerTy();
  bool targetInteger = target->isIntegerTy();
  if (valueInteger && targetInteger) {
    return true;
  }
  return valueBits == targetBits &&
         ((valueInteger && target->isFloatingPointTy()) ||
          (value->getType()->isFloatingPointTy() && targetInteger));
}

llvm::Value *InterfaceRewriter::coerceStackValue(llvm::IRBuilder<> &builder, llvm::Value *value,
                              llvm::Type *target, llvm::Twine name) {
  if (value == nullptr || target == nullptr) {
    return nullptr;
  }
  if (value->getType() == target) {
    return value;
  }
  if (value->getType()->isIntegerTy() && target->isIntegerTy()) {
    return builder.CreateZExtOrTrunc(value, target, name);
  }
  if (value->getType()->isIntegerTy() &&
      target->isFloatingPointTy() &&
      value->getType()->getScalarSizeInBits() ==
          target->getScalarSizeInBits()) {
    return builder.CreateBitCast(value, target, name);
  }
  if (value->getType()->isFloatingPointTy() && target->isIntegerTy() &&
      value->getType()->getScalarSizeInBits() ==
          target->getScalarSizeInBits()) {
    return builder.CreateBitCast(value, target, name);
  }
  return nullptr;
}

llvm::StoreInst *InterfaceRewriter::stackStoreForSlot(
    llvm::CallBase &call, const NativeSignatureSlot &slot,
    int64_t &frameOffset, uint64_t &size, uint64_t *outRelativeBytes,
    llvm::AllocaInst **outFrame) {
  if (outRelativeBytes != nullptr) {
    *outRelativeBytes = 0;
  }
  if (outFrame != nullptr) {
    *outFrame = nullptr;
  }
  std::optional<std::pair<llvm::AllocaInst *, int64_t>> frameSlot =
      callerFrameSlotForStackSlot(call, slot);
  if (!frameSlot) {
    return nullptr;
  }
  frameOffset = frameSlot->second;
  if (outFrame != nullptr) {
    *outFrame = frameSlot->first;
  }
  size = slot.StackSize;
  if (size == 0) {
    llvm::Type *type = slotType(slot);
    if (type == nullptr || !type->isSized()) {
      return nullptr;
    }
    llvm::TypeSize typeSize =
        Module.getDataLayout().getTypeStoreSize(type);
    if (typeSize.isScalable()) {
      return nullptr;
    }
    size = typeSize.getFixedValue();
  }
  if (llvm::Function *function = call.getFunction()) {
    std::optional<std::pair<llvm::AllocaInst *, int64_t>> aligned =
        alignedFrameOrigin(*function);
    if (aligned && frameSlot->first != nullptr &&
        aligned->first == frameSlot->first) {
      if (aligned->second >= 0) {
        return nullptr;
      }
      int64_t frameSize = -aligned->second;
      if (frameOffset < 0 || size > static_cast<uint64_t>(frameSize) ||
          frameOffset > frameSize - static_cast<int64_t>(size)) {
        return nullptr;
      }
    }
  }
  if (size == 0) {
    return nullptr;
  }
  return findStackStoreBefore(call, frameOffset, size, outRelativeBytes,
                              frameSlot->first);
}

// 动态 SP 调用点的槽信息：锚点 SP 值 + 相对调用点 SP 的字节 delta +
// 槽大小。命中 CallsiteSpByOwner 才返回 true。
bool InterfaceRewriter::dynamicSpForSlot(llvm::CallBase &call, const NativeSignatureSlot &slot,
                      llvm::Value *&spValue, int64_t &delta,
                      uint64_t &size) {
  auto it = CallsiteSpByOwner.find(&call);
  if (it == CallsiteSpByOwner.end() || it->second == nullptr) {
    return false;
  }
  std::optional<std::pair<llvm::Value *, uint64_t>> spInfo =
      parseNativeCallsiteSp(*it->second);
  if (!spInfo || spInfo->first == nullptr) {
    return false;
  }
  spValue = spInfo->first;
  // 尾调用（jmp）不压返回地址：callee 栈形参相对调用点 SP 的偏移就是
  // slot.StackOffset，不能减 ABI.StackShift。
  const auto *callInst = llvm::dyn_cast<llvm::CallInst>(&call);
  const bool isTailCall = callInst != nullptr && callInst->isTailCall();
  std::optional<int64_t> deltaValue =
      stackOffsetToCallerDelta(slot.StackOffset, Abi.StackShift, isTailCall);
  if (!deltaValue) {
    return false;
  }
  delta = *deltaValue;
  size = slot.StackSize;
  if (size == 0) {
    llvm::Type *type = slotType(slot);
    if (type == nullptr || !type->isSized()) {
      return false;
    }
    size = Module.getDataLayout().getTypeStoreSize(type).getFixedValue();
  }
  return size != 0;
}

// 从合并后的栈形参里取出一次访问所需的字节片段（小端）：先按相对字节
// 偏移右移，再截到访问类型。访问比槽窄时截断，相同宽度时直接复用。
llvm::Value *InterfaceRewriter::extractStackSlotValue(llvm::IRBuilder<> &builder,
                                   llvm::Value *argument,
                                   uint64_t relativeBytes,
                                   llvm::Type *accessType,
                                   llvm::StringRef name) {
  if (argument == nullptr || accessType == nullptr ||
      !accessType->isSized()) {
    return nullptr;
  }
  llvm::Type *argType = argument->getType();
  if (!argType->isSized()) {
    return nullptr;
  }
  if (relativeBytes == 0 && argType == accessType) {
    return argument;
  }
  unsigned accessBits = accessType->getScalarSizeInBits();
  unsigned argBits = argType->getScalarSizeInBits();
  if (accessBits == 0 || argBits == 0) {
    return nullptr;
  }
  llvm::Type *argIntType =
      llvm::IntegerType::get(accessType->getContext(), argBits);
  llvm::Value *bits = argument;
  if (!argType->isIntegerTy()) {
    if (!argType->isFloatingPointTy()) {
      return nullptr;
    }
    bits = builder.CreateBitCast(argument, argIntType,
                                 name + ".bits");
  }
  if (relativeBytes != 0) {
    uint64_t shift = relativeBytes * 8;
    if (shift >= argBits) {
      return nullptr;
    }
    bits = builder.CreateLShr(bits,
                              llvm::ConstantInt::get(argIntType, shift),
                              name + ".shr");
  }
  if (accessType->isIntegerTy()) {
    if (accessBits == argBits) {
      return bits;
    }
    if (accessBits > argBits) {
      return builder.CreateZExt(bits, accessType, name + ".zext");
    }
    return builder.CreateTrunc(bits, accessType, name + ".trunc");
  }
  if (accessType->isFloatingPointTy()) {
    if (accessBits > argBits) {
      return nullptr;
    }
    llvm::Value *narrow = bits;
    if (accessBits != argBits) {
      llvm::Type *accessIntType =
          llvm::IntegerType::get(accessType->getContext(), accessBits);
      narrow =
          builder.CreateTrunc(bits, accessIntType, name + ".trunc");
    }
    return builder.CreateBitCast(narrow, accessType, name + ".cast");
  }
  return nullptr;
}

bool InterfaceRewriter::canReadStackSlotBefore(llvm::CallBase &call,
                            const NativeSignatureSlot &slot) {
  llvm::Value *spValue = nullptr;
  int64_t delta = 0;
  uint64_t dynamicSize = 0;
  if (dynamicSpForSlot(call, slot, spValue, delta, dynamicSize)) {
    if (llvm::StoreInst *store =
            findDynamicStackStoreBefore(call, spValue, delta, dynamicSize)) {
      return stackValueFitsSlot(store->getValueOperand(), slot);
    }
    return canLoadDynamicStackSlotBefore(call, spValue, delta,
                                         dynamicSize);
  }
  int64_t frameOffset = 0;
  uint64_t size = 0;
  uint64_t relativeBytes = 0;
  llvm::AllocaInst *expectedFrame = nullptr;
  llvm::StoreInst *store =
      stackStoreForSlot(call, slot, frameOffset, size, &relativeBytes,
                        &expectedFrame);
  if (store != nullptr) {
    if (relativeBytes == 0) {
      return stackValueFitsSlot(store->getValueOperand(), slot);
    }
    // 更宽写的高半段切片：只能经 extractStackSlotValue 按相对字节偏移
    // 提取（lshr + trunc/zext），绝不能走 coerce 的低位截断。
    llvm::Type *valTy = store->getValueOperand()->getType();
    llvm::Type *dstTy = slotType(slot);
    if (valTy == nullptr || dstTy == nullptr || !valTy->isSized() ||
        !dstTy->isSized() || valTy->isAggregateType() ||
        dstTy->isAggregateType() || valTy->isVectorTy() ||
        dstTy->isVectorTy() ||
        !(valTy->isIntegerTy() || valTy->isFloatingPointTy()) ||
        !(dstTy->isIntegerTy() || dstTy->isFloatingPointTy())) {
      return false;
    }
    if (!(relativeBytes * 8 < valTy->getScalarSizeInBits())) {
      return false;
    }
    if (dstTy->isFloatingPointTy() &&
        dstTy->getScalarSizeInBits() > valTy->getScalarSizeInBits()) {
      return false;
    }
    return true;
  }
  // 单支配 store 快速路径失败（多前驱不同值 / 多 store 拼装）时，只要
  // 调用点之前的每条路径都完整覆盖了槽字节，就可以从帧里 load 当前值。
  llvm::AllocaInst *frame = nullptr;
  return size != 0 &&
         canLoadStackSlotFromFrameBefore(call, frameOffset, size, frame,
                                         expectedFrame);
}

// 剩余（未重写）call_in 的回写防呆：值本身就是同一寄存器的入口读
// （未改动的 entry 边界节点，或 entry 已替换成的 load / partial_read）时，
// `store (load @REG), @REG` 是自读写回，没有任何语义，直接丢掉。
bool InterfaceRewriter::valueIsSameRegisterEntryRead(llvm::Value *value,
                                  llvm::GlobalVariable *global) const {
  if (value == nullptr || global == nullptr) {
    return false;
  }
  if (auto *call = llvm::dyn_cast<llvm::CallInst>(value)) {
    if (std::optional<NativeRegisterBoundaryInfo> info =
            parseNativeRegisterBoundary(*call);
        info && info->Kind == NativeRegisterBoundaryKind::Entry &&
        info->Global == global) {
      return true;
    }
    if (std::optional<NativeRegisterPartialReadInfo> info =
            parseNativeRegisterPartialRead(*call);
        info && info->Global == global) {
      return true;
    }
    return false;
  }
  if (auto *load = llvm::dyn_cast<llvm::LoadInst>(value)) {
    return load->getPointerOperand()->stripPointerCasts() == global;
  }
  return false;
}

void InterfaceRewriter::rewriteBodies() {
  for (llvm::Function &function : Module) {
    if (function.isDeclaration()) {
      continue;
    }
    rewriteBody(function);
  }
}

void InterfaceRewriter::rewriteStackParamLoads(llvm::Function &function,
                           const SignatureShape &shape) {
  bool hasStackParam = false;
  for (const NativeSignatureSlot &slot : shape.Params) {
    if (slot.Kind == NativeSignatureSlotKind::IntegerStack ||
        slot.Kind == NativeSignatureSlotKind::FloatStack) {
      hasStackParam = true;
      break;
    }
  }
  if (!hasStackParam) {
    return;
  }
  NativeStackAddressAnalysis *analysis = stackAnalysis(function);
  if (analysis == nullptr) {
    return;
  }
  const llvm::DataLayout &layout = Module.getDataLayout();
  std::vector<StackSlotAccess> accesses;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    llvm::Value *pointer = nullptr;
    llvm::Type *type = nullptr;
    bool isStore = false;
    if (auto *load = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
      if (!load->getType()->isSized()) {
        continue;
      }
      pointer = load->getPointerOperand();
      type = load->getType();
    } else if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
      if (!store->getValueOperand()->getType()->isSized()) {
        continue;
      }
      pointer = store->getPointerOperand();
      type = store->getValueOperand()->getType();
      isStore = true;
    } else {
      continue;
    }
    std::optional<NativeStackAddress> address =
        analysis->addressForPointer(pointer);
    if (!address ||
        address->Kind != NativeStackAddressKind::EntryStackPointer ||
        address->Offset < 0) {
      continue;
    }
    llvm::TypeSize storeSize = layout.getTypeStoreSize(type);
    if (storeSize.isScalable()) {
      continue;
    }
    uint64_t size = storeSize.getFixedValue();
    if (size == 0) {
      continue;
    }
    accesses.push_back(StackSlotAccess{&inst,
                                       static_cast<uint64_t>(address->Offset),
                                       size, isStore});
  }
  // 取地址逃逸的入口栈参数：只看 load/store 指针操作数会漏掉
  // `add %RSP.entry, 32` 作为 call 实参这类叶级逃逸——callee 通过它
  // 原地改字段后，后续 load 若仍读未更新的入口形参就是误编译。收集
  // 所有解析到 EntrySP+off（off>=0）的整数/指针值的叶级 Use，落入
  // 任一栈形参槽的逃逸统一改到入口的连续局部缓冲上（字段相对偏移
  // 与 ABI 一致）；落在槽外（如返回地址+0）的逃逸绝不改写。
  {
    struct StackSlotInfo {
      const NativeSignatureSlot *Slot = nullptr;
      llvm::Argument *Argument = nullptr;
      uint64_t Offset = 0;
      uint64_t End = 0;
    };
    struct AddressEscape {
      llvm::Use *U = nullptr;
      llvm::Instruction *User = nullptr;
      uint64_t Offset = 0;
    };
    auto resolveEntryAddress =
        [&](llvm::Value *value) -> std::optional<NativeStackAddress> {
      if (value == nullptr) {
        return std::nullopt;
      }
      if (value->getType()->isPointerTy()) {
        return analysis->addressForPointer(value);
      }
      if (value->getType()->isIntegerTy()) {
        return analysis->addressForIntegerValue(value);
      }
      return std::nullopt;
    };
    auto isEntryAddress = [&](llvm::Value *value,
                              uint64_t &offset) -> bool {
      std::optional<NativeStackAddress> address =
          resolveEntryAddress(value);
      if (!address ||
          address->Kind != NativeStackAddressKind::EntryStackPointer ||
          address->Offset < 0) {
        return false;
      }
      offset = static_cast<uint64_t>(address->Offset);
      return true;
    };

    std::vector<StackSlotInfo> slotInfos;
    unsigned slotParamIndex = 0;
    for (const NativeSignatureSlot &slot : shape.Params) {
      llvm::Argument *argument =
          slotParamIndex < function.arg_size()
              ? function.getArg(slotParamIndex)
              : nullptr;
      ++slotParamIndex;
      if (slot.Kind != NativeSignatureSlotKind::IntegerStack &&
          slot.Kind != NativeSignatureSlotKind::FloatStack) {
        continue;
      }
      if (argument == nullptr) {
        continue;
      }
      uint64_t slotSize = slot.StackSize;
      if (slotSize == 0) {
        llvm::Type *type = slotType(slot);
        if (type == nullptr || !type->isSized()) {
          continue;
        }
        llvm::TypeSize slotTypeSize = layout.getTypeStoreSize(type);
        if (slotTypeSize.isScalable()) {
          continue;
        }
        slotSize = slotTypeSize.getFixedValue();
      }
      if (slotSize == 0) {
        continue;
      }
      slotInfos.push_back(StackSlotInfo{&slot, argument, slot.StackOffset,
                                        slot.StackOffset + slotSize});
    }

    if (!slotInfos.empty()) {
      std::vector<AddressEscape> escapes;
      for (llvm::Instruction &inst : llvm::instructions(function)) {
        uint64_t off = 0;
        if (!isEntryAddress(&inst, off)) {
          continue;
        }
        for (llvm::Use &use : inst.uses()) {
          auto *userInst =
              llvm::dyn_cast<llvm::Instruction>(use.getUser());
          if (userInst == nullptr) {
            continue;
          }
          // 已归入 accesses 的 load/store 指针操作数不是叶级逃逸。
          if (auto *load = llvm::dyn_cast<llvm::LoadInst>(userInst)) {
            if (load->getPointerOperand() == use.get() &&
                use.getOperandNo() == 0) {
              continue;
            }
          } else if (auto *store =
                         llvm::dyn_cast<llvm::StoreInst>(userInst)) {
            if (store->getPointerOperand() == use.get() &&
                use.getOperandNo() == 1) {
              continue;
            }
          }
          // 纯地址传递用户（且自身仍解析到 EntrySP）不是叶级逃逸：
          // 它的用户会在扫描该用户指令时被单独判定。
          bool pureAddressUser = false;
          if (llvm::isa<llvm::IntToPtrInst>(userInst) ||
              llvm::isa<llvm::PtrToIntInst>(userInst) ||
              llvm::isa<llvm::BitCastInst>(userInst) ||
              llvm::isa<llvm::AddrSpaceCastInst>(userInst) ||
              llvm::isa<llvm::GetElementPtrInst>(userInst) ||
              (llvm::isa<llvm::BinaryOperator>(userInst) &&
               (userInst->getOpcode() == llvm::Instruction::Add ||
                userInst->getOpcode() == llvm::Instruction::Sub))) {
            uint64_t ignored = 0;
            pureAddressUser = isEntryAddress(userInst, ignored);
          }
          if (pureAddressUser) {
            continue;
          }
          llvm::Type *usedType = use.get()->getType();
          if (!usedType->isPointerTy() && !usedType->isIntegerTy()) {
            continue;
          }
          escapes.push_back(AddressEscape{&use, userInst, off});
        }
      }

      uint64_t minOffset = slotInfos.front().Offset;
      uint64_t maxEnd = slotInfos.front().End;
      for (const StackSlotInfo &info : slotInfos) {
        minOffset = std::min(minOffset, info.Offset);
        maxEnd = std::max(maxEnd, info.End);
      }
      std::vector<AddressEscape> matchedEscapes;
      for (const AddressEscape &escape : escapes) {
        for (const StackSlotInfo &info : slotInfos) {
          if (escape.Offset >= info.Offset && escape.Offset < info.End) {
            matchedEscapes.push_back(escape);
            break;
          }
        }
      }
      const uint64_t spanBytes =
          maxEnd > minOffset ? maxEnd - minOffset : 0;
      bool crossingStore = false;
      for (const StackSlotAccess &access : accesses) {
        if (!access.IsStore) {
          continue;
        }
        const uint64_t accessEnd = access.Offset + access.Size;
        bool overlaps = access.Offset < maxEnd && minOffset < accessEnd;
        bool contained =
            access.Offset >= minOffset && accessEnd <= maxEnd;
        if (overlaps && !contained) {
          crossingStore = true;
          break;
        }
      }
      if (!matchedEscapes.empty() && spanBytes > 0 &&
          spanBytes <= 65536 && !crossingStore) {
        llvm::BasicBlock &entryBlock = function.getEntryBlock();
        llvm::IRBuilder<> entryBuilder(&entryBlock, entryBlock.begin());
        llvm::AllocaInst *local = entryBuilder.CreateAlloca(
            llvm::ArrayType::get(llvm::Type::getInt8Ty(Module.getContext()),
                                 spanBytes),
            nullptr, "stack_params.local");
        local->setAlignment(llvm::Align(16));
        auto *i8Type = llvm::Type::getInt8Ty(Module.getContext());
        auto *i64Type = llvm::Type::getInt64Ty(Module.getContext());
        auto localPointerAt = [&](llvm::IRBuilder<> &builder,
                                  uint64_t absoluteOffset,
                                  llvm::Twine name) -> llvm::Value * {
          uint64_t relative = absoluteOffset - minOffset;
          if (relative == 0) {
            return local;
          }
          return builder.CreateInBoundsGEP(
              i8Type, local,
              llvm::ConstantInt::get(i64Type, relative), name);
        };
        for (const StackSlotInfo &info : slotInfos) {
          llvm::Value *pointer = localPointerAt(
              entryBuilder, info.Offset, "stack_params.local.slot.ptr");
          llvm::StoreInst *store =
              entryBuilder.CreateStore(info.Argument, pointer);
          uint64_t relative = info.Offset - minOffset;
          unsigned align =
              layout.getABITypeAlign(info.Argument->getType()).value();
          if (relative != 0 && align != 0 && relative % align != 0) {
            store->setAlignment(llvm::Align(1));
          }
        }
        for (const StackSlotAccess &access : accesses) {
          const uint64_t accessEnd = access.Offset + access.Size;
          if (access.Inst == nullptr ||
              access.Inst->getParent() == nullptr ||
              access.Offset < minOffset || accessEnd > maxEnd) {
            continue;
          }
          uint64_t relative = access.Offset - minOffset;
          llvm::IRBuilder<> builder(access.Inst);
          llvm::Value *pointer = localPointerAt(
              builder, access.Offset, "stack_params.local.ptr");
          access.Inst->setOperand(access.IsStore ? 1 : 0, pointer);
          if (relative != 0) {
            if (auto *load =
                    llvm::dyn_cast<llvm::LoadInst>(access.Inst)) {
              if (relative % load->getAlign().value() != 0) {
                load->setAlignment(llvm::Align(1));
              }
            } else if (auto *store =
                           llvm::dyn_cast<llvm::StoreInst>(access.Inst)) {
              if (relative % store->getAlign().value() != 0) {
                store->setAlignment(llvm::Align(1));
              }
            }
          }
        }
        for (const AddressEscape &escape : matchedEscapes) {
          llvm::Type *origType = escape.U->get()->getType();
          llvm::IRBuilder<> builder(escape.User);
          if (auto *phi = llvm::dyn_cast<llvm::PHINode>(escape.User)) {
            llvm::BasicBlock *predecessor =
                phi->getIncomingBlock(escape.U->getOperandNo());
            if (predecessor == nullptr ||
                predecessor->getTerminator() == nullptr) {
              continue;
            }
            builder.SetInsertPoint(predecessor->getTerminator());
          }
          llvm::Value *gep = builder.CreateInBoundsGEP(
              i8Type, local,
              llvm::ConstantInt::get(i64Type,
                                     escape.Offset - minOffset),
              "stack_params.local.escape.ptr");
          if (origType->isPointerTy()) {
            escape.U->set(gep);
          } else if (origType->isIntegerTy()) {
            llvm::Value *cast =
                builder.CreatePtrToInt(gep, origType,
                                       "stack_params.local.escape.int");
            escape.U->set(cast);
          }
        }
        return;
      }
    }
  }
  if (accesses.empty()) {
    return;
  }

  llvm::DenseMap<unsigned, bool> onlyAddressSpaceCache;
  auto onlyAddressSpace = [&](unsigned addressSpace) {
    auto [it, inserted] =
        onlyAddressSpaceCache.try_emplace(addressSpace, false);
    if (inserted) {
      it->second = functionUsesOnlyAddressSpace(function, addressSpace);
    }
    return it->second;
  };
  unsigned paramIndex = 0;
  for (const NativeSignatureSlot &slot : shape.Params) {
    llvm::Argument *argument =
        paramIndex < function.arg_size() ? function.getArg(paramIndex)
                                         : nullptr;
    ++paramIndex;
    if (slot.Kind != NativeSignatureSlotKind::IntegerStack &&
        slot.Kind != NativeSignatureSlotKind::FloatStack) {
      continue;
    }
    if (argument == nullptr) {
      continue;
    }
    uint64_t slotSize = slot.StackSize;
    if (slotSize == 0) {
      llvm::Type *type = slotType(slot);
      if (type == nullptr || !type->isSized()) {
        continue;
      }
      llvm::TypeSize slotTypeSize = layout.getTypeStoreSize(type);
      if (slotTypeSize.isScalable()) {
        continue;
      }
      slotSize = slotTypeSize.getFixedValue();
    }
    if (slotSize == 0) {
      continue;
    }
    const uint64_t slotEnd = slot.StackOffset + slotSize;
    std::vector<size_t> contained;
    bool mutated = false;
    bool unsafe = false;
    for (size_t index = 0; index < accesses.size(); ++index) {
      const StackSlotAccess &access = accesses[index];
      const uint64_t accessEnd = access.Offset + access.Size;
      bool overlaps =
          access.Offset < slotEnd && slot.StackOffset < accessEnd;
      if (!overlaps) {
        continue;
      }
      bool isContained = access.Offset >= slot.StackOffset &&
                         accessEnd <= slotEnd;
      if (!isContained) {
        // 跨槽 store 不能只改到局部 alloca：它还会写槽外字节。
        if (access.IsStore) {
          unsafe = true;
          break;
        }
        continue;
      }
      contained.push_back(index);
      if (access.IsStore) {
        mutated = true;
      }
    }
    if (contained.empty()) {
      continue;
    }
    std::string slotName =
        slot.AbiName.empty() ? "stack.local" : slot.AbiName;
    if (unsafe) {
      llvm::BasicBlock &entryBlock = function.getEntryBlock();
      if (llvm::pred_empty(&entryBlock)) {
        auto storeTargetsLocalAlloca = [&](llvm::StoreInst &store) {
          llvm::Type *valueType = store.getValueOperand()->getType();
          if (valueType == nullptr || !valueType->isSized()) {
            return false;
          }
          llvm::TypeSize storeTypeSize = layout.getTypeStoreSize(valueType);
          if (storeTypeSize.isScalable() ||
              storeTypeSize.getFixedValue() == 0) {
            return false;
          }
          uint64_t storeSize = storeTypeSize.getFixedValue();
          llvm::Value *pointer = store.getPointerOperand();
          if (std::optional<std::pair<llvm::AllocaInst *, int64_t>> frameSlot =
                  resolveNativeFrameConstantOffset(pointer, layout,
                                                   /*includeAligned=*/true,
                                                   /*includeShadow=*/false)) {
            if (frameSlot->second < 0) {
              return false;
            }
            llvm::AllocaInst *frame = frameSlot->first;
            if (frame == nullptr || frame->getFunction() != &function ||
                store.getPointerAddressSpace() != frame->getAddressSpace() ||
                !(onlyAddressSpace(frame->getAddressSpace()) ||
                  valueExpressionStaysInAddressSpace(
                      pointer, frame->getAddressSpace()))) {
              return false;
            }
            std::optional<llvm::TypeSize> frameSize =
                frame->getAllocationSize(layout);
            if (!frameSize || !frameSize->isFixed()) {
              return false;
            }
            uint64_t slotBegin = static_cast<uint64_t>(frameSlot->second);
            uint64_t slotEnd = 0;
            if (__builtin_add_overflow(slotBegin, storeSize, &slotEnd)) {
              return false;
            }
            if (slotEnd > frameSize->getFixedValue()) {
              return false;
            }
            return true;
          }
          auto *alloca =
              llvm::dyn_cast<llvm::AllocaInst>(pointer->stripPointerCasts());
          if (alloca == nullptr || alloca->getFunction() != &function ||
              alloca->getName().starts_with("notdec_stack.shadow")) {
            return false;
          }
          if (store.getPointerAddressSpace() != alloca->getAddressSpace() ||
              !(onlyAddressSpace(alloca->getAddressSpace()) ||
                valueExpressionStaysInAddressSpace(
                    pointer, alloca->getAddressSpace()))) {
            return false;
          }
          std::optional<llvm::TypeSize> allocSize =
              alloca->getAllocationSize(layout);
          if (!allocSize || !allocSize->isFixed() ||
              storeSize > allocSize->getFixedValue()) {
            return false;
          }
          return true;
        };
        bool hasSlotLoadInEntry = false;
        bool slotLoadAddressSpacesUniform = true;
        unsigned slotLoadAddressSpace = 0;
        for (size_t index : contained) {
          const StackSlotAccess &access = accesses[index];
          if (access.IsStore || access.Inst == nullptr ||
              access.Inst->getParent() != &entryBlock) {
            continue;
          }
          auto *load = llvm::dyn_cast<llvm::LoadInst>(access.Inst);
          if (load == nullptr || load->isVolatile() || load->isAtomic()) {
            continue;
          }
          if (!hasSlotLoadInEntry) {
            hasSlotLoadInEntry = true;
            slotLoadAddressSpace = load->getPointerAddressSpace();
          } else if (slotLoadAddressSpace !=
                     load->getPointerAddressSpace()) {
            slotLoadAddressSpacesUniform = false;
          }
        }
        llvm::Instruction *firstBarrier = nullptr;
        for (llvm::Instruction &inst : entryBlock) {
          if (llvm::isa<llvm::AtomicRMWInst>(&inst) ||
              llvm::isa<llvm::AtomicCmpXchgInst>(&inst) ||
              llvm::isa<llvm::FenceInst>(&inst)) {
            firstBarrier = &inst;
            break;
          }
          if (auto *call = llvm::dyn_cast<llvm::CallBase>(&inst)) {
            if (parseNativeRegisterBoundary(*call).has_value() ||
                parseNativeRegisterPartialRead(*call).has_value() ||
                parseNativeRegisterPartialWrite(*call).has_value() ||
                parseNativeCallsiteSp(*call).has_value() ||
                isNativeFrameKeepCall(*call) ||
                llvm::isa<llvm::DbgInfoIntrinsic>(&inst)) {
              continue;
            }
            firstBarrier = &inst;
            break;
          }
          if (auto *store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
            if (store->isVolatile() || store->isAtomic()) {
              firstBarrier = store;
              break;
            }
            if (nativeRegisterGlobalFromPointer(
                    store->getPointerOperand()) != nullptr) {
              continue;
            }
            if (storeTargetsLocalAlloca(*store)) {
              continue;
            }
            bool storeAddressSpaceAllowed =
                store->getPointerAddressSpace() == 0 ||
                (hasSlotLoadInEntry && slotLoadAddressSpacesUniform &&
                 store->getPointerAddressSpace() == slotLoadAddressSpace);
            bool provenDisjointEntryStackStore = false;
            if (storeAddressSpaceAllowed &&
                (onlyAddressSpace(store->getPointerAddressSpace()) ||
                 valueExpressionStaysInAddressSpace(
                     store->getPointerOperand(),
                     store->getPointerAddressSpace()))) {
              std::optional<NativeStackAddress> address =
                  analysis->addressForPointer(store->getPointerOperand());
              if (address &&
                  address->Kind ==
                      NativeStackAddressKind::EntryStackPointer &&
                  address->Offset >= 0 &&
                  slot.StackOffset <=
                      static_cast<uint64_t>(
                          std::numeric_limits<int64_t>::max())) {
                llvm::Type *valueType = store->getValueOperand()->getType();
                if (valueType != nullptr && valueType->isSized()) {
                  llvm::TypeSize storeSize =
                      layout.getTypeStoreSize(valueType);
                  if (!storeSize.isScalable() &&
                      storeSize.getFixedValue() > 0 &&
                      storeSize.getFixedValue() <=
                          static_cast<uint64_t>(
                              std::numeric_limits<int64_t>::max()) &&
                      !nativeByteRangesOverlap(
                          address->Offset, storeSize.getFixedValue(),
                          static_cast<int64_t>(slot.StackOffset), slotSize)) {
                    provenDisjointEntryStackStore = true;
                  }
                }
              }
            }
            if (provenDisjointEntryStackStore) {
              continue;
            }
            firstBarrier = store;
            break;
          }
          if (inst.mayWriteToMemory()) {
            firstBarrier = &inst;
            break;
          }
        }
        for (size_t index : contained) {
          StackSlotAccess &access = accesses[index];
          if (access.IsStore || access.Inst == nullptr ||
              access.Inst->getParent() == nullptr) {
            continue;
          }
          auto *load = llvm::cast<llvm::LoadInst>(access.Inst);
          if (load->getParent() != &entryBlock || load->isVolatile() ||
              load->isAtomic()) {
            continue;
          }
          if (firstBarrier != nullptr &&
              !load->comesBefore(firstBarrier)) {
            continue;
          }
          llvm::IRBuilder<> builder(load);
          llvm::Value *value = extractStackSlotValue(
              builder, argument, access.Offset - slot.StackOffset,
              load->getType(), slotName + ".load");
          if (value == nullptr) {
            continue;
          }
          load->replaceAllUsesWith(value);
          load->eraseFromParent();
          access.Inst = nullptr;
        }
      }
      continue;
    }
    if (!mutated) {
      for (size_t index : contained) {
        StackSlotAccess &access = accesses[index];
        if (access.IsStore || access.Inst == nullptr ||
            access.Inst->getParent() == nullptr) {
          continue;
        }
        auto *load = llvm::cast<llvm::LoadInst>(access.Inst);
        llvm::IRBuilder<> builder(load);
        llvm::Value *value = extractStackSlotValue(
            builder, argument, access.Offset - slot.StackOffset,
            load->getType(), slotName + ".load");
        if (value == nullptr) {
          continue;
        }
        load->replaceAllUsesWith(value);
        load->eraseFromParent();
        access.Inst = nullptr;
      }
      continue;
    }
    // 被原地修改的入口栈参数槽：入口处 local alloca 承载形参初始值，再把
    // 区间内所有 load/store 改到这个局部对象。后续 InstCombine 会把
    // store->load 前向成 SSA，既保留“修改后值”的语义，也彻底去掉
    // %RSP.entry 的使用者。
    llvm::BasicBlock &entryBlock = function.getEntryBlock();
    llvm::IRBuilder<> entryBuilder(&entryBlock, entryBlock.begin());
    llvm::AllocaInst *local = entryBuilder.CreateAlloca(
        argument->getType(), nullptr, slotName + ".local");
    entryBuilder.CreateStore(argument, local);
    for (size_t index : contained) {
      StackSlotAccess &access = accesses[index];
      if (access.Inst == nullptr || access.Inst->getParent() == nullptr) {
        continue;
      }
      uint64_t relative = access.Offset - slot.StackOffset;
      llvm::IRBuilder<> builder(access.Inst);
      llvm::Value *pointer = local;
      if (relative != 0) {
        pointer = builder.CreateInBoundsGEP(
            llvm::Type::getInt8Ty(Module.getContext()), local,
            llvm::ConstantInt::get(
                llvm::Type::getInt64Ty(Module.getContext()), relative),
            slotName + ".local.ptr");
      }
      access.Inst->setOperand(access.IsStore ? 1 : 0, pointer);
      // 合并后的宽形参 alloca 只在类型 ABI 对齐上有保证；非零相对偏移
      // 不一定满足原访问的对齐要求，保守降到 align 1（绝不抬高）。
      if (relative != 0) {
        if (auto *load = llvm::dyn_cast<llvm::LoadInst>(access.Inst)) {
          if (relative % load->getAlign().value() != 0) {
            load->setAlignment(llvm::Align(1));
          }
        } else if (auto *store =
                       llvm::dyn_cast<llvm::StoreInst>(access.Inst)) {
          if (relative % store->getAlign().value() != 0) {
            store->setAlignment(llvm::Align(1));
          }
        }
      }
    }
  }
}

void InterfaceRewriter::rewriteBody(llvm::Function &function) {
  auto shapeIt = ActiveShapes.find(&function);
  const SignatureShape *shape =
      shapeIt != ActiveShapes.end() ? shapeIt->second : nullptr;

  std::vector<llvm::CallInst *> entries;
  std::vector<llvm::CallInst *> callIns;
  std::vector<llvm::CallInst *> callOuts;
  std::vector<llvm::CallInst *> exits;
  for (llvm::Instruction &inst : llvm::instructions(function)) {
    auto *call = llvm::dyn_cast<llvm::CallInst>(&inst);
    if (call == nullptr) {
      continue;
    }
    std::optional<NativeRegisterBoundaryInfo> info =
        parseNativeRegisterBoundary(*call);
    if (!info) {
      continue;
    }
    switch (info->Kind) {
    case NativeRegisterBoundaryKind::Entry:
      entries.push_back(call);
      break;
    case NativeRegisterBoundaryKind::CallIn:
      callIns.push_back(call);
      break;
    case NativeRegisterBoundaryKind::CallOut:
      callOuts.push_back(call);
      break;
    case NativeRegisterBoundaryKind::Exit:
      exits.push_back(call);
      break;
    }
  }

  for (llvm::CallInst *node : entries) {
    std::optional<NativeRegisterBoundaryInfo> info =
        parseNativeRegisterBoundary(*node);
    if (!info) {
      continue;
    }
    llvm::IRBuilder<> builder(node);
    llvm::Value *value =
        shape != nullptr
            ? buildEntryValue(function, *shape, *info, builder)
            : registerRead(builder, info->Global, info->BitOffset,
                           info->BitWidth,
                           unitName(info->Global) + ".entry_read");
    if (value == nullptr) {
      continue;
    }
    node->replaceAllUsesWith(value);
    node->eraseFromParent();
    ++Summary.EntryNodes;
  }

  if (shape != nullptr) {
    rewriteStackParamLoads(function, *shape);
  }

  // 没有被内部调用重写消费的 call_in：调用前落寄存器写（外部/间接调用）。
  for (llvm::CallInst *node : callIns) {
    std::optional<NativeRegisterBoundaryInfo> info =
        parseNativeRegisterBoundary(*node);
    if (!info) {
      continue;
    }
    if (valueIsSameRegisterEntryRead(info->Value, info->Global)) {
      node->eraseFromParent();
      ++Summary.CallInNodes;
      continue;
    }
    llvm::IRBuilder<> builder(node);
    registerWrite(builder, info->Global, info->BitOffset, info->BitWidth,
                  info->Value, unitName(info->Global) + ".arg_store");
    node->eraseFromParent();
    ++Summary.CallInNodes;
    ++Summary.ExternalCallsMaterialized;
  }

  // 同上：没被重写的 call_out 落调用后寄存器读。
  for (llvm::CallInst *node : callOuts) {
    std::optional<NativeRegisterBoundaryInfo> info =
        parseNativeRegisterBoundary(*node);
    if (!info) {
      continue;
    }
    llvm::IRBuilder<> builder(node);
    llvm::Value *value = nullptr;
    if (callOutObservedMask(node, info->BitWidth).isZero()) {
      // 没有被任何语义 sink 观察到：未观察位直接填 0。
      value = llvm::ConstantInt::get(node->getType(), 0);
    } else {
      value = registerRead(builder, info->Global, info->BitOffset,
                           info->BitWidth,
                           unitName(info->Global) + ".clobber_read");
    }
    if (value == nullptr) {
      continue;
    }
    node->replaceAllUsesWith(value);
    node->eraseFromParent();
    ++Summary.CallOutNodes;
  }

  rewriteReturns(function, shape, exits);
  for (llvm::CallInst *node : exits) {
    if (node->getParent() != nullptr) {
      node->eraseFromParent();
    }
    ++Summary.ExitNodes;
  }
}

void InterfaceRewriter::rewriteReturns(llvm::Function &function, const SignatureShape *shape,
                    llvm::ArrayRef<llvm::CallInst *> exits) {
  for (llvm::BasicBlock &block : function) {
    auto *ret = llvm::dyn_cast<llvm::ReturnInst>(block.getTerminator());
    if (ret == nullptr) {
      continue;
    }
    if (shape == nullptr || shape->Returns.empty()) {
      if (ret->getReturnValue() != nullptr) {
        llvm::IRBuilder<> builder(ret);
        builder.CreateRetVoid();
        ret->eraseFromParent();
      }
      continue;
    }
    llvm::IRBuilder<> builder(ret);
    std::vector<llvm::Value *> values;
    for (const NativeSignatureSlot &slot : shape->Returns) {
      std::vector<BitSource> sources;
      if (slot.Unit != nullptr) {
        // 先 exit（写过的位），再形参（ReturnEntry 双向位）；重叠的位不会
        // 被重复拼，剩下的位落寄存器读。
        for (llvm::CallInst *node : exits) {
          if (node->getParent() != &block) {
            continue;
          }
          std::optional<NativeRegisterBoundaryInfo> info =
              parseNativeRegisterBoundary(*node);
          if (!info || info->Global != slot.Unit->Global) {
            continue;
          }
          sources.push_back(
              BitSource{info->Value, info->BitOffset, info->BitWidth});
        }
        for (const BitSource &source :
             paramSources(function, *shape, slot.Unit->Global, builder)) {
          sources.push_back(source);
        }
      }
      llvm::Value *bits = assembleRange(
          builder, slot.Unit->Global, slot.OffsetBits, slot.SizeBits,
          sources, /*readGaps=*/true, slot.Unit->Name + ".ret_bits");
      llvm::Value *value = bitsToSlot(builder, bits, slot);
      if (value == nullptr) {
        value = llvm::Constant::getNullValue(slotType(slot));
      }
      values.push_back(value);
    }
    llvm::Value *returnValue = nullptr;
    if (values.size() == 1) {
      returnValue = values.front();
    } else {
      llvm::Type *structType = returnTypeForShape(Module.getContext(), *shape);
      returnValue = llvm::UndefValue::get(structType);
      for (unsigned index = 0; index < values.size(); ++index) {
        returnValue = builder.CreateInsertValue(returnValue, values[index],
                                                index);
      }
    }
    builder.CreateRet(returnValue);
    ret->eraseFromParent();
  }
}

} // namespace notdec::bin2llvm
